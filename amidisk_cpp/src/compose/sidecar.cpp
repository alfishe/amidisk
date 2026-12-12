#include "compose/sidecar.h"

#include "cli_util.h"
#include "compose/compose.h"
#include "compose/hostpath.h"

#include <nlohmann/json.hpp>

#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace amidisk::compose {

namespace stdfs = std::filesystem;

void Meta::fill_from(const Meta& l) {
    if (!amiga_name) amiga_name = l.amiga_name;
    if (!protect) protect = l.protect;
    if (!comment) comment = l.comment;
    if (!mtime) mtime = l.mtime;
    if (!softlink) softlink = l.softlink;
}

namespace {

std::string slurp(const stdfs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

int64_t utc(int y, int mo, int d, int h, int mi, int s) {
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
#ifdef _WIN32
    return _mkgmtime(&tm);
#else
    return timegm(&tm);
#endif
}

// "YYYY-MM-DD HH:MM:SS" or "YYYY-MM-DDTHH:MM:SS[Z]" (fractions ignored)
std::optional<int64_t> parse_time(const std::string& s) {
    int y, mo, d, h, mi, sec;
    char sep;
    if (std::sscanf(s.c_str(), "%4d-%2d-%2d%c%2d:%2d:%2d", &y, &mo, &d, &sep, &h, &mi, &sec) != 7 ||
        (sep != ' ' && sep != 'T'))
        return std::nullopt;
    return utc(y, mo, d, h, mi, sec);
}

// Host-side comments are UTF-8 when they decode, else Latin-1 bytes as they are.
std::string amiga_text(const std::string& s) { return utf8_to_amiga(s); }

}  // namespace

std::optional<uint32_t> protect_from_flags(const std::string& s) {
    static const char kLetters[] = "hsparwed";
    if (s.size() != 8) return std::nullopt;
    uint32_t flags = 0;
    for (int i = 0; i < 8; ++i) {
        if (s[i] == kLetters[i]) flags |= 1u << (7 - i);
        else if (s[i] != '-') return std::nullopt;
    }
    return flags ^ 0xF;                     // rwed: letter = allowed = bit clear
}

std::string flags_from_protect(uint32_t protect) {
    static const char kLetters[] = "hsparwed";
    const uint32_t flags = (protect ^ 0xF) & 0xFF;
    std::string s(8, '-');
    for (int i = 0; i < 8; ++i)
        if (flags & (1u << (7 - i))) s[i] = kLetters[i];
    return s;
}

std::optional<Meta> parse_uaem(const std::string& text) {
    std::string t = text;
    if (t.size() >= 3 && uint8_t(t[0]) == 0xEF && uint8_t(t[1]) == 0xBB && uint8_t(t[2]) == 0xBF)
        t.erase(0, 3);
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.pop_back();
    if (t.size() < 8) return std::nullopt;
    Meta m;
    m.protect = protect_from_flags(t.substr(0, 8));
    if (!m.protect) return std::nullopt;
    // " YYYY-MM-DD HH:MM:SS.cc comment"
    if (t.size() >= 9 + 22) {
        m.mtime = parse_time(t.substr(9, 19));
        if (t.size() > 9 + 23) m.comment = amiga_text(t.substr(9 + 23));
        else m.comment = "";
    }
    return m;
}

std::map<std::string, Meta> parse_uaefsdb(const std::string& b) {
    constexpr size_t kRec = 1 + 4 + 257 + 257 + 81;
    std::map<std::string, Meta> out;
    auto cstr = [&](size_t off, size_t n) {
        const size_t end = b.find('\0', off);
        return b.substr(off, std::min(n, (end == std::string::npos ? b.size() : end) - off));
    };
    for (size_t o = 0; o + kRec <= b.size(); o += kRec) {
        if (b[o] == 0) continue;            // deleted record
        Meta m;
        m.protect = uint32_t(uint8_t(b[o + 1])) << 24 | uint32_t(uint8_t(b[o + 2])) << 16 |
                    uint32_t(uint8_t(b[o + 3])) << 8 | uint32_t(uint8_t(b[o + 4]));
        m.amiga_name = cstr(o + 5, 257);
        const std::string nname = cstr(o + 5 + 257, 257);
        const std::string comment = cstr(o + 5 + 514, 81);
        if (!comment.empty()) m.comment = comment;
        if (!nname.empty()) out[nname] = m;
    }
    return out;
}

std::map<std::string, Meta> parse_amimeta(const std::string& text, const std::string& where) {
    std::map<std::string, Meta> out;
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(text);
    } catch (const std::exception& e) {
        throw ComposeError(where + ": " + e.what());
    }
    if (!j.is_object() || !j.contains("entries") || !j["entries"].is_object())
        throw ComposeError(where + ": {\"entries\": {...}} expected");
    for (auto it = j["entries"].begin(); it != j["entries"].end(); ++it) {
        const auto& e = it.value();
        const std::string at = where + ": " + it.key();
        if (!e.is_object()) throw ComposeError(at + ": an object is expected");
        Meta m;
        for (auto f = e.begin(); f != e.end(); ++f) {
            const std::string& k = f.key();
            const auto& v = f.value();
            if (k == "name" && v.is_string()) {
                m.amiga_name = amiga_text(v.get<std::string>());
            } else if (k == "protect" && v.is_number_unsigned()) {
                m.protect = v.get<uint32_t>();
            } else if (k == "protect" && v.is_string()) {
                m.protect = protect_from_flags(v.get<std::string>());
                if (!m.protect) throw ComposeError(at + ": protect: 8 letters of hsparwed or '-'");
            } else if (k == "comment" && v.is_string()) {
                m.comment = amiga_text(v.get<std::string>());
            } else if (k == "date" && v.is_string()) {
                m.mtime = parse_time(v.get<std::string>());
                if (!m.mtime) throw ComposeError(at + ": date: YYYY-MM-DDTHH:MM:SSZ");
            } else if (k == "date" && v.is_number_integer()) {
                m.mtime = v.get<int64_t>();
            } else if (k == "softlink" && v.is_string()) {
                m.softlink = amiga_text(v.get<std::string>());
            } else {
                throw ComposeError(at + ": unknown or mistyped key '" + k + "'");
            }
        }
        out[it.key()] = m;
    }
    return out;
}

std::map<std::string, Meta> load_folder_meta(const stdfs::path& dir) {
    std::map<std::string, Meta> out;
    std::error_code ec;
    if (stdfs::is_regular_file(dir / "_UAEFSDB.___", ec)) out = parse_uaefsdb(slurp(dir / "_UAEFSDB.___"));
    for (const auto& e : stdfs::directory_iterator(dir, ec)) {
        const std::string n = from_path(e.path().filename());
        if (n.size() <= 5 || n.compare(n.size() - 5, 5, ".uaem") != 0) continue;
        if (auto m = parse_uaem(slurp(e.path()))) {
            const std::string host = n.substr(0, n.size() - 5);
            m->fill_from(out[host]);
            out[host] = *m;
        }
    }
    if (stdfs::is_regular_file(dir / ".amimeta.json", ec)) {
        for (auto& [host, m] : parse_amimeta(slurp(dir / ".amimeta.json"),
                                              from_path(dir / ".amimeta.json"))) {
            m.fill_from(out[host]);
            out[host] = m;
        }
    }
    return out;
}

}  // namespace amidisk::compose
