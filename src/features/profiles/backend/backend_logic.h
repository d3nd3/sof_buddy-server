#pragma once

// sof-db-backend public alias/profile API: pure parsing, URL and display
// helpers. Host-testable: no Windows or engine headers.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace sofdb {

// ---------------------------------------------------------------------------
// Minimal JSON DOM (only what the two public endpoints return).
// ---------------------------------------------------------------------------
struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::vector<JsonValue> array;
    std::vector<std::pair<std::string, JsonValue>> object;

    const JsonValue* Find(const char* key) const {
        if (!key || type != Type::Object)
            return nullptr;
        for (const auto& kv : object) {
            if (kv.first == key)
                return &kv.second;
        }
        return nullptr;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& text) : text_(text) {}

    bool Parse(JsonValue& out) {
        SkipWs();
        if (!ParseValue(out, 0))
            return false;
        SkipWs();
        return pos_ == text_.size();
    }

private:
    const std::string& text_;
    std::size_t pos_ = 0;

    void SkipWs() {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                ++pos_;
            else
                break;
        }
    }

    static int HexVal(char c) {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    }

    static void AppendUtf8(std::string& out, std::uint32_t cp) {
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    bool ParseHex4(std::uint32_t& out) {
        if (pos_ + 4 > text_.size())
            return false;
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const int h = HexVal(text_[pos_ + static_cast<std::size_t>(i)]);
            if (h < 0)
                return false;
            v = (v << 4) | static_cast<std::uint32_t>(h);
        }
        pos_ += 4;
        out = v;
        return true;
    }

    bool ParseString(std::string& out) {
        if (pos_ >= text_.size() || text_[pos_] != '"')
            return false;
        ++pos_;
        out.clear();
        while (pos_ < text_.size()) {
            const unsigned char c = static_cast<unsigned char>(text_[pos_++]);
            if (c == '"')
                return true;
            if (c == '\\') {
                if (pos_ >= text_.size())
                    return false;
                const char e = text_[pos_++];
                switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!ParseHex4(cp))
                        return false;
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        std::uint32_t low = 0;
                        if (pos_ + 2 <= text_.size() && text_[pos_] == '\\' &&
                            text_[pos_ + 1] == 'u') {
                            const std::size_t save = pos_;
                            pos_ += 2;
                            if (!ParseHex4(low) || low < 0xDC00u || low > 0xDFFFu) {
                                pos_ = save;
                                low = 0;
                            }
                        }
                        if (low >= 0xDC00u && low <= 0xDFFFu)
                            cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
                        else
                            cp = 0xFFFDu;
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        cp = 0xFFFDu;
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default:
                    return false;
                }
                continue;
            }
            if (c < 0x20)
                return false;
            out.push_back(static_cast<char>(c));
        }
        return false;
    }

    bool ParseNumber(JsonValue& out) {
        const std::size_t start = pos_;
        if (pos_ < text_.size() && text_[pos_] == '-')
            ++pos_;
        if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9')
            return false;
        if (text_[pos_] == '0') {
            ++pos_;
        } else {
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9')
                ++pos_;
        }
        if (pos_ < text_.size() && text_[pos_] == '.') {
            ++pos_;
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9')
                return false;
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9')
                ++pos_;
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-'))
                ++pos_;
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9')
                return false;
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9')
                ++pos_;
        }
        const std::string num = text_.substr(start, pos_ - start);
        char* end = nullptr;
        const double v = std::strtod(num.c_str(), &end);
        if (!end || *end != '\0' || !std::isfinite(v))
            return false;
        out.type = JsonValue::Type::Number;
        out.number = v;
        return true;
    }

    bool Literal(const char* lit) {
        const std::size_t n = std::strlen(lit);
        if (text_.compare(pos_, n, lit) != 0)
            return false;
        pos_ += n;
        return true;
    }

    bool ParseArray(JsonValue& out, int depth) {
        ++pos_;  // [
        out.type = JsonValue::Type::Array;
        SkipWs();
        if (pos_ < text_.size() && text_[pos_] == ']') {
            ++pos_;
            return true;
        }
        for (;;) {
            JsonValue item;
            if (!ParseValue(item, depth + 1))
                return false;
            out.array.push_back(std::move(item));
            SkipWs();
            if (pos_ >= text_.size())
                return false;
            if (text_[pos_] == ',') {
                ++pos_;
                SkipWs();
                continue;
            }
            if (text_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return false;
        }
    }

    bool ParseObject(JsonValue& out, int depth) {
        ++pos_;  // {
        out.type = JsonValue::Type::Object;
        SkipWs();
        if (pos_ < text_.size() && text_[pos_] == '}') {
            ++pos_;
            return true;
        }
        for (;;) {
            std::string key;
            if (!ParseString(key))
                return false;
            SkipWs();
            if (pos_ >= text_.size() || text_[pos_] != ':')
                return false;
            ++pos_;
            JsonValue value;
            if (!ParseValue(value, depth + 1))
                return false;
            out.object.emplace_back(std::move(key), std::move(value));
            SkipWs();
            if (pos_ >= text_.size())
                return false;
            if (text_[pos_] == ',') {
                ++pos_;
                SkipWs();
                continue;
            }
            if (text_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return false;
        }
    }

    bool ParseValue(JsonValue& out, int depth) {
        if (depth > 48)
            return false;
        SkipWs();
        if (pos_ >= text_.size())
            return false;
        const char c = text_[pos_];
        if (c == '{')
            return ParseObject(out, depth);
        if (c == '[')
            return ParseArray(out, depth);
        if (c == '"') {
            out.type = JsonValue::Type::String;
            return ParseString(out.string);
        }
        if (c == 't') {
            if (!Literal("true"))
                return false;
            out.type = JsonValue::Type::Bool;
            out.boolean = true;
            return true;
        }
        if (c == 'f') {
            if (!Literal("false"))
                return false;
            out.type = JsonValue::Type::Bool;
            out.boolean = false;
            return true;
        }
        if (c == 'n') {
            if (!Literal("null"))
                return false;
            out.type = JsonValue::Type::Null;
            return true;
        }
        return ParseNumber(out);
    }
};

inline bool ParseJson(const std::string& text, JsonValue& out) {
    JsonParser parser(text);
    return parser.Parse(out);
}

inline std::string JsonString(const JsonValue* obj, const char* key) {
    if (!obj)
        return std::string();
    const JsonValue* v = obj->Find(key);
    return v && v->type == JsonValue::Type::String ? v->string : std::string();
}

inline bool JsonBool(const JsonValue* obj, const char* key, bool fallback = false) {
    if (!obj)
        return fallback;
    const JsonValue* v = obj->Find(key);
    return v && v->type == JsonValue::Type::Bool ? v->boolean : fallback;
}

inline double JsonNumber(const JsonValue* obj, const char* key, double fallback = 0.0) {
    if (!obj)
        return fallback;
    const JsonValue* v = obj->Find(key);
    return v && v->type == JsonValue::Type::Number ? v->number : fallback;
}

inline bool JsonNumberIfPresent(const JsonValue* obj, const char* key, double* out) {
    if (!obj || !out)
        return false;
    const JsonValue* v = obj->Find(key);
    if (!v || v->type != JsonValue::Type::Number)
        return false;
    *out = v->number;
    return true;
}

inline long long JsonInt(const JsonValue* obj, const char* key, long long fallback = 0) {
    if (!obj)
        return fallback;
    const JsonValue* v = obj->Find(key);
    if (!v || v->type != JsonValue::Type::Number)
        return fallback;
    return static_cast<long long>(v->number);
}

// ---------------------------------------------------------------------------
// API models.
// ---------------------------------------------------------------------------
struct LookupProfile {
    bool present = false;
    long long community_player_id = 0;
    std::string uuid;
    std::string display_name;
    std::string slug;
    std::string skin;
    long long matches = 0;
    long long frags = 0;
    long long deaths = 0;
    bool has_kd = false;
    double kd = 0.0;
    long long flags_captured = 0;
    long long flags_recovered = 0;
    long long playtime_sec = 0;
    std::string first_match_at;
    std::string last_match_at;
    bool has_frags_per_min = false;
    double frags_per_min = 0.0;
    bool has_deaths_per_min = false;
    double deaths_per_min = 0.0;
    bool has_flags_per_min = false;
    double flags_per_min = 0.0;
    std::string profile_url;
    std::string api_url;
};

struct LookupResult {
    bool found = false;
    bool ambiguous = false;
    bool has_profile = false;
    bool is_pro = false;
    LookupProfile profile;
};

struct MapStat {
    std::string map_name;
    long long matches = 0;
    long long frags = 0;
    long long deaths = 0;
    bool has_kd = false;
    double kd = 0.0;
    long long flags_captured = 0;
    long long flags_recovered = 0;
    long long playtime_sec = 0;
    long long wins = 0;
    long long losses = 0;
    long long draws = 0;
    bool has_win_pct = false;
    double win_pct = 0.0;
    std::string first_match_at;
    std::string last_match_at;
};

struct RecentMatch {
    std::string match_uuid;
    std::string ended_at;
    std::string map_name;
    std::string winner_side;
    long long blue_caps = 0;
    long long red_caps = 0;
    std::string end_reason;
    std::string server;
    long long frags = 0;
    long long deaths = 0;
    bool has_kd = false;
    double kd = 0.0;
    long long flags_captured = 0;
    long long flags_recovered = 0;
    long long playtime_sec = 0;
};

struct ProfileDetail {
    bool found = false;
    LookupProfile player;
    std::vector<MapStat> map_stats;
    std::vector<RecentMatch> recent_matches;
};

inline void ParseProfileFields(const JsonValue* obj, LookupProfile& out) {
    out = LookupProfile();
    if (!obj || obj->type != JsonValue::Type::Object)
        return;
    out.present = true;
    out.community_player_id = JsonInt(obj, "community_player_id");
    out.uuid = JsonString(obj, "uuid");
    out.display_name = JsonString(obj, "display_name");
    out.slug = JsonString(obj, "slug");
    out.skin = JsonString(obj, "skin");
    out.matches = JsonInt(obj, "matches");
    out.frags = JsonInt(obj, "frags");
    out.deaths = JsonInt(obj, "deaths");
    out.has_kd = JsonNumberIfPresent(obj, "kd", &out.kd);
    out.flags_captured = JsonInt(obj, "flags_captured");
    out.flags_recovered = JsonInt(obj, "flags_recovered");
    out.playtime_sec = JsonInt(obj, "playtime_sec");
    out.first_match_at = JsonString(obj, "first_match_at");
    out.last_match_at = JsonString(obj, "last_match_at");
    out.has_frags_per_min =
        JsonNumberIfPresent(obj, "frags_per_min", &out.frags_per_min);
    out.has_deaths_per_min =
        JsonNumberIfPresent(obj, "deaths_per_min", &out.deaths_per_min);
    out.has_flags_per_min =
        JsonNumberIfPresent(obj, "flags_per_min", &out.flags_per_min);
    out.profile_url = JsonString(obj, "profile_url");
    out.api_url = JsonString(obj, "api_url");
}

inline bool ParseLookupJson(const std::string& body, LookupResult* out) {
    if (!out)
        return false;
    JsonValue root;
    if (!ParseJson(body, root) || root.type != JsonValue::Type::Object)
        return false;
    LookupResult result;
    result.found = JsonBool(&root, "found");
    result.ambiguous = JsonBool(&root, "ambiguous");
    result.has_profile = JsonBool(&root, "has_profile");
    result.is_pro = JsonBool(&root, "is_pro");
    if (const JsonValue* profile = root.Find("profile"))
        ParseProfileFields(profile, result.profile);
    *out = std::move(result);
    return true;
}

inline bool ParseProfileDetailJson(const std::string& body, ProfileDetail* out) {
    if (!out)
        return false;
    JsonValue root;
    if (!ParseJson(body, root) || root.type != JsonValue::Type::Object)
        return false;
    ProfileDetail result;
    if (const JsonValue* player = root.Find("player")) {
        if (player->type == JsonValue::Type::Object) {
            ParseProfileFields(player, result.player);
            result.found = true;
        }
    }
    if (const JsonValue* maps = root.Find("map_stats")) {
        if (maps->type == JsonValue::Type::Array) {
            for (const JsonValue& row : maps->array) {
                if (result.map_stats.size() >= 64)
                    break;
                if (row.type != JsonValue::Type::Object)
                    continue;
                MapStat m;
                m.map_name = JsonString(&row, "map_name");
                m.matches = JsonInt(&row, "matches");
                m.frags = JsonInt(&row, "frags");
                m.deaths = JsonInt(&row, "deaths");
                m.has_kd = JsonNumberIfPresent(&row, "kd", &m.kd);
                m.flags_captured = JsonInt(&row, "flags_captured");
                m.flags_recovered = JsonInt(&row, "flags_recovered");
                m.playtime_sec = JsonInt(&row, "playtime_sec");
                m.wins = JsonInt(&row, "wins");
                m.losses = JsonInt(&row, "losses");
                m.draws = JsonInt(&row, "draws");
                m.has_win_pct = JsonNumberIfPresent(&row, "win_pct", &m.win_pct);
                m.first_match_at = JsonString(&row, "first_match_at");
                m.last_match_at = JsonString(&row, "last_match_at");
                result.map_stats.push_back(std::move(m));
            }
        }
    }
    if (const JsonValue* matches = root.Find("recent_matches")) {
        if (matches->type == JsonValue::Type::Array) {
            for (const JsonValue& row : matches->array) {
                if (result.recent_matches.size() >= 50)
                    break;
                if (row.type != JsonValue::Type::Object)
                    continue;
                RecentMatch r;
                r.match_uuid = JsonString(&row, "match_uuid");
                r.ended_at = JsonString(&row, "ended_at");
                r.map_name = JsonString(&row, "map_name");
                r.winner_side = JsonString(&row, "winner_side");
                r.blue_caps = JsonInt(&row, "blue_caps");
                r.red_caps = JsonInt(&row, "red_caps");
                r.end_reason = JsonString(&row, "end_reason");
                r.server = JsonString(&row, "server");
                r.frags = JsonInt(&row, "frags");
                r.deaths = JsonInt(&row, "deaths");
                r.has_kd = JsonNumberIfPresent(&row, "kd", &r.kd);
                r.flags_captured = JsonInt(&row, "flags_captured");
                r.flags_recovered = JsonInt(&row, "flags_recovered");
                r.playtime_sec = JsonInt(&row, "playtime_sec");
                result.recent_matches.push_back(std::move(r));
            }
        }
    }
    *out = std::move(result);
    return true;
}

// ---------------------------------------------------------------------------
// URL / cache-key helpers.
// ---------------------------------------------------------------------------
inline bool PercentUnreserved(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
}

inline std::string PercentEncode(const std::string& raw) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(raw.size() * 3);
    for (unsigned char c : raw) {
        if (PercentUnreserved(c)) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

// Cache key / query normalization: strips inline control/color bytes, trims
// outer ASCII spaces and lowercases ASCII. Backend does the authoritative
// Unicode/CP1252 normalization; this is only for matching cache entries.
inline std::string AliasKey(const std::string& raw) {
    std::string key;
    key.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7F)
            continue;
        if (c >= 'A' && c <= 'Z')
            c = static_cast<unsigned char>(c - 'A' + 'a');
        key.push_back(static_cast<char>(c));
    }
    std::size_t b = 0;
    while (b < key.size() && key[b] == ' ')
        ++b;
    std::size_t e = key.size();
    while (e > b && key[e - 1] == ' ')
        --e;
    return key.substr(b, e - b);
}

