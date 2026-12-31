// Park every cmd_text insert that arrives within reserve_ms of the next tick
// (console, .COMMAND, clc_stringcmd, timers, Cbuf_ExecuteText insert/append).
// Drip one fitting chunk per later sub-tick. Hold Cbuf_Execute while the tick
// is close. tick_pacing keeps boundary skip + spin only.

#include "cvar.h"
#include "cmdpark.h"
#ifdef SOF_FEATURE_MINIGAMES
#include "../../minigames/lagometer/lagometer.h"
#endif
#include "engine.h"
#include "../cpuopt.h"

#ifdef SOF_FEATURE_PRINT_GUARD
#include "../../print_guard/cbuf_guard.h"
#endif

#include "buddy_import.h"
#include "generated_detours.h"
#include "log.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <windows.h>

namespace cmdpark {
namespace {

constexpr int kParkMax = 0x20000;

struct Clock {
    LARGE_INTEGER freq = {};
    LARGE_INTEGER qpcStart = {};
    double        scale = 0.0;
    bool          ready = false;
    void Init() {
        if (ready)
            return;
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0 &&
            QueryPerformanceCounter(&qpcStart)) {
            scale = 1000.0 / static_cast<double>(freq.QuadPart);
            ready = true;
        }
    }
    bool Ready() const { return ready; }
    double NowMs() const {
        LARGE_INTEGER c;
        if (!QueryPerformanceCounter(&c))
            return 0.0;
        return static_cast<double>(c.QuadPart) * scale;
    }
};

struct State {
    Clock clock;
    bool  ready = false;
    bool  checked = false;
    Config cfg;
    double frameEntryMs = 0.0;
    int    qcfMsec = 0;
    bool   inFrame = false;
    bool   inCbuf = false;
    int    nestedCbuf = 0;
    bool   inReadPackets = false;
    bool   inExecNow = false;        // Cbuf_ExecuteText(EXEC_NOW) is on the stack
    bool   passLevelChange = false;  // rest of this ReadPackets stays in cmd_text
    bool   inSvFrame = false;
    bool   dripping = false;
    int    fillMax = 0;
    double cbufMaxMs = 0.0;
    double cbufLastMs = 0.0;
    long long defers = 0;
    char* park = nullptr;
    int   parkLen = 0;
    int   parkCap = 0;
    std::uint32_t svTimeAtPre = 0;
    bool          measuring = false;
    float         pingCreditMs = 0.0f;
    MapRestartProbe mapRestartProbe = nullptr;
};

State g;

constexpr unsigned kRvaSvsClients = 0x396EEC;
constexpr unsigned kClientStride = 0xD2AC;
constexpr unsigned kClientPingOfs = 0x264;
constexpr unsigned kClientEntOfs = 0x298;
// SV_CalcPings @0x2005F0C4: cl->ping = ...; edict = cl->edict (cl+0x298);
// game_client = *(edict+0x74); game_client->ping is at +0xC8. Do not write
// edict+0xC8 itself: that is an unrelated edict field.
constexpr unsigned kEdictClientOfs = 0x74;
constexpr unsigned kGameClientPingOfs = 0xC8;
constexpr int kClientConnected = 3;

HMODULE CmdparkExeMod() {
    if (HMODULE h = GetModuleHandleA("SoF.exe"))
        return h;
    if (HMODULE h = GetModuleHandleA("SoF-spsv.exe"))
        return h;
    return GetModuleHandleA(nullptr);
}

void EnsureReady() {
    if (g.ready || g.checked)
        return;
    g.checked = true;
    InitCvars();
    g.clock.Init();
    g.ready = g.clock.Ready() && EngineReady();
    if (!g.ready)
        PrintOut(PRINT_BAD, "[cmdpark] disabled: no usable clock or engine globals\n");
}

double ElapsedMs() { return g.clock.NowMs() - g.frameEntryMs; }

double MsUntilTickDue(int msec) {
    const std::uint32_t due = *Engine().svTime;
    const auto owed =
        static_cast<std::int32_t>(due - *Engine().svsRealtime - static_cast<std::uint32_t>(msec));
    return static_cast<double>(owed) - (g.inFrame ? ElapsedMs() : 0.0);
}

// True once the tick is within reserve_ms: the same strict-style protection
// (park arrivals, hold the queued drain), time-gated instead of unconditional.
// Pure X — no worst-drain adaptive term, so the cvar means what it says.
bool InWindow() {
    if (!(g.cfg.reserveMs > 0.0f))
        return false;
    const int msec = g.inFrame ? g.qcfMsec : 0;
    return MsUntilTickDue(msec) <= static_cast<double>(g.cfg.reserveMs);
}

// `map` / `gamemap` at a command boundary. SoFPlus queues
// `;map @real@ #_sp_sv_info_map_next;` from inside SV_ReadPackets; parking
// that appends it behind the drip backlog (one newline chunk per tick).
bool IsMapToken(const char* s, int n) {
    int i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r'))
        ++i;
    if (i < n && s[i] == '"')
        ++i;  // the engine's tokenizer treats a leading quote as syntax
    auto lower = [](char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    auto word = [&](const char* w, int wn) {
        if (i + wn > n)
            return false;
        for (int j = 0; j < wn; ++j)
            if (lower(s[i + j]) != w[j])
                return false;
        const int e = i + wn;
        return e == n || s[e] == ' ' || s[e] == '\t' || s[e] == ';' ||
               s[e] == '\n' || s[e] == '\r' || s[e] == '\0';
    };
    return word("gamemap", 7) || word("map", 3);
}

bool TextHasLevelChange(const char* s, int n) {
    if (!s || n <= 0)
        return false;
    // Match Cbuf_Execute's line split: semicolons inside double quotes do not
    // end a command. Without this, `say ";map x"` would look like a level
    // change and could disable the Cmd_ExecuteString carrier on a restart.
    int start = 0;
    bool quoted = false;
    for (int i = 0; i <= n; ++i) {
        const char c = (i < n) ? s[i] : '\n';
        if (i == n || c == '\n' || (c == ';' && !quoted)) {
            if (IsMapToken(s + start, i - start))
                return true;
            start = i + 1;
            quoted = false;
            continue;
        }
        if (c == '"')
            quoted = !quoted;
    }
    return false;
}

bool QueueHasLevelChange() {
    const int n = CmdTextBytes();
    unsigned char* data = CmdTextData();
    return n > 0 && data && TextHasLevelChange(reinterpret_cast<const char*>(data), n);
}

bool SpanLowerEq(const char* s, int n, const char* word) {
    int wl = 0;
    while (word[wl])
        ++wl;
    if (n != wl)
        return false;
    for (int i = 0; i < n; ++i) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        if (c != word[i])
            return false;
    }
    return true;
}

bool IsLatchCvarSpan(const char* s, int n) {
    return SpanLowerEq(s, n, "maxclients") || SpanLowerEq(s, n, "deathmatch") ||
           SpanLowerEq(s, n, "maxentities") || SpanLowerEq(s, n, "skill") ||
           SpanLowerEq(s, n, "cheats");
}

// Next console token inside one Cbuf command segment. Returns false at end.
// Double quotes group whitespace (the same syntax IsMapToken accepts).
bool NextCommandToken(const char* s, int n, int& pos, int& start, int& len) {
    while (pos < n && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r'))
        ++pos;
    if (pos >= n)
        return false;
    if (s[pos] == '"') {
        ++pos;
        start = pos;
        while (pos < n && s[pos] != '"' && s[pos] != '\n')
            ++pos;
        len = pos - start;
        if (pos < n && s[pos] == '"')
            ++pos;
        return true;
    }
    start = pos;
    while (pos < n && s[pos] != ' ' && s[pos] != '\t' && s[pos] != '\r' &&
           s[pos] != '\n')
        ++pos;
    len = pos - start;
    return true;
}

// Scan Cbuf commands in order, splitting on newline / unquoted ';' exactly
// like Cbuf_Execute. Marks `hazard` once a CVAR_LATCH assignment (direct
// `maxclients 16`, `set maxclients 16`, ...) is followed by map/gamemap.
struct LatchMapScan {
    bool sawLatch = false;
    bool hazard = false;

    void Command(const char* s, int n) {
        if (!s || n <= 0)
            return;
        int p = 0;
        int ts = 0, tl = 0;
        if (!NextCommandToken(s, n, p, ts, tl))
            return;
        // Console/cfg comments: not a command.
        if ((tl >= 2 && s[ts] == '/' && s[ts + 1] == '/') || (tl > 0 && s[ts] == '#'))
            return;
        const char* t1 = s + ts;
        if (SpanLowerEq(t1, tl, "map") || SpanLowerEq(t1, tl, "gamemap")) {
            if (sawLatch)
                hazard = true;
            return;
        }
        if (IsLatchCvarSpan(t1, tl)) {
            int s2 = 0, l2 = 0;
            if (NextCommandToken(s, n, p, s2, l2))
                sawLatch = true;  // a value token is present (not bare print)
            return;
        }
        if (SpanLowerEq(t1, tl, "set") || SpanLowerEq(t1, tl, "seta") ||
            SpanLowerEq(t1, tl, "setu")) {
            int s2 = 0, l2 = 0;
            if (!NextCommandToken(s, n, p, s2, l2))
                return;
            if (!IsLatchCvarSpan(s + s2, l2))
                return;
            int s3 = 0, l3 = 0;
            if (NextCommandToken(s, n, p, s3, l3))
                sawLatch = true;
        }
    }

    void Text(const char* s, int n) {
        if (!s || n <= 0)
            return;
        int start = 0;
        bool quoted = false;
        for (int i = 0; i <= n; ++i) {
            const char c = (i < n) ? s[i] : '\n';
            if (i == n || c == '\n' || (c == ';' && !quoted)) {
                Command(s + start, i - start);
                start = i + 1;
                quoted = false;
                continue;
            }
            if (c == '"')
                quoted = !quoted;
        }
    }
};

// True when queued text contains a CVAR_LATCH assignment before a later
// map/gamemap command. `set`/`seta`/`setu` and direct cvar writes are
// recognized; same-value assignments are treated conservatively as latches
// (a no-op map falls back to the normal path after the tail call).
bool TextLatchesBeforeMap(const char* s, int n) {
    LatchMapScan scan;
    scan.Text(s, n);
    return scan.hazard;
}

bool QueueLatchesBeforeMap() {
    LatchMapScan scan;
    if (g.park && g.parkLen > 0)
        scan.Text(g.park, g.parkLen);
    const int n = CmdTextBytes();
    unsigned char* data = CmdTextData();
    if (n > 0 && data)
        scan.Text(reinterpret_cast<const char*>(data), n);
    return scan.hazard;
}

bool MapRestartPending() {
    return g.mapRestartProbe && g.mapRestartProbe();
}

void DisableCmdExecuteHook() {
#ifdef SOF_FEATURE_CPU_OPTIMIZATIONS
    GetDetourSystem().RemoveDetourAtAddress(reinterpret_cast<void *>(0x200194F0u));
#endif
}

bool ShouldPark() {
    if (g.dripping || g.inCbuf || g.inExecNow)
        return false;
    if (!g.ready || !g.cfg.enabled || !g.cfg.dedicated || !ServerRunning())
        return false;
    if (g.inReadPackets)
        return true;
    if (InWindow())
        return true;
    // Strict parks every insert while the map runs, including the game's own
    // AddCommandString() calls inside SV_Frame. Excluding those split the
    // pending stream between this park and cmd_text, so a later post-tick
    // drip could run an older client command after a newer game command.
    if (g.cfg.strict)
        return true;
    return false;
}

bool GrowPark(int need) {
    if (g.parkLen + need < g.parkCap)
        return true;
    int cap = g.parkCap ? g.parkCap : 0x2000;
    while (cap <= g.parkLen + need && cap < kParkMax)
        cap *= 2;
    if (g.parkLen + need >= cap)
        return false;
    char* p = static_cast<char*>(std::realloc(g.park, static_cast<std::size_t>(cap)));
    if (!p)
        return false;
    g.park = p;
    g.parkCap = cap;
    return true;
}

/** Append (front=false) or prepend (front=true) text to the side store.
 *  Returns false when the park cannot grow - the caller must then let the
 *  engine handle the text instead of silently dropping it. */
bool Park(const char* text, bool front) {
    if (!text || !text[0])
        return true;
    const int n = static_cast<int>(std::strlen(text));
    if (n <= 0)
        return true;
    if (!GrowPark(n + 1))
        return false;
    if (front) {
        std::memmove(g.park + n, g.park, static_cast<std::size_t>(g.parkLen));
        std::memcpy(g.park, text, static_cast<std::size_t>(n));
    } else {
        std::memcpy(g.park + g.parkLen, text, static_cast<std::size_t>(n));
    }
    g.parkLen += n;
    g.park[g.parkLen] = '\0';
    return true;
}

void NoteFill() {
    const int n = CmdTextBytes();
    if (n > g.fillMax)
        g.fillMax = n;
}

#ifdef SOF_FEATURE_PRINT_GUARD
void DrainCbuf(detour_Cbuf_Execute::tCbuf_Execute original) {
    Pg_SafeCbufExecute(original);
}
#else
void DrainCbuf(detour_Cbuf_Execute::tCbuf_Execute original) {
    if (original)
        original();
}
#endif

void RunDrain(detour_Cbuf_Execute::tCbuf_Execute original) {
    if (!original)
        return;
    NoteFill();
    const double startMs = g.clock.NowMs();
    g.inCbuf = true;
    g.nestedCbuf = 0;
    DrainCbuf(original);
    g.inCbuf = false;
    const double tookMs = g.clock.NowMs() - startMs;
    g.cbufLastMs = tookMs;
    if (tookMs > g.cbufMaxMs)
        g.cbufMaxMs = tookMs;
    NoteFill();
}

// Move the whole queued buffer into the side store (appended after older
// parked bytes) instead of running it here. Appending keeps each store's
// internal order; the bytes rejoin through DripOne after the tick. Returns
// false — leaving the queue to drain as-is — when there is nothing queued,
// the buffer is unresolvable, or the park cannot grow: a full buffer must
// drain, tick or not.
bool MoveQueueToPark() {
    const int n = CmdTextBytes();
    if (n <= 0)
        return false;
    unsigned char* data = CmdTextData();
    if (!data)
        return false;
    if (!GrowPark(n + 1))
        return false;
    std::memcpy(g.park + g.parkLen, data, static_cast<std::size_t>(n));
    g.parkLen += n;
    g.park[g.parkLen] = '\0';
    ClearCmdText();
    ++g.defers;
    return true;
}

/** Move up to `maxMove` bytes from the front of the park into cmd_text.
 *  front=true inserts before what is already queued (normal drip/map case);
 *  front=false appends (text that the engine will defer across a map).
 *  Returns the number of bytes moved, or 0 when the buffer has no room. */
int MoveParkToCmdText(bool front, int maxMove) {
    if (g.parkLen <= 0 || maxMove <= 0)
        return 0;
    unsigned char* data = CmdTextData();
    if (!data || !Engine().cmdTextCursizeMut)
        return 0;
    const int cur = CmdTextBytes();
    const int max = CmdTextMax();
    if (cur < 0 || cur > max)
        return 0;
    int room = max - cur - 1;
    if (room <= 0)
        return 0;
    int n = g.parkLen < maxMove ? g.parkLen : maxMove;
    if (n > room)
        n = room;
    if (n <= 0)
        return 0;
    if (front) {
        std::memmove(data + n, data, static_cast<std::size_t>(cur));
        std::memcpy(data, g.park, static_cast<std::size_t>(n));
    } else {
        std::memcpy(data + cur, g.park, static_cast<std::size_t>(n));
    }
    *Engine().cmdTextCursizeMut = cur + n;
    std::memmove(g.park, g.park + n, static_cast<std::size_t>(g.parkLen - n));
    g.parkLen -= n;
    g.park[g.parkLen] = '\0';
    return n;
}

/** Move what fits of the park ahead of the queued map line. The park holds
 *  commands that arrived before the map, so they must run before it (and, for
 *  a game-DLL restart, must not be left in this DLL when it unloads). */
bool FlushParkBeforeCmdText() {
    if (g.parkLen <= 0)
        return true;
    MoveParkToCmdText(true, g.parkLen);
    return g.parkLen == 0;
}

/** Put the park in front of cmd_text. Used when a direct
 *  Cmd_ExecuteString(map) / Cbuf_ExecuteText(EXEC_NOW) will make the engine
 *  copy the queue into its own defer buffer: the park holds older commands,
 *  so it must stay ahead of the newer queued text after the restore. */
bool FlushParkAfterCmdText() {
    if (g.parkLen <= 0)
        return true;
    MoveParkToCmdText(true, g.parkLen);
    return g.parkLen == 0;
}

void DripOne() {
    if (g.parkLen <= 0)
        return;
    int cur = CmdTextBytes();
    int max = CmdTextMax();
    if (cur < 0 || cur > max)
        return;
    int room = max - cur - 1;
    if (room <= 0)
        return;
    int n = room < g.parkLen ? room : g.parkLen;
    if (n < g.parkLen) {
        // Prefer a whole line. If no complete line fits in the remaining
        // room, move the newer cmd_text tail into the park first (appending
        // it preserves order: park is older) and retry against an empty
        // buffer. Splitting is the last resort: it would execute half a
        // command line as its own command.
        int cut = n;
        while (cut > 0 && g.park[cut - 1] != '\n')
            --cut;
        if (cut > 0) {
            n = cut;
        } else if (CmdTextBytes() > 0 && MoveQueueToPark()) {
            cur = CmdTextBytes();
            max = CmdTextMax();
            room = max - cur - 1;
            if (room <= 0)
                return;
            n = room < g.parkLen ? room : g.parkLen;
            if (n < g.parkLen) {
                cut = n;
                while (cut > 0 && g.park[cut - 1] != '\n')
                    --cut;
                if (cut > 0)
                    n = cut;
            }
        }
    }
    MoveParkToCmdText(true, n);
}

}  // namespace

void SetMapRestartProbe(MapRestartProbe probe) {
    g.mapRestartProbe = probe;
}

static bool TakeText(char* text, bool insert) {
    EnsureReady();
    if (!g.inFrame)
        g.cfg = ReadConfig();
    if (!ShouldPark())
        return false;
    if (!text || !text[0])
        return true;
    // Level change stays in cmd_text so the next drain starts the map. Later
    // inserts in this ReadPackets stay too: SoFPlus InsertText's map_on_rotate
    // in front of `;map @real@ ...`, and parking only the script would reorder it.
    if (g.passLevelChange ||
        TextHasLevelChange(text, static_cast<int>(std::strlen(text))) ||
        QueueHasLevelChange()) {
        // A level change is now queued in cmd_text. All inserts from here
        // until that drain append to cmd_text as stock does, so commands
        // after the map are not parked and then accidentally flushed ahead
        // of it. The Qcommon-frame pre-hook clears this once the map is gone.
        g.passLevelChange = true;
        return false;
    }
    // The park and cmd_text are two segments of one FIFO. Parking a new line
    // while cmd_text still holds older lines must absorb those lines first,
    // otherwise the park would later be prepended ahead of text that arrived
    // before it. CmdTextBytes() is normally zero here; this closes the window
    // where the game/engine queued a line after the last drain.
    if (CmdTextBytes() > 0 && !MoveQueueToPark())
        return false;
    return Park(text, insert);
}

bool Take(char* text) { return TakeText(text, false); }
bool TakeInsert(char* text) { return TakeText(text, true); }

int ParkBytes() { return g.parkLen; }
bool HoldArmed() {
    // Client stringcmds are parked whenever the module is enabled, even with
    // strict and reserve at 0. The post-tick valve must therefore be armed
    // for the same condition; otherwise a permanently-late server can hold
    // those bytes forever (pre-frame dripping is skipped while a tick is due).
    return g.cfg.enabled && g.cfg.dedicated;
}
int ParkLines() {
    int n = 0;
    for (int i = 0; i < g.parkLen; ++i)
        if (g.park[i] == '\n')
            ++n;
    return n;
}
void ParkTimerText(const char* text) { Park(text, false); }
void DripTimers() { DripOne(); }
void FreePark() {
    std::free(g.park);
    g.park = nullptr;
    g.parkLen = 0;
    g.parkCap = 0;
}

void ApplyPingCredit() {
    if (g.pingCreditMs <= 0.0f || !g.ready || !g.cfg.enabled)
        return;
    HMODULE exe = CmdparkExeMod();
    if (!exe)
        return;
    auto* clientsPtr = reinterpret_cast<void**>(reinterpret_cast<char*>(exe) + kRvaSvsClients);
    char* clients = static_cast<char*>(*clientsPtr);
    if (!clients)
        return;
    static void* cvMax = nullptr;
    if (!cvMax)
        cvMax = Buddy_GetEngineCvar("maxclients", "8", 0, nullptr);
    int maxc = static_cast<int>(Buddy_ReadCvarValue(cvMax, 8.0f));
    if (maxc <= 0 || maxc > 32)
        return;
    const int credit = static_cast<int>(g.pingCreditMs);
    if (credit <= 0)
        return;
    for (int i = 0; i < maxc; ++i) {
        char* cl = clients + static_cast<std::size_t>(i) * kClientStride;
        if (*reinterpret_cast<int*>(cl) != kClientConnected)
            continue;
        int* ping = reinterpret_cast<int*>(cl + kClientPingOfs);
        *ping = (*ping > credit) ? *ping - credit : 0;
        void* edict = *reinterpret_cast<void**>(cl + kClientEntOfs);
        if (!edict)
            continue;
        void* game_client =
            *reinterpret_cast<void**>(static_cast<char*>(edict) + kEdictClientOfs);
        if (game_client)
            *reinterpret_cast<int*>(
                static_cast<char*>(game_client) + kGameClientPingOfs) = *ping;
    }
}

}  // namespace cmdpark

