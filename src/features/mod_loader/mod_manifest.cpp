#include "mod_manifest.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <unordered_set>

namespace mods {
namespace {

struct Line {
    int indent = 0;
    int number = 0;
    std::string text;
};

struct Parser {
    std::vector<Line> lines;
    std::size_t pos = 0;
    std::string err;

    bool Fail(int number, const std::string& msg) {
        char buf[256];
        if (number > 0)
            std::snprintf(buf, sizeof(buf), "line %d: ", number);
        else
            buf[0] = '\0';
        err = std::string(buf) + msg;
        return false;
    }
};

std::string Trim(const std::string& s) {
    std::size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
        ++a;
    std::size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n'))
        --b;
    return s.substr(a, b - a);
}

std::string StripComment(const std::string& line) {
    bool single = false, dbl = false, esc = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (esc) {
            esc = false;
            continue;
        }
        if (c == '\\' && (single || dbl)) {
            esc = true;
            continue;
        }
        if (c == '\'' && !dbl)
            single = !single;
        else if (c == '"' && !single)
            dbl = !dbl;
        else if (c == '#' && !single && !dbl) {
            if (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t')
                return line.substr(0, i);
        }
    }
    return line;
}

std::string Unquote(const std::string& raw, bool* ok, std::string* why) {
    *ok = true;
    std::string s = Trim(raw);
    if (s.size() < 2 || (s.front() != '"' && s.front() != '\'')) {
        // Unquoted scalar: trim only. Reject flow punctuation that signals an
        // unsupported YAML feature so mistakes are visible.
        return s;
    }
    char q = s.front();
    if (s.back() != q) {
        *ok = false;
        *why = "unterminated quoted string";
        return {};
    }
    std::string out;
    for (std::size_t i = 1; i + 1 < s.size(); ++i) {
        char c = s[i];
        if (c == '\\' && i + 2 <= s.size() - 1) {
            char n = s[++i];
            switch (n) {
                case 'n': out.push_back('\n'); break;
                case 't': out.push_back('\t'); break;
                case 'r': out.push_back('\r'); break;
                case '\\': out.push_back('\\'); break;
                case '"': out.push_back('"'); break;
                case '\'': out.push_back('\''); break;
                default:
                    *ok = false;
                    *why = std::string("unsupported escape \\") + n;
                    return {};
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

bool ParseScalar(const std::string& raw, std::string& out, Parser& p, int line) {
    bool ok = false;
    std::string why;
    out = Unquote(raw, &ok, &why);
    if (!ok)
        return p.Fail(line, why);
    return true;
}

bool SplitKeyValue(const std::string& text, std::string& key, std::string& value) {
    bool single = false, dbl = false, esc = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (esc) {
            esc = false;
            continue;
        }
        if (c == '\\' && (single || dbl)) {
            esc = true;
            continue;
        }
        if (c == '\'' && !dbl)
            single = !single;
        else if (c == '"' && !single)
            dbl = !dbl;
        else if (c == ':' && !single && !dbl) {
            key = Trim(text.substr(0, i));
            value = Trim(text.substr(i + 1));
            return !key.empty();
        }
    }
    return false;
}

bool ParseStringList(const std::string& inline_value, Parser& p, int line, int block_indent,
                     std::vector<std::string>& out) {
    out.clear();
    std::string v = Trim(inline_value);
    if (!v.empty()) {
        if (v.front() != '[' || v.back() != ']')
            return p.Fail(line, "expected an inline list like [a, b] or a block list");
        std::string inner = v.substr(1, v.size() - 2);
        std::size_t start = 0;
        bool any = false;
        bool single = false, dbl = false, esc = false;
        for (std::size_t i = 0; i <= inner.size(); ++i) {
            char c = i < inner.size() ? inner[i] : ',';
            if (esc) {
                esc = false;
                continue;
            }
            if (c == '\\' && (single || dbl)) {
                esc = true;
                continue;
            }
            if (c == '\'' && !dbl)
                single = !single;
            else if (c == '"' && !single)
                dbl = !dbl;
            else if (c == ',' && !single && !dbl) {
                std::string item = Trim(inner.substr(start, i - start));
                start = i + 1;
                if (item.empty())
                    continue;
                std::string s;
                if (!ParseScalar(item, s, p, line))
                    return false;
                if (s.empty())
                    return p.Fail(line, "empty item in list");
                out.push_back(s);
                any = true;
            }
        }
        if (single || dbl)
            return p.Fail(line, "unterminated quote in inline list");
        (void)any;
        return true;
    }

    // Block list: subsequent lines indented deeper than the key with "- ".
    while (p.pos < p.lines.size()) {
        const Line& ln = p.lines[p.pos];
        if (ln.indent <= block_indent)
            break;
        if (ln.indent < block_indent + 2)
            return p.Fail(ln.number, "list item must be indented under its key");
        if (ln.text.size() < 2 || ln.text[0] != '-' ||
            (ln.text.size() > 1 && ln.text[1] != ' ' && ln.text[1] != '\t'))
            return p.Fail(ln.number, "expected '- item' in list");
        std::string item = Trim(ln.text.substr(1));
        if (item.empty())
            return p.Fail(ln.number, "empty list item");
        std::string s;
        if (!ParseScalar(item, s, p, ln.number))
            return false;
        if (s.empty())
            return p.Fail(ln.number, "empty list item");
        out.push_back(s);
        ++p.pos;
    }
    return true;
}

// Parse a list of mappings: "- key: value" followed by deeper "key: value".
bool ParseMappingList(const std::string& inline_value, Parser& p, int line, int block_indent,
                      const std::set<std::string>& allowed_keys, const std::string& required_key,
                      std::vector<std::vector<std::pair<std::string, std::string>>>& out) {
    out.clear();
    std::string v = Trim(inline_value);
    if (!v.empty()) {
        if (v == "[]")
            return true;
        return p.Fail(line, "expected [] or a block list of mappings");
    }

    while (p.pos < p.lines.size()) {
        const Line& first = p.lines[p.pos];
        if (first.indent <= block_indent)
            break;
        if (first.text.empty() || first.text[0] != '-' ||
            (first.text.size() > 1 && first.text[1] != ' ' && first.text[1] != '\t'))
            return p.Fail(first.number, "expected '- key: value' in list");
        const int item_indent = first.indent;
        std::vector<std::pair<std::string, std::string>> item;
        auto add_kv = [&](const std::string& text, int lineno) -> bool {
            std::string key, val;
            if (!SplitKeyValue(text, key, val))
                return p.Fail(lineno, "expected 'key: value'");
            key = Trim(key);
            if (!allowed_keys.count(key))
                return p.Fail(lineno, "unknown key '" + key + "'");
            for (const auto& kv : item) {
                if (kv.first == key)
                    return p.Fail(lineno, "duplicate key '" + key + "'");
            }
            std::string parsed;
            if (!ParseScalar(val, parsed, p, lineno))
                return false;
            item.emplace_back(key, parsed);
            return true;
        };

        std::string rest = Trim(first.text.substr(1));
        ++p.pos;
        if (!rest.empty()) {
            if (!add_kv(rest, first.number))
                return false;
        }
        while (p.pos < p.lines.size()) {
            const Line& ln = p.lines[p.pos];
            if (ln.indent <= item_indent)
                break;
            if (ln.indent != item_indent + 2)
                return p.Fail(ln.number, "mapping entries must be indented by two spaces");
            if (!add_kv(ln.text, ln.number))
                return false;
            ++p.pos;
        }
        if (item.empty())
            return p.Fail(first.number, "empty list item");
        bool has_required = false;
        for (const auto& kv : item)
            if (kv.first == required_key)
                has_required = true;
        if (!has_required)
            return p.Fail(first.number, "missing required key '" + required_key + "'");
        out.push_back(std::move(item));
    }
    return true;
}

bool ParseInt(const std::string& s, int& out) {
    std::string t = Trim(s);
    if (t.empty())
        return false;
    char* end = nullptr;
    long v = std::strtol(t.c_str(), &end, 10);
    if (!end || *end != '\0' || v < -1000000 || v > 1000000)
        return false;
    out = static_cast<int>(v);
    return true;
}

bool ParseBool(const std::string& s, bool& out) {
    std::string t = Trim(s);
    for (char& c : t)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (t == "true" || t == "yes" || t == "1") {
        out = true;
        return true;
    }
    if (t == "false" || t == "no" || t == "0") {
        out = false;
        return true;
    }
    return false;
}

bool IsIdent(const std::string& s) {
    if (s.empty() || !(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_'))
        return false;
    for (char c : s) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_'))
            return false;
    }
    return true;
}

bool IsSafeEntry(const std::string& s) {
    if (s.empty() || s.size() > 128)
        return false;
    if (s[0] == '/' || s[0] == '\\' || s.find(':') != std::string::npos)
        return false;
    if (s.find("..") != std::string::npos)
        return false;
    for (char c : s) {
        if (c == '\\')
            return false;
    }
    return true;
}

}  // namespace

bool IsValidModId(const std::string& id) {
    if (id.empty() || id.size() > 32 || !std::islower(static_cast<unsigned char>(id[0])))
        return false;
    if (!std::isalnum(static_cast<unsigned char>(id[0])))
        return false;
    for (char c : id) {
        if (!(std::islower(static_cast<unsigned char>(c)) ||
              std::isdigit(static_cast<unsigned char>(c)) || c == '_' || c == '-'))
            return false;
    }
    return true;
}

bool IsValidVersion(const std::string& version) {
    if (version.empty() || version.size() > 32)
        return false;
    int parts = 0;
    std::size_t i = 0;
    while (i < version.size()) {
        std::size_t start = i;
        while (i < version.size() && std::isdigit(static_cast<unsigned char>(version[i])))
            ++i;
        if (i == start)
            return false;
        if (i - start > 6)
            return false;
        ++parts;
        if (parts > 4)
            return false;
        if (i == version.size())
            break;
        if (version[i] != '.')
            return false;
        ++i;
        if (i == version.size())
            return false;
    }
    return parts > 0;
}

int CompareVersions(const std::string& a, const std::string& b) {
    int pa[4] = {0, 0, 0, 0};
    int pb[4] = {0, 0, 0, 0};
    auto parse = [](const std::string& s, int out[4]) {
        int idx = 0;
        std::size_t i = 0;
        while (i < s.size() && idx < 4) {
            int v = 0;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])))
                v = v * 10 + (s[i++] - '0');
            out[idx++] = v;
            if (i < s.size() && s[i] == '.')
                ++i;
            else
                break;
        }
    };
    parse(a, pa);
    parse(b, pb);
    for (int i = 0; i < 4; ++i) {
        if (pa[i] < pb[i])
            return -1;
        if (pa[i] > pb[i])
            return 1;
    }
    return 0;
}

bool ParseDependency(const std::string& text, Dependency& out, std::string& err) {
    std::string s = Trim(text);
    out = {};
    std::size_t op_pos = std::string::npos;
    std::string op;
    for (const char* cand : {">=", "<=", "==", ">", "<"}) {
        std::size_t p = s.find(cand);
        if (p != std::string::npos && (op_pos == std::string::npos || p < op_pos)) {
            op_pos = p;
            op = cand;
        }
    }
    std::string id = op_pos == std::string::npos ? s : Trim(s.substr(0, op_pos));
    std::string ver = op_pos == std::string::npos ? "" : Trim(s.substr(op_pos + op.size()));
    if (!IsValidModId(id)) {
        err = "invalid mod id in dependency '" + text + "'";
        return false;
    }
    if (!op.empty() && !IsValidVersion(ver)) {
        err = "invalid version in dependency '" + text + "'";
        return false;
    }
    out.id = id;
    out.op = op;
    out.version = ver;
    return true;
}

bool DependencySatisfied(const Dependency& dep, const std::string& have_version) {
    if (dep.op.empty())
        return true;
    int cmp = CompareVersions(have_version, dep.version);
    if (dep.op == ">=") return cmp >= 0;
    if (dep.op == ">") return cmp > 0;
    if (dep.op == "<=") return cmp <= 0;
    if (dep.op == "<") return cmp < 0;
    if (dep.op == "==") return cmp == 0;
    return false;
}

bool ParseManifest(const std::string& text, ModManifest& out, std::string& err) {
    out = ModManifest();
    Parser p;
    std::size_t textOffset = 0;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF)
        textOffset = 3;
    std::string raw;
    int lineno = 0;
    std::size_t start = textOffset;
    while (start <= text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string::npos)
            end = text.size();
        raw = text.substr(start, end - start);
        if (!raw.empty() && raw.back() == '\r')
            raw.pop_back();
        ++lineno;
        std::string no_comment = StripComment(raw);
        std::size_t i = 0;
        while (i < no_comment.size() && no_comment[i] == ' ')
            ++i;
        if (i < no_comment.size() && no_comment[i] == '\t') {
            p.err = "line " + std::to_string(lineno) + ": tabs are not allowed for indentation";
            err = p.err;
            return false;
        }
        std::string trimmed = Trim(no_comment);
        if (!trimmed.empty())
            p.lines.push_back(Line{static_cast<int>(i), lineno, trimmed});
        if (end == text.size())
            break;
        start = end + 1;
    }

    std::set<std::string> seen_top;
    std::vector<std::vector<std::pair<std::string, std::string>>> cvar_items;

    while (p.pos < p.lines.size()) {
        const Line ln = p.lines[p.pos];
        if (ln.indent != 0) {
            p.err = "line " + std::to_string(ln.number) + ": unexpected indentation";
            err = p.err;
            return false;
        }
        std::string key, val;
        if (!SplitKeyValue(ln.text, key, val)) {
            p.err = "line " + std::to_string(ln.number) + ": expected 'key: value'";
            err = p.err;
            return false;
        }
        if (!seen_top.insert(key).second) {
            p.err = "line " + std::to_string(ln.number) + ": duplicate key '" + key + "'";
            err = p.err;
            return false;
        }
        ++p.pos;
        const int block_indent = 0;
        if (key == "id") {
            if (!ParseScalar(val, out.id, p, ln.number)) { err = p.err; return false; }
        } else if (key == "name") {
            if (!ParseScalar(val, out.name, p, ln.number)) { err = p.err; return false; }
        } else if (key == "version") {
            if (!ParseScalar(val, out.version, p, ln.number)) { err = p.err; return false; }
        } else if (key == "description") {
            std::string v = Trim(val);
            if (v == "|" || v == ">") {
                bool folded = v == ">";
                std::string joined;
                while (p.pos < p.lines.size() && p.lines[p.pos].indent > block_indent) {
                    const Line& dl = p.lines[p.pos++];
                    if (!joined.empty())
                        joined += folded ? " " : "\n";
                    joined += dl.text;
                }
                out.description = joined;
            } else {
                if (!ParseScalar(val, out.description, p, ln.number)) { err = p.err; return false; }
            }
        } else if (key == "entry") {
            if (!ParseScalar(val, out.entry, p, ln.number)) { err = p.err; return false; }
        } else if (key == "api") {
            int v = 0;
            if (!ParseInt(val, v))
                return (err = "line " + std::to_string(ln.number) + ": api must be an integer"), false;
            out.api = v;
        } else if (key == "memory_mb") {
            int v = 0;
            if (!ParseInt(val, v))
                return (err = "line " + std::to_string(ln.number) + ": memory_mb must be an integer"), false;
            out.memory_mb = v;
        } else if (key == "enabled") {
            if (!ParseBool(val, out.enabled))
                return (err = "line " + std::to_string(ln.number) + ": enabled must be true or false"), false;
        } else if (key == "permissions") {
            out.permissions_declared = true;
            if (!ParseStringList(val, p, ln.number, block_indent, out.permissions)) { err = p.err; return false; }
        } else if (key == "requires") {
            if (!ParseStringList(val, p, ln.number, block_indent, out.requires)) { err = p.err; return false; }
        } else if (key == "conflicts") {
            if (!ParseStringList(val, p, ln.number, block_indent, out.conflicts)) { err = p.err; return false; }
        } else if (key == "cvars") {
            if (!ParseMappingList(val, p, ln.number, block_indent, {"key", "default", "flags"}, "key", cvar_items)) { err = p.err; return false; }
        } else {
            return (err = "line " + std::to_string(ln.number) + ": unknown key '" + key + "'"), false;
        }
    }

    auto fail = [&](const std::string& msg) {
        err = msg;
        return false;
    };

    if (!IsValidModId(out.id))
        return fail("id is required and must match [a-z][a-z0-9_-]{0,31}");
    if (!IsValidVersion(out.version))
        return fail("version is required and must be 1-4 dot-separated numbers (e.g. 1.2.0)");
    if (out.api != 1)
        return fail("api must be 1 (this server implements mod API v1)");
    if (out.memory_mb < 1 || out.memory_mb > 64)
        return fail("memory_mb must be between 1 and 64");
    if (out.name.empty())
        out.name = out.id;
    if (!IsSafeEntry(out.entry))
        return fail("entry must be a relative path inside the mod folder");
    if (out.description.size() > 512)
        return fail("description is longer than 512 bytes");

    std::unordered_set<std::string> perms;
    static const char* const kPerms[] = {
        "log", "print", "cvar", "events", "timers", "storage", "commands", "entities", "stufftext"};
    for (const char* p : kPerms)
        perms.insert(p);
    std::unordered_set<std::string> seen_perm;
    for (const auto& perm : out.permissions) {
        if (!perms.count(perm))
            return fail("unknown permission '" + perm + "'");
        if (!seen_perm.insert(perm).second)
            return fail("duplicate permission '" + perm + "'");
    }

    std::unordered_set<std::string> req_ids;
    for (const auto& spec : out.requires) {
        Dependency d;
        std::string derr;
        if (!ParseDependency(spec, d, derr))
            return fail(derr);
        if (d.id == out.id)
            return fail("mod cannot require itself");
        if (!req_ids.insert(d.id).second)
            return fail("duplicate dependency '" + d.id + "'");
    }

    std::unordered_set<std::string> conflict_ids;
    for (const auto& spec : out.conflicts) {
        if (!IsValidModId(spec))
            return fail("invalid mod id in conflicts: '" + spec + "'");
        if (spec == out.id)
            return fail("mod cannot conflict with itself");
        if (!conflict_ids.insert(spec).second)
            return fail("duplicate conflict '" + spec + "'");
    }

    std::unordered_set<std::string> cvar_keys;
    for (const auto& item : cvar_items) {
        ModCvarDecl c;
        std::string flags;
        for (const auto& kv : item) {
            if (kv.first == "key") c.key = kv.second;
            else if (kv.first == "default") c.default_value = kv.second;
            else if (kv.first == "flags") flags = kv.second;
        }
        if (c.key.empty() || c.key.size() > 32 || !IsIdent(c.key))
            return fail("cvar key must be a valid identifier (1-32 chars)");
        if (c.default_value.size() > 128)
            return fail("cvar default is longer than 128 bytes");
        {
            const char* s = c.default_value.c_str();
            char* end = nullptr;
            (void)std::strtod(s, &end);
            while (end && *end && std::isspace(static_cast<unsigned char>(*end)))
                ++end;
            if (!s[0] || end == s || (end && *end != '\0'))
                return fail("cvar default for '" + c.key + "' must be numeric");
        }
        if (!cvar_keys.insert(c.key).second)
            return fail("duplicate cvar key '" + c.key + "'");
        if (!flags.empty() && flags != "archive" && flags != "plain")
            return fail("cvar flags must be 'archive' (default) or 'plain'");
        c.flags = flags == "plain" ? 0 : 1;
        out.cvars.push_back(std::move(c));
    }
    return true;
}

bool LoadManifestFile(const std::string& path, ModManifest& out, std::string& err) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        err = "cannot open " + path;
        return false;
    }
    std::string text;
    char buf[4096];
    const std::size_t kMaxManifest = 256 * 1024;
    while (true) {
        std::size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n > 0) {
            if (text.size() + n > kMaxManifest) {
                std::fclose(f);
                err = "manifest is larger than 256 KiB";
                return false;
            }
            text.append(buf, n);
        }
        if (n < sizeof(buf))
            break;
        if (std::ferror(f)) {
            std::fclose(f);
            err = "error reading manifest";
            return false;
        }
    }
    if (std::ferror(f)) {
        std::fclose(f);
        err = "error reading manifest";
        return false;
    }
    std::fclose(f);
    return ParseManifest(text, out, err);
}

}  // namespace mods
