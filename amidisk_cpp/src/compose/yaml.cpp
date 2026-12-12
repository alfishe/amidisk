// A strict YAML 1.2 subset for descriptors; see yaml.h for what is in it.
//
// Block structure is read line by line with the column of the current node as
// its indentation; flow collections are read character by character and may
// cross lines.  Every construct outside the subset is an error with its line
// and column, so a descriptor never means one thing here and another to a YAML
// parser.
#include "compose/yaml.h"

#include "compose/compose.h"

#include <charconv>
#include <cstdint>
#include <limits>
#include <regex>
#include <vector>

namespace amidisk::compose {

using json = nlohmann::json;

namespace {

bool is_flow_indicator(char c) { return c == ',' || c == '[' || c == ']' || c == '{' || c == '}'; }

void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out += char(cp);
    } else if (cp < 0x800) {
        out += char(0xC0 | (cp >> 6));
        out += char(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += char(0xE0 | (cp >> 12));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    } else {
        out += char(0xF0 | (cp >> 18));
        out += char(0x80 | ((cp >> 12) & 0x3F));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    }
}

class Parser {
public:
    explicit Parser(const std::string& text) {
        size_t start = 0;
        if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) start = 3;
        while (start <= text.size()) {
            size_t e = text.find('\n', start);
            if (e == std::string::npos) e = text.size();
            std::string line = text.substr(start, e - start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines_.push_back(std::move(line));
            start = e + 1;
        }
    }

    json document() {
        seek_content(0);
        if (li_ < lines_.size() && !lines_[li_].empty() && lines_[li_][0] == '%')
            fail("directives (%) are not supported");
        if (li_ < lines_.size() && lines_[li_].compare(0, 3, "---") == 0 && marker(li_)) {
            col_ = 3;
            if (!rest_blank()) fail("content on the '---' line is not supported");
            seek_content(li_ + 1);
        }
        if (at_end()) fail("an empty document");
        json root = block_node(-1);
        if (li_ < lines_.size()) {
            if (!marker(li_)) fail("unexpected content (check the indentation)");
            if (lines_[li_].compare(0, 3, "---") == 0) fail("several documents are not supported");
            col_ = 3;
            if (!rest_blank()) fail("content after '...'");
            for (size_t i = li_ + 1; i < lines_.size(); ++i)
                if (!blank(i)) {
                    li_ = i;
                    col_ = 0;
                    fail("content after the end of the document");
                }
        }
        return root;
    }

private:
    std::vector<std::string> lines_;
    size_t li_ = 0, col_ = 0;

    [[noreturn]] void fail(const std::string& what) const {
        throw ComposeError("yaml:" + std::to_string(li_ + 1) + ":" + std::to_string(col_ + 1) + ": " + what);
    }

    const std::string& line() const { return lines_[li_]; }
    char ch(size_t c) const { return li_ < lines_.size() && c < line().size() ? line()[c] : '\0'; }
    char ch() const { return ch(col_); }

    // Empty or comment-only; a tab before the first content is never blank (an error later).
    bool blank(size_t i) const {
        const std::string& s = lines_[i];
        size_t j = 0;
        while (j < s.size() && s[j] == ' ') ++j;
        return j == s.size() || s[j] == '#';
    }
    bool marker(size_t i) const {
        const std::string& s = lines_[i];
        return (s.compare(0, 3, "---") == 0 || s.compare(0, 3, "...") == 0) &&
               (s.size() == 3 || s[3] == ' ' || s[3] == '\t');
    }
    bool at_end() const { return li_ >= lines_.size() || marker(li_); }
    // Indentation of the current line (the cursor is at its first content), -1 at the end.
    int indent() const { return at_end() ? -1 : int(col_); }

    // Moves to the first content line at or after `from`, the cursor on its content.
    void seek_content(size_t from) {
        li_ = from;
        while (li_ < lines_.size() && blank(li_)) ++li_;
        col_ = 0;
        if (at_end()) return;
        while (ch() == ' ') ++col_;
        if (ch() == '\t') fail("a tab in indentation");
    }

