// server_demo: record each client's finished player_state_t every server tick.
//
// The capture point is ClientEndServerFrame Post: G_RunFrame has already run
// G_SetStats for the slot, so ps.stats, ps.pmove and the view fields are the
// values the client would have received this tick. The player edict's
// entity_state_t is captured beside it (origin/angles/model/frame/effects),
// which is what a renderer needs to draw the body and the camera separately.
//
// Files are written under <userdir>/<dir>/<name>.sbd. The container format is
// in server_demo_format.h; it is explicitly serialized and versioned, because
// the point is to read it later from a web renderer (and from a replay server)
// without needing SoF's network protocol.
//
// Offsets (verified against retail gamex86.dll and the SoF game source):
//   g_edicts .................... gamex86+0x15CCA0 (or ge->edicts)
//   edict stride ................ 0x464 (or ge->edict_size)
//   edict_t.client .............. ent+0x74
//   gclient_t.ps ................ client+0
//   player_state_t.stats ........ ps+164, short[16]
//   player_state_t size ......... 200
//   entity_state_t .............. ent+0, 116 bytes
//   gclient_t.pers.userinfo ..... client+0xCC (512)
//   gclient_t.pers.netname ...... client+0x2CC (16)
//   gclient_t.pers.spectator .... client+0x2DC (qboolean, userinfo request)
//   gclient_t.pers.connected .... client+0x2F8
//   gclient_t.pers.health ....... client+0x2FC
//   gclient_t.resp.spectator .... client+800 (qboolean, current state)
//   level.framenum .............. gamex86+0x15CCD8
//   level.time .................. gamex86+0x15CCDC
//   level.level_name ............ gamex86+0x15CCE0
//   level.mapname ............... gamex86+0x15CD20

#include "cvar.h"
#include "server_demo.h"
#include "server_demo_format.h"
#include "demo_index.h"
#include "demo_input_logic.h"
#include "demo_path_logic.h"
#include "dm2_export.h"
#ifdef SOF_FEATURE_MINIGAMES
#include "../minigames/minigames_api.h"
#endif

#include "buddy_import.h"
#include "buddy_module.h"
#include "generated_detours.h"
#include "generated_engine_pointers.h"
#include "log.h"
#ifdef SOF_FEATURE_RELIABLE_DEFER
#include "../reliable_defer/cvar.h"
#endif
#ifdef SOF_FEATURE_CLSV_PIPE
#include "../clsv_pipe/dl_unlock.h"
#endif

#include <cstdarg>
#include <cstddef>
#include <deque>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>
#include <windows.h>

extern "C" HMODULE Buddy_GetGameDllHandle(void);

namespace {

constexpr unsigned kRvaGEdicts = 0x15CCA0;
constexpr unsigned kRvaLevelFramenum = 0x15CCD8;
constexpr unsigned kRvaLevelTime = 0x15CCDC;
constexpr unsigned kRvaLevelName = 0x15CCE0;
constexpr unsigned kRvaLevelMapName = 0x15CD20;
constexpr unsigned kRvaCmdFunctions = 0x241840;
// SoF.exe server_t.configstrings: SV_FindIndex uses
// `offset unk_203A23B4 + index*64`; SoF.exe base 0x20000000.
constexpr unsigned kRvaConfigStrings = 0x3A23B4;
constexpr unsigned kConfigStringSize = 64;
constexpr int kConfigStringCount = 0xDE3;  // MAX_CONFIGSTRINGS

constexpr int kDefaultEdictStride = 0x464;
constexpr unsigned kEdictClientOfs = 0x74;
constexpr unsigned kClientUserinfoOfs = 0xCC;
constexpr unsigned kClientNetnameOfs = 0x2CC;
constexpr unsigned kClientPersSpectatorOfs = 0x2DC;
constexpr unsigned kClientPersConnectedOfs = 0x2F8;
constexpr unsigned kClientRespSpectatorOfs = 800;
constexpr unsigned kClientNeedBytes = 0x340;
constexpr unsigned kPsPmoveOriginOfs = 4;
constexpr unsigned kPsStatsOfs = 164;
constexpr int kStatHealth = 1;
constexpr int kStatFrags = 10;
constexpr int kActivityMotionFrames = 4;
constexpr int kActivityMotionDistance = 64;
constexpr int kActivityMaxStep = 256;
constexpr std::uint32_t kIdleStopMs = 15000;
constexpr std::uint32_t kIdleCheckMs = 1000;
constexpr int kMaxClients = 64;

// Engine server slot state (SoF.exe svs.clients). The game DLL can read the
// engine's view of the connection, which is more reliable than pm_type when
// deciding whether a slot is actually in the game or still in limbo.
constexpr unsigned kRvaSvsClients = 0x396EEC;
constexpr unsigned kEngineClientStride = 0xD2AC;
constexpr unsigned kEngineClientStateOfs = 0x00;
constexpr int kEngineClientStateSpawned = 3;
constexpr std::size_t kFlushThreshold = 64 * 1024;
constexpr std::size_t kCbufLineCap = 512;
constexpr int kCmdNameOfs = 0x04;
constexpr int kCmdFnOfs = 0x08;

// Packet capture (SPEC section 3.1): engine client_t layout shared with
// reliable_defer/engine.h (retail-verified there). Offsets are client_t
// based: netchan at +0x526C, its sizebuf (message) at +0x52B4.
constexpr unsigned kEngineClientNetchanOfs = 0x526C;
constexpr unsigned kEngineClientMessageOfs = 0x52B4;
constexpr unsigned kEngineClientReliableLenOfs = 0x92B8;
constexpr unsigned kUcmdButtonsOfs = 1;  // usercmd_t.buttons (q_shared.h)
constexpr unsigned char kMaxPendingPovSwitches = 8;
constexpr unsigned kSzDataOfs = 0x04;
constexpr unsigned kSzCursizeOfs = 0x0C;
constexpr int kCsConnected = 2;  // client_state_t >= cs_connected captures signon
constexpr std::size_t kPacketChunkMax = 65535;
constexpr std::size_t kExportReadCap = 256u * 1024u * 1024u;

// player_state_t pointer fields zeroed on disk; live values preserved when
// stamping recorded state back (playback must not null them).
constexpr unsigned kPsGunOfs = 108;
constexpr unsigned kPsBodOfs = 124;
constexpr unsigned long kExportExpiryMs = 15 * 60 * 1000;

void* g_gameExport = nullptr;
HMODULE g_gameModule = nullptr;
char* g_edicts = nullptr;
int g_edictStride = 0;
void* g_cvMaxClients = nullptr;
bool g_shuttingDown = false;
bool g_detachShutdown = false;
std::string g_userdir;
std::string g_gamedir;
std::string g_serverName;

uint32_t g_rosterHash[kMaxClients + 1] = {};
bool g_rosterValid[kMaxClients + 1] = {};

struct RecordingState {
    bool active = false;
    bool ioError = false;
    std::FILE* file = nullptr;
    std::vector<std::uint8_t> buffer;
    std::string path;
    std::string map;
    std::string levelName;
    std::uint32_t firstFrame = 0;
    std::uint32_t lastFrame = 0;
    std::uint64_t clientFrames = 0;
    std::uint32_t maxSlot = 0;
    std::uint64_t bytes = 0;
    unsigned long long maxBytes = 0;
    std::uint32_t startLevelMs = 0;
    std::uint32_t lastLevelMs = 0;
    int interval = 1;
    bool entities = true;
    bool automatic = false;
    bool combatSeen = false;
    std::uint32_t lastLiveMs = 0;
    std::uint32_t lastLiveCheckMs = 0;
};

RecordingState g_rec;

// Off-game-thread file writer. The game thread only appends to g_rec.buffer and
// hands full blocks to this queue; disk I/O (including the 64 KiB boundary
// writes and the final close) never runs in ClientEndServerFrame.
struct DemoWriterState {
    CRITICAL_SECTION lock = {};
    bool lockInit = false;
    HANDLE event = nullptr;
    HANDLE thread = nullptr;
    HANDLE finished = nullptr;  // signaled after final close, before thread exit
    std::deque<std::vector<std::uint8_t>> queue;
    bool stopping = false;
    bool busy = false;
    volatile LONG error = 0;
};

DemoWriterState g_writer;

DWORD WINAPI DemoWriterThreadProc(LPVOID) {
    for (;;) {
        std::vector<std::uint8_t> block;
        bool stopping = false;
        EnterCriticalSection(&g_writer.lock);
        if (!g_writer.queue.empty()) {
            block = std::move(g_writer.queue.front());
            g_writer.queue.pop_front();
            g_writer.busy = true;
        } else {
            stopping = g_writer.stopping;
        }
        LeaveCriticalSection(&g_writer.lock);

        if (block.empty()) {
            if (stopping)
                break;
            WaitForSingleObject(g_writer.event, 50);
            continue;
        }
        if (InterlockedCompareExchange(&g_writer.error, 0, 0) == 0) {
            if (!g_rec.file ||
                std::fwrite(block.data(), 1, block.size(), g_rec.file) != block.size()) {
                InterlockedExchange(&g_writer.error, 1);
            }
        }
        EnterCriticalSection(&g_writer.lock);
        g_writer.busy = false;
        LeaveCriticalSection(&g_writer.lock);
    }
    if (g_rec.file) {
        if (std::fflush(g_rec.file) != 0 ||
            std::fclose(g_rec.file) != 0) {
            InterlockedExchange(&g_writer.error, 1);
        }
        g_rec.file = nullptr;
    }
    // Signal completion before returning. On a DLL_PROCESS_DETACH path the
    // thread's exit notification needs the loader lock, which DllMain holds;
    // waiting on this event still completes because it is set here first.
    if (g_writer.finished)
        SetEvent(g_writer.finished);
    return 0;
}

bool WriterStart() {
    if (g_writer.thread)
        return true;
    InitializeCriticalSection(&g_writer.lock);
    g_writer.lockInit = true;
    g_writer.event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_writer.finished = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_writer.queue.clear();
    g_writer.stopping = false;
    g_writer.busy = false;
    InterlockedExchange(&g_writer.error, 0);
    if (!g_writer.event || !g_writer.finished) {
        if (g_writer.event) {
            CloseHandle(g_writer.event);
            g_writer.event = nullptr;
        }
        if (g_writer.finished) {
            CloseHandle(g_writer.finished);
            g_writer.finished = nullptr;
        }
        DeleteCriticalSection(&g_writer.lock);
        g_writer.lockInit = false;
        return false;
    }
    g_writer.thread = CreateThread(nullptr, 0, DemoWriterThreadProc, nullptr, 0, nullptr);
    if (!g_writer.thread) {
        CloseHandle(g_writer.event);
        g_writer.event = nullptr;
        CloseHandle(g_writer.finished);
        g_writer.finished = nullptr;
        DeleteCriticalSection(&g_writer.lock);
        g_writer.lockInit = false;
        return false;
    }
    return true;
}

bool WriterQueueBuffer() {
    if (!g_writer.thread)
        return false;
    if (InterlockedCompareExchange(&g_writer.error, 0, 0) != 0)
        return false;
    if (g_rec.buffer.empty())
        return true;
    EnterCriticalSection(&g_writer.lock);
    g_writer.queue.push_back(std::move(g_rec.buffer));
    g_rec.buffer.clear();
    LeaveCriticalSection(&g_writer.lock);
    SetEvent(g_writer.event);
    return true;
}

bool WriterWaitIdle() {
    if (!g_writer.thread)
        return false;
    for (;;) {
        EnterCriticalSection(&g_writer.lock);
        const bool idle = g_writer.queue.empty() && !g_writer.busy;
        LeaveCriticalSection(&g_writer.lock);
        if (idle)
            break;
        Sleep(1);
    }
    return InterlockedCompareExchange(&g_writer.error, 0, 0) == 0;
}

// Queue all pending bytes, wait for the worker to drain and close the file.
// Only runs at stop/map-change/shutdown, never on the per-tick capture path.
// `waitForExit=false` is the DllMain fallback: it waits for the worker's
// finished event (signaled before the thread exits and needs the loader
// lock) rather than the thread handle, avoiding a loader-lock deadlock.
bool WriterFinish(bool waitForExit = true) {
    if (!g_writer.thread) {
        if (g_rec.file) {
            std::fclose(g_rec.file);
            g_rec.file = nullptr;
        }
        return false;
    }
    EnterCriticalSection(&g_writer.lock);
    g_writer.stopping = true;
    LeaveCriticalSection(&g_writer.lock);
    SetEvent(g_writer.event);
    bool done = true;
    if (waitForExit) {
        WaitForSingleObject(g_writer.thread, INFINITE);
    } else {
        const DWORD wait = g_writer.finished
                               ? WaitForSingleObject(g_writer.finished, 5000)
                               : WAIT_FAILED;
        if (wait != WAIT_OBJECT_0) {
            InterlockedExchange(&g_writer.error, 1);
            done = false;
        }
    }
    const bool ok = InterlockedCompareExchange(&g_writer.error, 0, 0) == 0;
    if (done || waitForExit) {
        CloseHandle(g_writer.thread);
        g_writer.thread = nullptr;
        if (g_writer.event) {
            CloseHandle(g_writer.event);
            g_writer.event = nullptr;
        }
        if (g_writer.finished) {
            CloseHandle(g_writer.finished);
            g_writer.finished = nullptr;
        }
        if (g_writer.lockInit) {
            DeleteCriticalSection(&g_writer.lock);
            g_writer.lockInit = false;
        }
        g_writer.queue.clear();
        g_writer.stopping = false;
        g_writer.busy = false;
    }
    return ok;
}

// Per-slot play evidence for auto-start. A connected, spawned non-spectator
// client is not enough: idle test/limbo clients look like players to the game,
// but they never move or fight. Auto-recording waits for sustained horizontal
// movement, damage, or a frag before creating a file.
struct SlotActivity {
    bool initialized = false;
    std::int16_t origin[3] = {};
    int health = 0;
    int frags = 0;
    int motionFrames = 0;
    long long motionDistanceSq = 0;
    bool played = false;
};

SlotActivity g_activity[kMaxClients + 1];
std::string g_activityMap;

void StopRecording(std::uint8_t reason);

// ---------------------------------------------------------------------------
// Demomap playback state (SPEC section 5) and `.dm2` export capabilities
// (section 6.3). Playback stamps recorded state into live clients each tick
// from the ClientEndServerFrame Post hook — the same point the recorder
// captures from, so nothing else in the frame pipeline changes.
// ---------------------------------------------------------------------------
struct FileByteSource : svdemo::ByteSource {
    std::FILE* file = nullptr;
    std::uint64_t size = 0;

