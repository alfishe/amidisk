"""The merged tree of a partition's layers, bottom first."""

import contextlib
import hashlib
import os
import sys

from ..blkdev import BlockDeviceError
from ..fs.ffs import FSError
from ..fs.ngfs import NGFSVolume
from ..image import ImageError, open_image
from ..rdb.rdisk import RDiskError
from .common import (
    ComposeError, NameRules, amiga_from_host, glob_match, host_from_amiga, host_mtime,
    join, link_target, raw_bytes, read_softlink, service_file, shown, split, to_amiga,
    unix_time, whiteout_file,
)
from .sidecar import Meta, load_folder_meta

STAGE_SIZE = 4 << 30        # sparse
NGF0 = 0x4E474600


class Node:
    __slots__ = ("name", "is_dir", "layer", "host_path", "src_path", "size", "mtime",
                 "protect", "comment", "softlink", "children")

    def __init__(self, name=b"", is_dir=False, layer=-1, host_path="", src_path=b"", size=0,
                 mtime=0, protect=0, comment=b"", softlink=b""):
        self.name = name
        self.is_dir = is_dir
        self.layer = layer          # index of the layer that supplied it
        self.host_path = host_path
        self.src_path = src_path    # image layers: the path in the source volume
        self.size = size
        self.mtime = mtime          # Unix seconds, Amiga clock as UTC
        self.protect = protect
        self.comment = comment
        self.softlink = softlink
        self.children = {}          # NameRules.key(name) -> Node

    def ordered(self):
        """Children in build order: byte-wise by Amiga name."""
        return sorted(self.children.values(), key=lambda n: n.name)


class UnionReport:
    def __init__(self):
        self.lines = []             # "shadow DH0:path (layer a over b)" etc.
        self.files = self.dirs = self.bytes = 0


def find(root, path, rules):
    node = root
    for name in split(path):
        node = node.children.get(rules.key(name)) if node.is_dir else None
        if node is None:
            return None
    return node


class Sources:
    """Open volumes of image and archive layers, kept from the union to the
    build; scratch images of archives are removed at the end."""

    def __init__(self):
        self._open = {}
        self._stages = []

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        for image, _ in self._open.values():
            image.close()
        for path in self._stages:
            with contextlib.suppress(OSError):
                os.remove(path)

    def volume(self, index, layer):
        if index not in self._open:
            image = None
            try:
                image = open_image(self._stage(index, layer) if layer.archive else layer.image)
                self._open[index] = (image, image.get_volume(layer.partition).mount())
            except (ComposeError, ImageError, FSError, BlockDeviceError, RDiskError,
                    ValueError, OSError) as ex:
                if image:
                    image.close()
                raise ComposeError("layer %s: %s: %s" % (
                    layer.name, layer.image or layer.archive, ex)) from ex
        return self._open[index][1]

    def _stage(self, index, layer):
        """The archive unpacked into a scratch NGFS volume (254-byte names,
        dates kept) by the same code as `amidisk put`."""
        from ..archives import get_handler
        from ..blkdev import open_blkdev
        from ..cli import truncate_name

        if not os.path.isfile(layer.archive):
            raise ComposeError("no such file")
        handler = get_handler(layer.archive)
        if handler is None:
            raise ComposeError("not an archive this build reads")
        os.makedirs(layer.stage_dir, exist_ok=True)
        path = os.path.join(layer.stage_dir, "stage-%d-%d-%s.hdf" % (
            os.getpid(), index, hashlib.md5(raw_bytes(layer.archive)).hexdigest()))
        self._stages.append(path)
        with open(path, "wb") as fh:
            fh.truncate(STAGE_SIZE)
        dev = open_blkdev(path, read_only=False)
        try:
            NGFSVolume(dev).format(b"Stage", NGF0)
            vol = NGFSVolume(dev).open()
            # stdout belongs to the caller: `compose image` prints a path there
            with contextlib.redirect_stdout(sys.stderr), vol.bulk():
                if not handler.test_archive():
                    raise ComposeError("a damaged archive")
                handler.stream_to_volume(vol, "", truncate_name, vol.max_name_len, 0, b"")
        finally:
            dev.close()
        return path


