"""YAML descriptors: a strict subset of YAML 1.2, read into the same value a
JSON descriptor holds.

The subset is the part a descriptor needs: block mappings and sequences
(compact "- key: value" items, sequences at the key's indentation), flow
collections that may span lines, plain, single- and double-quoted scalars,
comments, one document with optional "---"/"...". Everything else is an error
with its line and column, never a different reading: anchors, aliases, tags,
directives, block scalars, complex keys, multi-line scalars, several
documents, tabs outside quotes, duplicate keys, and plain scalars that YAML
1.1 parsers read differently (yes/no/on/off, 0755, 1_000).
"""

import re

from .common import ComposeError

FLOW = ",[]{}"
ESCAPES = {"0": "\0", "a": "\a", "b": "\b", "t": "\t", "\t": "\t", "n": "\n",
           "v": "\v", "f": "\f", "r": "\r", "e": "\x1b", " ": " ", '"': '"',
           "/": "/", "\\": "\\", "N": "\x85", "_": "\xa0", "L": "\u2028", "P": "\u2029"}
HEX_ESCAPES = {"x": 2, "u": 4, "U": 8}

INTS = re.compile(r"[-+]?[0-9]+")
HEXS = re.compile(r"0x[0-9a-fA-F]+")
FLOATS = re.compile(r"\.[0-9]+|[-+]?[0-9]+\.[0-9]*")
SIGNED_DOT = re.compile(r"[-+]\.[0-9]+")
FLOATS_EXP = re.compile(r"[-+]?(\.[0-9]+|[0-9]+(\.[0-9]*)?)[eE][-+]?[0-9]+")
SPECIALS = re.compile(r"[-+]?\.(inf|Inf|INF)|\.(nan|NaN|NAN)")
YAML11_BOOL = re.compile(r"y|Y|yes|Yes|YES|n|N|no|No|NO|on|On|ON|off|Off|OFF")
YAML11_NUM = re.compile(
    r"[-+]0x[0-9a-fA-F_]+|[-+]?(0b[01_]+|0o[0-7_]+|0[0-7_]+|0x[0-9a-fA-F_]*_[0-9a-fA-F_]*"
    r"|[0-9][0-9_]*_[0-9_]*(\.[0-9_]*)?|[0-9][0-9_]*(:[0-5]?[0-9])+(\.[0-9_]*)?"
    r"|[0-9_]*\.[0-9_]*_[0-9_]*)")


