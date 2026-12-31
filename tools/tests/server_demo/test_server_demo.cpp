// Host-side tests for src/features/server_demo/server_demo_format.h.
//
// The container is the contract between the server recorder, the future
// replay server, and a web renderer. These tests pin the header, the chunk
// framing and the two fixed game-structure mirrors.

#include "server_demo_format.h"
#include "demo_index.h"
#include "demo_input_logic.h"
#include "demo_path_logic.h"
#include "dm2_export.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

static int fails = 0;

#define CHECK(cond, msg)                    \
    do {                                    \
        if (!(cond)) {                      \
            std::printf("FAIL: %s\n", msg); \
            ++fails;                        \
        }                                   \
    } while (0)

static bool Near(float a, float b) {
    return std::fabs(a - b) < 0.0001f;
}

static svdemo::FileInfo MakeInfo() {
    svdemo::FileInfo info;
    info.flags = svdemo::kChunkFlagHasEntity;
    info.max_clients = 12;
    info.tick_ms = 100;
    info.created_unix = 123456789u;
    info.map_name = "dm/arena";
    info.level_name = "The Arena";
    info.gamedir = "base";
    info.server_name = "test server";
    return info;
}

static void test_header_roundtrip() {
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    CHECK(file.size() > 8, "header: bytes written");
    CHECK(std::memcmp(file.data(), svdemo::kMagic, sizeof(svdemo::kMagic)) == 0,
          "header: magic");

    svdemo::FileInfo out;
    std::vector<svdemo::OwnedChunk> chunks;
    CHECK(svdemo::ReadWholeFile(file, out, chunks), "header: parses");
    CHECK(out.flags == svdemo::kChunkFlagHasEntity, "header: flags");
    CHECK(out.max_clients == 12, "header: max clients");
    CHECK(out.tick_ms == 100, "header: tick");
    CHECK(out.created_unix == 123456789u, "header: created");
    CHECK(out.map_name == "dm/arena", "header: map");
    CHECK(out.level_name == "The Arena", "header: level");
    CHECK(out.gamedir == "base", "header: gamedir");
    CHECK(out.server_name == "test server", "header: server");
    CHECK(chunks.empty(), "header: no chunks yet");
}

static svdemo::ClientFrame MakeFrame() {
    svdemo::ClientFrame f;
    f.frame = 900;
    f.time_ms = 90000;
    f.slot = 3;
    f.flags = svdemo::kClientFlagHasEntity | svdemo::kClientFlagSpectator;
    f.ps.pmove.pm_type = 2;
    f.ps.pmove.origin[0] = 100;
    f.ps.pmove.origin[1] = -200;
    f.ps.pmove.origin[2] = 300;
    f.ps.pmove.velocity[0] = 4;
    f.ps.pmove.delta_angles[2] = 7;
    f.ps.pmove.moveScale = 9;
    f.ps.viewangles[0] = 12.5f;
    f.ps.viewangles[1] = 90.0f;
    f.ps.viewangles[2] = -3.25f;
    f.ps.viewoffset[2] = 22.0f;
    f.ps.gunUUID = 44;
    f.ps.gunType = 5;
    f.ps.gunClip = 8;
    f.ps.gunAmmo = 30;
    f.ps.gunReload = 1;
    f.ps.restart_count = 2;
    f.ps.buttons_inhibit = 0x10;
    f.ps.bodUUID = 55;
    f.ps.blend[0] = 0.1f;
    f.ps.blend[3] = 0.9f;
    f.ps.fov = 91.0f;
    f.ps.rdflags = 0x40;
    f.ps.soundID = 3;
    f.ps.musicID = 2;
    f.ps.damageLoc = 6;
    f.ps.damageDir = 7;
    for (int i = 0; i < 16; ++i)
        f.ps.stats[i] = static_cast<std::int16_t>(i * 100);
    f.ps.dmRank = 4;
    f.ps.dmRankedPlyrs = 8;
    f.ps.spectatorId = 2;
    f.ps.cinematicfreeze = 1;
    f.es.number = 3;
    f.es.origin[0] = 1.5f;
    f.es.origin[1] = 2.5f;
    f.es.origin[2] = 3.5f;
    f.es.angles[1] = 45.0f;
    f.es.modelindex = 77;
    f.es.frame = 12;
    f.es.effects = 0x8000;
    f.es.effectData[2].effectId = 9;
    f.es.effectData[2].bolt = 10;
    f.es.effectData[2].size = 11;
    return f;
}