    // Tabs are refused outside quotes and comments (YAML parsers disagree on them).
    void skip_ws() {
        while (ch() == ' ') ++col_;
        if (ch() == '\t') fail("a tab outside quotes and comments");
    }
    // Nothing but spaces and a comment from the cursor on.
    bool rest_blank() const {
        size_t c = col_;
        while (ch(c) == ' ') ++c;
        if (c >= line().size()) return true;
        return ch(c) == '#' && (c == 0 || line()[c - 1] == ' ');
    }
    void finish_line() {
        if (!rest_blank()) {
            skip_ws();
            if (ch() == ':') fail("unexpected ':' (quote a scalar that holds ': ' or ends in ':')");
            fail(std::string("unexpected '") + ch() + "'");
        }
        seek_content(li_ + 1);
    }

    bool seq_entry() {
        if (ch() != '-') return false;
        const char n = ch(col_ + 1);
        if (n == '\t') {
            ++col_;
            fail("a tab after '-'");
        }
        return n == '\0' || n == ' ';
    }

    bool plain_start(size_t c, bool flow) const {
        const char x = ch(c);
        if (x == '\0' || x == ' ' || x == '\t') return false;
        if (flow && x == ':') return false;  // YAML 1.1 parsers refuse it
        if (x == '-' || x == '?' || x == ':') {
            const char n = ch(c + 1);
            return !(n == '\0' || n == ' ' || n == '\t' || (flow && is_flow_indicator(n)));
        }
        static const std::string bad = ",[]{}#&*!|>'\"%@`";
        return bad.find(x) == std::string::npos;
    }
    // End (exclusive, without trailing blanks) of a plain scalar starting at c.
    size_t scan_plain(size_t c, bool flow) const {
        const std::string& s = line();
        size_t i = c, last = c;
        while (i < s.size()) {
            const char x = s[i];
            if (x == ':') {
                const char n = i + 1 < s.size() ? s[i + 1] : '\0';
                if (n == '\0' || n == ' ' || n == '\t' || (flow && is_flow_indicator(n))) break;
            }
            if (x == '#' && i > c && s[i - 1] == ' ') break;
            if (x == '\t' || (flow && is_flow_indicator(x))) break;
            ++i;
            if (x != ' ') last = i;
        }
        return last;
    }

    // A quoted scalar at c; returns the column after the closing quote.
    size_t scan_quoted(size_t c, std::string& out) {
        const std::string& s = line();
        const char q = s[c];
        size_t i = c + 1;
        out.clear();
        for (;;) {
            if (i >= s.size()) {
                col_ = c;
                fail("a quoted scalar must end on its line");
            }
            const char x = s[i];
            if (q == '\'') {
                if (x == '\'') {
                    if (i + 1 < s.size() && s[i + 1] == '\'') {
                        out += '\'';
                        i += 2;
                        continue;
                    }
                    return i + 1;
                }
                out += x;
                ++i;
                continue;
            }
            if (x == '"') return i + 1;
            if (x != '\\') {
                out += x;
                ++i;
                continue;
            }
            if (i + 1 >= s.size()) {
                col_ = i;
                fail("a quoted scalar must end on its line");
            }
            const char e = s[i + 1];
            i += 2;
            int hex = 0;
            switch (e) {
                case '0': out += '\0'; break;
                case 'a': out += '\a'; break;
                case 'b': out += '\b'; break;
                case 't': case '\t': out += '\t'; break;
                case 'n': out += '\n'; break;
                case 'v': out += '\v'; break;
                case 'f': out += '\f'; break;
                case 'r': out += '\r'; break;
                case 'e': out += '\x1B'; break;
                case ' ': out += ' '; break;
                case '"': out += '"'; break;
                case '/': out += '/'; break;
                case '\\': out += '\\'; break;
                case 'N': append_utf8(out, 0x85); break;
                case '_': append_utf8(out, 0xA0); break;
                case 'L': append_utf8(out, 0x2028); break;
                case 'P': append_utf8(out, 0x2029); break;
                case 'x': hex = 2; break;
                case 'u': hex = 4; break;
                case 'U': hex = 8; break;
                default:
                    col_ = i - 2;
                    fail(std::string("unknown escape '\\") + e + "'");
            }
            if (hex) {
                uint32_t cp = 0;
                for (int k = 0; k < hex; ++k, ++i) {
                    const char h = i < s.size() ? s[i] : '\0';
                    int d = h >= '0' && h <= '9' ? h - '0'
                          : h >= 'a' && h <= 'f' ? h - 'a' + 10
                          : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
                    if (d < 0) {
                        col_ = i;
                        fail("bad hex digit in an escape");
                    }
                    cp = cp * 16 + uint32_t(d);
                }
                if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                    col_ = i - hex - 2;
                    fail("escape is not a Unicode scalar value");
                }
                append_utf8(out, cp);
            }
        }
    }