inline std::string AliasQueryValue(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7F)
            continue;
        out.push_back(static_cast<char>(c));
    }
    std::size_t b = 0;
    while (b < out.size() && out[b] == ' ')
        ++b;
    std::size_t e = out.size();
    while (e > b && out[e - 1] == ' ')
        --e;
    return out.substr(b, e - b);
}

inline std::string BuildLookupPath(const std::string& rawAlias) {
    const std::string value = AliasQueryValue(rawAlias);
    if (value.empty())
        return std::string();
    return "/v1/public/player-lookup?alias=" + PercentEncode(value);
}

inline std::string BuildDetailPath(const std::string& slug) {
    if (slug.empty())
        return std::string();
    return "/v1/public/community-player?player=" + PercentEncode(slug);
}

inline bool SafeRelativeApiPath(const std::string& path) {
    if (path.empty() || path.size() > 512 || path[0] != '/')
        return false;
    if (path.size() >= 2 && path[1] == '/')
        return false;
    for (unsigned char c : path) {
        if (c < 0x20 || c == 0x7F)
            return false;
    }
    return true;
}

inline std::string DetailPathForLookup(const LookupResult& lookup) {
    if (!lookup.found || !lookup.is_pro || !lookup.profile.present)
        return std::string();
    if (SafeRelativeApiPath(lookup.profile.api_url))
        return lookup.profile.api_url;
    return BuildDetailPath(lookup.profile.slug);
}