void cmdpark_CbufAddText(char* text, detour_Cbuf_AddText::tCbuf_AddText original) {
    if (cmdpark::Take(text))
        return;
    if (original)
        original(text);
}

extern "C" int cmdpark_CbufExecuteTextBody(
    int exec_when, char* text, detour_Cbuf_ExecuteText::tCbuf_ExecuteText original) {
    if (!original)
        return 0;
    if (exec_when == 0) {
        const bool levelChange = text &&
            cmdpark::TextHasLevelChange(text, static_cast<int>(std::strlen(text)));
        if (levelChange) {
            cmdpark::g.passLevelChange = true;
            // Stock EXEC_NOW saves cmd_text, executes the map, then restores
            // the queue. Move the older park into that saved queue first so
            // commands pending before a map are not left in this DLL when a
            // restart unloads it.
            if (!cmdpark::FlushParkAfterCmdText())
                PrintOut(PRINT_BAD, "[cmdpark] park did not fit before EXEC_NOW map\n");
            if (cmdpark::MapRestartPending()) {
                cmdpark::DisableCmdExecuteHook();
                return 1;
            }
        }
        // EXEC_NOW saves the current queue and executes immediately. Inserts
        // made by handlers during that call belong to the post-restore queue,
        // so parking them (and later prepending them) would reverse order.
        // Drop them into the engine's own queue for the duration instead.
        const bool savedExecNow = cmdpark::g.inExecNow;
        cmdpark::g.inExecNow = true;
#ifdef SOF_FEATURE_PRINT_GUARD
        Pg_SafeCbufExecuteText(text);
#else
        original(exec_when, text);
#endif
        cmdpark::g.inExecNow = savedExecNow;
        return 0;
    }
    // Only the engine's two documented insert modes are parked. Anything else
    // must reach the engine's own "bad exec_when" error unchanged.
    if (exec_when == 1) {
        if (cmdpark::TakeInsert(text))
            return 0;
    } else if (exec_when == 2) {
        if (cmdpark::Take(text))
            return 0;
    }
    if (original)
        original(exec_when, text);
    return 0;
}