    // A plain scalar resolved by the YAML 1.2 core schema; refuses what YAML 1.1 reads otherwise.
    json resolve_plain(const std::string& t, size_t at) {
        static const std::regex ints("[-+]?[0-9]+");
        static const std::regex hexs("0x[0-9a-fA-F]+");
        static const std::regex floats("\\.[0-9]+|[-+]?[0-9]+\\.[0-9]*");
        static const std::regex signed_dot("[-+]\\.[0-9]+");
        static const std::regex floats_exp("[-+]?(\\.[0-9]+|[0-9]+(\\.[0-9]*)?)[eE][-+]?[0-9]+");
        static const std::regex specials("[-+]?\\.(inf|Inf|INF)|\\.(nan|NaN|NAN)");
        static const std::regex yaml11_bool("y|Y|yes|Yes|YES|n|N|no|No|NO|on|On|ON|off|Off|OFF");
        static const std::regex yaml11_num(
            "[-+]0x[0-9a-fA-F_]+|[-+]?(0b[01_]+|0o[0-7_]+|0[0-7_]+|0x[0-9a-fA-F_]*_[0-9a-fA-F_]*|[0-9][0-9_]*_[0-9_]*"
            "(\\.[0-9_]*)?|[0-9][0-9_]*(:[0-5]?[0-9])+(\\.[0-9_]*)?|[0-9_]*\\.[0-9_]*_[0-9_]*)");
        auto refuse = [&](const std::string& why) {
            col_ = at;
            fail("'" + t + "' " + why + "; quote it");
        };
        if (t == "~" || t == "null" || t == "Null" || t == "NULL") return nullptr;
        if (t == "true" || t == "True" || t == "TRUE") return true;
        if (t == "false" || t == "False" || t == "FALSE") return false;
        if (t == "<<") refuse("is a merge key in YAML 1.1");
        if (std::regex_match(t, yaml11_bool)) refuse("is a boolean in YAML 1.1 and a string in 1.2");
        if (std::regex_match(t, ints)) {
            const size_t d = (t[0] == '-' || t[0] == '+') ? 1 : 0;
            if (t.size() - d > 1 && t[d] == '0') refuse("is octal in YAML 1.1 and decimal in 1.2");
            const char* b = t.data() + d;
            const char* e = t.data() + t.size();
            if (t[0] == '-') {
                int64_t v = 0;
                auto r = std::from_chars(t.data(), e, v);
                if (r.ec != std::errc() || r.ptr != e) refuse("does not fit 64 bits");
                return v;
            }
            uint64_t v = 0;
            auto r = std::from_chars(b, e, v);
            if (r.ec != std::errc() || r.ptr != e) refuse("does not fit 64 bits");
            if (v <= uint64_t(std::numeric_limits<int64_t>::max())) return int64_t(v);
            return v;
        }
        if (std::regex_match(t, hexs)) {
            uint64_t v = 0;
            const char* e = t.data() + t.size();
            auto r = std::from_chars(t.data() + 2, e, v, 16);
            if (r.ec != std::errc() || r.ptr != e) refuse("does not fit 64 bits");
            if (v <= uint64_t(std::numeric_limits<int64_t>::max())) return int64_t(v);
            return v;
        }
        if (std::regex_match(t, yaml11_num)) refuse("is a number in YAML 1.1 and a string in 1.2");
        if (std::regex_match(t, floats_exp)) refuse("is a float in YAML 1.2 and may be a string in 1.1");
        if (std::regex_match(t, specials)) refuse("is not a JSON number");
        if (std::regex_match(t, signed_dot)) refuse("is a float in YAML 1.2 and a string in 1.1");
        if (std::regex_match(t, floats)) return std::stod(t);
        return t;
    }