inline std::string JoinUrl(const std::string& base, const std::string& path) {
    if (path.empty())
        return std::string();
    if (path.compare(0, 7, "http://") == 0 ||
        path.compare(0, 8, "https://") == 0)
        return path;
    std::string b = base;
    while (!b.empty() && (b.back() == '/' || b.back() == '\\'))
        b.pop_back();
    if (b.empty())
        return path[0] == '/' ? path : "/" + path;
    if (path[0] == '/')
        return b + path;
    return b + "/" + path;
}

inline std::string ProfilePagePath(const LookupResult& lookup) {
    if (!lookup.found || !lookup.is_pro || !lookup.profile.present)
        return std::string();
    if (SafeRelativeApiPath(lookup.profile.profile_url))
        return lookup.profile.profile_url;
    if (!lookup.profile.slug.empty())
        return "/players/view?player=" + PercentEncode(lookup.profile.slug);
    return std::string();
}

inline std::string PortraitPath(const std::string& skin) {
    if (skin.empty())
        return std::string();
    return "/players/portrait/" + PercentEncode(skin) + ".png";
}

inline std::string NameImagePath(const std::string& rawAlias) {
    std::string name = rawAlias;
    if (name.size() > 80)
        name.resize(80);
    return "/players/name.png?v=8&name=" + PercentEncode(name);
}