void cmdpark_QcommonFrame(int& msec) {
    using namespace cmdpark;
    EnsureReady();
    if (!g.ready)
        return;
    g.cfg = ReadConfig();
    g.frameEntryMs = g.clock.NowMs();
    g.qcfMsec = FoldMsec(msec);
    g.inFrame = true;
    // The map that latched passLevelChange has been drained (or deferred by
    // the engine); the next inserts can park again.
    if (g.passLevelChange && !QueueHasLevelChange())
        g.passLevelChange = false;
}

extern "C" int cmdpark_CbufExecuteBody(detour_Cbuf_Execute::tCbuf_Execute original) {
    using namespace cmdpark;
    if (!original)
        return 0;
    const bool levelChange = QueueHasLevelChange();
    if (levelChange)
        g.passLevelChange = true;
    // A latched allocation/game cvar makes map invoke SV_InitGame, which
    // unloads this DLL synchronously. This must run even when parking itself
    // is off: the Cbuf_Execute override is the carrier for that detour, and
    // leaving a shim frame on the stack across the unload is the hazard.
    // Flush any older park first so it is not lost with this image.
    // The probe only sees an already-latched cvar. A queued command that sets
    // a CVAR_LATCH ahead of map/gamemap (e.g. two lines from a cfg/rcon batch)
    // has not run yet, so ask the queue scanner as well. Either way the
    // engine drain must be reached through the naked tail jump: SV_InitGame
    // unloads this DLL synchronously while the drain runs.
    if (!g.inCbuf && levelChange && (MapRestartPending() || QueueLatchesBeforeMap())) {
        if (g.ready && g.parkLen > 0 && !FlushParkBeforeCmdText())
            PrintOut(PRINT_BAD, "[cmdpark] park did not fit before restart map\n");
        if (MapRestartPending())
            DisableCmdExecuteHook();
        return 1;
    }
    if (!g.ready) {
        DrainCbuf(original);
        return 0;
    }
    if (!g.cfg.enabled) {
        // A live `_sofbuddy_cmdpark 0` must not strand bytes in the side
        // store. Put them back in the engine queue and let this drain run.
        if (g.parkLen > 0 && !FlushParkAfterCmdText())
            PrintOut(PRINT_BAD, "[cmdpark] disabled with %d parked bytes left\n", g.parkLen);
        DrainCbuf(original);
        return 0;
    }
    // A queued map/gamemap runs on this drain. Move the older park ahead of
    // it; otherwise pending commands would either run after the map or be
    // lost when a game-DLL restart unloads this module.
    if (levelChange && g.parkLen > 0 && !FlushParkBeforeCmdText())
        PrintOut(PRINT_BAD, "[cmdpark] park did not fit before map\n");
    if (g.inCbuf) {
        ++g.nestedCbuf;
        DrainCbuf(original);
        --g.nestedCbuf;
        return 0;
    }
    if (!g.inFrame) {
        DrainCbuf(original);
        return 0;
    }
    NoteFill();
    if (!ServerRunning()) {
        RunDrain(original);
        return 0;
    }
    // Single wall sample: MsUntilTickDue() reads ElapsedMs() internally, so
    // calling it and then InWindow() (which calls it again) can straddle an
    // integer boundary and disagree within one frame (park but drip, or move
    // but run). Derive both decisions from the same instant.
    const double until = MsUntilTickDue(g.qcfMsec);
    const bool tickNow = until <= 0.0;
    const bool inWindow = (g.cfg.reserveMs > 0.0f) &&
                          (until <= static_cast<double>(g.cfg.reserveMs));
    // Strict moves every pre-frame queue aside (no between-tick execution);
    // otherwise move only inside the window. Either way the bytes rejoin the
    // one park and come back through DripOne after the tick.
    // A queued map/gamemap runs on this drain. Moving it aside would put the
    // level change behind the one-chunk-per-tick drip.
    if (g.cfg.dedicated && (g.cfg.strict || inWindow) &&
        !levelChange && !g.passLevelChange)
        MoveQueueToPark();
    // Safe pre-frame drips are the non-strict path: strict runs its backlog
    // post-tick only (see SvFramePost), so dripping here would reintroduce
    // exactly the between-tick execution strict exists to stop.
    if (!g.cfg.strict && !tickNow && !inWindow)
        DripOne();
    RunDrain(original);
    return 0;
}

