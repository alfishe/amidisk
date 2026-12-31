"""Write-back of a session into writable folder layers (§3.6).

The session is compared with the base image, both read by the same engine, so
names, dates and bits compare exactly. Every difference is attributed with
the union of the layers:

  created, modified         the file, folder or link in the writable layer
                            (copy-up when it came from a lower layer)
  protection/comment/date   .amimeta.json of the host folder (+ host date)
  deleted                   on_delete: whiteout (default: the layer's own copy
                            removed, a lower one listed in
                            .amicompose-whiteout), delete (own copy only),
                            trash (moved to .amicompose-trash), ignore

A file is "modified" when its size or date differs (every write dates it),
else only its bits or comment are. Changes the layer cannot hold are listed
as skipped.
"""

import json
import os
import shutil
import time
from dataclasses import replace

from ..image import DiskImage, ImageError
from .cache import content_key
from .common import (
    TRASH_FOLDER, WHITEOUT_FILE, ComposeError, NameRules, amiga_from_host, host_from_amiga,
    iso, join, raw_bytes, read_softlink, service_file, shown, split, to_amiga, unix_time,
    whiteout_file,
)
from .sidecar import flags_from_protect, load_folder_meta
from .union import build_union, find


class Skip(Exception):
    """A change the layer cannot hold."""


class WritebackResult:
    def __init__(self):
        self.plan = []              # one line per operation, "skip ..." for those not applied
        self.applied = self.skipped = 0


# ---------------------------------------------------------------- differences
def _listing(vol, path, rules):
    return {rules.key(bytes(e.name)): e for e in vol.list_dir(path)
            if path or not rules.is_reserved(bytes(e.name))}


def _state(entry):
    return entry.protect, bytes(entry.comment), unix_time(entry)


def _diff(base, session, path, rules, out):
    """Appends (kind, path, is_dir); kinds: create, modify, meta, delete."""
    b, s = _listing(base, path, rules), _listing(session, path, rules)
    for key in sorted(b.keys() | s.keys()):
        be, se = b.get(key), s.get(key)
        if be is None or se is None or (
                (be.is_dir(), be.is_link(), bytes(be.name)) != (se.is_dir(), se.is_link(), bytes(se.name))):
            if be is not None:
                out.append(("delete", join(path, bytes(be.name)), be.is_dir()))
            if se is not None:
                out.append(("create", join(path, bytes(se.name)), se.is_dir()))
            continue
        p = join(path, bytes(se.name))
        if se.is_dir():
            changed = None
        elif se.is_link():
            changed = read_softlink(base, p) != read_softlink(session, p)
        else:
            changed = (be.size, unix_time(be)) != (se.size, unix_time(se))
        if changed:
            out.append(("modify", p, False))
        elif _state(be) != _state(se):
            out.append(("meta", p, se.is_dir()))
        if se.is_dir():
            _diff(base, session, p, rules, out)


# ---------------------------------------------------------------- host side
def _host_name(amiga):
    """A host name for an Amiga name; characters Windows does not allow are
    replaced (the Amiga name then goes into the sidecar)."""
    return "".join("_" if c in '\\*?"<>|' or c < " " else c for c in shown(amiga))


def _remove(path):
    if os.path.isdir(path) and not os.path.islink(path):
        shutil.rmtree(path)
    elif os.path.lexists(path):
        os.remove(path)


def _set_time(path, t):
    if not os.path.islink(path):
        os.utime(path, (t, t))
    elif os.utime in os.supports_follow_symlinks:
        os.utime(path, (t, t), follow_symlinks=False)