// ---------------------------------------------------------------------------
// Display helpers: backend JSON is UTF-8; SoF's layout font uses raw bytes,
// with the high range mapping to CP1252 glyphs. Convert canonical names back
// to single-byte game labels and strip unsafe layout delimiters.
// ---------------------------------------------------------------------------
inline bool DecodeUtf8(const std::string& s, std::size_t& i, std::uint32_t& cp) {
    if (i >= s.size())
        return false;
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        cp = c;
        ++i;
        return true;
    }
    int extra = 0;
    std::uint32_t value = 0;
    if ((c & 0xE0) == 0xC0) {
        extra = 1;
        value = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        extra = 2;
        value = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        extra = 3;
        value = c & 0x07;
    } else {
        return false;
    }
    if (i + static_cast<std::size_t>(extra) >= s.size())
        return false;
    for (int k = 1; k <= extra; ++k) {
        const unsigned char cc = static_cast<unsigned char>(s[i + static_cast<std::size_t>(k)]);
        if ((cc & 0xC0) != 0x80)
            return false;
        value = (value << 6) | (cc & 0x3F);
    }
    i += static_cast<std::size_t>(extra + 1);
    cp = value;
    return true;
}

inline bool Cp1252Byte(std::uint32_t cp, unsigned char* out) {
    if (!out)
        return false;
    if (cp <= 0xFF) {
        *out = static_cast<unsigned char>(cp);
        return true;
    }
    static const std::uint16_t kMap[32] = {
        0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
        0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
        0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
        0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178,
    };
    for (int i = 0; i < 32; ++i) {
        if (kMap[i] && kMap[i] == cp) {
            *out = static_cast<unsigned char>(0x80 + i);
            return true;
        }
    }
    return false;
}

inline std::string SafeGameLabel(const std::string& text, std::size_t maxBytes = 0) {
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        std::uint32_t cp = 0;
        unsigned char b = 0;
        if (!DecodeUtf8(text, i, cp)) {
            b = static_cast<unsigned char>(text[i++]);
        } else if (!Cp1252Byte(cp, &b)) {
            b = '?';
        }
        if (b < 0x20 || b == 0x7F)
            continue;
        if (b == '"' || b == '\\')
            b = ' ';
        if (maxBytes && out.size() >= maxBytes)
            break;
        out.push_back(static_cast<char>(b));
    }
    return out;
}

}  // namespace sofdb