    std::uint64_t Size() const override { return size; }
    bool Read(std::uint64_t offset, void* dst, std::size_t n) override {
        if (!file || !dst || offset + n < offset || offset + n > size)
            return false;
        if (offset > 0x7fffffffULL)
            return false;  // fseek range guard; demos are capped far below this
        if (std::fseek(file, static_cast<long>(offset), SEEK_SET) != 0)
            return false;
        return n == 0 || std::fread(dst, 1, n, file) == n;
    }
    void Close() {
        if (file) {
            std::fclose(file);
            file = nullptr;
        }
        size = 0;
    }
};

bool OpenByteSource(FileByteSource& src, const std::string& path) {
    src.Close();
    src.file = std::fopen(path.c_str(), "rb");
    if (!src.file)
        return false;
    if (std::fseek(src.file, 0, SEEK_END) != 0) {
        src.Close();
        return false;
    }
    const long end = std::ftell(src.file);
    if (end < 0) {
        src.Close();
        return false;
    }
    src.size = static_cast<std::uint64_t>(end);
    return true;
}

struct PlaybackState {
    bool active = false;         // demo validated + loaded, map matches
    bool pending_resume = false; // _playing cvar set, waiting for its map
    bool playing = true;
    double speed = 1.0;
    double playhead_ms = 0.0;    // in demo time_ms space
    FileByteSource src;
    svdemo::DemoIndex idx;
    std::string name;            // sanitized base name (no extension)
    std::string path;            // disk path
    std::string pending_map;     // expected map while pending_resume
    std::string pending_from_map;  // map that asked for the switch
    bool pending_from_explicit = false;
    std::uint32_t last_tick_frame = 0;
    bool tick_init = false;
    int group_cache_idx = -1;
    std::vector<svdemo::ClientFrame> group_cache;
};

PlaybackState g_play;
int g_pov_slot1[kMaxClients + 1] = {};  // per-viewer POV (1-based slot, 0 = auto)
int g_director_slot1 = 0;               // live viewer controlling all cameras, 0 = off
bool g_useHeld[kMaxClients + 1] = {};
unsigned char g_povSwitchPending[kMaxClients + 1] = {};

void ClearPovInputState() {
    std::memset(g_useHeld, 0, sizeof(g_useHeld));
    std::memset(g_povSwitchPending, 0, sizeof(g_povSwitchPending));
}

struct ExportCapability {
    std::string serve_path;  // userdir-relative path the client downloads
    std::string disk_path;   // path for unlink
    int slot1 = 0;
    unsigned long expiry_tick = 0;
    bool consumed = false;
};

std::vector<ExportCapability> g_exports;
unsigned long g_packet_drops = 0;

// ---------------------------------------------------------------------------
// Memory / module validation (same helpers as the other server features).
// ---------------------------------------------------------------------------

HMODULE GameMod() {
    if (g_gameModule)
        return g_gameModule;
    HMODULE h = Buddy_GetGameDllHandle();
    if (!h)
        h = GetModuleHandleA("oldgamex86.dll");
    if (!h)
        h = GetModuleHandleA("OLDGAMEX86.DLL");
    g_gameModule = h;
    return h;
}

bool IsSafeMemoryBlock(const void* ptr, std::size_t size) {
    auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    if (!ptr || size == 0 || addr < 0x10000 || addr > 0x7FFFFFFF)
        return false;
    if (addr + size < addr)
        return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT)
        return false;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return false;
    const auto end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return addr + size <= end;
}

bool IsValidModuleRva(HMODULE h, unsigned rva, std::size_t size) {
    if (!h)
        return false;
    return IsSafeMemoryBlock(reinterpret_cast<char*>(h) + rva, size);
}

bool IsExecutableCodeAddress(const void* ptr) {
    if (!ptr)
        return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT)
        return false;
    const DWORD exec_mask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & exec_mask) != 0;
}

void* GameExportPointer(unsigned offset, std::size_t size) {
    if (!g_gameExport || !IsSafeMemoryBlock(static_cast<char*>(g_gameExport) + offset, size))
        return nullptr;
    return static_cast<char*>(g_gameExport) + offset;
}

// ---------------------------------------------------------------------------
// Game globals.
// ---------------------------------------------------------------------------
char* Edicts() {
    if (g_edicts)
        return g_edicts;
    if (void* p = GameExportPointer(0x60, sizeof(void*))) {
        char* edicts = *reinterpret_cast<char**>(p);
        if (IsSafeMemoryBlock(edicts, 1))
            g_edicts = edicts;
    }
    if (!g_edicts) {
        HMODULE h = GameMod();
        if (IsValidModuleRva(h, kRvaGEdicts, sizeof(void*))) {
            char* edicts = *reinterpret_cast<char**>(
                reinterpret_cast<char*>(h) + kRvaGEdicts);
            if (IsSafeMemoryBlock(edicts, 1))
                g_edicts = edicts;
        }
    }
    return g_edicts;
}

int EdictStride() {
    if (g_edictStride > 0)
        return g_edictStride;
    if (void* p = GameExportPointer(0x64, sizeof(int))) {
        const int stride = *reinterpret_cast<int*>(p);
        if (stride >= 0x100 && stride <= 0x1000)
            g_edictStride = stride;
    }
    if (g_edictStride <= 0)
        g_edictStride = kDefaultEdictStride;
    return g_edictStride;
}

int MaxClients() {
    int n = static_cast<int>(Buddy_ReadCvarValue(g_cvMaxClients, 8.0f));
    if (n < 1)
        n = 1;
    if (n > kMaxClients)
        n = kMaxClients;
    return n;
}

void* ClientForEnt(void* ent) {
    if (!ent || !IsSafeMemoryBlock(static_cast<char*>(ent) + kEdictClientOfs, sizeof(void*)))
        return nullptr;
    void* client = *reinterpret_cast<void**>(static_cast<char*>(ent) + kEdictClientOfs);
    if (!client || !IsSafeMemoryBlock(client, kClientNeedBytes))
        return nullptr;
    return client;
}

int SlotForEnt(void* ent) {
    char* edicts = Edicts();
    const int stride = EdictStride();
    if (!ent || !edicts || stride <= 0)
        return 0;
    const auto diff = static_cast<char*>(ent) - edicts;
    if (diff > 0 && diff % stride == 0) {
        const int slot = static_cast<int>(diff / stride);
        if (slot >= 1 && slot <= MaxClients())
            return slot;
    }
    const int n = MaxClients();
    for (int slot = 1; slot <= n; ++slot) {
        if (edicts + static_cast<unsigned>(slot) * static_cast<unsigned>(stride) == ent)
            return slot;
    }
    return 0;
}

std::uint32_t LevelFrame() {
    HMODULE h = GameMod();
    if (!IsValidModuleRva(h, kRvaLevelFramenum, sizeof(int)))
        return 0;
    return static_cast<std::uint32_t>(
        *reinterpret_cast<const int*>(reinterpret_cast<char*>(h) + kRvaLevelFramenum));
}

std::uint32_t LevelTimeMs() {
    HMODULE h = GameMod();
    if (!IsValidModuleRva(h, kRvaLevelTime, sizeof(float)))
        return 0;
    const float t = *reinterpret_cast<const float*>(reinterpret_cast<char*>(h) + kRvaLevelTime);
    if (!(t > 0.0f))
        return 0;
    const double ms = static_cast<double>(t) * 1000.0 + 0.5;
    if (ms > 0xffffffffu)
        return 0xffffffffu;
    return static_cast<std::uint32_t>(ms);
}

bool ReadShortAt(const void* base, unsigned offset, std::int16_t* out) {
    if (!base || !out)
        return false;
    const void* p = static_cast<const char*>(base) + offset;
    if (!IsSafeMemoryBlock(p, sizeof(*out)))
        return false;
    *out = *reinterpret_cast<const std::int16_t*>(p);
    return true;
}

bool ReadIntAt(const void* base, unsigned offset, std::int32_t* out) {
    if (!base || !out)
        return false;
    const void* p = static_cast<const char*>(base) + offset;
    if (!IsSafeMemoryBlock(p, sizeof(*out)))
        return false;
    *out = *reinterpret_cast<const std::int32_t*>(p);
    return true;
}

bool ClientIsSpectator(void* client) {
    // resp.spectator is the state set by PutClientInServer; pers.spectator is
    // the userinfo/request value. Treat either as spectator so a client that
    // requested spectator but has not respawned yet is not counted as playing.
    std::int32_t resp = 0;
    if (ReadIntAt(client, kClientRespSpectatorOfs, &resp) && resp != 0)
        return true;
    std::int32_t pers = 0;
    if (ReadIntAt(client, kClientPersSpectatorOfs, &pers) && pers != 0)
        return true;
    return false;
}

// Returns the engine's client-state check. `known` is false when the engine
// globals are unavailable, in which case the caller should fall back to the
// game-DLL fields instead of assuming the slot is not spawned.
bool EngineClientSpawned(int slot0, bool* known) {
    if (known)
        *known = false;
    if (slot0 < 0 || slot0 >= kMaxClients)
        return false;
    HMODULE h = Buddy_EngineModule();
    if (!IsValidModuleRva(h, kRvaSvsClients, sizeof(void*)))
        return false;
    char* clients = *reinterpret_cast<char**>(
        reinterpret_cast<char*>(h) + kRvaSvsClients);
    if (!IsSafeMemoryBlock(clients, 1))
        return false;
    char* client = clients + static_cast<unsigned>(slot0) * kEngineClientStride;
    if (!IsSafeMemoryBlock(client + kEngineClientStateOfs, sizeof(int)))
        return false;
    if (known)
        *known = true;
    return *reinterpret_cast<const int*>(client + kEngineClientStateOfs) ==
           kEngineClientStateSpawned;
}

int SlotFromEngineClient(void* client) {
    if (!client)
        return 0;
    HMODULE h = Buddy_EngineModule();
    if (!IsValidModuleRva(h, kRvaSvsClients, sizeof(void*)))
        return 0;
    char* clients = *reinterpret_cast<char**>(
        reinterpret_cast<char*>(h) + kRvaSvsClients);
    if (!IsSafeMemoryBlock(clients, 1))
        return 0;
    const auto base = reinterpret_cast<std::uintptr_t>(clients);
    const auto addr = reinterpret_cast<std::uintptr_t>(client);
    if (addr < base)
        return 0;
    const auto off = addr - base;
    if (off % kEngineClientStride != 0)
        return 0;
    const int slot = static_cast<int>(off / kEngineClientStride) + 1;
    return slot >= 1 && slot <= MaxClients() ? slot : 0;
}

bool IsLivePlayer(void* ent, void* client, int slot) {
    if (!ent || !client || slot < 1 || slot > kMaxClients)
        return false;
    bool engineKnown = false;
    const bool spawned = EngineClientSpawned(slot - 1, &engineKnown);
    if (engineKnown && !spawned)
        return false;
    if (ClientIsSpectator(client))
        return false;
    std::int32_t connected = 0;
    if (ReadIntAt(client, kClientPersConnectedOfs, &connected) && connected == 0)
        return false;
    return true;
}

void ClearActivity() {
    for (int slot = 0; slot <= kMaxClients; ++slot)
        g_activity[slot] = SlotActivity();
}

void ResetActivityForMap(const std::string& map) {
    if (map == g_activityMap)
        return;
    g_activityMap = map;
    ClearActivity();
}

