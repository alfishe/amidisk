"""`amidisk compose plan|ls|image|session|flatten|writeback|build`."""

import os
import sys

from ..blkdev import ImageFileBlkDev
from .build import build_image
from .cache import build_cached, cache_folder, content_key
from .common import ComposeError, NameRules, join, shown
from .descriptor import load_descriptor
from .session import ComposedSession
from .union import build_union
from .writeback import write_back


def _say(text, stream=None):
    print(text, file=stream or sys.stdout)


def cmd_plan(args):
    from ..cli import human_size

    for p in load_descriptor(args.descriptor).partitions:
        _, report = build_union(p, NameRules(p.dos_type))
        _say("%s: %d files, %d folders, %s from %d layer(s)" % (
            p.name, report.files, report.dirs, human_size(report.bytes), len(p.layers)))
        for line in report.lines:
            _say("  " + line)
    return 0


def cmd_ls(args):
    spec = load_descriptor(args.descriptor)
    name = args.partition
    part = next((p for p in spec.partitions if not name or p.name.upper() == name.upper()), None)
    if part is None:
        raise ComposeError("no partition " + name)

    def show(node, path):
        for child in node.ordered():
            p = join(path, child.name)
            layer = part.layers[child.layer].name if child.layer >= 0 else ""
            if child.is_dir:
                _say("      <dir>  %s/  [%s]" % (shown(p), layer))
                show(child, p)
            else:
                _say("%11d  %s  [%s]" % (child.size, shown(p), layer))

    show(build_union(part, NameRules(part.dos_type))[0], b"")
    return 0


def cmd_build(args):
    from ..cli import human_size

    result = build_image(load_descriptor(args.descriptor), args.image, force=args.force,
                         check=not args.no_check, log=_say)
    _say("built %s (%s)" % (args.image, human_size(result.image_size)))
    return 0


def cmd_image(args):
    spec = load_descriptor(args.descriptor)

    def log(text):
        _say(text, sys.stderr)

    path, built = build_cached(spec, args.cache, log=None if args.quiet else log)
    if not args.quiet:
        log("%s %s" % ("built" if built else "cached", content_key(spec)))
    _say(path)                          # stdout: the path only, for scripts
    return 0


def cmd_session(args):
    d = load_descriptor(args.descriptor)
    path = {"delta": d.delta or d.descriptor_path + ".delta",
            "flat": d.flat or d.descriptor_path + ".flat.hdf",
            "writeback": d.descriptor_path + ".writeback.log"}.get(d.session)
    _say("%s %s" % (d.session, path) if path else d.session)
    return 0


def cmd_writeback(args):
    """From the descriptor's delta file, or from a raw image of base and
    session (an emulator's own overlay flattened) made on the base --key."""
    spec = load_descriptor(args.descriptor)
    journal = spec.descriptor_path + ".writeback.log"
    if args.image:
        base = os.path.join(cache_folder(spec, args.cache),
                            (args.key or content_key(spec)) + ".hdf")
        dev = ImageFileBlkDev(args.image)
        try:
            result = write_back(spec, base, dev, args.dry_run, journal, _say)
        finally:
            dev.close()
    else:
        spec.session = "delta"
        with ComposedSession(spec, args.cache) as session:
            delta = session.delta_path()
            if not session.restored_blocks:
                raise ComposeError("no session to write back: %s is missing or empty" % delta)
            result = session.write_back(args.dry_run, journal, _say)
        if not args.dry_run:            # the base it was made for is gone with the layers' change
            os.replace(delta, delta + ".written-back")
            _say("the delta is kept as %s.written-back" % delta)
    _say("%s %d, skipped %d" % ("would apply" if args.dry_run else "applied",
                                result.applied, result.skipped))
    return 3 if result.skipped else 0


def cmd_flatten(args):
    spec = load_descriptor(args.descriptor)
    if args.delta:
        spec.session, spec.delta = "delta", args.delta
    with ComposedSession(spec, args.cache) as session:
        session.flatten(args.image)
        _say("flattened %s (%d sectors from the delta)" % (args.image, session.restored_blocks))
    return 0


def add_parser(commands):
    """The `compose` command with its subcommands."""
    top = commands.add_parser("compose", help="build a disk image from layers of host folders "
                                              "(descriptor *.amicompose.json or .yaml)")
    sub = top.add_subparsers(dest="compose_cmd", required=True)

    def add(name, func, text):
        p = sub.add_parser(name, help=text)
        p.add_argument("descriptor", help="descriptor file")
        p.set_defaults(func=func)
        return p

    add("plan", cmd_plan, "show what each partition gets from its layers")
    p = add("ls", cmd_ls, "list a partition's merged tree")
    p.add_argument("-p", "--partition", default="", help="partition (default: the first)")
    p = add("image", cmd_image, "print the cached image's path, building it when the inputs changed")
    p.add_argument("--cache", default="", help="cache folder (default: .amicompose-cache beside it)")
    p.add_argument("-q", "--quiet", action="store_true", help="print the path only")
    add("session", cmd_session, "print the descriptor's session policy and file")
    p = add("flatten", cmd_flatten, "write base image + delta as a new image")
    p.add_argument("image", help="output image")
    p.add_argument("--delta", default="", help="delta file (default: the descriptor's)")
    p.add_argument("--cache", default="", help="cache folder")
    p = add("writeback", cmd_writeback, "write the guest's changes back into the writable folder layers")
    p.add_argument("--image", default="", help="raw image of base + session (default: the descriptor's delta)")
    p.add_argument("--key", default="", help="content key of the base the --image session ran on")
    p.add_argument("--cache", default="", help="cache folder")
    p.add_argument("-n", "--dry-run", action="store_true", help="print the plan only")
    p = add("build", cmd_build, "build the image")
    p.add_argument("image", help="output image")
    p.add_argument("--force", action="store_true", help="overwrite an existing image")
    p.add_argument("--no-check", action="store_true", help="skip the file system check after the build")
