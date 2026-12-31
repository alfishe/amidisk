"""Names, times and host files shared by the compose modules.

Amiga names and paths are Latin-1 `bytes`, host names and paths are `str`.
"""

import calendar
import functools
import os
import re
import time
from datetime import datetime, timedelta

from ..fs.util import UPPER_TABLE_INTL, UPPER_TABLE_STD

# A writable layer's deletions of lower entries: one partition-relative
# Amiga path (UTF-8) per line, '#' comments.
WHITEOUT_FILE = ".amicompose-whiteout"
# on_delete "trash": deleted host entries are moved here, in the layer folder.
TRASH_FOLDER = ".amicompose-trash"
CACHE_FOLDER = ".amicompose-cache"

UNIX_EPOCH = datetime(1970, 1, 1)
AMIGA_EPOCH_UNIX = 2922 * 86400


class ComposeError(ValueError):
    pass


# ---------------------------------------------------------------- names
def raw_bytes(text):
    """The host's bytes of a file name or path (UTF-8 for all others)."""
    return text.encode("utf-8", "surrogateescape")


def to_amiga(text):
    """Latin-1 form of host text: '?' for characters without one; bytes that
    are not UTF-8 are taken as they are (already in the Amiga charset)."""
    if isinstance(text, bytes):
        try:
            text = text.decode("utf-8")
        except UnicodeDecodeError:
            return text
    if any(0xDC80 <= ord(c) <= 0xDCFF for c in text):
        return raw_bytes(text)
    return text.encode("latin-1", "replace")


def shown(name):
    return name.decode("latin-1")


def join(a, b):
    return a + b"/" + b if a else b


def split(path):
    return [p for p in path.split(b"/") if p]


class NameRules:
    """How the target file system compares and limits names."""

    def __init__(self, dos_type):
        prefix, version = dos_type >> 8, dos_type & 0xFF
        self.international = True       # Latin-1 case folding
        # Root entries the file system makes itself when it is formatted: a
        # source's copy is skipped.
        self.reserved = ()
        if prefix == 0x444F53:                      # DOS\n
            self.international = version >= 2       # DOS\0, DOS\1: ASCII only
            self.max_len = 107 if version >= 6 else 30
        elif prefix == 0x4E4746:                    # NGF\n
            self.max_len = 254
            self.reserved = (b".restored",)
        else:                                       # PFS\n, PDS\n, AFS\n, SFS\n
            self.max_len = 107
            self.reserved = (b".recycled",)
        self._table = UPPER_TABLE_INTL if self.international else UPPER_TABLE_STD

    def key(self, name):
        return name.translate(self._table)

    def is_reserved(self, name):
        return any(self.key(r) == self.key(name) for r in self.reserved)


@functools.lru_cache(maxsize=1024)
def _glob(pattern):
    out = b""
    i = 0
    while i < len(pattern):
        c = pattern[i:i + 1]
        if pattern[i:i + 2] == b"**":
            out += b".*"
            i += 2
            if pattern[i:i + 1] == b"/":            # "**/" also matches no folder
                i += 1
            continue
        out += b"[^/]*" if c == b"*" else b"[^/]" if c == b"?" else re.escape(c)
        i += 1
    return re.compile(out, re.DOTALL)


def glob_match(pattern, path, rules):
    """'*' and '?' within a name, '**' across '/'; case folded by the rules."""
    return _glob(rules.key(to_amiga(pattern))).fullmatch(rules.key(path)) is not None


def link_target(host):
    """A host symlink's target in AmigaDOS form: "../" -> "/", "./" dropped;
    None for an absolute one (no Amiga meaning)."""
    if not host or host[0] == "/" or host[1:2] == ":":
        return None
    up, rest = b"", host
    while True:
        if rest.startswith("../"):
            up, rest = up + b"/", rest[3:]
        elif rest.startswith("./"):
            rest = rest[2:]
        elif rest == "..":
            up, rest = up + b"/", ""
        else:
            return up + to_amiga(rest)


# ---------------------------------------------------------------- times
# An Amiga stamp is local wall-clock time, carried as if it were UTC.
def host_mtime(path):
    try:
        return os.stat(path).st_mtime_ns // 10**9
    except OSError:
        return 0


def amiga_from_host(t):
    return calendar.timegm(time.localtime(t))


def host_from_amiga(t):
    tm = time.gmtime(t)
    return int(time.mktime(tm[:8] + (-1,)))


def to_datetime(t):
    """Unix seconds as the engines' naive datetime; 0 = now (None)."""
    return UNIX_EPOCH + timedelta(seconds=max(t, AMIGA_EPOCH_UNIX)) if t else None


def unix_time(entry):
    return int((entry.mtime() - UNIX_EPOCH).total_seconds())


def iso(t):
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(t))


# ---------------------------------------------------------------- host files
def service_file(name):
    """Metadata sidecars, the host's own litter and this module's files."""
    return (name in ("_UAEFSDB.___", ".amimeta.json", ".DS_Store", "Thumbs.db",
                     "desktop.ini", WHITEOUT_FILE, TRASH_FOLDER)
            or (len(name) > 5 and name.endswith(".uaem"))
            or name.startswith("._"))               # AppleDouble


def whiteout_file(folder):
    out = []
    try:
        with open(os.path.join(folder, WHITEOUT_FILE), "rb") as fh:
            lines = fh.read().split(b"\n")
    except OSError:
        return out
    for line in lines:
        if line.endswith(b"\r"):
            line = line[:-1]
        if not line or line.startswith(b"#"):
            continue
        path = to_amiga(line).strip(b"/")
        if path:
            out.append(path)
    return out


def read_softlink(vol, path):
    """Target of the soft link at `path`; None for anything else."""
    if not hasattr(vol, "read_softlink"):
        return None
    entry = vol.resolve(path)
    return (vol.read_softlink(entry).encode("latin-1")
            if entry.type_str() == "softlink" else None)