// Returns true once this slot has shown enough evidence of actual play.
// One teleporting/intermission position change is deliberately not enough.
// `combat` reports a health change or frag gain seen on this tick.
bool UpdateActivity(void* client, int slot, bool* combat) {
    if (combat)
        *combat = false;
    if (!client || slot < 1 || slot > kMaxClients)
        return false;
    std::int16_t origin[3] = {};
    std::int16_t healthShort = 0;
    std::int16_t fragsShort = 0;
    for (int i = 0; i < 3; ++i) {
        if (!ReadShortAt(client, kPsPmoveOriginOfs + static_cast<unsigned>(i) * 2,
                         &origin[i]))
            return false;
    }
    if (!ReadShortAt(client, kPsStatsOfs + kStatHealth * 2, &healthShort) ||
        !ReadShortAt(client, kPsStatsOfs + kStatFrags * 2, &fragsShort))
        return false;

    SlotActivity& a = g_activity[slot];
    if (!a.initialized) {
        a.initialized = true;
        std::memcpy(a.origin, origin, sizeof(a.origin));
        a.health = healthShort;
        a.frags = fragsShort;
        return false;
    }

    const int dx = static_cast<int>(origin[0]) - static_cast<int>(a.origin[0]);
    const int dy = static_cast<int>(origin[1]) - static_cast<int>(a.origin[1]);
    const long long stepSq =
        static_cast<long long>(dx) * dx + static_cast<long long>(dy) * dy;
    // A single large horizontal jump is a teleport/spectator/intermission
    // move, not sustained walking. Ignore those steps for the activity score.
    if (stepSq <= static_cast<long long>(kActivityMaxStep) * kActivityMaxStep) {
        if (stepSq >= 4) {
            ++a.motionFrames;
            a.motionDistanceSq += stepSq;
        }
    }

    if (a.motionFrames >= kActivityMotionFrames &&
        a.motionDistanceSq >=
            static_cast<long long>(kActivityMotionDistance) * kActivityMotionDistance)
        a.played = true;
    if (healthShort != a.health) {
        a.played = true;
        if (combat)
            *combat = true;
    }
    if (fragsShort > a.frags) {
        a.played = true;
        if (combat)
            *combat = true;
    }

    std::memcpy(a.origin, origin, sizeof(a.origin));
    a.health = healthShort;
    a.frags = fragsShort;
    return a.played;
}

int CountLivePlayers() {
    char* edicts = Edicts();
    const int stride = EdictStride();
    if (!edicts || stride <= 0)
        return 0;
    int count = 0;
    const int maxClients = MaxClients();
    for (int slot = 1; slot <= maxClients; ++slot) {
        char* ent = edicts + static_cast<unsigned>(slot) * static_cast<unsigned>(stride);
        if (!IsSafeMemoryBlock(ent, kEdictClientOfs + sizeof(void*)))
            continue;
        void* client = ClientForEnt(ent);
        if (IsLivePlayer(ent, client, slot))
            ++count;
    }
    return count;
}

std::string ReadGameString(unsigned rva, std::size_t cap) {
    HMODULE h = GameMod();
    if (!IsValidModuleRva(h, rva, cap))
        return std::string();
    const char* p = reinterpret_cast<const char*>(h) + rva;
    std::size_t n = 0;
    while (n < cap && p[n])
        ++n;
    return std::string(p, n);
}

std::string LevelName() {
    return ReadGameString(kRvaLevelName, 64);
}

std::string LevelMapName() {
    return ReadGameString(kRvaLevelMapName, 64);
}

// ---------------------------------------------------------------------------
// Engine cvar strings / filenames.
// ---------------------------------------------------------------------------
std::string CvarStringByName(const char* name, const char* fallback) {
    void* cv = Buddy_GetEngineCvar(name, fallback, 0, nullptr);
    if (!cv || !IsSafeMemoryBlock(static_cast<char*>(cv) + 0x04, sizeof(char*)))
        return std::string(fallback ? fallback : "");
    const char* s = *reinterpret_cast<char**>(static_cast<char*>(cv) + 0x04);
    if (!s || !IsSafeMemoryBlock(s, 1))
        return std::string(fallback ? fallback : "");
    std::size_t n = 0;
    while (n < 512 && s[n])
        ++n;
    return std::string(s, n);
}

void SanitizeName(const char* in, char* out, std::size_t cap) {
    if (!out || cap == 0)
        return;
    std::size_t j = 0;
    if (in) {
        for (std::size_t i = 0; in[i] && j + 1 < cap; ++i) {
            const char c = in[i];
            const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            out[j++] = safe ? c : '_';
        }
    }
    out[j] = '\0';
    if (j == 0)
        std::snprintf(out, cap, "demo");
    if (out[0] == '.')
        out[0] = '_';
}

std::string MapBaseName() {
    std::string map = LevelMapName();
    const std::size_t slash = map.find_last_of("/\\");
    if (slash != std::string::npos)
        map = map.substr(slash + 1);
    const std::size_t dot = map.find_last_of('.');
    if (dot != std::string::npos && dot > 0)
        map = map.substr(0, dot);
    if (map.empty())
        map = "demo";
    return map;
}

void MakeAutoName(char* out, std::size_t cap) {
    char map[64];
    SanitizeName(MapBaseName().c_str(), map, sizeof(map));
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    std::snprintf(out, cap, "%s_%04u%02u%02u_%02u%02u%02u", map,
                  static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
                  static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
                  static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond));
}

void BuildRecordingPath(const char* requested, char* out, std::size_t cap) {
    if (!out || cap == 0)
        return;
    out[0] = '\0';
    char name[80];
    if (requested && requested[0])
        SanitizeName(requested, name, sizeof(name));
    else
        MakeAutoName(name, sizeof(name));

    const char* user = g_userdir.empty() ? "." : g_userdir.c_str();
    const char* dir = ServerDemo_Dir();
    char file_name[96];
    const std::size_t n = std::strlen(name);
    if (n > 4 && std::strcmp(name + n - 4, ".sbd") == 0)
        std::snprintf(file_name, sizeof(file_name), "%s", name);
    else
        std::snprintf(file_name, sizeof(file_name), "%s.sbd", name);
    // FS_CreatePath (gi slot 96) writes temporary NULs into its argument, so
    // this must be a mutable buffer, not std::string::c_str().
    std::snprintf(out, cap, "%s/%s/%s", user, dir, file_name);
}

// ---------------------------------------------------------------------------
// File writer.
// ---------------------------------------------------------------------------
bool FlushBuffer() {
    if (g_rec.buffer.empty())
        return true;
    if (!g_writer.thread)
        return false;
    return WriterQueueBuffer();
}

bool AppendChunk(const std::vector<std::uint8_t>& chunk) {
    if (!g_rec.active)
        return false;
    if (InterlockedCompareExchange(&g_writer.error, 0, 0) != 0) {
        g_rec.ioError = true;
        if (!g_shuttingDown)
            Buddy_DebugPrintf("[svdemo] write failed: %s\n", g_rec.path.c_str());
        StopRecording(svdemo::kEndError);
        return false;
    }
    // g_rec.bytes counts accepted bytes (buffer + queued + written), so the
    // size cap stays exact without querying the writer thread.
    if (g_rec.maxBytes && g_rec.bytes + chunk.size() > g_rec.maxBytes) {
        StopRecording(svdemo::kEndSizeCap);
        return false;
    }
    g_rec.bytes += chunk.size();
    g_rec.buffer.insert(g_rec.buffer.end(), chunk.begin(), chunk.end());
    if (g_rec.buffer.size() >= kFlushThreshold && !FlushBuffer()) {
        g_rec.ioError = true;
        if (!g_shuttingDown)
            Buddy_DebugPrintf("[svdemo] write failed: %s\n", g_rec.path.c_str());
        StopRecording(svdemo::kEndError);
        return false;
    }
    return true;
}

void WriteConfigStringsToRecording() {
    HMODULE exe = Buddy_EngineModule();
    if (!IsValidModuleRva(exe, kRvaConfigStrings, kConfigStringSize)) {
        Buddy_DebugPrintf("[svdemo] configstrings unavailable; map assets unresolved\n");
        return;
    }
    char* base = reinterpret_cast<char*>(exe) + kRvaConfigStrings;
    const bool wholeArray =
        IsSafeMemoryBlock(base, static_cast<std::size_t>(kConfigStringCount) * kConfigStringSize);
    int written = 0;
    for (int i = 0; i < kConfigStringCount; ++i) {
        char* s = base + static_cast<unsigned>(i) * kConfigStringSize;
        if (!wholeArray && !IsSafeMemoryBlock(s, kConfigStringSize))
            continue;
        std::size_t n = 0;
        while (n < kConfigStringSize && s[n])
            ++n;
        if (n == 0)
            continue;
        svdemo::ConfigString cs;
        cs.index = static_cast<std::uint16_t>(i);
        cs.value.assign(s, n);
        std::vector<std::uint8_t> chunk;
        chunk.reserve(6 + n);
        svdemo::WriteConfigString(chunk, cs);
        if (!AppendChunk(chunk))
            break;
        ++written;
    }
    Buddy_DebugPrintf("[svdemo] captured %d configstring(s)\n", written);
}

void ResetRecordingState() {
    g_rec.active = false;
    g_rec.ioError = false;
    g_rec.file = nullptr;
    g_rec.buffer.clear();
    g_rec.path.clear();
    g_rec.map.clear();
    g_rec.levelName.clear();
    g_rec.firstFrame = 0;
    g_rec.lastFrame = 0;
    g_rec.clientFrames = 0;
    g_rec.maxSlot = 0;
    g_rec.bytes = 0;
    g_rec.maxBytes = 0;
    g_rec.startLevelMs = 0;
    g_rec.lastLevelMs = 0;
    g_rec.interval = 1;
    g_rec.entities = true;
    g_rec.automatic = false;
    g_rec.combatSeen = false;
    g_rec.lastLiveMs = 0;
    g_rec.lastLiveCheckMs = 0;
}

const char* EndReasonName(std::uint8_t reason) {
    switch (reason) {
        case svdemo::kEndStopped:
            return "stopped";
        case svdemo::kEndMapChange:
            return "map change";
        case svdemo::kEndDisabled:
            return "disabled";
        case svdemo::kEndSizeCap:
            return "size cap";
        case svdemo::kEndShutdown:
            return "shutdown";
        case svdemo::kEndError:
            return "error";
        case svdemo::kEndIdle:
            return "idle";
        default:
            return "unknown";
    }
}

void StopRecording(std::uint8_t reason) {
    if (!g_rec.active && !g_rec.file)
        return;

    const bool wasActive = g_rec.active;
    const std::string path = g_rec.path;
    const std::uint64_t frames = g_rec.clientFrames;
    // Automatic files only exist for real play. Movement alone is not enough:
    // a test/limbo client can wander the map without ever fighting. If no
    // damage or frag occurred before the stop, discard the file so demosync
    // never publishes an empty replay.
    const bool discard = wasActive && g_rec.automatic &&
                         (!g_rec.combatSeen || frames == 0);

    if (InterlockedCompareExchange(&g_writer.error, 0, 0) != 0)
        g_rec.ioError = true;
    const std::uint64_t bytes = g_rec.bytes;
    g_rec.active = false;
    if (g_rec.file || g_writer.thread) {
        if (wasActive) {
            svdemo::EndInfo end;
            end.first_frame = g_rec.firstFrame;
            end.last_frame = g_rec.lastFrame;
            end.client_frames = static_cast<std::uint32_t>(g_rec.clientFrames);
            end.max_clients = g_rec.maxSlot;
            end.duration_ms = g_rec.lastLevelMs >= g_rec.startLevelMs
                                  ? g_rec.lastLevelMs - g_rec.startLevelMs
                                  : 0;
            end.reason = g_rec.ioError ? static_cast<std::uint8_t>(svdemo::kEndError)
                                       : reason;
            std::vector<std::uint8_t> tail;
            svdemo::WriteEnd(tail, end);
            g_rec.buffer.insert(g_rec.buffer.end(), tail.begin(), tail.end());
        }
        FlushBuffer();
        if (!WriterFinish(!g_detachShutdown))
            g_rec.ioError = true;
        g_rec.file = nullptr;
    }

    if (wasActive && !g_shuttingDown) {
        Buddy_DebugPrintf("[svdemo] stopped (%s): %s - %u client-frames, %u bytes\n",
                          EndReasonName(reason), path.c_str(),
                          static_cast<unsigned>(frames),
                          static_cast<unsigned>(bytes));
    }
    if (discard) {
        if (std::remove(path.c_str()) == 0) {
            if (!g_shuttingDown)
                Buddy_DebugPrintf("[svdemo] discarded no-combat recording: %s\n",
                                  path.c_str());
        } else if (!g_shuttingDown) {
            Buddy_DebugPrintf("[svdemo] could not discard %s\n", path.c_str());
        }
    }
    ResetRecordingState();
    ClearActivity();
}