#if defined(_WIN32) || defined(__MINGW32__)
using CmdExecuteFn = void (__cdecl *)(char*);
#else
using CmdExecuteFn = void (*)(char*);
#endif

extern "C" int cmdpark_CmdExecuteStringBody(char* text, CmdExecuteFn original) {
    using namespace cmdpark;
    if (!original)
        return 0;
    if (text && TextHasLevelChange(text, static_cast<int>(std::strlen(text)))) {
        g.passLevelChange = true;
        // A direct console/rcon map does not pass through Cbuf_Execute. Stock
        // would defer any queued cmd_text across the load; move the park into
        // that queue so it survives the same way.
        if (g.parkLen > 0 && !FlushParkAfterCmdText())
            PrintOut(PRINT_BAD, "[cmdpark] park did not fit before direct map\n");
        // Return through the naked stub even inside a drain: the stub jumps
        // to the engine entry and discards this frame before map can unload us.
        if (MapRestartPending())
            return 1;
    }
#ifdef SOF_FEATURE_CPU_OPTIMIZATIONS
    auto& mgr = detour_Cmd_ExecuteString::GetManager();
    if (mgr.GetPreCallbackCount() > 0)
        mgr.DispatchPre(text);
    original(text);
    if (mgr.GetPostCallbackCount() > 0)
        mgr.DispatchPost(text);
#else
    original(text);
#endif
    return 0;
}

