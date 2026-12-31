// Host-side tests for sofdb:: backend API parsing/URL/display helpers.
#include "backend_logic.h"

#include <iostream>
#include <string>
#include <vector>

static int g_checks = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { \
    std::cerr << "FAIL line " << __LINE__ << ": " #cond "\n"; return 1; } } while (0)

int main() {
    using namespace sofdb;

    // JSON parser: escapes, nested fields, arrays, surrogate pair.
    JsonValue json;
    CHECK(ParseJson("{\"s\":\"a\\\"b\\\\c\\n\\u00e9\\uD83D\\uDE00\",\"n\":-1.5e2,\"b\":true,\"z\":null}", json));
    CHECK(JsonString(&json, "s") == "a\"b\\c\n\xC3\xA9\xF0\x9F\x98\x80");
    CHECK(JsonNumber(&json, "n") == -150.0);
    CHECK(JsonBool(&json, "b"));
    CHECK(json.Find("z") && json.Find("z")->type == JsonValue::Type::Null);
    CHECK(!ParseJson("{bad}", json));
    CHECK(!ParseJson("{\"x\":1} trailing", json));

    // Alias lookup: found pro profile with rates/urls.
    const char* proJson =
        "{\"found\":true,\"ambiguous\":false,\"has_profile\":true,\"is_pro\":true,"
        "\"profile\":{\"community_player_id\":3,\"uuid\":\"u-1\",\"display_name\":\"Fabel\","
        "\"slug\":\"fabel\",\"skin\":\"butcher\",\"matches\":72,\"frags\":3975,"
        "\"deaths\":3360,\"kd\":1.18,\"flags_captured\":247,\"flags_recovered\":368,"
        "\"playtime_sec\":75440,\"first_match_at\":\"2026-11-29\","
        "\"last_match_at\":\"2026-12-24\",\"frags_per_min\":3.16,"
        "\"deaths_per_min\":2.67,\"flags_per_min\":0.2,"
        "\"profile_url\":\"/players/view?player=fabel\","
        "\"api_url\":\"/v1/public/community-player?player=fabel\"}}";
    LookupResult pro;
    CHECK(ParseLookupJson(proJson, &pro));
    CHECK(pro.found && !pro.ambiguous && pro.has_profile && pro.is_pro);
    CHECK(pro.profile.present && pro.profile.community_player_id == 3);
    CHECK(pro.profile.display_name == "Fabel" && pro.profile.slug == "fabel");
    CHECK(pro.profile.skin == "butcher");
    CHECK(pro.profile.matches == 72 && pro.profile.frags == 3975 &&
          pro.profile.deaths == 3360);
    CHECK(pro.profile.has_kd && pro.profile.kd == 1.18);
    CHECK(pro.profile.flags_captured == 247 && pro.profile.flags_recovered == 368);
    CHECK(pro.profile.playtime_sec == 75440);
    CHECK(pro.profile.has_frags_per_min && pro.profile.frags_per_min == 3.16);
    CHECK(pro.profile.profile_url == "/players/view?player=fabel");
    CHECK(pro.profile.api_url == "/v1/public/community-player?player=fabel");
    CHECK(DetailPathForLookup(pro) == "/v1/public/community-player?player=fabel");
    CHECK(ProfilePagePath(pro) == "/players/view?player=fabel");
    CHECK(PortraitPath(pro.profile.skin) == "/players/portrait/butcher.png");
    CHECK(NameImagePath("Fabel") == "/players/name.png?v=8&name=Fabel");

    // Unknown alias.
    LookupResult unknown;
    CHECK(ParseLookupJson(
        "{\"found\":false,\"ambiguous\":false,\"is_pro\":false,"
        "\"has_profile\":false,\"profile\":null}",
        &unknown));
    CHECK(!unknown.found && !unknown.ambiguous && !unknown.has_profile &&
          !unknown.is_pro && !unknown.profile.present);
    CHECK(DetailPathForLookup(unknown).empty());

    // Shared alias: ambiguous, no guessed profile.
    LookupResult shared;
    CHECK(ParseLookupJson(
        "{\"found\":false,\"ambiguous\":true,\"is_pro\":false,"
        "\"has_profile\":false,\"profile\":null}",
        &shared));
    CHECK(!shared.found && shared.ambiguous && !shared.has_profile &&
          !shared.is_pro);
    CHECK(DetailPathForLookup(shared).empty());

    // Zero-match community profile: resolved, not pro, empty public URLs.
    LookupResult zero;
    CHECK(ParseLookupJson(
        "{\"found\":true,\"ambiguous\":false,\"has_profile\":true,\"is_pro\":false,"
        "\"profile\":{\"display_name\":\"Chin\",\"slug\":\"chin\",\"skin\":\"\","
        "\"matches\":0,\"frags\":0,\"deaths\":0,\"kd\":null,"
        "\"flags_captured\":0,\"flags_recovered\":0,\"playtime_sec\":0,"
        "\"frags_per_min\":null,\"deaths_per_min\":null,\"flags_per_min\":null,"
        "\"profile_url\":\"\",\"api_url\":\"\"}}",
        &zero));
    CHECK(zero.found && zero.has_profile && !zero.is_pro && !zero.ambiguous);
    CHECK(zero.profile.matches == 0 && !zero.profile.has_kd &&
          !zero.profile.has_frags_per_min);
    CHECK(DetailPathForLookup(zero).empty());
    CHECK(ProfilePagePath(zero).empty());

    // Profile detail: player summary + map_stats + recent_matches.
    const char* detailJson =
        "{\"player\":{\"display_name\":\"Fabel\",\"slug\":\"fabel\",\"skin\":\"butcher\","
        "\"matches\":72,\"frags\":3975,\"deaths\":3360,\"kd\":1.18,"
        "\"flags_captured\":247,\"flags_recovered\":368,\"playtime_sec\":75440,"
        "\"frags_per_min\":3.16,\"deaths_per_min\":2.67,\"flags_per_min\":0.2},"
        "\"map_stats\":[{\"map_name\":\"dm/iraq_small\",\"matches\":14,\"frags\":1053,"
        "\"deaths\":723,\"kd\":1.46,\"flags_captured\":58,\"flags_recovered\":52,"
        "\"playtime_sec\":16989,\"wins\":9,\"losses\":4,\"draws\":1,\"win_pct\":64.3}],"
        "\"recent_matches\":[{\"match_uuid\":\"m-1\",\"ended_at\":\"2026-12-24\","
        "\"map_name\":\"dm/iraq_small\",\"winner_side\":\"blue\",\"blue_caps\":2,"
        "\"red_caps\":1,\"end_reason\":\"flaglimit\",\"server\":\"SoF Buddy\","
        "\"frags\":18,\"deaths\":12,\"kd\":1.5,\"flags_captured\":2,"
        "\"flags_recovered\":1,\"playtime_sec\":600}]}";
    ProfileDetail detail;
    CHECK(ParseProfileDetailJson(detailJson, &detail));
    CHECK(detail.found && detail.player.present);
    CHECK(detail.player.display_name == "Fabel" && detail.player.matches == 72);
    CHECK(detail.map_stats.size() == 1);
    CHECK(detail.map_stats[0].map_name == "dm/iraq_small" &&
          detail.map_stats[0].matches == 14 && detail.map_stats[0].wins == 9 &&
          detail.map_stats[0].has_kd && detail.map_stats[0].kd == 1.46 &&
          detail.map_stats[0].has_win_pct && detail.map_stats[0].win_pct == 64.3);
    CHECK(detail.recent_matches.size() == 1);
    CHECK(detail.recent_matches[0].match_uuid == "m-1" &&
          detail.recent_matches[0].winner_side == "blue" &&
          detail.recent_matches[0].blue_caps == 2 &&
          detail.recent_matches[0].red_caps == 1 &&
          detail.recent_matches[0].frags == 18);
    CHECK(!ParseProfileDetailJson("{\"player\":broken}", &detail));

    // Alias normalization / exact URL query encoding (raw bytes allowed).
    std::string raw = " \x01\x02" "Fabel\x03 ";
    CHECK(AliasKey(raw) == "fabel");
    CHECK(AliasQueryValue(raw) == "Fabel");
    CHECK(BuildLookupPath(raw) == "/v1/public/player-lookup?alias=Fabel");
    CHECK(BuildLookupPath("A B") == "/v1/public/player-lookup?alias=A%20B");
    std::string glyph;
    glyph.push_back(static_cast<char>(0x88));
    glyph += "Clan";
    CHECK(AliasKey(glyph) == std::string(1, static_cast<char>(0x88)) + "clan");
    CHECK(BuildLookupPath(glyph) == "/v1/public/player-lookup?alias=%88Clan");
    CHECK(NameImagePath(glyph) == "/players/name.png?v=8&name=%88Clan");
    CHECK(BuildLookupPath("   ").empty());
    CHECK(BuildDetailPath("fabel") == "/v1/public/community-player?player=fabel");
    CHECK(JoinUrl("https://sof1stats.servequake.com/", "/v1/x") ==
          "https://sof1stats.servequake.com/v1/x");
    CHECK(SafeRelativeApiPath("/v1/public/community-player?player=fabel"));
    CHECK(!SafeRelativeApiPath("//evil/x"));
    CHECK(!SafeRelativeApiPath("/v1/x\r\nInjected: 1"));

    // UTF-8 backend canonical name -> CP1252/game bytes, layout-safe.
    CHECK(SafeGameLabel("Fabel") == "Fabel");
    CHECK(SafeGameLabel("\xC3\xA9") == std::string(1, static_cast<char>(0xE9)));
    CHECK(SafeGameLabel("\xCB\x86") == std::string(1, static_cast<char>(0x88)));
    CHECK(SafeGameLabel("a\"b\\c\x01") == "a b c");
    CHECK(SafeGameLabel("abcdef", 3) == "abc");

    std::cout << "backend_logic: " << g_checks << " checks passed\n";
    return 0;
}