bool StartRecording(const char* requested, bool automatic) {
    if (g_rec.active || g_rec.file)
        return false;
    if (g_play.active || g_play.pending_resume) {
        if (!g_shuttingDown)
            Buddy_DebugPrintf("[svdemo] demomap active; svdemo_demomap_stop it first\n");
        return false;
    }
    if (!ServerDemo_Enabled()) {
        Buddy_DebugPrintf("[svdemo] recorder is disabled (_sofbuddy_svdemo 0)\n");
        return false;
    }
    const std::string map = LevelMapName();
    if (map.empty()) {
        Buddy_DebugPrintf("[svdemo] no level loaded; cannot start\n");
        return false;
    }

    char path_buf[512];
    BuildRecordingPath(requested, path_buf, sizeof(path_buf));
    if (!path_buf[0]) {
        Buddy_DebugPrintf("[svdemo] could not build a recording path\n");
        return false;
    }
    Buddy_FS_CreatePath(path_buf);
    std::FILE* file = std::fopen(path_buf, "wb");
    if (!file) {
        Buddy_DebugPrintf("[svdemo] cannot open %s\n", path_buf);
        return false;
    }
    const std::string path(path_buf);

    ResetRecordingState();
    g_rec.file = file;
    if (!WriterStart()) {
        std::fclose(file);
        g_rec.file = nullptr;
        ResetRecordingState();
        return false;
    }
    g_rec.path = path;
    g_rec.map = map;
    g_rec.levelName = LevelName();
    g_rec.entities = ServerDemo_EntitiesEnabled();
    g_rec.interval = ServerDemo_Interval();
    g_rec.maxBytes = ServerDemo_MaxBytes();
    g_rec.firstFrame = LevelFrame();
    g_rec.lastFrame = g_rec.firstFrame;
    g_rec.startLevelMs = LevelTimeMs();
    g_rec.lastLevelMs = g_rec.startLevelMs;
    g_rec.maxSlot = 0;
    g_rec.automatic = automatic;
    g_rec.combatSeen = false;
    g_rec.lastLiveMs = g_rec.startLevelMs;
    g_rec.lastLiveCheckMs = g_rec.startLevelMs;

    svdemo::FileInfo info;
    info.flags = g_rec.entities ? svdemo::kChunkFlagHasEntity : svdemo::kChunkFlagNone;
    info.max_clients = static_cast<std::uint32_t>(MaxClients());
    info.tick_ms = 100;
    info.created_unix = static_cast<std::uint32_t>(std::time(nullptr));
    info.map_name = map;
    info.level_name = g_rec.levelName;
    info.gamedir = g_gamedir;
    info.server_name = g_serverName;
    std::vector<std::uint8_t> header;
    svdemo::WriteFileHeader(header, info);
    g_rec.bytes += header.size();
    g_rec.buffer.insert(g_rec.buffer.end(), header.begin(), header.end());

    if (!FlushBuffer()) {
        WriterFinish();
        g_rec.file = nullptr;
        ResetRecordingState();
        return false;
    }

    std::memset(g_rosterHash, 0, sizeof(g_rosterHash));
    std::memset(g_rosterValid, 0, sizeof(g_rosterValid));
    g_rec.active = true;
    WriteConfigStringsToRecording();
    if (!g_rec.active)
        return false;
    Buddy_DebugPrintf("[svdemo] recording%s: %s (map %s, every %d tick(s)%s)\n",
                      automatic ? " (auto)" : "", path.c_str(), map.c_str(),
                      g_rec.interval, g_rec.entities ? ", entity state" : "");
    return true;
}

// ---------------------------------------------------------------------------
// Roster.
// ---------------------------------------------------------------------------
std::string FixedString(const char* src, std::size_t cap) {
    if (!src)
        return std::string();
    std::size_t n = 0;
    while (n < cap && src[n])
        ++n;
    return std::string(src, n);
}

std::uint32_t HashRoster(const std::string& name, const std::string& userinfo,
                         std::uint8_t flags) {
    std::uint32_t h = 2166136261u;
    auto mix = [&h](const void* data, std::size_t n) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        for (std::size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 16777619u;
        }
    };
    mix(name.data(), name.size());
    mix(userinfo.data(), userinfo.size());
    mix(&flags, sizeof(flags));
    return h ? h : 1u;
}

void MaybeWriteRoster(void* client, int slot, std::uint32_t frame, std::uint32_t timeMs) {
    const std::string name = FixedString(static_cast<char*>(client) + kClientNetnameOfs, 16);
    const std::string rawUserinfo =
        FixedString(static_cast<char*>(client) + kClientUserinfoOfs, 512);
    // A .sbd is a publishable replay input: strip the profile carrier and
    // password-like keys before hashing/storing so credentials never land on
    // disk in a roster chunk. Hash the redacted form so later carrier changes
    // do not emit chunks carrying the secret.
    const std::string userinfo = svdemo::RedactUserinfo(rawUserinfo);
    const std::uint8_t spectator = ClientIsSpectator(client)
                                       ? svdemo::kClientFlagSpectator
                                       : svdemo::kClientFlagNone;
    const std::uint32_t hash = HashRoster(name, userinfo, spectator);
    if (g_rosterValid[slot] && g_rosterHash[slot] == hash)
        return;

    svdemo::RosterEntry entry;
    entry.frame = frame;
    entry.time_ms = timeMs;
    entry.slot = static_cast<std::uint8_t>(slot);
    entry.flags = spectator;
    entry.name = name;
    entry.userinfo = userinfo;
    std::vector<std::uint8_t> chunk;
    chunk.reserve(24 + name.size() + userinfo.size());
    svdemo::WriteRoster(chunk, entry);
    if (!AppendChunk(chunk))
        return;
    g_rosterHash[slot] = hash;
    g_rosterValid[slot] = true;
}

// ---------------------------------------------------------------------------
// Capture.
// ---------------------------------------------------------------------------
void CaptureClient(void* ent) {
    if (!g_rec.active || !ent)
        return;
    void* client = ClientForEnt(ent);
    if (!client)
        return;
    const int slot = SlotForEnt(ent);
    if (slot < 1 || slot > kMaxClients)
        return;

    const std::uint32_t frame = LevelFrame();
    const std::uint32_t timeMs = LevelTimeMs();
    if (timeMs != g_rec.lastLevelMs)
        g_rec.lastLevelMs = timeMs;

    // Roster changes are recorded even on skipped frames, so a name/model
    // change is never lost just because the interval did not align.
    MaybeWriteRoster(client, slot, frame, timeMs);

    if (g_rec.interval > 1 && (frame % static_cast<std::uint32_t>(g_rec.interval)) != 0)
        return;

    svdemo::ClientFrame cf;
    cf.frame = frame;
    cf.time_ms = timeMs;
    cf.slot = static_cast<std::uint8_t>(slot);
    cf.flags = svdemo::kClientFlagNone;
    std::memcpy(&cf.ps, static_cast<char*>(client), sizeof(cf.ps));
    // These are process-local pointers in the live game; never write them.
    cf.ps.gun = 0;
    cf.ps.bod = 0;
    if (ClientIsSpectator(client))
        cf.flags |= svdemo::kClientFlagSpectator;

    if (g_rec.entities) {
        if (IsSafeMemoryBlock(ent, sizeof(cf.es))) {
            std::memcpy(&cf.es, ent, sizeof(cf.es));
            cf.flags |= svdemo::kClientFlagHasEntity;
        }
    }

    std::vector<std::uint8_t> chunk;
    chunk.reserve(12 + sizeof(cf.ps) + (g_rec.entities ? sizeof(cf.es) : 0));
    svdemo::WriteClientFrame(chunk, cf);
    if (!AppendChunk(chunk))
        return;

    if (g_rec.clientFrames == 0)
        g_rec.firstFrame = frame;
    ++g_rec.clientFrames;
    g_rec.lastFrame = frame;
    if (static_cast<std::uint32_t>(slot) > g_rec.maxSlot)
        g_rec.maxSlot = static_cast<std::uint32_t>(slot);
}

// ---------------------------------------------------------------------------
// Demomap: load, stamp, controls state (SPEC section 5).
// ---------------------------------------------------------------------------
bool MapNameEquals(const std::string& a, const std::string& b) {
    return _stricmp(a.c_str(), b.c_str()) == 0;
}

bool QueueCbufLine(const std::string& line) {
    auto add = detour_Cbuf_AddText::oCbuf_AddText;
    if (!add || !IsExecutableCodeAddress(reinterpret_cast<const void*>(add)))
        return false;
    if (line.size() >= kCbufLineCap ||
        line.find('\0') != std::string::npos)
        return false;
    char buf[kCbufLineCap];
    std::memcpy(buf, line.data(), line.size());
    buf[line.size()] = '\0';
    add(buf);
    return true;
}

bool SetPlayingCvar(const char* playing_ref) {
    return QueueCbufLine(std::string("set _sofbuddy_svdemo_playing \"") +
                         (playing_ref ? playing_ref : "") + "\"\n");
}

void ClearPlayingCvar() {
    QueueCbufLine("set _sofbuddy_svdemo_playing \"\"\n");
}

// Resolves a user-supplied demo name (or, when `allow_explicit_path` is set,
// an explicit `.sbd` path) to a disk path plus the sanitized base name.
// Name mode is traversal-safe: SanitizeName maps '/' to '_'.
// `allow_explicit_path` is enabled only for the server-console command and
// boot-time resume; it lets an admin point svdemo_demomap at an existing
// `.sbd` anywhere on disk (e.g. a file copied in from another machine).
bool ResolveDemoPath(const char* requested, char* out_path, std::size_t cap,
                     char* out_base, std::size_t base_cap,
                     bool allow_explicit_path = false,
                     char* out_play_ref = nullptr, std::size_t play_ref_cap = 0) {
    if (!requested || !requested[0] || !out_path || cap == 0)
        return false;
    std::string req = requested;
    if (allow_explicit_path && svdemo::HasExplicitPath(req)) {
        if (!svdemo::IsSafePlayingRef(req))
            return false;
        std::string path = req;
        if (!svdemo::EndsWithSbd(path))
            path += ".sbd";
        if (!svdemo::IsSafePlayingRef(path))
            return false;
        const std::string stem = svdemo::DemoStem(path);
        char base[80];
        SanitizeName(stem.c_str(), base, sizeof(base));
        if (out_base && base_cap)
            std::snprintf(out_base, base_cap, "%s", base);
        if (out_play_ref && play_ref_cap &&
            std::snprintf(out_play_ref, play_ref_cap, "%s", path.c_str()) >=
                static_cast<int>(play_ref_cap))
            return false;
        if (std::snprintf(out_path, cap, "%s", path.c_str()) >=
            static_cast<int>(cap))
            return false;
        return true;
    }
    char base[80];
    SanitizeName(requested, base, sizeof(base));
    const std::size_t n = std::strlen(base);
    if (n > 4 && (base[n - 4] == '.') &&
        (base[n - 3] == 's' || base[n - 3] == 'S') &&
        (base[n - 2] == 'b' || base[n - 2] == 'B') &&
        (base[n - 1] == 'd' || base[n - 1] == 'D'))
        base[n - 4] = '\0';
    if (out_base && base_cap)
        std::snprintf(out_base, base_cap, "%s", base);
    if (out_play_ref && play_ref_cap)
        std::snprintf(out_play_ref, play_ref_cap, "%s", base);
    const char* user = g_userdir.empty() ? "." : g_userdir.c_str();
    if (std::snprintf(out_path, cap, "%s/%s/%s.sbd", user, ServerDemo_Dir(), base) >=
        static_cast<int>(cap))
        return false;
    return out_path[0] != '\0';
}

void UnloadDemo() {
    g_play.src.Close();
    g_play.active = false;
    g_play.idx = svdemo::DemoIndex();
    g_play.group_cache.clear();
    g_play.group_cache_idx = -1;
    g_play.tick_init = false;
    g_play.name.clear();
    g_play.path.clear();
    g_play.pending_resume = false;
    g_play.pending_map.clear();
    g_play.pending_from_map.clear();
    g_play.pending_from_explicit = false;
    g_director_slot1 = 0;
    ClearPovInputState();
}

void LogConfigstringCheck() {
    HMODULE exe = Buddy_EngineModule();
    if (!IsValidModuleRva(exe, kRvaConfigStrings, kConfigStringSize))
        return;
    char* base = reinterpret_cast<char*>(exe) + kRvaConfigStrings;
    const bool whole = IsSafeMemoryBlock(
        base, static_cast<std::size_t>(kConfigStringCount) * kConfigStringSize);
    int mismatch = 0, compared = 0;
    for (int i = 35; i <= 1415; ++i) {
        auto it = g_play.idx.configstrings.find(static_cast<std::uint16_t>(i));
        if (it == g_play.idx.configstrings.end() || it->second.empty())
            continue;
        char* s = base + static_cast<unsigned>(i) * kConfigStringSize;
        if (!whole && !IsSafeMemoryBlock(s, kConfigStringSize))
            continue;
        const std::string live = FixedString(s, kConfigStringSize);
        if (live.empty())
            continue;
        ++compared;
        if (live != it->second)
            ++mismatch;
    }
    if (mismatch > 0)
        Buddy_DebugPrintf("[svdemo] demomap: %d/%d model/skin configstrings differ "
                          "from recording (models may misresolve)\n",
                          mismatch, compared);
}

// Loads + validates a demo into g_play. Caller guarantees the map matches.
bool LoadDemoValidated(const char* path, const char* base, std::string& err) {
    UnloadDemo();
    if (!OpenByteSource(g_play.src, path)) {
        err = "cannot open file";
        return false;
    }
    if (!svdemo::BuildIndex(g_play.src, g_play.idx, err)) {
        g_play.src.Close();
        return false;
    }
    if (!g_play.idx.has_end) {
        err = "no END chunk (incomplete/truncated)";
        g_play.src.Close();
        return false;
    }
    if (g_play.idx.frames.empty() || g_play.idx.client_frames == 0) {
        err = "no recorded frames";
        g_play.src.Close();
        return false;
    }
    g_play.path = path;
    g_play.name = base;
    g_play.active = true;
    g_play.playing = true;
    g_play.speed = 1.0;
    g_play.playhead_ms = g_play.idx.first_time_ms;
    g_play.pending_resume = false;
    LogConfigstringCheck();
    return true;
}