    [[noreturn]] void unsupported(char x) {
        switch (x) {
            case '|': case '>': fail("block scalars (| >) are not supported");
            case '&': fail("anchors (&) are not supported");
            case '*': fail("aliases (*) are not supported");
            case '!': fail("tags (!) are not supported");
            case '?': fail("complex keys (?) are not supported");
            case '%': case '@': case '`': fail(std::string("'") + x + "' cannot start a plain scalar");
            default: fail(std::string("unexpected '") + x + "'");
        }
    }

    // A key and its ':' at column c of the current line, without moving the cursor.
    bool map_key(size_t c, std::string* key = nullptr, size_t* after = nullptr) {
        const char x = ch(c);
        size_t e = 0;
        std::string text;
        if (x == '"' || x == '\'') {
            const size_t keep = col_;
            e = scan_quoted(c, text);
            col_ = keep;
        } else {
            if (!plain_start(c, false)) return false;
            e = scan_plain(c, false);
            text = line().substr(c, e - c);
        }
        while (ch(e) == ' ') ++e;
        if (ch(e) != ':') return false;
        const char n = ch(e + 1);
        if (n == '\t') {
            col_ = e + 1;
            fail("a tab after ':'");
        }
        if (n != '\0' && n != ' ') return false;
        if (x != '"' && x != '\'') {
            if (text == "<<") {
                col_ = c;
                fail("'<<' is a merge key in YAML 1.1; quote it");
            }
            string_key(text, c);
        }
        if (key) *key = text;
        if (after) *after = e + 1;
        return true;
    }

    json block_node(int parent) {
        const size_t n = col_;
        if (seq_entry()) return block_seq(n);
        if (map_key(col_)) return block_map(n);
        json v = inline_value(parent);
        finish_line();
        return v;
    }

    json block_map(size_t n) {
        json m = json::object();
        for (;;) {
            std::string key;
            size_t after = 0;
            if (!map_key(col_, &key, &after)) fail("expected 'key: value'");
            if (m.contains(key)) fail("duplicate key '" + key + "'");
            col_ = after;
            json v;
            if (rest_blank()) {
                seek_content(li_ + 1);
                const int ind = indent();
                if (ind > int(n)) v = block_node(int(n));
                else if (ind == int(n) && seq_entry()) v = block_seq(n);
                else v = nullptr;
            } else {
                skip_ws();
                if (seq_entry()) fail("a block sequence cannot start on the key's line");
                if (map_key(col_)) fail("a block mapping cannot start on the key's line (quote a scalar that holds ': ' or ends in ':')");
                v = inline_value(int(n));
                finish_line();
            }
            m[key] = std::move(v);
            const int ind = indent();
            if (ind < int(n)) break;
            if (ind > int(n)) fail("bad indentation");
        }
        return m;
    }

    json block_seq(size_t n) {
        json a = json::array();
        for (;;) {
            ++col_;  // the '-'
            json v;
            if (rest_blank()) {
                seek_content(li_ + 1);
                v = indent() > int(n) ? block_node(int(n)) : json(nullptr);
            } else {
                while (ch() == ' ') ++col_;
                if (ch() == '\t') fail("a tab in indentation");
                v = block_node(int(n));
            }
            a.push_back(std::move(v));
            const int ind = indent();
            if (ind < int(n)) break;
            if (ind > int(n)) fail("bad indentation");
            if (!seq_entry()) break;
        }
        return a;
    }

    json inline_value(int parent) {
        const char x = ch();
        if (x == '[' || x == '{') return flow_collection(parent);
        if (x == '"' || x == '\'') {
            std::string s;
            col_ = scan_quoted(col_, s);
            return s;
        }
        if (!plain_start(col_, false)) unsupported(x);
        const size_t at = col_;
        const size_t e = scan_plain(col_, false);
        const std::string t = line().substr(col_, e - col_);
        col_ = e;
        return resolve_plain(t, at);
    }