static void test_client_frame_roundtrip() {
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    const svdemo::ClientFrame in = MakeFrame();
    svdemo::WriteClientFrame(file, in);

    svdemo::FileInfo info;
    std::vector<svdemo::OwnedChunk> chunks;
    CHECK(svdemo::ReadWholeFile(file, info, chunks), "frame: parses");
    CHECK(chunks.size() == 1, "frame: one chunk");
    CHECK(chunks[0].type == svdemo::kChunkClientFrame, "frame: type");
    CHECK(chunks[0].flags == svdemo::kChunkFlagHasEntity, "frame: entity chunk flag");
    CHECK(chunks[0].payload.size() == 12 + svdemo::kPlayerStateSize + svdemo::kEntityStateSize,
          "frame: payload size");

    svdemo::ClientFrame out;
    CHECK(svdemo::ParseClientFrame(chunks[0], out), "frame: parse payload");
    CHECK(out.frame == in.frame, "frame: number");
    CHECK(out.time_ms == in.time_ms, "frame: time");
    CHECK(out.slot == in.slot, "frame: slot");
    CHECK(out.flags == in.flags, "frame: flags");
    CHECK(out.ps.pmove.pm_type == 2, "frame: pm_type");
    CHECK(out.ps.pmove.origin[0] == 100 && out.ps.pmove.origin[1] == -200 &&
              out.ps.pmove.origin[2] == 300,
          "frame: origin");
    CHECK(out.ps.pmove.delta_angles[2] == 7, "frame: delta angles");
    CHECK(out.ps.pmove.moveScale == 9, "frame: move scale");
    CHECK(Near(out.ps.viewangles[0], 12.5f) && Near(out.ps.viewangles[1], 90.0f) &&
              Near(out.ps.viewangles[2], -3.25f),
          "frame: view angles");
    CHECK(Near(out.ps.viewoffset[2], 22.0f), "frame: view offset");
    CHECK(out.ps.gunUUID == 44 && out.ps.gunType == 5 && out.ps.gunClip == 8 &&
              out.ps.gunAmmo == 30,
          "frame: gun");
    CHECK(out.ps.gunReload == 1 && out.ps.restart_count == 2 &&
              out.ps.buttons_inhibit == 0x10,
          "frame: reload/restart/inhibit");
    CHECK(out.ps.bodUUID == 55, "frame: body");
    CHECK(Near(out.ps.blend[0], 0.1f) && Near(out.ps.blend[3], 0.9f), "frame: blend");
    CHECK(Near(out.ps.fov, 91.0f), "frame: fov");
    CHECK(out.ps.rdflags == 0x40, "frame: rdflags");
    CHECK(out.ps.soundID == 3 && out.ps.musicID == 2, "frame: sound");
    CHECK(out.ps.damageLoc == 6 && out.ps.damageDir == 7, "frame: damage");
    CHECK(out.ps.stats[0] == 0 && out.ps.stats[9] == 900 && out.ps.stats[15] == 1500,
          "frame: stats");
    CHECK(out.ps.dmRank == 4 && out.ps.dmRankedPlyrs == 8 && out.ps.spectatorId == 2 &&
              out.ps.cinematicfreeze == 1,
          "frame: dm fields");
    CHECK(out.ps.gun == 0 && out.ps.bod == 0, "frame: pointers zeroed");
    CHECK(out.es.number == 3, "frame: entity number");
    CHECK(Near(out.es.origin[0], 1.5f) && Near(out.es.origin[2], 3.5f), "frame: entity origin");
    CHECK(Near(out.es.angles[1], 45.0f), "frame: entity angles");
    CHECK(out.es.modelindex == 77 && out.es.frame == 12, "frame: entity model/frame");
    CHECK(out.es.effects == 0x8000, "frame: entity effects");
    CHECK(out.es.effectData[2].effectId == 9 && out.es.effectData[2].bolt == 10 &&
              out.es.effectData[2].size == 11,
          "frame: entity effect data");
}

static void test_client_frame_without_entity() {
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    svdemo::ClientFrame in = MakeFrame();
    in.flags = svdemo::kClientFlagNone;
    svdemo::WriteClientFrame(file, in);

    svdemo::FileInfo info;
    std::vector<svdemo::OwnedChunk> chunks;
    CHECK(svdemo::ReadWholeFile(file, info, chunks), "no-entity: parses");
    CHECK(chunks.size() == 1, "no-entity: one chunk");
    CHECK(chunks[0].flags == svdemo::kChunkFlagNone, "no-entity: chunk flag");
    CHECK(chunks[0].payload.size() == 12 + svdemo::kPlayerStateSize,
          "no-entity: payload size");
    svdemo::ClientFrame out;
    CHECK(svdemo::ParseClientFrame(chunks[0], out), "no-entity: parse");
    CHECK(out.flags == svdemo::kClientFlagNone, "no-entity: flags");
}