int PlayheadEntryIndex() {
    if (g_play.idx.frames.empty())
        return -1;
    int i = svdemo::FrameIndexAtOrBefore(
        g_play.idx, static_cast<std::uint32_t>(g_play.playhead_ms));
    if (i < 0)
        i = 0;
    if (i >= static_cast<int>(g_play.idx.frames.size()))
        i = static_cast<int>(g_play.idx.frames.size()) - 1;
    return i;
}

const std::vector<svdemo::ClientFrame>* GroupAt(int entry_idx) {
    if (entry_idx < 0)
        return nullptr;
    if (g_play.group_cache_idx == entry_idx)
        return &g_play.group_cache;
    std::vector<svdemo::ClientFrame> fresh;
    if (!svdemo::ReadFrameGroup(g_play.src, g_play.idx,
                                static_cast<std::size_t>(entry_idx), fresh))
        return nullptr;
    g_play.group_cache = std::move(fresh);
    g_play.group_cache_idx = entry_idx;
    return &g_play.group_cache;
}

char* EdictForSlot(int slot1) {
    char* edicts = Edicts();
    if (!edicts || slot1 < 1)
        return nullptr;
    return edicts + static_cast<unsigned>(slot1) *
                        static_cast<unsigned>(EdictStride());
}

void ConsolePrintf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = '\0';
    SOF_EP_Com_Printf("%s", buf);
}

std::string LiveSlotName(int slot1) {
    void* client = ClientForEnt(EdictForSlot(slot1));
    if (!client)
        return std::string();
    return FixedString(static_cast<const char*>(client) + kClientNetnameOfs, 16);
}

bool SlotIsSpectator(int slot1) {
    if (slot1 < 1 || slot1 > MaxClients())
        return false;
    bool engineKnown = false;
    const bool spawned = EngineClientSpawned(slot1 - 1, &engineKnown);
    if (engineKnown && !spawned)
        return false;
    void* client = ClientForEnt(EdictForSlot(slot1));
    if (!client)
        return false;
    std::int32_t connected = 0;
    if (ReadIntAt(client, kClientPersConnectedOfs, &connected) && connected == 0)
        return false;
    return ClientIsSpectator(client);
}

bool EnsureDirectorAlive() {
    if (g_director_slot1 <= 0)
        return false;
    if (SlotIsSpectator(g_director_slot1))
        return true;
    const int player = g_director_slot1 - 1;
    g_director_slot1 = 0;
    ConsolePrintf("[svdemo] director (player %d) left; every viewer has their own camera again\n",
                   player);
    return false;
}

// Stamp every recorded slot's ghost body + player state at the playhead.
void StampGhosts() {
    const std::vector<svdemo::ClientFrame>* group = GroupAt(PlayheadEntryIndex());
    if (!group)
        return;
    for (const svdemo::ClientFrame& cf : *group) {
        char* ent = EdictForSlot(cf.slot);
        if (!ent || !IsSafeMemoryBlock(ent, sizeof(cf.es)))
            continue;
        if (cf.flags & svdemo::kClientFlagHasEntity)
            std::memcpy(ent, &cf.es, sizeof(cf.es));
        void* client = ClientForEnt(ent);
        if (!client || !IsSafeMemoryBlock(client, sizeof(cf.ps)))
            continue;
        const std::uint32_t gun =
            *reinterpret_cast<const std::uint32_t*>(
                static_cast<char*>(client) + kPsGunOfs);
        const std::uint32_t bod =
            *reinterpret_cast<const std::uint32_t*>(
                static_cast<char*>(client) + kPsBodOfs);
        std::memcpy(client, &cf.ps, sizeof(cf.ps));
        *reinterpret_cast<std::uint32_t*>(static_cast<char*>(client) + kPsGunOfs) = gun;
        *reinterpret_cast<std::uint32_t*>(static_cast<char*>(client) + kPsBodOfs) = bod;
    }
}

bool FindSlotInGroup(const std::vector<svdemo::ClientFrame>& group, int slot1,
                     svdemo::ClientFrame& out) {
    for (const svdemo::ClientFrame& cf : group) {
        if (cf.slot == slot1) {
            out = cf;
            return true;
        }
    }
    return false;
}

// POV frame for a viewer: current entry first, then backwards (bounded) so a
// slot that briefly has no recorded frame keeps its last camera.
bool FindPovFrame(int entry_idx, int pov_slot1, svdemo::ClientFrame& out) {
    if (const std::vector<svdemo::ClientFrame>* group = GroupAt(entry_idx)) {
        if (FindSlotInGroup(*group, pov_slot1, out))
            return true;
    }
    const int floor_idx = entry_idx - 100 < 0 ? 0 : entry_idx - 100;
    std::vector<svdemo::ClientFrame> group;
    for (int i = entry_idx - 1; i >= floor_idx; --i) {
        if (!svdemo::ReadFrameGroup(g_play.src, g_play.idx,
                                    static_cast<std::size_t>(i), group))
            return false;
        if (FindSlotInGroup(group, pov_slot1, out))
            return true;
    }
    return false;
}

int AutoPovSlot(int entry_idx) {
    if (const std::vector<svdemo::ClientFrame>* group = GroupAt(entry_idx)) {
        if (!group->empty())
            return (*group)[0].slot;
    }
    return 0;
}

int ViewerPovSlot(int viewer_slot1) {
    if (viewer_slot1 < 1 || viewer_slot1 > kMaxClients)
        return AutoPovSlot(PlayheadEntryIndex());
    const int pov = g_pov_slot1[viewer_slot1];
    return pov >= 1 ? pov : AutoPovSlot(PlayheadEntryIndex());
}

int CycleViewerPov(int viewer_slot, int step) {
    if (viewer_slot < 1 || viewer_slot > kMaxClients)
        return 0;
    const std::vector<svdemo::ClientFrame>* group = GroupAt(PlayheadEntryIndex());
    if (!group || group->empty())
        return 0;
    std::vector<int> slots;
    slots.reserve(group->size());
    for (const svdemo::ClientFrame& cf : *group)
        slots.push_back(cf.slot);
    const int next = svdemo::CycledSlot(slots, ViewerPovSlot(viewer_slot), step);
    if (next < 1)
        return 0;
    g_pov_slot1[viewer_slot] = next;
    return next;
}

// Stamp one viewer's camera from its POV slot's recorded frame. Weapon/Gun
// pointer fields stay live; only view-relevant fields are copied.
void StampCamera(void* ent) {
    void* client = ClientForEnt(ent);
    const int viewer_slot = SlotForEnt(ent);
    if (!client || viewer_slot < 1 || viewer_slot > kMaxClients)
        return;
    const int entry_idx = PlayheadEntryIndex();
    const int owner_slot =
        g_director_slot1 > 0 ? g_director_slot1 : viewer_slot;
    int pov_slot = ViewerPovSlot(owner_slot);
    if (pov_slot < 1)
        return;
    svdemo::ClientFrame cf;
    if (!FindPovFrame(entry_idx, pov_slot, cf) && pov_slot != owner_slot) {
        // Explicit POV absent recently: fall back to the camera owner's slot.
        if (!FindPovFrame(entry_idx, owner_slot, cf))
            return;
    }
    char* dst = static_cast<char*>(client);
    const char* srcp = reinterpret_cast<const char*>(&cf.ps);
    std::memcpy(dst + 0, srcp + 0, 28);     // pmove (origin/velocity/type)
    // PM_FREEZE, as the client sets itself while attractloop is on. With a
    // normal type it draws its own predicted mouse angles, not viewangles.
    // The game sets pm_type again on the next ClientThink.
    *reinterpret_cast<std::int32_t*>(dst) = 5;
    std::memcpy(dst + 28, srcp + 28, 24);   // viewangles + viewoffset
    std::memcpy(dst + 112, srcp + 112, 10); // gun uuid/type/clip/ammo/reload
    std::memcpy(dst + 148, srcp + 148, 4);  // fov
    std::memcpy(dst + 164, srcp + 164, 32); // stats[16] (HUD)
}

void ApplyPovButtonSwitches(void* ent) {
    const int slot = SlotForEnt(ent);
    if (slot < 1 || slot > kMaxClients)
        return;
    const unsigned char pending = g_povSwitchPending[slot];
    if (pending == 0)
        return;
    g_povSwitchPending[slot] = 0;
    if (g_director_slot1 > 0 && slot != g_director_slot1)
        return;
    for (unsigned char i = 0; i < pending; ++i)
        CycleViewerPov(slot, 1);
}

// One demomap tick for this client frame. Returns true when demomap owns
// the tick (caller skips recording).
bool PlaybackPost(void* ent) {
    if (!g_play.active)
        return false;
    EnsureDirectorAlive();
    const std::uint32_t tf = LevelFrame();
    if (!g_play.tick_init || tf != g_play.last_tick_frame) {
        if (g_play.tick_init && g_play.playing && tf > g_play.last_tick_frame &&
            tf - g_play.last_tick_frame <= 4) {
            g_play.playhead_ms +=
                100.0 * g_play.speed * (tf - g_play.last_tick_frame);
            if (g_play.playhead_ms >= g_play.idx.last_time_ms) {
                if (ServerDemo_DemomapLoop()) {
                    g_play.playhead_ms = g_play.idx.first_time_ms;
                } else {
                    g_play.playhead_ms = g_play.idx.last_time_ms;
                    g_play.playing = false;
                }
            }
        }
        g_play.last_tick_frame = tf;
        g_play.tick_init = true;
        StampGhosts();
    }
    ApplyPovButtonSwitches(ent);
    StampCamera(ent);
    return true;
}

std::string LatestRosterName(int slot1, std::uint32_t at_frame) {
    std::string name;
    for (const svdemo::RosterEntry& r : g_play.idx.rosters) {
        if (r.slot == slot1 && r.frame <= at_frame)
            name = r.name;
    }
    return name;
}

bool StartDemomap(const char* requested, std::string& msg,
                  bool allow_explicit_path = false) {
    if (!ServerDemo_Enabled()) {
        msg = "svdemo is disabled (_sofbuddy_svdemo 0)";
        return false;
    }
    if (g_rec.active) {
        msg = "recording active; svdemo_stop it first";
        return false;
    }
    char path[512];
    char base[80];
    char play_ref[512];
    if (!ResolveDemoPath(requested, path, sizeof(path), base, sizeof(base),
                         allow_explicit_path, play_ref, sizeof(play_ref))) {
        msg = "usage: svdemo_demomap <name|path.sbd>";
        return false;
    }
    // Peek-validate before touching current state or the map.
    FileByteSource peek;
    svdemo::DemoIndex peek_idx;
    std::string err;
    if (!OpenByteSource(peek, path)) {
        msg = std::string("demo not found: ") + path;
        return false;
    }
    const bool built = svdemo::BuildIndex(peek, peek_idx, err);
    peek.Close();
    if (!built) {
        msg = "invalid demo: " + err;
        return false;
    }
    if (!peek_idx.has_end || peek_idx.frames.empty()) {
        msg = "demo incomplete (no END chunk / no frames)";
        return false;
    }
    const std::string demo_map = peek_idx.header.map_name;
    const bool map_change = !MapNameEquals(demo_map, LevelMapName());
    const std::string set_line = std::string("set _sofbuddy_svdemo_playing \"") +
                                 play_ref + "\"\n";
    const std::string switch_line =
        map_change ? set_line + "map " + demo_map + "\n" : std::string();
    if ((map_change ? switch_line.size() : set_line.size()) >= kCbufLineCap) {
        msg = "demo path or map name too long";
        return false;
    }
    UnloadDemo();
    g_play.name = base;
    g_play.path = path;
    if (map_change) {
        // One insert containing both lines: cmdpark's level-change detection
        // keeps the pair in cmd_text in order across the map change.
        if (!QueueCbufLine(switch_line)) {
            msg = "cannot queue map switch";
            return false;
        }
        g_play.pending_resume = true;
        g_play.pending_map = demo_map;
        g_play.pending_from_map = LevelMapName();
        g_play.pending_from_explicit = true;
        msg = "switching to map " + demo_map + " for demo " + base;
        return true;
    }
    if (!SetPlayingCvar(play_ref)) {
        msg = "cannot queue playback cvar";
        return false;
    }
    if (!LoadDemoValidated(path, base, err)) {
        msg = "load failed: " + err;
        ClearPlayingCvar();
        return false;
    }
    msg = std::string("demomap: ") + base + " (" + demo_map + ")";
    return true;
}

void StopDemomap() {
    UnloadDemo();
    g_play.pending_resume = false;
    g_play.pending_map.clear();
    g_play.pending_from_map.clear();
    g_play.pending_from_explicit = false;
    ClearPlayingCvar();
    std::memset(g_pov_slot1, 0, sizeof(g_pov_slot1));
}

