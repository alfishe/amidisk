"""Amiga metadata stored next to host files (doc/layered-volumes-design.md §4).

  .amimeta.json   this module's own, one per folder
  <file>.uaem     FS-UAE / Amiberry, one text line per file:
                  "hsparwed YYYY-MM-DD HH:MM:SS.cc comment"
  _UAEFSDB.___    WinUAE's generic fsdb, one per folder: 600-byte records,
                  valid(1) mode(4, BE, Amiga protection) aname(257, Latin-1)
                  nname(257, host) comment(81)

Precedence per field: .amimeta.json, then .uaem, then _UAEFSDB.___.
"""

import calendar
import json
import os
import re
from dataclasses import dataclass, fields
from typing import Optional

from ..fs.util import PROT_FLAGS, protect_to_str
from .common import ComposeError, to_amiga

RECORD = 1 + 4 + 257 + 257 + 81


@dataclass
class Meta:
    amiga_name: Optional[bytes] = None
    protect: Optional[int] = None
    comment: Optional[bytes] = None
    mtime: Optional[int] = None         # Unix seconds (Amiga clock as UTC)
    softlink: Optional[bytes] = None

    def fill_from(self, lower):
        """Take the fields this one lacks."""
        for f in fields(self):
            if getattr(self, f.name) is None:
                setattr(self, f.name, getattr(lower, f.name))
        return self


def parse_time(text):
    """"YYYY-MM-DD HH:MM:SS", also with 'T'; fractions and zone are ignored."""
    m = re.match(r"\s*(\d{1,4})-(\d{1,2})-(\d{1,2})[ T](\d{1,2}):(\d{1,2}):(\d{1,2})", text)
    if not m:
        return None
    f = tuple(int(x) for x in m.groups())
    return calendar.timegm(f) if 1 <= f[1] <= 12 else None


def protect_from_flags(text):
    """Amiga protection of an "hsparwed" string; None when it is none."""
    if len(text) != 8:
        return None
    flags = 0
    for i, c in enumerate(text):
        if c == PROT_FLAGS[i]:
            flags |= 1 << (7 - i)
        elif c != "-":
            return None
    return flags ^ 0xF                  # rwed: letter = allowed = bit clear


def flags_from_protect(protect):
    return protect_to_str(protect & 0xFF)


def parse_uaem(data):
    if data.startswith(b"\xef\xbb\xbf"):
        data = data[3:]
    data = data.rstrip(b"\r\n")
    protect = protect_from_flags(data[:8].decode("latin-1"))
    if protect is None:
        return None
    meta = Meta(protect=protect)
    if len(data) >= 9 + 22:             # " YYYY-MM-DD HH:MM:SS.cc comment"
        meta.mtime = parse_time(data[9:28].decode("latin-1"))
        meta.comment = to_amiga(data[32:])
    return meta


def parse_uaefsdb(data):
    out = {}
    for o in range(0, len(data) - RECORD + 1, RECORD):
        rec = data[o:o + RECORD]
        if rec[0] == 0:                 # deleted
            continue
        aname, nname, comment = (rec[a:b].split(b"\0")[0]
                                 for a, b in ((5, 262), (262, 519), (519, 600)))
        if nname:
            out[nname.decode("utf-8", "surrogateescape")] = Meta(
                aname, int.from_bytes(rec[1:5], "big"), comment or None)
    return out


def parse_amimeta(text, where):
    try:
        value = json.loads(text)
    except (ValueError, RecursionError) as ex:
        raise ComposeError("%s: %s" % (where, ex)) from None
    if not isinstance(value, dict) or not isinstance(value.get("entries"), dict):
        raise ComposeError(where + ': {"entries": {...}} expected')
    out = {}
    for name, entry in value["entries"].items():
        at = "%s: %s" % (where, name)
        if not isinstance(entry, dict):
            raise ComposeError(at + ": an object is expected")
        meta = out[name] = Meta()
        for k, v in entry.items():
            text = isinstance(v, str)
            number = type(v) is int
            if k == "name" and text:
                meta.amiga_name = to_amiga(v)
            elif k == "protect" and number and v >= 0:
                meta.protect = v & 0xFFFFFFFF
            elif k == "protect" and text:
                meta.protect = protect_from_flags(v)
                if meta.protect is None:
                    raise ComposeError(at + ": protect: 8 letters of hsparwed or '-'")
            elif k == "comment" and text:
                meta.comment = to_amiga(v)
            elif k == "date" and text:
                meta.mtime = parse_time(v)
                if meta.mtime is None:
                    raise ComposeError(at + ": date: YYYY-MM-DDTHH:MM:SSZ")
            elif k == "date" and number:
                meta.mtime = v
            elif k == "softlink" and text:
                meta.softlink = to_amiga(v)
            else:
                raise ComposeError("%s: unknown or mistyped key '%s'" % (at, k))
    return out


def load_folder_meta(folder):
    """Metadata of the entries of one host folder, keyed by host name."""
    def read(name):
        with open(os.path.join(folder, name), "rb") as fh:
            return fh.read()

    def merge(host, meta):
        out[host] = meta.fill_from(out.get(host, Meta()))

    out = {}
    try:
        names = os.listdir(folder)
    except OSError:
        return out
    if "_UAEFSDB.___" in names:
        out = parse_uaefsdb(read("_UAEFSDB.___"))
    for name in names:
        if len(name) > 5 and name.endswith(".uaem"):
            meta = parse_uaem(read(name))
            if meta:
                merge(name[:-5], meta)
    if ".amimeta.json" in names:
        path = os.path.join(folder, ".amimeta.json")
        try:
            text = read(".amimeta.json").decode("utf-8")
        except UnicodeDecodeError as ex:
            raise ComposeError("%s: %s" % (path, ex)) from None
        for host, meta in parse_amimeta(text, path).items():
            merge(host, meta)
    return out