class _Union:
    def __init__(self, part, rules, report, sources):
        self.part, self.rules, self.report, self.sources = part, rules, report, sources
        self.root = Node(is_dir=True)
        self.index, self.layer = -1, None

    def note(self, text):
        self.report.lines.append(text)

    def add(self, index, layer):
        self.index, self.layer = index, layer
        name = self.part.name
        whiteouts = list(layer.whiteout)
        if layer.folder:
            whiteouts += whiteout_file(layer.host_folder())
        for path in whiteouts:
            parts = split(path)
            if not parts:
                continue
            parent = find(self.root, b"/".join(parts[:-1]), self.rules)
            gone = parent and parent.is_dir and parent.children.pop(self.rules.key(parts[-1]), None)
            self.note("whiteout %s:%s%s (layer %s)" % (
                name, shown(path), "" if gone else ": nothing below", layer.name))
        for path in layer.opaque:
            node = find(self.root, path, self.rules)
            if node and node.is_dir and node.children:
                node.children.clear()
                self.note("opaque %s:%s (layer %s)" % (name, shown(path), layer.name))
        if layer.image or layer.archive:
            vol = self.sources.volume(index, layer)
            self.overlay_image(vol, to_amiga(layer.source_path).rstrip(b"/"),
                               self.ensure_dir(layer.mount), layer.mount)
        elif layer.folder:
            folder = layer.host_folder()
            if not os.path.isdir(folder):
                raise ComposeError("layer %s: %s is not a folder" % (layer.name, folder))
            self.overlay(folder, self.ensure_dir(layer.mount), layer.mount)

    def ensure_dir(self, path):
        node = self.root
        for name in split(path):
            key = self.rules.key(name)
            child = node.children.get(key)
            if child and not child.is_dir:
                self.note("replace %s:%s (a file) with a directory (layer %s)" % (
                    self.part.name, shown(name), self.layer.name))
                child = None
            if child is None:
                child = node.children[key] = Node(name, True, self.index)
            node = child
        return node

    def included(self, path, is_dir):
        if any(glob_match(x, path, self.rules) for x in self.layer.exclude):
            return False
        return (is_dir or not self.layer.include
                or any(glob_match(x, path, self.rules) for x in self.layer.include))

    def host_time(self, meta, path):
        if meta.mtime is not None:
            return meta.mtime
        t = host_mtime(path)
        return t if self.part.utc else amiga_from_host(t)

    def image_time(self, entry):
        # archives come through amidisk's import, which made their dates local
        t = unix_time(entry)
        return host_from_amiga(t) if self.part.utc and self.layer.archive else t

    def place(self, into, node, label):
        """A file or link takes its place in the merged tree."""
        key = self.rules.key(node.name)
        old = into.children.pop(key, None)
        if old:
            verb = "replace" if old.is_dir else "shadow"
            why = ("a link of layer %s" % self.layer.name if node.softlink and not node.host_path
                   else "layer %s over %s" % (self.layer.name, self.part.layers[old.layer].name))
            self.note("%s %s (%s)" % (verb, label, why))
        into.children[key] = node

    def place_dir(self, into, name, label):
        """(the merged folder, whether this layer made it)"""
        key = self.rules.key(name)
        old = into.children.get(key)
        if old and not old.is_dir:
            self.note("replace %s (a file of layer %s) with a directory" % (
                label, self.part.layers[old.layer].name))
            old = None
        created = old is None
        if created:
            old = into.children[key] = Node(name, True)
        old.layer = self.index
        return old, created

    def drop_empty(self, into, node, created):
        # a folder only walked for an include filter that took nothing from it
        if created and self.layer.include and not node.children:
            del into.children[self.rules.key(node.name)]

    def refused(self, name, rel, label):
        """Names the target cannot hold or makes itself."""
        if len(name) > self.rules.max_len:
            self.note("skip %s: longer than %d bytes" % (label, self.rules.max_len))
        elif not rel and self.rules.is_reserved(name):
            self.note("skip %s: the file system makes its own" % label)
        else:
            return False
        return True

    def overlay(self, folder, into, rel):
        """Host folder `folder` onto merged directory `into` (Amiga path `rel`)."""
        layer = self.layer
        try:
            with os.scandir(folder) as it:
                entries = sorted(it, key=lambda e: raw_bytes(e.name))
        except OSError as ex:
            raise ComposeError("cannot read %s: %s" % (folder, ex.strerror)) from None
        seen = {}                               # key -> name, within this layer
        metas = load_folder_meta(folder)
        for e in entries:
            if service_file(e.name):
                continue
            meta = metas.get(e.name) or Meta()
            name = to_amiga(e.name) if meta.amiga_name is None else meta.amiga_name
            label = "%s:%s%s" % (self.part.name, shown(rel) + "/" if rel else "", e.name)
            if not name or any(c in b":/" or c < 0x20 for c in name):
                self.note("skip %s: not a valid Amiga name" % label)
                continue
            if self.refused(name, rel, label):
                continue
            key = self.rules.key(name)
            if key in seen:
                text = "conflict %s: same name as '%s' in layer %s" % (
                    label, shown(seen[key]), layer.name)
                if layer.conflict_error:
                    raise ComposeError(text)
                self.note(text + " (kept the first)")
                continue
            seen[key] = name
            if e.is_symlink():
                target = link_target(os.readlink(e.path))
                if target:
                    self.place(into, Node(name, layer=self.index, softlink=target,
                                          mtime=self.host_time(meta, e.path)), label)
                    continue
                self.note("follow %s: a link to an absolute host path is copied" % label)
            is_dir = os.path.isdir(e.path)
            if not is_dir and not os.path.isfile(e.path):
                self.note("skip %s: not a file or folder" % label)
                continue
            path = join(rel, name)
            if not self.included(path, is_dir):
                continue
            if is_dir:
                node, created = self.place_dir(into, name, label)
                node.host_path = e.path
                node.mtime = self.host_time(meta, e.path)
                node.protect = meta.protect or 0
                node.comment = meta.comment or b""
                self.overlay(e.path, node, path)
                self.drop_empty(into, node, created)
            else:
                self.place(into, Node(
                    name, layer=self.index, host_path=e.path, size=os.stat(e.path).st_size,
                    mtime=self.host_time(meta, e.path), protect=meta.protect or 0,
                    comment=meta.comment or b"", softlink=meta.softlink or b""), label)

    def overlay_image(self, vol, src, into, rel):
        """Directory `src` of an image volume onto merged directory `into`."""
        for e in sorted(vol.list_dir(src), key=lambda e: bytes(e.name)):
            name = bytes(e.name)
            src_path, path = join(src, name), join(rel, name)
            label = "%s:%s" % (self.part.name, shown(path))
            if not src and e.is_dir() and name in (b".recycled", b".restored"):
                continue
            link = None
            if e.is_link():
                link = read_softlink(vol, src_path)
                if not link:
                    self.note("skip %s: a hard link (layer %s)" % (label, self.layer.name))
                    continue
            if self.refused(name, rel, label) or not self.included(path, e.is_dir()):
                continue
            if link:
                self.place(into, Node(name, layer=self.index, softlink=link,
                                      mtime=self.image_time(e)), label)
            elif e.is_dir():
                node, created = self.place_dir(into, name, label)
                node.src_path = src_path
                node.mtime = self.image_time(e)
                node.protect, node.comment = e.protect, bytes(e.comment)
                self.overlay_image(vol, src_path, node, path)
                self.drop_empty(into, node, created)
            else:
                self.place(into, Node(
                    name, layer=self.index, src_path=src_path, size=e.size,
                    mtime=self.image_time(e), protect=e.protect, comment=bytes(e.comment)), label)


def _count(node, report):
    for child in node.children.values():
        if child.is_dir:
            report.dirs += 1
            _count(child, report)
        else:
            report.files += 1
            report.bytes += child.size


def build_union(part, rules=None, sources=None):
    """(root Node, UnionReport) of a partition's layers. ComposeError on an
    error-policy conflict or an unreadable source."""
    with Sources() if sources is None else contextlib.nullcontext(sources) as src:
        report = UnionReport()
        union = _Union(part, rules or NameRules(part.dos_type), report, src)
        for i, layer in enumerate(part.layers):
            union.add(i, layer)
        _count(union.root, report)
        return union.root, report