class _Parser:
    def __init__(self, text):
        if text.startswith("\ufeff"):
            text = text[1:]
        self.lines = [ln[:-1] if ln.endswith("\r") else ln for ln in text.split("\n")]
        self.li = self.col = 0

    # -- the cursor ----------------------------------------------------------
    def fail(self, what):
        # the column counts UTF-8 bytes, as the C++ tool does
        line = self.lines[self.li] if self.li < len(self.lines) else ""
        col = len(line[:self.col].encode("utf-8", "surrogatepass")) + max(0, self.col - len(line))
        raise ComposeError("yaml:%d:%d: %s" % (self.li + 1, col + 1, what))

    def ch(self, c=None):
        """The character at column c (default: the cursor), "" past the end."""
        c = self.col if c is None else c
        return self.lines[self.li][c:c + 1] if self.li < len(self.lines) else ""

    def blank(self, i):
        rest = self.lines[i].lstrip(" ")
        return not rest or rest[0] == "#"

    def marker(self, i):
        s = self.lines[i]
        return s[:3] in ("---", "...") and s[3:4] in ("", " ", "\t")

    def at_end(self):
        return self.li >= len(self.lines) or self.marker(self.li)

    def indent(self):
        return -1 if self.at_end() else self.col

    def seek_content(self, start):
        """To the first content line at or after `start`."""
        self.li, self.col = start, 0
        while self.li < len(self.lines) and self.blank(self.li):
            self.li += 1
        if not self.at_end():
            self.skip_indent()

    def skip_indent(self):
        while self.ch() == " ":
            self.col += 1
        if self.ch() == "\t":
            self.fail("a tab in indentation")

    def skip_ws(self):
        while self.ch() == " ":
            self.col += 1
        if self.ch() == "\t":
            self.fail("a tab outside quotes and comments")

    def rest_blank(self):
        c = self.col
        while self.ch(c) == " ":
            c += 1
        return self.ch(c) == "" or (self.ch(c) == "#" and (c == 0 or self.ch(c - 1) == " "))

    def finish_line(self):
        if not self.rest_blank():
            self.skip_ws()
            if self.ch() == ":":
                self.fail("unexpected ':' (quote a scalar that holds ': ' or ends in ':')")
            self.fail("unexpected '%s'" % self.ch())
        self.seek_content(self.li + 1)

    # -- scalars -------------------------------------------------------------
    def seq_entry(self):
        if self.ch() != "-":
            return False
        n = self.ch(self.col + 1)
        if n == "\t":
            self.col += 1
            self.fail("a tab after '-'")
        return n in ("", " ")

    def plain_start(self, c, flow):
        x = self.ch(c)
        if x in ("", " ", "\t") or (flow and x == ":"):     # YAML 1.1 refuses [:x]
            return False
        if x in "-?:":
            n = self.ch(c + 1)
            return not (n in ("", " ", "\t") or (flow and n in FLOW))
        return x not in ",[]{}#&*!|>'\"%@`"

    def scan_plain(self, c, flow):
        """End (exclusive, without trailing blanks) of a plain scalar."""
        s = self.lines[self.li]
        i = last = c
        while i < len(s):
            x = s[i]
            if x == ":":
                n = s[i + 1:i + 2]
                if n in ("", " ", "\t") or (flow and n in FLOW):
                    break
            if (x == "#" and i > c and s[i - 1] == " ") or x == "\t" or (flow and x in FLOW):
                break
            i += 1
            if x != " ":
                last = i
        return last

    def scan_quoted(self, c):
        """(column after the closing quote, text) of a quoted scalar."""
        s, q, out, i = self.lines[self.li], self.ch(c), [], c + 1
        while True:
            x = s[i:i + 1]
            if x == "" or (q == '"' and x == "\\" and i + 1 >= len(s)):
                self.col = i if x else c
                self.fail("a quoted scalar must end on its line")
            if q == "'":
                if x != "'":
                    out.append(x)
                    i += 1
                elif s[i + 1:i + 2] == "'":
                    out.append("'")
                    i += 2
                else:
                    return i + 1, "".join(out)
                continue
            if x == '"':
                return i + 1, "".join(out)
            if x != "\\":
                out.append(x)
                i += 1
                continue
            e = s[i + 1]
            i += 2
            if e in ESCAPES:
                out.append(ESCAPES[e])
                continue
            if e not in HEX_ESCAPES:
                self.col = i - 2
                self.fail("unknown escape '\\%s'" % e)
            n = HEX_ESCAPES[e]
            for k in range(n):
                if s[i + k:i + k + 1] not in tuple("0123456789abcdefABCDEF"):
                    self.col = i + k
                    self.fail("bad hex digit in an escape")
            code = int(s[i:i + n], 16)
            i += n
            if code > 0x10FFFF or 0xD800 <= code <= 0xDFFF:
                self.col = i - n - 2
                self.fail("escape is not a Unicode scalar value")
            out.append(chr(code))

    def resolve_plain(self, t, at):
        """A plain scalar by the YAML 1.2 core schema."""
        def refuse(why):
            self.col = at
            self.fail("'%s' %s; quote it" % (t, why))

        if t in ("~", "null", "Null", "NULL"):
            return None
        if t in ("true", "True", "TRUE"):
            return True
        if t in ("false", "False", "FALSE"):
            return False
        if t == "<<":
            refuse("is a merge key in YAML 1.1")
        if YAML11_BOOL.fullmatch(t):
            refuse("is a boolean in YAML 1.1 and a string in 1.2")
        if INTS.fullmatch(t):
            digits = t.lstrip("+-")
            if len(digits) > 1 and digits[0] == "0":
                refuse("is octal in YAML 1.1 and decimal in 1.2")
            if len(digits) > 20 or not -(1 << 63) <= int(t) < 1 << 64:
                refuse("does not fit 64 bits")
            return int(t)
        if HEXS.fullmatch(t):
            value = int(t, 16)
            if value >= 1 << 64:
                refuse("does not fit 64 bits")
            return value
        if YAML11_NUM.fullmatch(t):
            refuse("is a number in YAML 1.1 and a string in 1.2")
        if FLOATS_EXP.fullmatch(t):
            refuse("is a float in YAML 1.2 and may be a string in 1.1")
        if SPECIALS.fullmatch(t):
            refuse("is not a JSON number")
        if SIGNED_DOT.fullmatch(t):
            refuse("is a float in YAML 1.2 and a string in 1.1")
        return float(t) if FLOATS.fullmatch(t) else t

    def unsupported(self, x):
        what = {"|": "block scalars (| >)", ">": "block scalars (| >)", "&": "anchors (&)",
                "*": "aliases (*)", "!": "tags (!)", "?": "complex keys (?)"}.get(x)
        if what:
            self.fail(what + " are not supported")
        if x and x in "%@`":
            self.fail("'%s' cannot start a plain scalar" % x)
        self.fail("unexpected '%s'" % x)

    def string_key(self, t, at):
        """A plain key must read as a string, not as null, a boolean or a number."""
        if t == "<<":
            self.col = at
            self.fail("'<<' is a merge key in YAML 1.1; quote it")
        if not isinstance(self.resolve_plain(t, at), str):
            self.col = at
            self.fail("key '%s' is not a string; quote it" % t)

    def map_key(self, c):
        """(key, column after its ':') at column c, or None."""
        x = self.ch(c)
        quoted = x in ('"', "'")
        if quoted:
            e, text = self.scan_quoted(c)
        else:
            if not self.plain_start(c, False):
                return None
            e = self.scan_plain(c, False)
            text = self.lines[self.li][c:e]
        while self.ch(e) == " ":
            e += 1
        if self.ch(e) != ":":
            return None
        n = self.ch(e + 1)
        if n == "\t":
            self.col = e + 1
            self.fail("a tab after ':'")
        if n not in ("", " "):
            return None
        if not quoted:
            self.string_key(text, c)
        return text, e + 1

    # -- nodes ---------------------------------------------------------------
    def document(self):
        self.seek_content(0)
        if self.li < len(self.lines) and self.lines[self.li].startswith("%"):
            self.fail("directives (%) are not supported")
        if self.li < len(self.lines) and self.lines[self.li].startswith("---") and self.marker(self.li):
            self.col = 3
            if not self.rest_blank():
                self.fail("content on the '---' line is not supported")
            self.seek_content(self.li + 1)
        if self.at_end():
            self.fail("an empty document")
        root = self.block_node(-1)
        if self.li < len(self.lines):
            if not self.marker(self.li):
                self.fail("unexpected content (check the indentation)")
            if self.lines[self.li].startswith("---"):
                self.fail("several documents are not supported")
            self.col = 3
            if not self.rest_blank():
                self.fail("content after '...'")
            for i in range(self.li + 1, len(self.lines)):
                if not self.blank(i):
                    self.li, self.col = i, 0
                    self.fail("content after the end of the document")
        return root

    def block_node(self, parent):
        n = self.col
        if self.seq_entry():
            return self.block_seq(n)
        if self.map_key(n):
            return self.block_map(n)
        value = self.inline_value(parent)
        self.finish_line()
        return value

    def block_map(self, n):
        out = {}
        while True:
            found = self.map_key(self.col)
            if not found:
                self.fail("expected 'key: value'")
            key, after = found
            if key in out:
                self.fail("duplicate key '%s'" % key)
            self.col = after
            if self.rest_blank():
                self.seek_content(self.li + 1)
                ind = self.indent()
                if ind > n:
                    out[key] = self.block_node(n)
                elif ind == n and self.seq_entry():
                    out[key] = self.block_seq(n)
                else:
                    out[key] = None
            else:
                self.skip_ws()
                if self.seq_entry():
                    self.fail("a block sequence cannot start on the key's line")
                if self.map_key(self.col):
                    self.fail("a block mapping cannot start on the key's line "
                              "(quote a scalar that holds ': ' or ends in ':')")
                out[key] = self.inline_value(n)
                self.finish_line()
            ind = self.indent()
            if ind < n:
                return out
            if ind > n:
                self.fail("bad indentation")

    def block_seq(self, n):
        out = []
        while True:
            self.col += 1                           # the '-'
            if self.rest_blank():
                self.seek_content(self.li + 1)
                out.append(self.block_node(n) if self.indent() > n else None)
            else:
                self.skip_indent()
                out.append(self.block_node(n))
            ind = self.indent()
            if ind < n:
                return out
            if ind > n:
                self.fail("bad indentation")
            if not self.seq_entry():
                return out

    def inline_value(self, parent, flow=False):
        x = self.ch()
        if x and x in "[{":
            return self.flow_collection(parent)
        if x and x in "\"'":
            self.col, text = self.scan_quoted(self.col)
            return text
        if not self.plain_start(self.col, flow):
            self.unsupported(x)
        at = self.col
        return self.resolve_plain(self.take_plain(flow), at)

    def take_plain(self, flow):
        e = self.scan_plain(self.col, flow)
        t = self.lines[self.li][self.col:e]
        if flow and "?" in t:                       # yaml-cpp rejects it there
            self.fail("'?' in a plain scalar inside [ ] or { }; quote it")
        self.col = e
        return t

    def flow_ws(self, parent):
        """Blanks, comments and line breaks inside a flow collection."""
        while True:
            self.skip_ws()
            if self.ch() == "#" and (self.col == 0 or self.ch(self.col - 1) == " "):
                self.col = len(self.lines[self.li])
            if self.col < len(self.lines[self.li]):
                return
            self.li += 1
            self.col = 0
            if self.li >= len(self.lines):
                self.li -= 1
                self.col = len(self.lines[self.li])
                self.fail("unterminated flow collection")
            if self.marker(self.li):
                self.fail("a document marker inside a flow collection")
            self.skip_indent()
            if self.blank(self.li):
                continue
            if self.col <= parent:
                self.fail("a flow collection must be indented more than its key")
            if self.ch() == ",":
                self.fail("a line inside [ ] or { } cannot start with ','")

    def flow_collection(self, parent):
        seq = self.ch() == "["
        close, out = ("]", []) if seq else ("}", {})
        self.col += 1
        while True:
            self.flow_ws(parent)
            if self.ch() == close:
                self.col += 1
                return out
            if seq:
                value = self.inline_value(parent, True)
                self.flow_ws(parent)
                if self.ch() == ":":
                    self.fail("single-pair mappings inside [ ] are not supported")
                out.append(value)
            else:
                self.flow_pair(parent, out)
            if self.ch() == ",":
                self.col += 1
            elif self.ch() != close:
                self.fail("expected ',' or '%s'" % close)

    def flow_pair(self, parent, out):
        x, key_line = self.ch(), self.li
        quoted = x in ('"', "'")
        if quoted:
            self.col, key = self.scan_quoted(self.col)
        elif self.plain_start(self.col, True):
            at = self.col
            key = self.take_plain(True)
            after = self.col
            self.string_key(key, at)
            self.col = after
        else:
            self.unsupported(x)
        while self.ch() == " ":
            self.col += 1
        if self.ch() != ":" or self.li != key_line:
            self.fail("expected ':' after a key")
        if key in out:
            self.fail("duplicate key '%s'" % key)
        self.col += 1
        if not quoted and self.ch() not in ("", " ", "\t", ",", "}"):
            self.fail("a blank is needed after ':' (or quote the key)")
        self.flow_ws(parent)
        out[key] = None if self.ch() in (",", "}") else self.inline_value(parent, True)
        self.flow_ws(parent)


def parse_yaml(text):
    """The document's value; ComposeError("yaml:LINE:COL: ...") on anything
    outside the subset."""
    return _Parser(text).document()