class _Applier:
    """Applies the changes of one partition to its writable layer."""

    def __init__(self, part, rules, index, session, dry_run):
        self.part, self.rules, self.session, self.dry = part, rules, session, dry_run
        self.layer = layer = part.layers[index]
        self.root = layer.host_folder()
        self.mount = split(layer.mount)
        # the lower layers as the writable one sees them: its whiteouts applied
        top = replace(layer, folder="", whiteout=layer.whiteout + whiteout_file(self.root))
        self.lower = build_union(replace(part, layers=part.layers[:index] + [top]), rules)[0]
        self.listings = {}          # Amiga folder -> key -> session entry
        self.folder_metas = {}      # host folder -> its sidecars
        self.metas = {}             # host folder -> host name -> new entry (None: remove)
        self.whiteouts = set()
        self.dir_dates = {}         # Amiga path -> host folder

    # -- the session ---------------------------------------------------------
    def entry(self, path):
        parts = split(path)
        parent = b"/".join(parts[:-1])
        if parent not in self.listings:
            self.listings[parent] = {self.rules.key(bytes(e.name)): e
                                     for e in self.session.list_dir(parent)}
        return self.listings[parent].get(self.rules.key(parts[-1]))

    def to_host(self, t):
        return t if self.part.utc else host_from_amiga(t)

    def from_host(self, t):
        return t if self.part.utc else amiga_from_host(t)

    # -- one change ----------------------------------------------------------
    def apply(self, kind, path, is_dir):
        """What was done beyond the plain operation; raises Skip."""
        rel = split(path)
        n = len(self.mount)
        if [self.rules.key(c) for c in rel[:n]] != [self.rules.key(c) for c in self.mount]:
            raise Skip("outside the mount of layer " + self.layer.name)
        rel = rel[n:]
        if not rel:
            raise Skip("the mount folder of layer %s (its bits and date come from below)"
                       % self.layer.name)
        if kind == "delete":
            return self.delete(path, rel)
        host = self.resolve(rel, True)
        if kind != "meta":
            self.copy_out(path, host)
            return ""
        if not os.path.lexists(host):
            if is_dir:                          # copy-up of a folder for its bits and date
                if not self.dry:
                    os.makedirs(host)
                self.dir_dates[path] = host
                self.write_meta(path, host)
            else:
                self.copy_out(path, host)
            return "copy-up"
        self.write_meta(path, host)
        if is_dir:
            self.dir_dates[path] = host
        elif not self.dry:
            _set_time(host, self.to_host(unix_time(self.entry(path))))
        return ""

    def delete(self, path, rel):
        host = self.resolve(rel, False)
        mode = self.layer.on_delete
        if mode == "ignore":
            raise Skip("on_delete ignore")
        how = []
        if os.path.lexists(host):
            if mode == "trash":
                how.append("moved to " + TRASH_FOLDER)
                if not self.dry:
                    target = os.path.join(self.root, TRASH_FOLDER, *map(_host_name, rel))
                    os.makedirs(os.path.dirname(target), exist_ok=True)
                    n = 1
                    while os.path.lexists(target):
                        target += ".%d" % n
                        n += 1
                    os.rename(host, target)
            else:
                how.append("removed")
                if not self.dry:
                    _remove(host)
            self.metas.setdefault(os.path.dirname(host), {})[os.path.basename(host)] = None
        if find(self.lower, path, self.rules):
            if mode == "delete":
                how.append("a lower layer still has it")
            else:
                self.whiteouts.add(path)
                how.append("whiteout")
        return ", ".join(how)

    # -- files ---------------------------------------------------------------
    def folder_meta(self, folder):
        if folder not in self.folder_metas:
            self.folder_metas[folder] = load_folder_meta(folder)
        return self.folder_metas[folder]

    def resolve(self, rel, create_parents):
        """The host path of a layer-relative Amiga path: existing host names
        by the file system's rules; missing parents are created."""
        host, amiga = self.root, self.layer.mount
        for i, name in enumerate(rel):
            amiga = join(amiga, name)
            found = None
            if os.path.isdir(host):
                metas = self.folder_meta(host)
                for h in sorted(os.listdir(host), key=raw_bytes):
                    meta = metas.get(h)
                    own = meta.amiga_name if meta and meta.amiga_name is not None else to_amiga(h)
                    if not service_file(h) and self.rules.key(own) == self.rules.key(name):
                        found = h
                        break
            host = os.path.join(host, found or _host_name(name))
            if i + 1 < len(rel):
                if create_parents and not self.dry and not os.path.isdir(host):
                    os.makedirs(host)
                    self.write_meta(amiga, host)    # a copied-up folder takes its bits and date
                self.dir_dates[amiga] = host
        return host

    def copy_out(self, path, host):
        e = self.entry(path)
        if e is None:
            raise Skip("gone from the session")
        if self.dry:
            return
        if e.is_dir():
            if os.path.lexists(host) and not os.path.isdir(host):
                os.remove(host)
            os.makedirs(host, exist_ok=True)
            self.write_meta(path, host)
            self.dir_dates[path] = host
            for child in self.session.list_dir(path):
                name = bytes(child.name)
                self.copy_out(join(path, name), os.path.join(host, _host_name(name)))
            return
        target = read_softlink(self.session, path) if e.is_link() else None
        if e.is_link() and not target:
            raise Skip("a hard link")
        _remove(host)
        if target:
            rest = target.lstrip(b"/")
            os.symlink("../" * (len(target) - len(rest)) + shown(rest), host)
        else:
            with open(host, "wb") as fh:
                for chunk in self.session.read_file(path):
                    fh.write(chunk)
        self.write_meta(path, host)
        _set_time(host, self.to_host(unix_time(e)))

    # -- sidecars ------------------------------------------------------------
    def write_meta(self, path, host):
        """What the sidecar must say so that the next build reads the
        session's entry back: bits and comment when set, the name when the
        host name does not carry it, the date when the host date cannot
        (links, times the local clock skips) -- or all of them when another
        sidecar (.uaem, _UAEFSDB.___) speaks of the entry."""
        e = self.entry(path)
        if e is None:
            return
        folder, name = os.path.split(host)
        amiga, date = bytes(e.name), unix_time(e)
        other = name in self.folder_meta(folder)
        meta = {}
        if to_amiga(name) != amiga:
            meta["name"] = shown(amiga)
        if e.protect or other:
            meta["protect"] = flags_from_protect(e.protect)
        if e.comment or other:
            meta["comment"] = shown(bytes(e.comment))
        if e.is_link() or other or self.from_host(self.to_host(date)) != date:
            meta["date"] = iso(date)
        self.metas.setdefault(folder, {})[name] = meta

    def flush_meta(self, folder, changes):
        path = os.path.join(folder, ".amimeta.json")
        value = {}
        if os.path.isfile(path):
            with open(path, encoding="utf-8") as fh:
                value = json.load(fh)
        entries = value.setdefault("entries", {})
        for name, meta in sorted(changes.items()):
            if meta:
                entries[name] = meta
            else:
                entries.pop(name, None)
        if not entries and len(value) == 1:
            if os.path.isfile(path):
                os.remove(path)
            return
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(value, fh, indent=2, ensure_ascii=False)
            fh.write("\n")

    def finish(self):
        """Everything deferred: sidecars, then folder dates, deepest first."""
        if self.dry:
            return
        for folder, changes in sorted(self.metas.items()):
            if os.path.isdir(folder):
                self.flush_meta(folder, changes)
        if self.whiteouts:
            with open(os.path.join(self.root, WHITEOUT_FILE), "ab") as fh:
                for path in sorted(self.whiteouts):
                    fh.write(shown(path).encode("utf-8") + b"\n")
        for path, host in sorted(self.dir_dates.items(), key=lambda kv: -kv[0].count(b"/")):
            e = self.entry(path)
            if e is not None and os.path.isdir(host):
                _set_time(host, self.to_host(unix_time(e)))