    // Blanks, comments and line breaks inside a flow collection.
    void flow_ws(int parent) {
        for (;;) {
            skip_ws();
            if (ch() == '#' && (col_ == 0 || line()[col_ - 1] == ' '))
                col_ = line().size();
            if (col_ < line().size()) return;
            ++li_;
            col_ = 0;
            if (li_ >= lines_.size()) {
                li_ = lines_.size() - 1;
                col_ = line().size();
                fail("unterminated flow collection");
            }
            if (marker(li_)) fail("a document marker inside a flow collection");
            while (ch() == ' ') ++col_;
            if (ch() == '\t') fail("a tab in indentation");
            if (blank(li_)) continue;
            if (int(col_) <= parent) fail("a flow collection must be indented more than its key");
            if (ch() == ',') fail("a line inside [ ] or { } cannot start with ','");
        }
    }

    // A plain scalar inside [ ] or { }; '?' in it is refused (yaml-cpp rejects it there).
    std::string flow_plain() {
        const size_t e = scan_plain(col_, true);
        const std::string t = line().substr(col_, e - col_);
        if (t.find('?') != std::string::npos) fail("'?' in a plain scalar inside [ ] or { }; quote it");
        col_ = e;
        return t;
    }

    // A plain key must read as a string, not as null, a boolean or a number.
    void string_key(const std::string& t, size_t at) {
        const size_t keep = col_;
        if (!resolve_plain(t, at).is_string()) {
            col_ = at;
            fail("key '" + t + "' is not a string; quote it");
        }
        col_ = keep;
    }

    json flow_node(int parent) {
        const char x = ch();
        if (x == '[' || x == '{') return flow_collection(parent);
        if (x == '"' || x == '\'') {
            std::string s;
            col_ = scan_quoted(col_, s);
            return s;
        }
        if (!plain_start(col_, true)) unsupported(x);
        const size_t at = col_;
        return resolve_plain(flow_plain(), at);
    }

    json flow_collection(int parent) {
        const bool seq = ch() == '[';
        const char close = seq ? ']' : '}';
        ++col_;
        json out = seq ? json::array() : json::object();
        for (;;) {
            flow_ws(parent);
            if (ch() == close) {
                ++col_;
                return out;
            }
            if (seq) {
                json v = flow_node(parent);
                flow_ws(parent);
                if (ch() == ':') fail("single-pair mappings inside [ ] are not supported");
                out.push_back(std::move(v));
            } else {
                const char x = ch();
                std::string key;
                const size_t key_line = li_;
                if (x == '"' || x == '\'') {
                    col_ = scan_quoted(col_, key);
                } else if (plain_start(col_, true)) {
                    const size_t at = col_;
                    key = flow_plain();
                    if (key == "<<") fail("'<<' is a merge key in YAML 1.1; quote it");
                    string_key(key, at);
                } else {
                    unsupported(x);
                }
                const bool quoted_key = x == '"' || x == '\'';
                while (ch() == ' ') ++col_;
                if (ch() != ':' || li_ != key_line) fail("expected ':' after a key");
                if (out.contains(key)) fail("duplicate key '" + key + "'");
                ++col_;
                if (!quoted_key) {
                    const char n = ch();
                    if (n != '\0' && n != ' ' && n != '\t' && n != ',' && n != '}')
                        fail("a blank is needed after ':' (or quote the key)");
                }
                flow_ws(parent);
                json v;
                if (ch() == ',' || ch() == '}') v = nullptr;
                else v = flow_node(parent);
                out[key] = std::move(v);
                flow_ws(parent);
            }
            if (ch() == ',') {
                ++col_;
                continue;
            }
            if (ch() == close) {
                ++col_;
                return out;
            }
            fail(std::string("expected ',' or '") + close + "'");
        }
    }
};

}  // namespace

json parse_yaml(const std::string& text) { return Parser(text).document(); }

}  // namespace amidisk::compose