void ClearStalePending(const char* why) {
    Buddy_DebugPrintf("[svdemo] demomap pending cleared (%s): %s (wanted %s)\n",
                      why ? why : "stale", g_play.name.c_str(),
                      g_play.pending_map.c_str());
    g_play.pending_resume = false;
    g_play.pending_map.clear();
    g_play.pending_from_map.clear();
    g_play.pending_from_explicit = false;
    ClearPlayingCvar();
}

// Lazy resume after a map change (also covers cvar intent restored at boot).
void TryResumePending() {
    if (!g_play.pending_resume || g_play.active || g_rec.active)
        return;
    const std::string map = LevelMapName();
    if (map.empty())
        return;
    if (!MapNameEquals(map, g_play.pending_map)) {
        // The queued map command may not have executed yet: keep waiting on
        // the map that requested the switch. Any other loaded map means the
        // switch failed or was superseded; drop the stale intent (and the
        // resume cvar) instead of firing on an unrelated future visit.
        if (g_play.pending_from_explicit &&
            (g_play.pending_from_map.empty() ||
             MapNameEquals(map, g_play.pending_from_map)))
            return;
        ClearStalePending("map changed");
        return;
    }
    // Copy first: LoadDemoValidated calls UnloadDemo, which clears g_play.path
    // and g_play.name before opening the file.
    const std::string path = g_play.path;
    const std::string name = g_play.name;
    std::string err;
    if (LoadDemoValidated(path.c_str(), name.c_str(), err)) {
        Buddy_DebugPrintf("[svdemo] demomap resumed: %s\n", g_play.name.c_str());
    } else {
        Buddy_DebugPrintf("[svdemo] demomap resume failed (%s): %s\n",
                          name.c_str(), err.c_str());
        g_play.pending_resume = false;
        g_play.pending_map.clear();
        g_play.pending_from_map.clear();
        g_play.pending_from_explicit = false;
        ClearPlayingCvar();
    }
}