def _mount(image, spec, part):
    try:
        ref = image.get_volume(part.name)
    except ImageError:
        if len(spec.partitions) != 1:
            raise
        ref = image.get_volume("")          # a single volume, an ADF (DF0)
    return ref.mount()


def write_back(spec, base_image, session, dry_run=False, journal=None, log=None):
    """Write the guest's changes into each partition's topmost writable layer.

    `session` is any block device that holds the base and the guest's writes.
    The base must be the image of the current inputs: else ComposeError."""
    stem = os.path.splitext(os.path.basename(base_image))[0]
    key = content_key(spec)
    if stem != key:
        raise ComposeError(
            "the layers changed since the session's base was built (%s, now %s): write-back "
            "would apply the changes to other files" % (os.path.basename(base_image), key))
    result = WritebackResult()
    ses = DiskImage("", blkdev=session)
    with DiskImage(base_image) as base:
        for part in spec.partitions:
            _write_back_partition(spec, part, base, ses, dry_run, log, result)
    if journal and not dry_run and result.plan:
        with open(journal, "a", encoding="utf-8", newline="\n") as fh:
            fh.write("# write-back %s base %s\n" % (iso(int(time.time())), stem))
            fh.writelines(line + "\n" for line in result.plan)
    return result


def _write_back_partition(spec, part, base, ses, dry_run, log, result):
    rules = NameRules(part.dos_type)
    session = _mount(ses, spec, part)
    diffs = []
    _diff(_mount(base, spec, part), session, b"", rules, diffs)
    if not diffs:
        return
    index = max((i for i, layer in enumerate(part.layers) if layer.writable), default=-1)
    full = applier = None
    if index >= 0:
        full = build_union(part, rules)[0]
        applier = _Applier(part, rules, index, session, dry_run)
    for kind, path, is_dir in diffs:
        line = "%s %s:%s%s" % (kind, part.name, shown(path), "/" if is_dir else "")
        try:
            if applier is None:
                raise Skip("no writable layer")
            node = find(full, path, rules)
            if node and node.layer > index and not node.is_dir:
                raise Skip("layer %s above the writable one has it" % part.layers[node.layer].name)
            how = applier.apply(kind, path, is_dir)
            line += " -> %s%s" % (applier.layer.name, " (%s)" % how if how else "")
            result.applied += 1
        except Skip as ex:
            line = "skip %s: %s" % (line, ex)
            result.skipped += 1
        result.plan.append(line)
        if log:
            log(line)
    if applier:
        applier.finish()