static void test_roster_roundtrip() {
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    svdemo::RosterEntry in;
    in.frame = 0;
    in.time_ms = 0;
    in.slot = 1;
    in.flags = svdemo::kClientFlagNone;
    in.name = "Grim";
    in.userinfo = "\\name\\Grim\\model\\male\\skin\\base";
    svdemo::WriteRoster(file, in);

    svdemo::FileInfo info;
    std::vector<svdemo::OwnedChunk> chunks;
    CHECK(svdemo::ReadWholeFile(file, info, chunks), "roster: parses");
    CHECK(chunks.size() == 1 && chunks[0].type == svdemo::kChunkRoster, "roster: type");
    svdemo::RosterEntry out;
    CHECK(svdemo::ParseRoster(chunks[0], out), "roster: parse");
    CHECK(out.slot == 1 && out.name == "Grim", "roster: name");
    CHECK(out.userinfo == in.userinfo, "roster: userinfo");
}

static void test_userinfo_redaction() {
    const std::string in =
        "\\name\\Grim\\team_red_blue\\303041696\\model\\male"
        "\\password\\hunter2\\skin\\base\\ServerPassword\\topsecret\\passwd\\x";
    const std::string out = svdemo::RedactUserinfo(in);
    CHECK(out.find("\\name\\Grim") != std::string::npos, "redact: keeps name");
    CHECK(out.find("\\model\\male") != std::string::npos, "redact: keeps model");
    CHECK(out.find("\\skin\\base") != std::string::npos, "redact: keeps skin");
    CHECK(out.find("team_red_blue") != std::string::npos,
          "redact: keeps key for structure");
    CHECK(out.find("303041696") == std::string::npos, "redact: strips carrier guid");
    CHECK(out.find("hunter2") == std::string::npos, "redact: strips password");
    CHECK(out.find("topsecret") == std::string::npos, "redact: strips password key case-folded");
    CHECK(out.find("\\passwd\\x") == std::string::npos, "redact: strips passwd");
    CHECK(out.find("[redacted]") != std::string::npos, "redact: marker present");
    CHECK(svdemo::RedactUserinfo("\\team_red_blue\\123456") ==
              "\\team_red_blue\\[redacted]",
          "redact: trailing key value");
    CHECK(svdemo::RedactUserinfo("\\name\\Plain") == "\\name\\Plain",
          "redact: non-sensitive unchanged");
    CHECK(svdemo::RedactUserinfo("") == "", "redact: empty");
    CHECK(svdemo::RedactUserinfo("\\password\\\\name\\Bob") ==
              "\\password\\[redacted]\\name\\Bob",
          "redact: empty sensitive value keeps following key");
    // Store/read path carries the redacted form; raw carrier value is absent.
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    svdemo::RosterEntry entry;
    entry.name = "Grim";
    entry.userinfo = out;
    svdemo::WriteRoster(file, entry);
    svdemo::FileInfo info;
    std::vector<svdemo::OwnedChunk> chunks;
    CHECK(svdemo::ReadWholeFile(file, info, chunks), "redact: roster file parses");
    svdemo::RosterEntry parsed;
    CHECK(chunks.size() == 1 && svdemo::ParseRoster(chunks[0], parsed),
          "redact: roster chunk parses");
    CHECK(parsed.userinfo.find("303041696") == std::string::npos,
          "redact: carrier not stored");
    CHECK(parsed.userinfo.find("hunter2") == std::string::npos,
          "redact: password not stored");
}

static void test_configstring_roundtrip() {
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    svdemo::ConfigString in;
    in.index = 35;
    in.value = "models/player/grim";
    svdemo::WriteConfigString(file, in);

    svdemo::FileInfo info;
    std::vector<svdemo::OwnedChunk> chunks;
    CHECK(svdemo::ReadWholeFile(file, info, chunks), "configstring: parses");
    CHECK(chunks.size() == 1 && chunks[0].type == svdemo::kChunkConfigString,
          "configstring: type");
    svdemo::ConfigString out;
    CHECK(svdemo::ParseConfigString(chunks[0], out), "configstring: parse");
    CHECK(out.index == 35 && out.value == in.value, "configstring: value");
}

static void test_event_roundtrip() {
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    svdemo::Event in;
    in.frame = 12;
    in.time_ms = 1200;
    in.kind = svdemo::kEventMark;
    in.text = "nice shot";
    svdemo::WriteEvent(file, in);

    svdemo::FileInfo info;
    std::vector<svdemo::OwnedChunk> chunks;
    CHECK(svdemo::ReadWholeFile(file, info, chunks), "event: parses");
    svdemo::Event out;
    CHECK(chunks.size() == 1 && svdemo::ParseEvent(chunks[0], out), "event: parse");
    CHECK(out.frame == 12 && out.time_ms == 1200 && out.kind == svdemo::kEventMark,
          "event: fields");
    CHECK(out.text == "nice shot", "event: text");
}