// Expired/consumed `.dm2` capability files are unlinked here (never at the
// download handler: the engine loads the file synchronously, so unlinking
// on the next tick is safe and race-free).
void SweepExports() {
    if (g_exports.empty())
        return;
    const unsigned long now = GetTickCount();
    for (std::size_t i = g_exports.size(); i-- > 0;) {
        const ExportCapability& cap = g_exports[i];
        if (cap.consumed || (now >= cap.expiry_tick)) {
            std::remove(cap.disk_path.c_str());
            g_exports.erase(g_exports.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
}

// ---------------------------------------------------------------------------
// Packet capture (SPEC section 3.1), registered as a reliable_defer
// Netchan_Transmit observer: runs before any reordering, with the raw
// (netchan, length, data) arguments. Reliable increment sampling follows
// the SoF++ nix recorder: bytes exist in chan->message only until the
// engine moves them into reliable_buf inside Netchan_Transmit, and only
// when reliable_length == 0.
// ---------------------------------------------------------------------------
int Slot0FromNetchan(void* netchan) {
    if (!netchan)
        return -1;
    HMODULE exe = Buddy_EngineModule();
    if (!IsValidModuleRva(exe, kRvaSvsClients, sizeof(void*)))
        return -1;
    char* clients = *reinterpret_cast<char**>(
        reinterpret_cast<char*>(exe) + kRvaSvsClients);
    if (!IsSafeMemoryBlock(clients, 1))
        return -1;
    const std::uintptr_t base =
        reinterpret_cast<std::uintptr_t>(clients) + kEngineClientNetchanOfs;
    const std::uintptr_t value = reinterpret_cast<std::uintptr_t>(netchan);
    if (value < base)
        return -1;
    const std::uintptr_t delta = value - base;
    if (delta % kEngineClientStride)
        return -1;
    const int slot0 = static_cast<int>(delta / kEngineClientStride);
    return (slot0 >= 0 && slot0 < MaxClients()) ? slot0 : -1;
}

void PacketTransmitObserver(void* netchan, int length, void* data) {
    if (!g_rec.active || !ServerDemo_PacketsEnabled())
        return;
    const int slot0 = Slot0FromNetchan(netchan);
    if (slot0 < 0)
        return;
    HMODULE exe = Buddy_EngineModule();
    char* clients = *reinterpret_cast<char**>(
        reinterpret_cast<char*>(exe) + kRvaSvsClients);
    char* cl = clients + static_cast<unsigned>(slot0) * kEngineClientStride;
    const int state = *reinterpret_cast<const int*>(cl);
    if (state < kCsConnected)
        return;  // capture from cs_connected so the signon burst is included

    std::vector<std::uint8_t> rel;
    if (*reinterpret_cast<const int*>(cl + kEngineClientReliableLenOfs) == 0) {
        char* msg = cl + kEngineClientMessageOfs;
        const int cur = *reinterpret_cast<const int*>(msg + kSzCursizeOfs);
        char* src = *reinterpret_cast<char**>(msg + kSzDataOfs);
        if (cur > 0 && cur <= 0x20000 && src && IsSafeMemoryBlock(src, cur)) {
            rel.assign(reinterpret_cast<const std::uint8_t*>(src),
                       reinterpret_cast<const std::uint8_t*>(src) + cur);
        } else if (cur > 0 && ++g_packet_drops == 1) {
            Buddy_DebugPrintf("[svdemo] dropped oversized reliable capture\n");
        }
    }
    std::vector<std::uint8_t> unrel;
    if (length > 0 && data && IsSafeMemoryBlock(data, length)) {
        unrel.assign(static_cast<const std::uint8_t*>(data),
                     static_cast<const std::uint8_t*>(data) + length);
    } else if (length > 0 && ++g_packet_drops <= 2) {
        Buddy_DebugPrintf("[svdemo] dropped unreadable unreliable capture\n");
    }
    if (rel.empty() && unrel.empty())
        return;
    if (unrel.size() + 14 > kPacketChunkMax) {
        if (++g_packet_drops <= 2)
            Buddy_DebugPrintf("[svdemo] dropped oversized unreliable datagram\n");
        return;
    }
    const std::uint32_t frame = LevelFrame();
    const std::uint32_t tms = LevelTimeMs();
    std::size_t off = 0;
    bool first = true;
    do {
        const std::size_t room = kPacketChunkMax - 14 - (first ? unrel.size() : 0);
        const std::size_t piece = (rel.size() - off) < room ? (rel.size() - off) : room;
        const bool more = off + piece < rel.size();
        svdemo::PacketFrame pkt;
        pkt.frame = frame;
        pkt.time_ms = tms;
        pkt.slot = static_cast<std::uint8_t>(slot0);
        pkt.flags = static_cast<std::uint8_t>(
            (piece > 0 ? svdemo::kPacketFlagHasReliable : 0) |
            (more ? svdemo::kPacketFlagReliableMore : 0));
        pkt.rel.assign(rel.begin() + static_cast<std::ptrdiff_t>(off),
                       rel.begin() + static_cast<std::ptrdiff_t>(off + piece));
        if (first)
            pkt.unrel = unrel;
        std::vector<std::uint8_t> chunk;
        chunk.reserve(14 + pkt.rel.size() + pkt.unrel.size());
        svdemo::WritePacketFrame(chunk, pkt);
        if (!AppendChunk(chunk))
            return;
        off += piece;
        first = false;
    } while (off < rel.size());
}

// ---------------------------------------------------------------------------
// `.dm2` export + per-player capability download (SPEC section 6.3).
// ---------------------------------------------------------------------------
extern "C" BOOLEAN __stdcall SystemFunction036(void* RandomBuffer,
                                               unsigned long RandomBufferLength);

bool PathEqualsFold(const std::string& a, const char* b) {
    if (!b)
        return false;
    std::size_t i = 0;
    for (; a[i] && b[i]; ++i) {
        char ca = a[i], cb = b[i];
        if (ca == '\\')
            ca = '/';
        if (cb == '\\')
            cb = '/';
        if (ca >= 'A' && ca <= 'Z')
            ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb)
            return false;
    }
    return a[i] == '\0' && b[i] == '\0';
}

bool DownloadAllowPredicate(const char* path) {
    if (!path)
        return false;
    const unsigned long now = GetTickCount();
    for (ExportCapability& cap : g_exports) {
        if (PathEqualsFold(cap.serve_path, path)) {
            if (now >= cap.expiry_tick || cap.consumed)
                return false;
            cap.consumed = true;  // one-shot; SweepExports unlinks next tick
            return true;
        }
    }
    return false;
}

bool GenerateExport(int viewer_slot1, int pov_slot1, std::string& reply,
                    std::string& serve_path_out) {
    if (!g_play.active) {
        reply = "demomap is not playing";
        return false;
    }
    std::vector<svdemo::PacketFrame> pkts;
    if (!svdemo::ReadPackets(g_play.src, g_play.idx,
                             static_cast<std::uint8_t>(pov_slot1 - 1), pkts,
                             kExportReadCap)) {
        reply = "could not read packet data from recording";
        return false;
    }
    const svdemo::Dm2Result result = svdemo::ExportDm2(std::move(pkts));
    if (!result.ok) {
        reply = result.error;
        return false;
    }
    unsigned char rnd[8] = {};
    if (!SystemFunction036(rnd, sizeof(rnd))) {
        const unsigned long t = GetTickCount();
        for (int i = 0; i < 8; ++i)
            rnd[i] = static_cast<unsigned char>((t >> (i % 4 * 8)) & 0xff) ^
                     static_cast<unsigned char>(i * 37);
    }
    char token[17];
    std::snprintf(token, sizeof(token),
                  "%02x%02x%02x%02x%02x%02x%02x%02x", rnd[0], rnd[1], rnd[2],
                  rnd[3], rnd[4], rnd[5], rnd[6], rnd[7]);
    const char* user = g_userdir.empty() ? "." : g_userdir.c_str();
    char serve_path[256];
    std::snprintf(serve_path, sizeof(serve_path), "%s/%s-%s.dm2",
                  ServerDemo_ExportDir(), g_play.name.c_str(), token);
    char disk_path[512];
    std::snprintf(disk_path, sizeof(disk_path), "%s/%s", user, serve_path);
    char mutable_path[512];
    std::snprintf(mutable_path, sizeof(mutable_path), "%s", disk_path);
    Buddy_FS_CreatePath(mutable_path);
    std::FILE* f = std::fopen(disk_path, "wb");
    if (!f) {
        reply = "cannot create export file";
        return false;
    }
    const std::size_t written = std::fwrite(result.bytes.data(), 1, result.bytes.size(), f);
    const int close_rc = std::fclose(f);
    if (written != result.bytes.size() || close_rc != 0) {
        std::remove(disk_path);
        reply = "export write failed";
        return false;
    }
    // Fail closed: never promise a download the engine FS cannot serve.
    void* loaded = nullptr;
    const int loaded_len = Buddy_FS_LoadFile(serve_path, &loaded, false);
    const bool servable = loaded && loaded_len == static_cast<int>(result.bytes.size());
    if (loaded)
        Buddy_FS_FreeFile(loaded);
    if (!servable) {
        std::remove(disk_path);
        reply = "export is not servable by the engine filesystem";
        return false;
    }
    // One live export per player: replace (and unlink) any previous one.
    for (std::size_t i = g_exports.size(); i-- > 0;) {
        if (g_exports[i].slot1 == viewer_slot1) {
            std::remove(g_exports[i].disk_path.c_str());
            g_exports.erase(g_exports.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    ExportCapability cap;
    cap.serve_path = serve_path;
    cap.disk_path = disk_path;
    cap.slot1 = viewer_slot1;
    cap.expiry_tick = GetTickCount() + kExportExpiryMs;
    g_exports.push_back(std::move(cap));
    serve_path_out = serve_path;
    reply = "export ready (" + std::to_string(result.bytes.size()) +
            " bytes, one-time download)";
    return true;
}

// ---------------------------------------------------------------------------
// Player demomap commands (SPEC section 5.4). Internal impl; the public seam
// ServerDemo_HandleClientCommand (below, outside the anonymous namespace)
// normalizes cmd/words into argv and dispatches here.
// ---------------------------------------------------------------------------
std::string LowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return out;
}

void ClientReply(void* ent, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    Buddy_ClientPrintf(ent, 2, "%s", buf);
}

std::string FmtClock(std::uint32_t ms) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%u:%02u", ms / 60000u, (ms / 1000u) % 60u);
    return buf;
}

// Player-facing position is relative to the demo start, not absolute level
// time (recordings rarely start at level ms 0).
std::string DemoClock() {
    const double rel = g_play.playhead_ms - g_play.idx.first_time_ms;
    return FmtClock(rel > 0.0 ? static_cast<std::uint32_t>(rel) : 0u);
}

int ResolvePovArg(const std::string& arg, std::uint32_t at_frame) {
    if (arg.empty())
        return 0;
    char* end = nullptr;
    const long n = std::strtol(arg.c_str(), &end, 10);
    if (end && *end == '\0' && n >= 1 && n <= MaxClients())
        return static_cast<int>(n);
    const std::string want = LowerAscii(arg);
    for (int slot = 1; slot <= MaxClients(); ++slot) {
        const std::string name = LatestRosterName(slot, at_frame);
        if (!name.empty() && LowerAscii(name) == want)
            return slot;
    }
    return 0;
}

bool DemomapClientCommand(void* ent, const std::vector<std::string>& args) {
    if (args.empty())
        return false;
    std::string verb = LowerAscii(args[0]);
    if (!verb.empty() && verb[0] == '.')
        verb.erase(verb.begin());  // say-box dot form (.svdemo_now)
    const std::string arg = args.size() > 1 ? args[1] : std::string();
    const int viewer_slot = SlotForEnt(ent);

    if (verb == "svdemo_list") {
        const char* user = g_userdir.empty() ? "." : g_userdir.c_str();
        std::string pat = std::string(user) + "/" + ServerDemo_Dir() + "/*.sbd";
        WIN32_FIND_DATAA fd = {};
        HANDLE h = FindFirstFileA(pat.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) {
            ClientReply(ent, "[svdemo] no recordings in %s/%s\n", user, ServerDemo_Dir());
            return true;
        }
        int shown = 0;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            const unsigned long kb =
                (fd.nFileSizeHigh * 65536UL + fd.nFileSizeLow) / 1024UL;
            ClientReply(ent, "[svdemo] %s (%lu KB)\n", fd.cFileName, kb);
            if (++shown >= 32) {
                ClientReply(ent, "[svdemo] ... (more)\n");
                break;
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
        if (shown == 0)
            ClientReply(ent, "[svdemo] no recordings in %s/%s\n", user, ServerDemo_Dir());
        return true;
    }

    if (verb == "svdemo_pick") {
        if (!ServerDemo_DemomapAnyPlayer()) {
            ClientReply(ent, "[svdemo] picking is console-only right now\n");
            return true;
        }
        std::string msg;
        StartDemomap(arg.c_str(), msg);
        ClientReply(ent, "[svdemo] %s\n", msg.c_str());
        return true;
    }

    const bool isSession = verb == "svdemo_pause" || verb == "svdemo_play" ||
                           verb == "svdemo_ff" || verb == "svdemo_rw" ||
                           verb == "svdemo_goto" || verb == "svdemo_speed";
    const bool isViewer = verb == "svdemo_pov" || verb == "svdemo_pov_next" ||
                          verb == "svdemo_pov_prev" || verb == "svdemo_now" ||
                          verb == "svdemo_download";
    if (!isSession && !isViewer)
        return false;

    if (!g_play.active) {
        ClientReply(ent, "[svdemo] demomap is not playing (svdemo_list, then svdemo_pick <name>)\n");
        return true;
    }
    EnsureDirectorAlive();
    const bool controlsCamera = isSession || verb == "svdemo_pov" ||
                                verb == "svdemo_pov_next" ||
                                verb == "svdemo_pov_prev";
    if (g_director_slot1 > 0 && viewer_slot != g_director_slot1 &&
        controlsCamera) {
        ClientReply(ent, "[svdemo] the director has the camera\n");
        return true;
    }
    const std::uint32_t cur_frame =
        g_play.idx.frames[static_cast<std::size_t>(PlayheadEntryIndex())].frame;

    if (verb == "svdemo_pause") {
        g_play.playing = false;
        ClientReply(ent, "[svdemo] paused at %s\n",
                    DemoClock().c_str());
    } else if (verb == "svdemo_play") {
        g_play.playing = true;
        ClientReply(ent, "[svdemo] playing (speed %.2g)\n", g_play.speed);
    } else if (verb == "svdemo_ff" || verb == "svdemo_rw") {
        double sec = std::atof(arg.c_str());
        if (sec < 0)
            sec = 0;
        if (sec > 3600)
            sec = 3600;
        const double delta = sec * 1000.0 * (verb == "svdemo_ff" ? 1.0 : -1.0);
        g_play.playhead_ms += delta;
        if (g_play.playhead_ms < g_play.idx.first_time_ms)
            g_play.playhead_ms = g_play.idx.first_time_ms;
        if (g_play.playhead_ms > g_play.idx.last_time_ms)
            g_play.playhead_ms = g_play.idx.last_time_ms;
        ClientReply(ent, "[svdemo] %s -> %s\n", verb.c_str(),
                    DemoClock().c_str());
    } else if (verb == "svdemo_goto") {
        double target_ms = 0;
        if (!arg.empty() && arg.back() == '%') {
            double pct = std::atof(arg.c_str());
            if (pct < 0)
                pct = 0;
            if (pct > 100)
                pct = 100;
            const double span = static_cast<double>(
                g_play.idx.last_time_ms - g_play.idx.first_time_ms);
            target_ms = g_play.idx.first_time_ms + span * pct / 100.0;
        } else {
            target_ms = g_play.idx.first_time_ms + std::atof(arg.c_str()) * 1000.0;
        }
        if (target_ms < g_play.idx.first_time_ms)
            target_ms = g_play.idx.first_time_ms;
        if (target_ms > g_play.idx.last_time_ms)
            target_ms = g_play.idx.last_time_ms;
        g_play.playhead_ms = target_ms;
        ClientReply(ent, "[svdemo] goto %s\n",
                    DemoClock().c_str());
    } else if (verb == "svdemo_speed") {
        if (arg.empty()) {
            ClientReply(ent, "[svdemo] speed %.2g\n", g_play.speed);
        } else {
            double s = std::atof(arg.c_str());
            if (s < 0.1)
                s = 0.1;
            if (s > 8.0)
                s = 8.0;
            g_play.speed = s;
            ClientReply(ent, "[svdemo] speed %.2g\n", g_play.speed);
        }
    } else if (verb == "svdemo_pov") {
        const int slot = ResolvePovArg(arg, cur_frame);
        if (slot < 1 || viewer_slot < 1) {
            ClientReply(ent, "[svdemo] no such recorded player: %s\n", arg.c_str());
        } else {
            g_pov_slot1[viewer_slot] = slot;
            ClientReply(ent, "[svdemo] POV: %s (slot %d)\n",
                        LatestRosterName(slot, cur_frame).c_str(), slot);
        }
    } else if (verb == "svdemo_pov_next" || verb == "svdemo_pov_prev") {
        const int step = verb == "svdemo_pov_next" ? 1 : -1;
        const int slot = CycleViewerPov(viewer_slot, step);
        if (slot < 1) {
            ClientReply(ent, "[svdemo] no recorded players at this point\n");
        } else {
            ClientReply(ent, "[svdemo] POV: %s (slot %d)\n",
                        LatestRosterName(slot, cur_frame).c_str(), slot);
        }
    } else if (verb == "svdemo_now") {
        const int owner_slot =
            g_director_slot1 > 0 ? g_director_slot1 : viewer_slot;
        const int pov = ViewerPovSlot(owner_slot);
        ClientReply(ent,
                    "[svdemo] %s @ %s / %s, %s, speed %.2g, POV %s (slot %d)\n",
                    g_play.name.c_str(),
                    DemoClock().c_str(),
                    FmtClock(g_play.idx.last_time_ms - g_play.idx.first_time_ms).c_str(),
                    g_play.playing ? "playing" : "paused", g_play.speed,
                    pov >= 1 ? LatestRosterName(pov, cur_frame).c_str() : "?",
                    pov);
    } else if (verb == "svdemo_download") {
        if (viewer_slot < 1) {
            ClientReply(ent, "[svdemo] cannot identify your slot\n");
            return true;
        }
        int pov = 0;
        if (!arg.empty())
            pov = ResolvePovArg(arg, cur_frame);
        if (pov < 1) {
            const int owner_slot =
                g_director_slot1 > 0 ? g_director_slot1 : viewer_slot;
            pov = ViewerPovSlot(owner_slot);
        }
        if (pov < 1) {
            ClientReply(ent, "[svdemo] no POV player to export\n");
            return true;
        }
        std::string reply, serve_path;
        if (GenerateExport(viewer_slot, pov, reply, serve_path)) {
            const std::string dl = "download " + serve_path + "\n";
            Buddy_StuffText(ent, dl.c_str());
        }
        ClientReply(ent, "[svdemo] %s\n", reply.c_str());
    }
    return true;
}

// ---------------------------------------------------------------------------
// Commands.
// ---------------------------------------------------------------------------
void** CmdFunctionsHead() {
    HMODULE h = Buddy_EngineModule();
    if (!IsValidModuleRva(h, kRvaCmdFunctions, sizeof(void*)))
        return nullptr;
    return reinterpret_cast<void**>(reinterpret_cast<char*>(h) + kRvaCmdFunctions);
}

void* FindCmdNode(const char* name) {
    void** head = CmdFunctionsHead();
    if (!head)
        return nullptr;
    for (void* node = *head; node; node = *reinterpret_cast<void**>(node)) {
        if (!IsSafeMemoryBlock(node, 0x0C))
            break;
        const char* n = *reinterpret_cast<char**>(static_cast<char*>(node) + kCmdNameOfs);
        if (n && IsSafeMemoryBlock(n, 1) && std::strcmp(n, name) == 0)
            return node;
    }
    return nullptr;
}

void InstallCommand(const char* name, void* fn) {
    void* node = FindCmdNode(name);
    if (node) {
        *reinterpret_cast<void**>(static_cast<char*>(node) + kCmdFnOfs) = fn;
        return;
    }
    if (detour_Cmd_AddCommand::oCmd_AddCommand)
        SOF_EP_Cmd_AddCommand(const_cast<char*>(name), fn);
}

std::string JoinArgs(int argc) {
    std::string out;
    for (int i = 1; i < argc; ++i) {
        const char* arg =
            detour_Cmd_Argv::oCmd_Argv ? SOF_EP_Cmd_Argv(i) : nullptr;
        if (!arg)
            continue;
        if (!out.empty())
            out.push_back(' ');
        out += arg;
    }
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public lifecycle.
// ---------------------------------------------------------------------------
extern "C" void __cdecl svdemo_Start_f();
extern "C" void __cdecl svdemo_Stop_f();
extern "C" void __cdecl svdemo_Status_f();
extern "C" void __cdecl svdemo_Mark_f();
extern "C" void __cdecl svdemo_Flush_f();
extern "C" void __cdecl svdemo_Roster_f();
extern "C" void __cdecl svdemo_Demomap_f();
extern "C" void __cdecl svdemo_DemomapStop_f();
extern "C" void __cdecl svdemo_Director_f();

void ServerDemo_OnGameDllLoaded(void* gameExport) {
    g_gameExport = gameExport;
    g_gameModule = nullptr;
    g_edicts = nullptr;
    g_edictStride = 0;
    g_cvMaxClients = nullptr;
    g_shuttingDown = false;
    g_detachShutdown = false;
    ClearPovInputState();
    g_userdir.clear();
    g_gamedir.clear();
    g_serverName.clear();

    ServerDemo_InitCvars();
    // Bind everything the frame path needs here, in bootstrap context. Reading
    // cvar values later is safe; calling Cvar_Get from the frame path is not.
    g_cvMaxClients = Buddy_GetEngineCvar("maxclients", "8", 0, nullptr);
    const char* userdir = Buddy_FS_Userdir();
    if (userdir && userdir[0])
        g_userdir = userdir;
    g_gamedir = CvarStringByName("gamedir", "");
    g_serverName = CvarStringByName("hostname", "");

    if (!detour_Cmd_AddCommand::oCmd_AddCommand ||
        !IsExecutableCodeAddress(
            reinterpret_cast<const void*>(detour_Cmd_AddCommand::oCmd_AddCommand))) {
        PrintOut(PRINT_BAD, "[svdemo] Cmd_AddCommand unavailable - commands not registered\n");
        return;
    }
    InstallCommand("svdemo_start", reinterpret_cast<void*>(&svdemo_Start_f));
    InstallCommand("svdemo_stop", reinterpret_cast<void*>(&svdemo_Stop_f));
    InstallCommand("svdemo_status", reinterpret_cast<void*>(&svdemo_Status_f));
    InstallCommand("svdemo_mark", reinterpret_cast<void*>(&svdemo_Mark_f));
    InstallCommand("svdemo_flush", reinterpret_cast<void*>(&svdemo_Flush_f));
    InstallCommand("svdemo_roster", reinterpret_cast<void*>(&svdemo_Roster_f));
    InstallCommand("svdemo_demomap", reinterpret_cast<void*>(&svdemo_Demomap_f));
    InstallCommand("svdemo_demomap_stop", reinterpret_cast<void*>(&svdemo_DemomapStop_f));
    InstallCommand("svdemo_director", reinterpret_cast<void*>(&svdemo_Director_f));
#ifdef SOF_FEATURE_RELIABLE_DEFER
    RelDef_SetTransmitObserver(&PacketTransmitObserver);
#endif
#ifdef SOF_FEATURE_CLSV_PIPE
    DlUnlock_SetAllowPredicate(&DownloadAllowPredicate);
#endif
    // Resume demomap intent persisted across a map change (SPEC 5.1). The
    // map may not be set yet at bootstrap; the Post hook retries lazily.
    {
        const char* want = ServerDemo_PlayingName();
        if (want && want[0]) {
            char path[512];
            char base[80];
            if (ResolveDemoPath(want, path, sizeof(path), base, sizeof(base),
                                true)) {
                FileByteSource peek;
                svdemo::DemoIndex peek_idx;
                std::string err;
                if (OpenByteSource(peek, path) &&
                    svdemo::BuildIndex(peek, peek_idx, err)) {
                    g_play.pending_resume = true;
                    g_play.pending_map = peek_idx.header.map_name;
                    g_play.name = base;
                    g_play.path = path;
                } else {
                    Buddy_DebugPrintf("[svdemo] clearing stale _sofbuddy_svdemo_playing "
                                      "(%s unavailable)\n",
                                      want);
                    ClearPlayingCvar();
                }
                peek.Close();
            }
        }
    }
    PrintOut(PRINT_LOG, "[svdemo] state-demo recorder ready (format v%u)\n",
             static_cast<unsigned>(svdemo::kVersion));
}

void ServerDemo_ClientEndServerFramePost(void* ent) {
    if (!ent)
        return;

    SweepExports();
    TryResumePending();
    if (g_play.active && !g_rec.active) {
        const std::string liveMap = LevelMapName();
        if (!liveMap.empty() && !MapNameEquals(liveMap, g_play.idx.header.map_name)) {
            Buddy_DebugPrintf("[svdemo] demomap stopped: live map %s != demo map %s\n",
                              liveMap.c_str(), g_play.idx.header.map_name.c_str());
            StopDemomap();
            return;
        }
        PlaybackPost(ent);
        return;
    }

    // Idle path: no allocation, no map string, no VirtualQuery when recording
    // is off and auto-start is not requested. This hook runs for every client
    // on every server tick.
    if (!g_rec.active) {
        if (!ServerDemo_Enabled() || !ServerDemo_AutoEnabled())
            return;
    } else if (!ServerDemo_Enabled()) {
        StopRecording(svdemo::kEndDisabled);
        return;
    }

    const std::string map = LevelMapName();
    if (g_rec.active && (map.empty() || map != g_rec.map))
        StopRecording(svdemo::kEndMapChange);

    if (!g_rec.active) {
        if (!ServerDemo_AutoEnabled() || map.empty())
            return;
        ResetActivityForMap(map);
        void* client = ClientForEnt(ent);
        const int slot = SlotForEnt(ent);
        if (!IsLivePlayer(ent, client, slot)) {
            if (slot >= 1 && slot <= kMaxClients)
                g_activity[slot] = SlotActivity();
            return;
        }
        // Auto-recording starts on evidence of play, not merely on a
        // connected slot. This keeps spectator/limbo/test clients from
        // producing empty per-map files.
        bool combat = false;
        if (!UpdateActivity(client, slot, &combat))
            return;
        if (!StartRecording(nullptr, true))
            return;
        g_rec.combatSeen = combat;
    } else if (g_rec.automatic) {
        void* client = ClientForEnt(ent);
        const int slot = SlotForEnt(ent);
        if (IsLivePlayer(ent, client, slot)) {
            bool combat = false;
            UpdateActivity(client, slot, &combat);
            if (combat)
                g_rec.combatSeen = true;
        }
        // A recording that ran out of non-spectator players (all disconnected
        // or switched to spectator) is closed after a grace period. Players
        // standing still are still live; only the absence of live players
        // stops the file.
        const std::uint32_t timeMs = LevelTimeMs();
        if (timeMs >= g_rec.lastLiveCheckMs &&
            timeMs - g_rec.lastLiveCheckMs >= kIdleCheckMs) {
            g_rec.lastLiveCheckMs = timeMs;
            if (CountLivePlayers() > 0) {
                g_rec.lastLiveMs = timeMs;
            } else if (timeMs > g_rec.lastLiveMs &&
                       timeMs - g_rec.lastLiveMs >= kIdleStopMs) {
                StopRecording(svdemo::kEndIdle);
            }
        }
    }

    CaptureClient(ent);
}

// SV_ClientThink Pre: +use cycles this viewer's demomap POV (spectator-style).
// Leave the usercmd button intact so score/minigame paths still see it; skip
// switching while a minigame menu owns +use for navigation.
void ServerDemo_ClientThinkPre(void*& client, void*& cmd) {
    if (!g_play.active || g_rec.active || !client || !cmd)
        return;
    const int slot = SlotFromEngineClient(client);
    if (slot < 1)
        return;
    if (!IsSafeMemoryBlock(cmd, kUcmdButtonsOfs + 1))
        return;
    const unsigned char buttons = *reinterpret_cast<const unsigned char*>(
        static_cast<const char*>(cmd) + kUcmdButtonsOfs);
    if (!svdemo::UsePressed(buttons, &g_useHeld[slot]))
        return;
    if (g_director_slot1 > 0 && slot != g_director_slot1)
        return;
#ifdef SOF_FEATURE_MINIGAMES
    if (MgMinigameTabOpen(slot))
        return;
#endif
    unsigned char& pending = g_povSwitchPending[slot];
    if (pending < kMaxPendingPovSwitches)
        ++pending;
}

extern "C" void __cdecl svdemo_Start_f() {
    if (!detour_Cmd_Argc::oCmd_Argc)
        return;
    const int argc = SOF_EP_Cmd_Argc();
    const char* name =
        argc >= 2 && detour_Cmd_Argv::oCmd_Argv ? SOF_EP_Cmd_Argv(1) : nullptr;
    if (g_rec.active) {
        Buddy_DebugPrintf("[svdemo] already recording: %s\n", g_rec.path.c_str());
        return;
    }
    StartRecording(name, false);
}

extern "C" void __cdecl svdemo_Stop_f() {
    if (!g_rec.active) {
        Buddy_DebugPrintf("[svdemo] not recording\n");
        return;
    }
    StopRecording(svdemo::kEndStopped);
}

extern "C" void __cdecl svdemo_Status_f() {
    if (!g_rec.active) {
        Buddy_DebugPrintf("[svdemo] idle (master %d, auto %d, dir %s)\n",
                          ServerDemo_Enabled() ? 1 : 0, ServerDemo_AutoEnabled() ? 1 : 0,
                          ServerDemo_Dir());
        return;
    }
    Buddy_DebugPrintf(
        "[svdemo] recording %s\n"
        "[svdemo]   map=%s level=%s frames=%u..%u client-frames=%u bytes=%u max-slot=%u\n"
        "[svdemo]   interval=%d entities=%d auto=%d combat=%d live=%d level-ms=%u\n",
        g_rec.path.c_str(), g_rec.map.c_str(), g_rec.levelName.c_str(),
        static_cast<unsigned>(g_rec.firstFrame), static_cast<unsigned>(g_rec.lastFrame),
        static_cast<unsigned>(g_rec.clientFrames),
        static_cast<unsigned>(g_rec.bytes),
        static_cast<unsigned>(g_rec.maxSlot), g_rec.interval, g_rec.entities ? 1 : 0,
        g_rec.automatic ? 1 : 0, g_rec.combatSeen ? 1 : 0, CountLivePlayers(),
        static_cast<unsigned>(g_rec.lastLevelMs));
}

extern "C" void __cdecl svdemo_Mark_f() {
    if (!g_rec.active) {
        Buddy_DebugPrintf("[svdemo] not recording\n");
        return;
    }
    if (!detour_Cmd_Argc::oCmd_Argc)
        return;
    const int argc = SOF_EP_Cmd_Argc();
    std::string text = JoinArgs(argc);
    if (text.empty())
        text = "mark";
    if (text.size() > 1024)
        text.resize(1024);
    svdemo::Event event;
    event.frame = LevelFrame();
    event.time_ms = LevelTimeMs();
    event.kind = svdemo::kEventMark;
    event.text = text;
    std::vector<std::uint8_t> chunk;
    svdemo::WriteEvent(chunk, event);
    if (AppendChunk(chunk))
        Buddy_DebugPrintf("[svdemo] mark @ %u ms: %s\n", static_cast<unsigned>(event.time_ms),
                          text.c_str());
}

extern "C" void __cdecl svdemo_Flush_f() {
    if (!g_rec.active) {
        Buddy_DebugPrintf("[svdemo] not recording\n");
        return;
    }
    if (FlushBuffer() && WriterWaitIdle())
        Buddy_DebugPrintf("[svdemo] flushed (%u bytes)\n", static_cast<unsigned>(g_rec.bytes));
    else {
        g_rec.ioError = true;
        StopRecording(svdemo::kEndError);
    }
}

extern "C" void __cdecl svdemo_Roster_f() {
    if (!g_rec.active) {
        Buddy_DebugPrintf("[svdemo] not recording\n");
        return;
    }
    std::memset(g_rosterValid, 0, sizeof(g_rosterValid));
    Buddy_DebugPrintf("[svdemo] roster will be re-emitted on the next client frame\n");
}

extern "C" void __cdecl svdemo_Demomap_f() {
    if (!detour_Cmd_Argc::oCmd_Argc)
        return;
    const int argc = SOF_EP_Cmd_Argc();
    const char* name =
        argc >= 2 && detour_Cmd_Argv::oCmd_Argv ? SOF_EP_Cmd_Argv(1) : nullptr;
    if (!name || !name[0]) {
        Buddy_DebugPrintf("[svdemo] usage: svdemo_demomap <name|path.sbd>\n");
        return;
    }
    std::string msg;
    StartDemomap(name, msg, true);
    Buddy_DebugPrintf("[svdemo] %s\n", msg.c_str());
}

extern "C" void __cdecl svdemo_DemomapStop_f() {
    StopDemomap();
    Buddy_DebugPrintf("[svdemo] demomap stopped\n");
}

extern "C" void __cdecl svdemo_Director_f() {
    if (!detour_Cmd_Argc::oCmd_Argc)
        return;
    const int argc = SOF_EP_Cmd_Argc();
    if (!g_play.active) {
        ConsolePrintf("[svdemo] demomap is not playing\n");
        return;
    }
    EnsureDirectorAlive();
    if (argc < 2) {
        if (g_director_slot1 <= 0) {
            ConsolePrintf("[svdemo] director: off\n");
        } else {
            const int player = g_director_slot1 - 1;
            const std::string name = LiveSlotName(g_director_slot1);
            if (!name.empty())
                ConsolePrintf("[svdemo] director: player %d (%s)\n", player,
                              name.c_str());
            else
                ConsolePrintf("[svdemo] director: player %d\n", player);
        }
        return;
    }
    const char* arg =
        detour_Cmd_Argv::oCmd_Argv ? SOF_EP_Cmd_Argv(1) : nullptr;
    if (!arg || !arg[0]) {
        ConsolePrintf("[svdemo] usage: svdemo_director <status#|off>\n");
        return;
    }
    if (_stricmp(arg, "off") == 0) {
        g_director_slot1 = 0;
        ConsolePrintf("[svdemo] director: off\n");
        return;
    }
    char* end = nullptr;
    const long player = std::strtol(arg, &end, 10);
    if (!end || end == arg || *end != '\0' || player < 0 ||
        player >= MaxClients()) {
        ConsolePrintf("[svdemo] usage: svdemo_director <status#|off> (0-%d)\n",
                      MaxClients() - 1);
        return;
    }
    const int slot1 = static_cast<int>(player) + 1;
    if (!SlotIsSpectator(slot1)) {
        ConsolePrintf("[svdemo] player %ld must be in the game as a spectator\n",
                      player);
        return;
    }
    g_director_slot1 = slot1;
    const std::string name = LiveSlotName(slot1);
    if (!name.empty())
        ConsolePrintf("[svdemo] director: player %ld (%s)\n", player,
                      name.c_str());
    else
        ConsolePrintf("[svdemo] director: player %ld\n", player);
}

bool ServerDemo_HandleClientCommand(void* ent, int /*slot1*/, const char* cmd, int splitN,
                                    const char* const* words) {
    if (!ent)
        return false;
    std::vector<std::string> args;
    if (splitN >= 1 && words && words[0]) {
        for (int i = 0; i < splitN; ++i)
            args.push_back(words[i] ? words[i] : "");
    } else {
        if (!cmd || !cmd[0])
            return false;
        args.push_back(cmd);
        if (detour_Cmd_Argc::oCmd_Argc && detour_Cmd_Argv::oCmd_Argv) {
            const int argc = SOF_EP_Cmd_Argc();
            for (int i = 1; i < argc; ++i) {
                const char* a = SOF_EP_Cmd_Argv(i);
                args.push_back(a ? a : "");
            }
        }
    }
    if (args.empty() || args[0].empty())
        return false;
    return DemomapClientCommand(ent, args);
}

namespace {
void ShutdownImpl(bool detach) {
    if (g_shuttingDown)
        return;
    g_shuttingDown = true;
    g_detachShutdown = detach;
#ifdef SOF_FEATURE_RELIABLE_DEFER
    RelDef_SetTransmitObserver(nullptr);
#endif
#ifdef SOF_FEATURE_CLSV_PIPE
    DlUnlock_SetAllowPredicate(nullptr);
#endif
    StopRecording(svdemo::kEndShutdown);
    UnloadDemo();
    g_play.pending_resume = false;
    g_play.pending_map.clear();
    g_play.pending_from_map.clear();
    g_play.pending_from_explicit = false;
    g_gameExport = nullptr;
    g_gameModule = nullptr;
    g_edicts = nullptr;
    g_edictStride = 0;
    g_cvMaxClients = nullptr;
    g_detachShutdown = false;
}
}  // namespace

extern "C" void ServerDemo_Shutdown() {
    ShutdownImpl(false);
}

// DllMain fallback: if the engine did not call game_export_t::Shutdown first,
// flush without waiting for the worker thread exit (which needs the loader
// lock held by DllMain).
extern "C" void ServerDemo_ShutdownDetach() {
    ShutdownImpl(true);
}