#if defined(__i386__) && !defined(SOF_CMDPARK_TEST)
void cmdpark_CbufExecute(detour_Cbuf_Execute::tCbuf_Execute original)
    __attribute__((naked, noinline));
void cmdpark_CbufExecute(detour_Cbuf_Execute::tCbuf_Execute) {
    __asm__(
        "pushl 4(%esp)\n"
        "call _cmdpark_CbufExecuteBody\n"
        "addl $4,%esp\n"
        "testl %eax,%eax\n"
        "jz 1f\n"
        "movl 4(%esp),%eax\n"
        "movl 0x20(%esp),%edx\n"
        "movl %edx,(%esp)\n"
        "addl $0x20,%esp\n"
        "jmp *%eax\n"
        "1: ret\n");
}

void cmdpark_CbufExecuteText(int exec_when, char* text,
                             detour_Cbuf_ExecuteText::tCbuf_ExecuteText original)
    __attribute__((naked, noinline));
void cmdpark_CbufExecuteText(int, char*, detour_Cbuf_ExecuteText::tCbuf_ExecuteText) {
    __asm__(
        "pushl 12(%esp)\n"
        "pushl 12(%esp)\n"
        "pushl 12(%esp)\n"
        "call _cmdpark_CbufExecuteTextBody\n"
        "addl $12,%esp\n"
        "testl %eax,%eax\n"
        "jz 1f\n"
        "movl 12(%esp),%eax\n"
        "movl 0x20(%esp),%edx\n"
        "movl %edx,(%esp)\n"
        "addl $0x20,%esp\n"
        "jmp *%eax\n"
        "1: ret\n");
}