static void test_end_roundtrip() {
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    svdemo::EndInfo in;
    in.first_frame = 10;
    in.last_frame = 99;
    in.client_frames = 320;
    in.max_clients = 6;
    in.duration_ms = 8900;
    in.reason = svdemo::kEndMapChange;
    svdemo::WriteEnd(file, in);

    svdemo::FileInfo info;
    std::vector<svdemo::OwnedChunk> chunks;
    CHECK(svdemo::ReadWholeFile(file, info, chunks), "end: parses");
    svdemo::EndInfo out;
    CHECK(chunks.size() == 1 && svdemo::ParseEnd(chunks[0], out), "end: parse");
    CHECK(out.first_frame == 10 && out.last_frame == 99, "end: frames");
    CHECK(out.client_frames == 320 && out.max_clients == 6, "end: counts");
    CHECK(out.duration_ms == 8900 && out.reason == svdemo::kEndMapChange, "end: reason");
}

static void test_rejects_bad_magic_and_truncation() {
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    svdemo::WriteClientFrame(file, MakeFrame());

    std::vector<std::uint8_t> bad = file;
    bad[0] = 'X';
    svdemo::FileInfo info;
    std::vector<svdemo::OwnedChunk> chunks;
    CHECK(!svdemo::ReadWholeFile(bad, info, chunks), "bad magic rejected");

    std::vector<std::uint8_t> truncated = file;
    truncated.resize(truncated.size() - 7);
    CHECK(!svdemo::ReadWholeFile(truncated, info, chunks), "truncated chunk rejected");

    std::vector<std::uint8_t> bad_version = file;
    bad_version[8] = 99;
    bad_version[9] = 0;
    CHECK(!svdemo::ReadWholeFile(bad_version, info, chunks), "bad version rejected");
}

static void test_demo_path_logic() {
    CHECK(!svdemo::HasExplicitPath("jc_sv1"), "path: bare name");
    CHECK(!svdemo::HasExplicitPath("jc_sv1.sbd"), "path: bare sbd name");
    CHECK(svdemo::HasExplicitPath("C:\\demos\\jc_sv1.sbd"), "path: windows path");
    CHECK(svdemo::HasExplicitPath("/tmp/jc_sv1.sbd"), "path: posix path");
    CHECK(svdemo::EndsWithSbd("x.sbd") && svdemo::EndsWithSbd("X.SBD"),
          "path: sbd extension case-insensitive");
    CHECK(!svdemo::EndsWithSbd("x.svd"), "path: svd is not sbd");
    CHECK(svdemo::DemoStem("C:\\demos\\jc_sv1.SBD") == "jc_sv1",
          "path: stem from windows path");
    CHECK(svdemo::DemoStem("/tmp/jc_sv1.sbd") == "jc_sv1",
          "path: stem from posix path");
    CHECK(svdemo::DemoStem("jc_sv1") == "jc_sv1", "path: stem bare");
    CHECK(svdemo::IsSafePlayingRef("C:\\demos\\jc_sv1.sbd"),
          "path: safe playing ref");
    CHECK(!svdemo::IsSafePlayingRef("dir/\"bad.sbd"), "path: quote rejected");
    CHECK(!svdemo::IsSafePlayingRef("dir/bad\n.sbd"), "path: newline rejected");
    CHECK(!svdemo::IsSafePlayingRef(""), "path: empty rejected");
}

static void test_demo_input_logic() {
    bool held = false;
    CHECK(!svdemo::UsePressed(0, &held) && !held, "input: idle");
    CHECK(svdemo::UsePressed(2, &held) && held, "input: use press edge");
    CHECK(!svdemo::UsePressed(2, &held) && held, "input: use hold no repeat");
    CHECK(!svdemo::UsePressed(0, &held) && !held, "input: use release");
    CHECK(svdemo::UsePressed(3, &held) && held, "input: use+attack edge");
    CHECK(!svdemo::UsePressed(2, nullptr), "input: null state");

    const std::vector<int> slots = {2, 5, 9};
    CHECK(svdemo::CycledSlot(slots, 2, 1) == 5, "cycle: next");
    CHECK(svdemo::CycledSlot(slots, 9, 1) == 2, "cycle: next wraps");
    CHECK(svdemo::CycledSlot(slots, 2, -1) == 9, "cycle: prev wraps");
    CHECK(svdemo::CycledSlot(slots, 5, -1) == 2, "cycle: prev");
    CHECK(svdemo::CycledSlot(slots, 7, 1) == 5, "cycle: absent next");
    CHECK(svdemo::CycledSlot(slots, 7, -1) == 9, "cycle: absent prev");
    CHECK(svdemo::CycledSlot({}, 1, 1) == 0, "cycle: empty");
}

static void test_structure_sizes() {
    CHECK(sizeof(svdemo::PmoveState) == 28, "pmove size");
    CHECK(sizeof(svdemo::PlayerState) == 200, "player state size");
    CHECK(offsetof(svdemo::PlayerState, viewangles) == 28, "viewangles offset");
    CHECK(offsetof(svdemo::PlayerState, blend) == 132, "blend offset");
    CHECK(offsetof(svdemo::PlayerState, fov) == 148, "fov offset");
    CHECK(offsetof(svdemo::PlayerState, stats) == 164, "stats offset");
    CHECK(offsetof(svdemo::PlayerState, cinematicfreeze) == 199, "cinematicfreeze offset");
    CHECK(sizeof(svdemo::EntityState) == 116, "entity state size");
    CHECK(offsetof(svdemo::EntityState, effectData) == 92, "effectData offset");
}

static void test_packet_frame_roundtrip() {
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    svdemo::PacketFrame in;
    in.frame = 900;
    in.time_ms = 90000;
    in.slot = 2;
    in.flags = svdemo::kPacketFlagHasReliable | svdemo::kPacketFlagReliableMore;
    in.rel = {1, 2, 3, 4, 5};
    in.unrel = {24, 9, 9, 9};
    svdemo::WritePacketFrame(file, in);

    svdemo::FileInfo info;
    std::vector<svdemo::OwnedChunk> chunks;
    CHECK(svdemo::ReadWholeFile(file, info, chunks), "packet: parses");
    svdemo::PacketFrame out;
    CHECK(chunks.size() == 1 && svdemo::ParsePacketFrame(chunks[0], out), "packet: parse");
    CHECK(out.frame == 900 && out.time_ms == 90000 && out.slot == 2, "packet: head fields");
    CHECK(out.flags == in.flags, "packet: flags");
    CHECK(out.rel == in.rel && out.unrel == in.unrel, "packet: payloads");
}

struct MemorySource : svdemo::ByteSource {
    const std::vector<std::uint8_t>* data = nullptr;
    std::uint64_t Size() const override { return data ? data->size() : 0; }
    bool Read(std::uint64_t off, void* dst, std::size_t n) override {
        if (!data || off + n > data->size())
            return false;
        std::memcpy(dst, data->data() + off, n);
        return true;
    }
};

static void test_demo_index() {
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    svdemo::ConfigString cs;
    cs.index = 35;
    cs.value = "models/p1.md3";
    svdemo::WriteConfigString(file, cs);

    auto frame = [](std::uint32_t fr, std::uint32_t tms, std::uint8_t slot) {
        svdemo::ClientFrame f;
        f.frame = fr;
        f.time_ms = tms;
        f.slot = slot;
        f.flags = svdemo::kClientFlagHasEntity;
        f.ps.pmove.origin[0] = static_cast<std::int16_t>(fr);
        return f;
    };
    svdemo::WriteClientFrame(file, frame(10, 1000, 1));
    svdemo::WriteClientFrame(file, frame(10, 1000, 2));
    svdemo::RosterEntry roster;
    roster.frame = 10;
    roster.time_ms = 1000;
    roster.slot = 2;
    roster.name = "bob";
    roster.userinfo = "\\name\\bob";
    svdemo::WriteRoster(file, roster);
    svdemo::WriteClientFrame(file, frame(11, 1100, 1));
    svdemo::WriteClientFrame(file, frame(11, 1100, 2));
    svdemo::PacketFrame pkt;
    pkt.frame = 11;
    pkt.time_ms = 1100;
    pkt.slot = 1;
    pkt.flags = svdemo::kPacketFlagHasReliable;
    pkt.rel = {14, 1};
    svdemo::WritePacketFrame(file, pkt);
    svdemo::EndInfo end;
    end.first_frame = 10;
    end.last_frame = 11;
    end.client_frames = 4;
    end.reason = svdemo::kEndStopped;
    svdemo::WriteEnd(file, end);

    MemorySource src;
    src.data = &file;
    svdemo::DemoIndex idx;
    std::string err;
    CHECK(svdemo::BuildIndex(src, idx, err), "index: builds");
    CHECK(idx.frames.size() == 2, "index: two frame entries");
    CHECK(idx.first_frame == 10 && idx.last_frame == 11, "index: frame range");
    CHECK(idx.first_time_ms == 1000 && idx.last_time_ms == 1100, "index: time range");
    CHECK(idx.client_frames == 4, "index: client frame count");
    CHECK(idx.has_end && idx.has_packets, "index: end + packets seen");
    CHECK(idx.configstrings.count(35) && idx.configstrings[35] == "models/p1.md3",
          "index: configstring captured");
    CHECK(idx.rosters.size() == 1 && idx.rosters[0].name == "bob", "index: roster");
    CHECK(svdemo::FrameIndexAtOrBefore(idx, 1050) == 0, "index: at-or-before mid");
    CHECK(svdemo::FrameIndexAtOrBefore(idx, 1100) == 1, "index: at-or-before exact");
    CHECK(svdemo::FrameIndexAtOrBefore(idx, 999) == -1, "index: before first");

    std::vector<svdemo::ClientFrame> group;
    CHECK(svdemo::ReadFrameGroup(src, idx, 1, group) && group.size() == 2,
          "index: frame group read (roster interleave tolerated)");
    CHECK(group[0].slot == 1 && group[1].slot == 2, "index: group slots");

    std::vector<svdemo::PacketFrame> pkts;
    CHECK(svdemo::ReadPackets(src, idx, 1, pkts, 1 << 20) && pkts.size() == 1,
          "index: packets filtered by slot");
    CHECK(!svdemo::ReadPackets(src, idx, 0, pkts, 1 << 20) || pkts.empty(),
          "index: other slot has none");
}