void cmdpark_CmdExecuteString(char*, CmdExecuteFn)
    __attribute__((naked, noinline));
void cmdpark_CmdExecuteString(char*, CmdExecuteFn) {
    __asm__(
        "pushl 8(%esp)\n"
        "pushl 8(%esp)\n"
        "call _cmdpark_CmdExecuteStringBody\n"
        "addl $8,%esp\n"
        "testl %eax,%eax\n"
        "jz 1f\n"
        "movl 8(%esp),%eax\n"
        "movl 0x20(%esp),%edx\n"
        "movl %edx,(%esp)\n"
        "addl $0x20,%esp\n"
        "jmp *%eax\n"
        "1: ret\n");
}
#else
void cmdpark_CbufExecute(detour_Cbuf_Execute::tCbuf_Execute original) {
    if (cmdpark_CbufExecuteBody(original) && original)
        original();
}

void cmdpark_CbufExecuteText(int exec_when, char* text,
                             detour_Cbuf_ExecuteText::tCbuf_ExecuteText original) {
    if (cmdpark_CbufExecuteTextBody(exec_when, text, original) && original)
        original(exec_when, text);
}

void cmdpark_CmdExecuteString(char* text, CmdExecuteFn original) {
    if (cmdpark_CmdExecuteStringBody(text, original) && original)
        original(text);
}
#endif