static void test_index_rejects_truncated() {
    std::vector<std::uint8_t> file;
    svdemo::WriteFileHeader(file, MakeInfo());
    svdemo::WriteClientFrame(file, MakeFrame());
    file.resize(file.size() - 5);
    MemorySource src;
    src.data = &file;
    svdemo::DemoIndex idx;
    std::string err;
    CHECK(!svdemo::BuildIndex(src, idx, err), "index: truncated rejected");
}

// ---- `.dm2` exporter -------------------------------------------------------

static void PutRawStr(std::vector<std::uint8_t>& out, const char* s) {
    while (*s)
        out.push_back(static_cast<std::uint8_t>(*s++));
    out.push_back(0);
}

static std::vector<std::uint8_t> MakeServerdata(std::uint8_t attract) {
    std::vector<std::uint8_t> out;
    svdemo::PutU8(out, svdemo::kSvcServerdata);
    svdemo::PutU32(out, 33);  // protocol
    svdemo::PutU32(out, 7);   // spawncount
    svdemo::PutU8(out, attract);
    svdemo::PutU8(out, 1);  // deathmatch
    PutRawStr(out, "base");
    svdemo::PutU16(out, 2);  // playernum
    PutRawStr(out, "dm/arena");
    return out;
}

static std::vector<std::uint8_t> MakeConfigstringMsg(std::uint16_t index,
                                                     const std::string& value) {
    std::vector<std::uint8_t> out;
    svdemo::PutU8(out, svdemo::kSvcConfigstring);
    svdemo::PutU16(out, index);
    svdemo::PutU16(out, static_cast<std::uint16_t>(-1));  // literal code
    PutRawStr(out, value.c_str());
    return out;
}

static std::vector<std::vector<std::uint8_t>> ParseDm2Blocks(
        const std::vector<std::uint8_t>& bytes, bool& terminated) {
    std::vector<std::vector<std::uint8_t>> blocks;
    terminated = false;
    std::size_t p = 0;
    while (p + 4 <= bytes.size()) {
        const std::uint32_t u = static_cast<std::uint32_t>(bytes[p]) |
            (static_cast<std::uint32_t>(bytes[p + 1]) << 8) |
            (static_cast<std::uint32_t>(bytes[p + 2]) << 16) |
            (static_cast<std::uint32_t>(bytes[p + 3]) << 24);
        p += 4;
        if (static_cast<std::int32_t>(u) == -1) {
            terminated = (p == bytes.size());
            break;
        }
        if (p + u > bytes.size())
            break;
        blocks.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(p),
                            bytes.begin() + static_cast<std::ptrdiff_t>(p + u));
        p += u;
    }
    return blocks;
}

static void test_dm2_export() {
    // Happy path: serverdata + configstring in transmit 1 (with unrel),
    // reliable split across two chunks in transmit 2, print-only transmit 3.
    {
        std::vector<svdemo::PacketFrame> pkts;
        svdemo::PacketFrame p1;
        p1.frame = 1;
        p1.slot = 2;
        p1.flags = svdemo::kPacketFlagHasReliable;
        p1.rel = MakeServerdata(0);
        const auto cs = MakeConfigstringMsg(35, "models/p1.md3");
        p1.rel.insert(p1.rel.end(), cs.begin(), cs.end());
        p1.unrel = {24, 1, 2, 3};
        pkts.push_back(p1);

        svdemo::PacketFrame p2a;
        p2a.frame = 2;
        p2a.slot = 2;
        p2a.flags = svdemo::kPacketFlagHasReliable | svdemo::kPacketFlagReliableMore;
        p2a.rel = {13};
        PutRawStr(p2a.rel, "precache 7; reset_predn\n");
        p2a.rel.push_back(77);  // split marker byte carried by chunk 2 below
        svdemo::PacketFrame p2b;
        p2b.frame = 2;
        p2b.slot = 2;
        p2b.flags = svdemo::kPacketFlagHasReliable;
        p2b.rel = {88};
        p2b.unrel = {24, 4, 5};
        pkts.push_back(p2a);
        pkts.push_back(p2b);

        const svdemo::Dm2Result r = svdemo::ExportDm2(pkts);
        CHECK(r.ok, "dm2: happy path exports");
        bool terminated = false;
        const auto blocks = ParseDm2Blocks(r.bytes, terminated);
        CHECK(terminated, "dm2: -1 terminator at exact EOF");
        CHECK(blocks.size() == 2, "dm2: one block per transmit");
        if (blocks.size() == 2) {
            CHECK(blocks[0].size() >= 10 && blocks[0][0] == 14, "dm2: serverdata first");
            CHECK(blocks[0][9] == 1, "dm2: attractloop rewritten to demo flag");
            CHECK(blocks[0].back() == 3, "dm2: unrel tail after rel in block 1");
            CHECK(blocks[1].size() > 2 && blocks[1][0] == 13, "dm2: split rel reassembled");
            CHECK(blocks[1][blocks[1].size() - 3] == 88 ||
                  blocks[1][blocks[1].size() - 4] == 88,
                  "dm2: second rel chunk byte present before unrel");
        }
    }
    // Retail signon prefix: complete configstring/stufftext messages queued
    // before serverdata in the first reliable increment are discarded.
    {
        std::vector<svdemo::PacketFrame> pkts;
        svdemo::PacketFrame p1;
        p1.frame = 1;
        p1.slot = 2;
        p1.flags = svdemo::kPacketFlagHasReliable;
        p1.rel = MakeConfigstringMsg(1415, "prefix-only-skin");
        p1.rel.push_back(13);
        PutRawStr(p1.rel, "allow_download 1\n");
        const auto sd = MakeServerdata(0);
        p1.rel.insert(p1.rel.end(), sd.begin(), sd.end());
        p1.unrel = {24, 8, 8};
        pkts.push_back(p1);

        const svdemo::Dm2Result r = svdemo::ExportDm2(pkts);
        CHECK(r.ok, "dm2: retail pre-serverdata prefix exports");
        bool terminated = false;
        const auto blocks = ParseDm2Blocks(r.bytes, terminated);
        CHECK(terminated && blocks.size() == 1, "dm2: prefix case has one block");
        if (!blocks.empty()) {
            CHECK(blocks[0][0] == 14 && blocks[0][9] == 1,
                  "dm2: demo starts at serverdata with attractloop set");
            const std::string joined(blocks[0].begin(), blocks[0].end());
            CHECK(joined.find("prefix-only-skin") == std::string::npos,
                  "dm2: pre-serverdata configstring discarded");
            CHECK(joined.find("allow_download") == std::string::npos,
                  "dm2: pre-serverdata stufftext discarded");
        }

        // An opaque message before serverdata cannot be skipped safely.
        std::vector<svdemo::PacketFrame> opaque;
        svdemo::PacketFrame p;
        p.slot = 2;
        p.flags = svdemo::kPacketFlagHasReliable;
        p.rel = {16, 1, 2, 3};
        p.rel.insert(p.rel.end(), sd.begin(), sd.end());
        opaque.push_back(p);
        const svdemo::Dm2Result bad = svdemo::ExportDm2(opaque);
        CHECK(!bad.ok && bad.bytes.empty(), "dm2: opaque pre-serverdata prefix refused");
    }
    // Header de-interactivation: live chunk-request stufftexts are dropped
    // and "cmd begin" becomes the stock precache terminator.
    {
        std::vector<svdemo::PacketFrame> pkts;
        svdemo::PacketFrame p1;
        p1.frame = 1;
        p1.slot = 2;
        p1.flags = svdemo::kPacketFlagHasReliable;
        p1.rel = MakeServerdata(0);  // spawncount 7 in the fixture builder
        p1.rel.push_back(13);
        PutRawStr(p1.rel, "cmd configstrings 7 0\n");
        p1.rel.push_back(13);
        PutRawStr(p1.rel, "cmd ghoulstrings 7 0\n");
        p1.rel.push_back(13);
        PutRawStr(p1.rel, "cmd begin 7\n");
        pkts.push_back(p1);
        svdemo::PacketFrame p2;
        p2.frame = 2;
        p2.slot = 2;
        p2.unrel = {23, 1, 2, 3};  // svc_frame: header phase ends here
        pkts.push_back(p2);

        const svdemo::Dm2Result r = svdemo::ExportDm2(pkts);
        CHECK(r.ok, "dm2: header transform exports");
        bool terminated = false;
        const auto blocks = ParseDm2Blocks(r.bytes, terminated);
        CHECK(terminated && blocks.size() == 2, "dm2: transform keeps block count");
        std::string joined;
        for (const auto& b : blocks)
            joined.append(b.begin(), b.end());
        CHECK(joined.find("precache 7; reset_predn") != std::string::npos,
              "dm2: cmd begin replaced with precache terminator");
        CHECK(joined.find("cmd configstrings") == std::string::npos,
              "dm2: chunk-request stufftext dropped");
        CHECK(joined.find("cmd ghoulstrings") == std::string::npos,
              "dm2: ghoulstrings request dropped");
        CHECK(joined.find("cmd begin") == std::string::npos,
              "dm2: interactive begin dropped");
    }
    // Refusals: empty, and no serverdata (capture began after signon).
    {
        const svdemo::Dm2Result empty = svdemo::ExportDm2({});
        CHECK(!empty.ok && empty.bytes.empty(), "dm2: empty packet list refused");
        std::vector<svdemo::PacketFrame> pkts;
        svdemo::PacketFrame p;
        p.slot = 0;
        p.unrel = {24};
        pkts.push_back(p);
        const svdemo::Dm2Result r = svdemo::ExportDm2(pkts);
        CHECK(!r.ok && r.bytes.empty(), "dm2: unrel-only stream refused");
    }
    // Oversized reliable burst splits at message boundaries, blocks <= cap.
    {
        std::vector<std::uint8_t> rel = MakeServerdata(0);
        for (int i = 0; i < 120; ++i) {
            const auto cs = MakeConfigstringMsg(
                static_cast<std::uint16_t>(100 + i),
                std::string(180, 'x'));
            rel.insert(rel.end(), cs.begin(), cs.end());
        }
        std::vector<svdemo::PacketFrame> pkts;
        svdemo::PacketFrame p;
        p.slot = 0;
        p.flags = svdemo::kPacketFlagHasReliable;
        p.rel = rel;
        p.unrel = {24};
        pkts.push_back(p);
        const svdemo::Dm2Result r = svdemo::ExportDm2(pkts);
        CHECK(r.ok, "dm2: oversized burst exports via boundary splits");
        CHECK(r.splits >= 1, "dm2: splits counted");
        bool terminated = false;
        const auto blocks = ParseDm2Blocks(r.bytes, terminated);
        CHECK(terminated, "dm2: burst terminated");
        bool capped = true;
        std::vector<std::uint8_t> joined;
        for (const auto& b : blocks) {
            if (b.size() > svdemo::kDm2BlockMax)
                capped = false;
            joined.insert(joined.end(), b.begin(), b.end());
        }
        CHECK(capped, "dm2: every block within cap");
        CHECK(joined.size() == rel.size() + 1, "dm2: no bytes lost/duplicated in splits");
        CHECK(joined[9] == 1, "dm2: attractloop set in burst");
    }
    // One message larger than the cap: refuse, never emit partial output.
    {
        std::vector<std::uint8_t> rel = MakeServerdata(0);
        const auto cs = MakeConfigstringMsg(35, std::string(17000, 'y'));
        rel.insert(rel.end(), cs.begin(), cs.end());
        std::vector<svdemo::PacketFrame> pkts;
        svdemo::PacketFrame p;
        p.slot = 0;
        p.flags = svdemo::kPacketFlagHasReliable;
        p.rel = rel;
        pkts.push_back(p);
        const svdemo::Dm2Result r = svdemo::ExportDm2(pkts);
        CHECK(!r.ok && r.bytes.empty(), "dm2: oversized single message refused");
    }
}

int main() {
    test_demo_path_logic();
    test_demo_input_logic();
    test_structure_sizes();
    test_header_roundtrip();
    test_client_frame_roundtrip();
    test_client_frame_without_entity();
    test_roster_roundtrip();
    test_userinfo_redaction();
    test_configstring_roundtrip();
    test_event_roundtrip();
    test_end_roundtrip();
    test_rejects_bad_magic_and_truncation();
    test_packet_frame_roundtrip();
    test_demo_index();
    test_index_rejects_truncated();
    test_dm2_export();
    if (fails == 0)
        std::printf("server_demo: all tests passed\n");
    return fails == 0 ? 0 : 1;
}