void cmdpark_ReadPacketsPre() {
    cmdpark::g.inReadPackets = true;
}
void cmdpark_ReadPacketsPost() {
    cmdpark::g.inReadPackets = false;
    // g.passLevelChange stays latched until the next Qcommon-frame pre-hook:
    // the map may still be sitting in cmd_text, and later inserts in this
    // frame must append behind it, not enter the park.
}
void cmdpark_SvFramePre(int& msec) {
    using namespace cmdpark;
    (void)msec;
    g.inFrame = false;
    g.inSvFrame = true;
    g.measuring = g.ready && g.cfg.enabled && ServerRunning();
    if (g.measuring)
        g.svTimeAtPre = *Engine().svTime;
}
void cmdpark_SvFramePost(int msec) {
    using namespace cmdpark;
    (void)msec;
    g.inSvFrame = false;
    if (!g.ready)
        return;
    NoteFill();
    const bool ticked = g.measuring && *Engine().svTime != g.svTimeAtPre;
    float cmd_drain_ms = 0.0f;
    if (ticked && HoldArmed()) {
    // Post-tick processing slot: the boundary just passed, so this is the
    // max-headroom moment. Drip one parked chunk and run whatever is
    // staged. This is what keeps a permanently-behind server draining —
    // pre-frame work near the boundary is always moved aside, post-tick
    // always makes progress. Under strict it is the ONLY execution (no
    // between-tick runs at all). Gated on HoldArmed so everything-off stays
    // bit-identical stock.
        DripOne();
        if (CommandsQueued()) {
            // RunDrain is called directly here, outside the Cbuf override.
            // Leave a pending restart for the next hooked Cbuf entry so its
            // tail path can get the engine completely out of this DLL.
            if (!(QueueHasLevelChange() &&
                  (MapRestartPending() || QueueLatchesBeforeMap()))) {
                auto exec = detour_Cbuf_Execute::oCbuf_Execute;
                if (exec)
                    RunDrain(exec);
                cmd_drain_ms = static_cast<float>(g.cbufLastMs);
            }
        }
        g.pingCreditMs = cmd_drain_ms;
    } else if (ticked) {
        g.pingCreditMs = 0.0f;
    }
    if (ticked) {
#ifdef SOF_FEATURE_MINIGAMES
        lag_NoteTickCmdDrain(cmd_drain_ms);
#endif
        SetOutputs(static_cast<float>(g.cbufLastMs), static_cast<float>(g.cbufMaxMs),
                   g.defers, CmdTextBytes(), g.fillMax);
    }
    g.measuring = false;
}

void cmdpark_CalcPingsPost() {
    cmdpark::ApplyPingCredit();
}

void cmdpark_OnGameDllLoaded(void* game_export) {
    (void)game_export;
    cmdpark::InitCvars();
    cmdpark::EnsureReady();
}

extern "C" void CmdPark_Shutdown() {
    cmdpark::FreePark();
    cmdpark::RestoreOutputs();
}
