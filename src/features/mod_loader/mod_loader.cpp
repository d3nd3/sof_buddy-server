// Runtime WASM mod loader.
//
// Mods are loose folders under <userdir>/mods/<id>/ (mod.yaml + mod.wasm).
// Each mod runs in its own wasm3 runtime with bounded linear memory and a
// loop/time budget. The host exposes a flat C-style ABI through imports from
// module "buddy"; mods export mod_init / mod_event / mod_timer / mod_command.
// Deep engine patching remains in the core feature tree.

#include "mod_manifest.h"

#include "buddy_import.h"
#include "buddy_module.h"
#include "generated_detours.h"
#include "generated_engine_pointers.h"
#include "log.h"
#include "tick_gate.h"

#include <windows.h>

extern "C" {
#include "wasm3.h"
#include "m3_env.h"
}

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------
constexpr std::size_t kMaxMods = 32;
constexpr std::size_t kMaxWasmBytes = 4 * 1024 * 1024;
constexpr std::size_t kMaxStorageBytes = 2 * 1024 * 1024;
constexpr std::size_t kMaxStorageKeys = 256;
constexpr std::size_t kMaxStorageValue = 2048;
constexpr std::size_t kMaxMessageBytes = 1024;
constexpr int kMaxTimersPerMod = 64;
constexpr int kMaxCommandsPerMod = 32;
constexpr int kMaxErrorsBeforeSuspend = 8;
constexpr uint64_t kMinTimerMs = 50;
constexpr uint64_t kTimerMaxMs = 7ull * 24ull * 60ull * 60ull * 1000ull;
constexpr uint64_t kCallbackBudgetMs = 2;
constexpr uint64_t kCommandBudgetMs = 10;
constexpr uint64_t kLoadBudgetMs = 750;
constexpr uint64_t kTickBudgetMs = 5;
constexpr uint64_t kStorageFlushIntervalMs = 10000;
constexpr uint32_t kRuntimeStackBytes = 64 * 1024;
constexpr std::size_t kPlayerInfoSize = 48;  // handle,slot,team,health,name[32]

// Engine cvar_t layout shared by all server features.
constexpr unsigned kCvarStringOfs = 0x04;
constexpr unsigned kCvarValueOfs = 0x18;
constexpr int kCvarFlagArchive = 1;

// game_export_t offsets verified in docs/game_import_t.md.
constexpr unsigned kExportEdictsOfs = 0x60;
constexpr unsigned kExportEdictSizeOfs = 0x64;
constexpr unsigned kExportMaxEdictsOfs = 0x6C;

// gclient_t / edict_t offsets verified in existing features.
constexpr unsigned kEdictClientOfs = 0x74;
constexpr unsigned kEdictInuseOfs = 0x78;
constexpr unsigned kClientUserinfoOfs = 0xCC;
constexpr unsigned kClientNetnameOfs = 0x2CC;
constexpr unsigned kClientHealthOfs = 0x2FC;
constexpr unsigned kClientTeamOfs = 0x324;
constexpr unsigned kClientMinBytes = 0x340;
constexpr unsigned kClientStatsOfs = 164;
constexpr unsigned kClientStatLayouts = 9;
constexpr int kSvcLayout = 2;

enum Perm : unsigned {
    PERM_LOG = 1u << 0,
    PERM_PRINT = 1u << 1,
    PERM_CVAR = 1u << 2,
    PERM_EVENTS = 1u << 3,
    PERM_TIMERS = 1u << 4,
    PERM_STORAGE = 1u << 5,
    PERM_COMMANDS = 1u << 6,
    PERM_ENTITIES = 1u << 7,
    PERM_STUFFTEXT = 1u << 8,
};
constexpr unsigned kAllPerms =
    PERM_LOG | PERM_PRINT | PERM_CVAR | PERM_EVENTS | PERM_TIMERS |
    PERM_STORAGE | PERM_COMMANDS | PERM_ENTITIES | PERM_STUFFTEXT;

enum class EventId : int {
    ServerTick = 0,
    GameLoaded,
    ClientBegin,
    ClientDisconnect,
    ClientUserinfo,
    PlayerSpawn,
    PlayerDie,
    FlagTouch,
    Count
};

const char* const kEventNames[static_cast<int>(EventId::Count)] = {
    "server_tick",
    "game_loaded",
    "client_begin",
    "client_disconnect",
    "client_userinfo",
    "player_spawn",
    "player_die",
    "flag_touch",
};

struct ModCvar {
    std::string key;
    void* cv = nullptr;
    char* originalString = nullptr;  // engine string displaced by ownString
    char* ownString = nullptr;       // Z_Malloc'd string currently installed
};

struct Mod {
    mods::ModManifest manifest;
    std::string dir;
    std::string error;
    bool enabled = false;
    bool loaded = false;
    bool suspended = false;
    unsigned permissions = kAllPerms;

    std::vector<ModCvar> cvars;
    std::map<std::string, std::string> storage;
    bool storageDirty = false;
    bool storageErrorLogged = false;

    std::vector<uint8_t> wasmBytes;
    IM3Environment env = nullptr;
    IM3Runtime runtime = nullptr;
    IM3Module module = nullptr;
    IM3Function fnInit = nullptr;
    IM3Function fnShutdown = nullptr;
    IM3Function fnEvent = nullptr;
    IM3Function fnTimer = nullptr;
    IM3Function fnCommand = nullptr;

    uint32_t eventMask = 0;
    int timerCount = 0;
    int errorCount = 0;
    int nextCommandId = 0;
};

struct TimerEntry {
    Mod* mod = nullptr;
    uint32_t callbackId = 0;
    uint64_t nextMs = 0;
    uint64_t intervalMs = 0;
    bool cancelled = false;
};

struct CommandBinding {
    Mod* mod = nullptr;
    std::string name;
    uint32_t id = 0;
};

struct HudSlot {
    Mod* owner = nullptr;
    std::string layout;
    void* edict = nullptr;
    bool dirty = false;
};

// ---------------------------------------------------------------------------
// Runtime state
// ---------------------------------------------------------------------------
bool g_initialized = false;
bool g_commandsRegistered = false;
bool g_detaching = false;
void* g_ge = nullptr;
void* g_cvEnabled = nullptr;
void* g_cvDir = nullptr;
std::string g_storeDir;

std::vector<std::unique_ptr<Mod>> g_mods;
std::map<uint64_t, TimerEntry> g_timers;
std::vector<CommandBinding> g_commands;
HudSlot g_hudSlots[64];
std::unordered_map<std::string, void*> g_cvarCache;
uint64_t g_nextHandle = 1;
uint64_t g_lastFlushMs = 0;
uint64_t g_tickCount = 0;

// Active in-call context for host imports.
Mod* g_hostMod = nullptr;
Mod* g_currentEventMod = nullptr;
std::string g_currentEventString;
bool g_hasCurrentEventString = false;
Mod* g_currentCommandMod = nullptr;
std::vector<std::string> g_currentCommandArgs;
uint64_t g_budgetDeadlineMs = UINT64_MAX;

// Hooked into the vendored wasm3 interpreter (see m3_exec.h).
extern "C" {
uint32_t sb_mod_yield_count = 0;

const void* sb_mod_check_budget(void) {
    sb_mod_yield_count = 0;
    if (GetTickCount64() > g_budgetDeadlineMs)
        return "script time budget exceeded";
    return nullptr;
}
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
bool SafeRead(const void* ptr, std::size_t size) {
    if (!ptr || size == 0)
        return false;
    auto addr = reinterpret_cast<uintptr_t>(ptr);
    if (addr < 0x10000 || addr > 0x7FFFFFFFu)
        return false;
    if (addr + size < addr || addr + size > 0x7FFFFFFFu)
        return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT)
        return false;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return false;
    const auto end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return addr + size <= end;
}

bool IsExecutable(const void* ptr) {
    if (!ptr)
        return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT)
        return false;
    const DWORD exec = PAGE_EXECUTE | PAGE_EXECUTE_READ |
                       PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & exec) != 0;
}

std::string JoinPath(const std::string& a, const std::string& b) {
    if (a.empty())
        return b;
    if (b.empty())
        return a;
    char last = a.back();
    if (last == '/' || last == '\\')
        return a + b;
    return a + "/" + b;
}

bool IsAbsolutePath(const std::string& p) {
    if (p.empty())
        return false;
    if (p[0] == '/' || p[0] == '\\')
        return true;
    return p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':';
}

bool IsDir(const std::string& path) {
    DWORD attr = GetFileAttributesA(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool FileExists(const std::string& path) {
    DWORD attr = GetFileAttributesA(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool EnsureDirTree(const std::string& path) {
    if (path.empty())
        return false;
    if (IsDir(path))
        return true;
    std::string current;
    std::size_t i = 0;
    if (IsAbsolutePath(path)) {
        if (path.size() >= 3 && path[1] == ':') {
            current = path.substr(0, 2);
            i = 2;
        } else if (path[0] == '/' || path[0] == '\\') {
            current = path.substr(0, 1);
            i = 1;
        }
    }
    while (i < path.size()) {
        while (i < path.size() && (path[i] == '/' || path[i] == '\\'))
            ++i;
        if (i >= path.size())
            break;
        std::size_t start = i;
        while (i < path.size() && path[i] != '/' && path[i] != '\\')
            ++i;
        std::string part = path.substr(start, i - start);
        if (part.empty())
            continue;
        if (!current.empty() && current.back() != '/' && current.back() != '\\')
            current += "/";
        current += part;
        if (!IsDir(current)) {
            if (!CreateDirectoryA(current.c_str(), nullptr)) {
                DWORD err = GetLastError();
                if (err != ERROR_ALREADY_EXISTS)
                    return false;
            }
        }
    }
    return IsDir(path);
}

bool ReadFileBytes(const std::string& path, std::size_t maxBytes, std::vector<uint8_t>& out,
                   std::string& err) {
    out.clear();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        err = "cannot open " + path;
        return false;
    }
    uint8_t buf[8192];
    while (true) {
        std::size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n > 0) {
            if (out.size() + n > maxBytes) {
                std::fclose(f);
                err = "file is larger than the allowed limit";
                return false;
            }
            out.insert(out.end(), buf, buf + n);
        }
        if (n < sizeof(buf))
            break;
    }
    bool bad = std::ferror(f) != 0;
    std::fclose(f);
    if (bad) {
        err = "error reading " + path;
        return false;
    }
    return true;
}

bool ReadFileText(const std::string& path, std::size_t maxBytes, std::string& out, std::string& err) {
    out.clear();
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(path, maxBytes, bytes, err))
        return false;
    out.assign(bytes.begin(), bytes.end());
    return true;
}

const char* ReadCvarString(void* cv, const char* fallback) {
    if (!cv || !SafeRead(static_cast<char*>(cv) + kCvarStringOfs, sizeof(char*)))
        return fallback;
    char* s = *reinterpret_cast<char* const*>(static_cast<char*>(cv) + kCvarStringOfs);
    if (!s || !SafeRead(s, 1))
        return fallback;
    return s;
}

bool ModsEnabled() {
    if (!g_cvEnabled)
        return true;
    if (!SafeRead(static_cast<char*>(g_cvEnabled) + kCvarValueOfs, sizeof(float)))
        return true;
    return *reinterpret_cast<const float*>(static_cast<char*>(g_cvEnabled) + kCvarValueOfs) != 0.0f;
}

std::string ModsDirSetting() {
    const char* s = ReadCvarString(g_cvDir, "mods");
    return (s && s[0]) ? std::string(s) : std::string("mods");
}

std::string UserDir() {
    const char* s = Buddy_FS_Userdir();
    return (s && s[0]) ? std::string(s) : std::string(".");
}

std::string ModsRoot() {
    std::string dir = ModsDirSetting();
    if (IsAbsolutePath(dir))
        return dir;
    return JoinPath(UserDir(), dir);
}

uint64_t NextHandle() {
    uint64_t h = g_nextHandle++;
    if (g_nextHandle == 0)
        g_nextHandle = 1;
    return h;
}

unsigned PermissionsFromManifest(const mods::ModManifest& mf) {
    if (!mf.permissions_declared)
        return kAllPerms;
    unsigned mask = 0;
    for (const auto& p : mf.permissions) {
        if (p == "log") mask |= PERM_LOG;
        else if (p == "print") mask |= PERM_PRINT;
        else if (p == "cvar") mask |= PERM_CVAR;
        else if (p == "events") mask |= PERM_EVENTS;
        else if (p == "timers") mask |= PERM_TIMERS;
        else if (p == "storage") mask |= PERM_STORAGE;
        else if (p == "commands") mask |= PERM_COMMANDS;
        else if (p == "entities") mask |= PERM_ENTITIES;
        else if (p == "stufftext") mask |= PERM_STUFFTEXT;
    }
    return mask;
}

std::string CvarTokenEncode(const std::string& s) {
    // Every non-alphanumeric byte becomes _hh. Encoded strings can never
    // contain "__", making it an unambiguous id/key delimiter.
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c)) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
            out.push_back(hex[(c >> 4) & 0xF]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

std::string CvarFullName(const std::string& modId, const std::string& key) {
    return std::string("_sofm_") + CvarTokenEncode(modId) + "__" + CvarTokenEncode(key);
}

bool StorageKeyValid(const std::string& key) {
    if (key.empty() || key.size() > 64)
        return false;
    for (char c : key) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.'))
            return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Error handling / logging
// ---------------------------------------------------------------------------
void SanitizeAndLog(const char* modId, const char* what, const char* msg) {
    char buf[512];
    std::size_t n = 0;
    if (msg) {
        for (; *msg && n + 1 < sizeof(buf); ++msg) {
            char c = *msg;
            if (c == '\n' || c == '\r' || c == '\t')
                c = ' ';
            buf[n++] = c;
        }
    }
    buf[n] = '\0';
    PrintOut(PRINT_BAD, "[mods] %s: %s: %s\n", modId ? modId : "?",
             what ? what : "error", buf);
}

void ReportWasmError(Mod* m, const char* what, M3Result result) {
    if (!m)
        return;
    if (m->errorCount < kMaxErrorsBeforeSuspend)
        SanitizeAndLog(m->manifest.id.c_str(), what,
                       result ? static_cast<const char*>(result) : "error");
    ++m->errorCount;
    if (m->errorCount == kMaxErrorsBeforeSuspend) {
        m->suspended = true;
        PrintOut(PRINT_BAD, "[mods] %s: suspended after %d runtime errors\n",
                 m->manifest.id.c_str(), m->errorCount);
    }
}

void LogInfo(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void LogInfo(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    PrintOut(PRINT_LOG, "%s\n", buf);
}

// ---------------------------------------------------------------------------
// Storage
// ---------------------------------------------------------------------------
std::string PercentEncode(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (std::isalnum(c) || c == '_' || c == '-' || c == '.' || c == ',' ||
            c == ':' || c == '/' || c == ' ') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0xF]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool PercentDecode(const std::string& in, std::string& out) {
    out.clear();
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '%') {
            if (i + 2 >= in.size())
                return false;
            int hi = HexVal(in[i + 1]);
            int lo = HexVal(in[i + 2]);
            if (hi < 0 || lo < 0)
                return false;
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            out.push_back(c);
        }
    }
    return true;
}

std::string StoragePath(const Mod* m) {
    return JoinPath(g_storeDir, m->manifest.id + ".cfg");
}

void LoadStorage(Mod* m) {
    m->storage.clear();
    std::string path = StoragePath(m);
    if (!FileExists(path))
        return;
    std::string text, err;
    if (!ReadFileText(path, kMaxStorageBytes, text, err)) {
        SanitizeAndLog(m->manifest.id.c_str(), "storage", err.c_str());
        return;
    }
    std::size_t start = 0;
    while (start <= text.size() && m->storage.size() < kMaxStorageKeys) {
        std::size_t end = text.find('\n', start);
        if (end == std::string::npos)
            end = text.size();
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty() && line[0] != '#') {
            std::size_t eq = line.find('=');
            if (eq != std::string::npos) {
                std::string key = line.substr(0, eq);
                std::string val;
                if (StorageKeyValid(key) && PercentDecode(line.substr(eq + 1), val) &&
                    val.size() <= kMaxStorageValue) {
                    m->storage[key] = val;
                }
            }
        }
        if (end == text.size())
            break;
        start = end + 1;
    }
}

bool FlushStorage(Mod* m, bool logErrors) {
    if (!m || !m->storageDirty)
        return true;
    if (!EnsureDirTree(g_storeDir)) {
        if (logErrors && !m->storageErrorLogged) {
            m->storageErrorLogged = true;
            SanitizeAndLog(m->manifest.id.c_str(), "storage",
                           ("cannot create directory " + g_storeDir).c_str());
        }
        return false;
    }
    std::string path = StoragePath(m);
    std::string tmp = path + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
        if (logErrors && !m->storageErrorLogged) {
            m->storageErrorLogged = true;
            SanitizeAndLog(m->manifest.id.c_str(), "storage",
                           ("cannot write " + tmp).c_str());
        }
        return false;
    }
    bool ok = true;
    for (const auto& kv : m->storage) {
        std::string line = kv.first + "=" + PercentEncode(kv.second) + "\n";
        if (std::fwrite(line.data(), 1, line.size(), f) != line.size()) {
            ok = false;
            break;
        }
    }
    if (std::fclose(f) != 0)
        ok = false;
    if (!ok) {
        std::remove(tmp.c_str());
        return false;
    }
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::remove(tmp.c_str());
        if (logErrors && !m->storageErrorLogged) {
            m->storageErrorLogged = true;
            SanitizeAndLog(m->manifest.id.c_str(), "storage",
                           ("cannot replace " + path).c_str());
        }
        return false;
    }
    m->storageDirty = false;
    return true;
}

// ---------------------------------------------------------------------------
// Engine helpers (cvars, entities, console)
// ---------------------------------------------------------------------------
bool EnsureModCvars(Mod* m, bool allowCreate, std::string& err) {
    for (const auto& decl : m->manifest.cvars) {
        std::string full = CvarFullName(m->manifest.id, decl.key);
        void* cv = nullptr;
        auto it = g_cvarCache.find(full);
        if (it != g_cvarCache.end()) {
            cv = it->second;
        } else if (allowCreate) {
            const char* def = decl.default_value.empty() ? "0" : decl.default_value.c_str();
            cv = Buddy_GetEngineCvar(full.c_str(), def, decl.flags, nullptr);
            if (!cv) {
                err = "could not register cvar " + full;
                return false;
            }
            g_cvarCache[full] = cv;
        } else {
            err = "cvar '" + decl.key + "' is new in this reload; restart the server to register it";
            return false;
        }
        if (!cv || !SafeRead(static_cast<char*>(cv) + kCvarValueOfs, sizeof(float))) {
            err = "cvar storage unavailable for " + full;
            return false;
        }
        ModCvar mc;
        mc.key = decl.key;
        mc.cv = cv;
        mc.originalString = *reinterpret_cast<char**>(static_cast<char*>(cv) + kCvarStringOfs);
        m->cvars.push_back(mc);
    }
    return true;
}

bool WriteModCvar(ModCvar& c, double value) {
    if (!c.cv || !SafeRead(static_cast<char*>(c.cv) + kCvarValueOfs, sizeof(float)))
        return false;
    char* base = static_cast<char*>(c.cv);
    char text[64];
    std::snprintf(text, sizeof(text), "%.6g", value);
    char* cur = *reinterpret_cast<char**>(base + kCvarStringOfs);

    if (c.ownString && cur == c.ownString) {
        // replacing our own string below
    } else if (cur != c.originalString) {
        c.ownString = nullptr;
        if (c.originalString && c.originalString != cur && detour_Z_Free_Call::oZ_Free_Call)
            SOF_EP_Z_Free_Call(c.originalString);
        c.originalString = cur;
    }

    char* fresh = nullptr;
    if (detour_Z_Malloc_Call::oZ_Malloc_Call) {
        void* mem = SOF_EP_Z_Malloc_Call(static_cast<int>(std::strlen(text) + 1));
        if (mem) {
            std::memcpy(mem, text, std::strlen(text) + 1);
            fresh = static_cast<char*>(mem);
        }
    }
    char* oldOwn = (c.ownString && cur == c.ownString) ? c.ownString : nullptr;
    *reinterpret_cast<volatile float*>(base + kCvarValueOfs) = static_cast<float>(value);
    if (fresh) {
        *reinterpret_cast<char* volatile*>(base + kCvarStringOfs) = fresh;
        c.ownString = fresh;
    }
    if (oldOwn && detour_Z_Free_Call::oZ_Free_Call)
        SOF_EP_Z_Free_Call(oldOwn);
    return true;
}

void ReleaseModCvars(Mod* m) {
    if (!m)
        return;
    for (auto& mc : m->cvars) {
        if (!mc.cv || !SafeRead(static_cast<char*>(mc.cv) + kCvarStringOfs, sizeof(char*)))
            continue;
        char** slot = reinterpret_cast<char**>(static_cast<char*>(mc.cv) + kCvarStringOfs);
        char* cur = *slot;
        if (mc.ownString && cur == mc.ownString) {
            *reinterpret_cast<char* volatile*>(static_cast<char*>(mc.cv) + kCvarStringOfs) =
                mc.originalString;
            if (!g_detaching && detour_Z_Free_Call::oZ_Free_Call)
                SOF_EP_Z_Free_Call(mc.ownString);
        } else if (mc.ownString) {
            if (!g_detaching && mc.originalString && mc.originalString != cur &&
                detour_Z_Free_Call::oZ_Free_Call)
                SOF_EP_Z_Free_Call(mc.originalString);
        }
        mc.ownString = nullptr;
        mc.originalString = nullptr;
    }
    m->cvars.clear();
}

ModCvar* FindModCvar(Mod* m, const std::string& key) {
    if (!m)
        return nullptr;
    for (auto& c : m->cvars) {
        if (c.key == key)
            return &c;
    }
    return nullptr;
}

struct ArrayInfo {
    char* edicts = nullptr;
    int stride = 0;
    int maxEdicts = 0;
};

bool ReadArrayInfo(ArrayInfo& out) {
    out = {};
    if (!g_ge || !SafeRead(static_cast<char*>(g_ge) + kExportEdictsOfs, 16))
        return false;
    char* edicts = *reinterpret_cast<char* const*>(static_cast<char*>(g_ge) + kExportEdictsOfs);
    int stride = *reinterpret_cast<const int*>(static_cast<char*>(g_ge) + kExportEdictSizeOfs);
    int maxEdicts = *reinterpret_cast<const int*>(static_cast<char*>(g_ge) + kExportMaxEdictsOfs);
    if (!edicts || !SafeRead(edicts, 0x80) || stride < 0x100 || stride > 0x10000 ||
        maxEdicts < 1 || maxEdicts > 4096)
        return false;
    out.edicts = edicts;
    out.stride = stride;
    out.maxEdicts = maxEdicts;
    return true;
}

bool ResolvePlayerHandle(uint32_t handle, void** entOut, char** clientOut) {
    void* p = reinterpret_cast<void*>(static_cast<uintptr_t>(handle));
    ArrayInfo ai;
    if (!p || !ReadArrayInfo(ai))
        return false;
    auto base = reinterpret_cast<uintptr_t>(ai.edicts);
    auto addr = reinterpret_cast<uintptr_t>(p);
    if (addr < base)
        return false;
    std::size_t off = static_cast<std::size_t>(addr - base);
    if (off % static_cast<std::size_t>(ai.stride) != 0)
        return false;
    std::size_t index = off / static_cast<std::size_t>(ai.stride);
    if (index == 0 || index >= static_cast<std::size_t>(ai.maxEdicts))
        return false;
    if (!SafeRead(p, 0x80))
        return false;
    int inuse = *reinterpret_cast<const int*>(static_cast<char*>(p) + kEdictInuseOfs);
    if (!inuse)
        return false;
    void* client = *reinterpret_cast<void* const*>(static_cast<char*>(p) + kEdictClientOfs);
    if (!client || !SafeRead(client, kClientMinBytes))
        return false;
    *entOut = p;
    *clientOut = static_cast<char*>(client);
    return true;
}

void CopySafeCString(const char* p, char* out, std::size_t cap, std::size_t* outLen = nullptr) {
    if (!out || cap == 0)
        return;
    std::size_t n = 0;
    for (std::size_t i = 0; i + 1 < cap; ++i) {
        if (!SafeRead(p + i, 1))
            break;
        char c = p[i];
        if (!c)
            break;
        out[n++] = c;
    }
    out[n] = '\0';
    if (outLen)
        *outLen = n;
}

void CopyClientString(char* client, unsigned offset, char* out, std::size_t cap,
                      std::size_t* outLen = nullptr) {
    CopySafeCString(client + offset, out, cap, outLen);
}

bool InfoValueForKeyC(const char* userinfo, const char* key, char* out, std::size_t cap,
                      std::size_t* outLen = nullptr) {
    if (!out || cap == 0 || !userinfo || !key)
        return false;
    out[0] = '\0';
    std::size_t i = 0;
    while (userinfo[i]) {
        if (userinfo[i] != '\\') {
            ++i;
            continue;
        }
        ++i;
        std::size_t ks = i;
        while (userinfo[i] && userinfo[i] != '\\')
            ++i;
        std::size_t klen = i - ks;
        if (!userinfo[i])
            break;
        ++i;
        std::size_t vs = i;
        while (userinfo[i] && userinfo[i] != '\\')
            ++i;
        std::size_t vlen = i - vs;
        if (klen == std::strlen(key)) {
            bool eq = true;
            for (std::size_t j = 0; j < klen; ++j) {
                if (std::tolower(static_cast<unsigned char>(userinfo[ks + j])) !=
                    std::tolower(static_cast<unsigned char>(key[j]))) {
                    eq = false;
                    break;
                }
            }
            if (eq) {
                std::size_t copy = vlen < cap - 1 ? vlen : cap - 1;
                std::memcpy(out, userinfo + vs, copy);
                out[copy] = '\0';
                if (outLen)
                    *outLen = copy;
                return true;
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// HUD layout helper (svc_layout + STAT_LAYOUTS)
// ---------------------------------------------------------------------------
void SendHudLayout(void* ent, const char* layout) {
    if (!ent || !layout || !layout[0] || !Buddy_GetGameImport())
        return;
    Buddy_WriteByte(kSvcLayout);
    Buddy_WriteString(layout);
    Buddy_Unicast(ent, 1);
}

void ClearHudSlot(int slot, bool sendEmpty) {
    if (slot < 0 || slot >= 64)
        return;
    HudSlot& h = g_hudSlots[slot];
    if (sendEmpty && !g_detaching && h.edict && h.layout[0]) {
        ArrayInfo ai;
        if (ReadArrayInfo(ai)) {
            void* ent = ai.edicts + static_cast<std::size_t>(slot + 1) * static_cast<std::size_t>(ai.stride);
            if (SafeRead(ent, 0x80) && *reinterpret_cast<const int*>(static_cast<char*>(ent) + kEdictInuseOfs)) {
                Buddy_WriteByte(kSvcLayout);
                Buddy_WriteString("");
                Buddy_Unicast(ent, 1);
            }
        }
    }
    h.owner = nullptr;
    h.layout.clear();
    h.edict = nullptr;
    h.dirty = false;
}

void ClearHudForMod(Mod* m) {
    for (int i = 0; i < 64; ++i) {
        if (g_hudSlots[i].owner == m)
            ClearHudSlot(i, true);
    }
}

void ApplyHud() {
    if (!ModsEnabled())
        return;
    ArrayInfo ai;
    if (!ReadArrayInfo(ai))
        return;
    for (int slot = 0; slot < 64; ++slot) {
        HudSlot& h = g_hudSlots[slot];
        if (!h.owner || !h.owner->loaded || h.owner->suspended || h.layout.empty())
            continue;
        char* ent = ai.edicts + static_cast<std::size_t>(slot + 1) * static_cast<std::size_t>(ai.stride);
        if (!SafeRead(ent, 0x80))
            continue;
        if (!*reinterpret_cast<const int*>(ent + kEdictInuseOfs))
            continue;
        void* client = *reinterpret_cast<void* const*>(ent + kEdictClientOfs);
        if (!client || !SafeRead(client, kClientStatsOfs + (kClientStatLayouts + 1) * 2u))
            continue;
        if (h.edict != ent) {
            h.edict = ent;
            h.dirty = true;
        }
        if (h.dirty) {
            SendHudLayout(ent, h.layout.c_str());
            h.dirty = false;
        }
        short* stats = reinterpret_cast<short*>(static_cast<char*>(client) + kClientStatsOfs);
        stats[kClientStatLayouts] = static_cast<short>(stats[kClientStatLayouts] | 1);
    }
}

// ---------------------------------------------------------------------------
// wasm3 helpers and host imports
// ---------------------------------------------------------------------------
bool GuestRange(IM3Runtime runtime, void* mem, uint32_t ptr, uint32_t len, void** out) {
    if (!out)
        return false;
    if (len == 0) {
        *out = nullptr;
        return true;
    }
    if (!mem || ptr == 0)
        return false;
    uint32_t size = m3_GetMemorySize(runtime);
    if (size == 0 || ptr > size || len > size - ptr)
        return false;
    *out = static_cast<uint8_t*>(mem) + ptr;
    return true;
}

bool ReadGuestString(IM3Runtime runtime, void* mem, uint32_t ptr, uint32_t len,
                     std::size_t maxLen, std::string& out) {
    if (len > maxLen)
        return false;
    void* p = nullptr;
    if (!GuestRange(runtime, mem, ptr, len, &p))
        return false;
    out.assign(static_cast<const char*>(p), len);
    return true;
}

// Writes up to cap bytes and returns the full source length, or -2 on a bad
// destination pointer. ptr=0/cap=0 is a size query.
int32_t WriteGuestOut(IM3Runtime runtime, void* mem, uint32_t ptr, uint32_t cap,
                      const char* data, std::size_t len) {
    uint32_t copy = len > cap ? cap : static_cast<uint32_t>(len);
    if (copy > 0) {
        void* dst = nullptr;
        if (!GuestRange(runtime, mem, ptr, copy, &dst))
            return -2;
        std::memcpy(dst, data, copy);
    }
    return static_cast<int32_t>(len);
}

Mod* HostMod(IM3Runtime runtime) {
    return static_cast<Mod*>(m3_GetUserData(runtime));
}

bool HasPerm(Mod* m, unsigned perm) {
    return m && (m->permissions & perm) == perm;
}

static m3ApiRawFunction(host_log) {
    m3ApiGetArg(uint32_t, ptr)
    m3ApiGetArg(uint32_t, len)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_LOG))
        m3ApiTrap("permission denied: log");
    std::string msg;
    if (!ReadGuestString(runtime, _mem, ptr, len, kMaxMessageBytes, msg))
        m3ApiTrap("invalid message pointer");
    PrintOut(PRINT_LOG, "[mod:%s] %s\n", m->manifest.id.c_str(), msg.c_str());
    m3ApiSuccess();
}

static m3ApiRawFunction(host_server_print) {
    m3ApiGetArg(uint32_t, ptr)
    m3ApiGetArg(uint32_t, len)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_PRINT))
        m3ApiTrap("permission denied: print");
    std::string msg;
    if (!ReadGuestString(runtime, _mem, ptr, len, kMaxMessageBytes, msg))
        m3ApiTrap("invalid message pointer");
    Buddy_DebugPrintf("[mod:%s] %s", m->manifest.id.c_str(), msg.c_str());
    m3ApiSuccess();
}

static m3ApiRawFunction(host_broadcast) {
    m3ApiGetArg(uint32_t, level)
    m3ApiGetArg(uint32_t, ptr)
    m3ApiGetArg(uint32_t, len)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_PRINT))
        m3ApiTrap("permission denied: print");
    if (level > 7)
        level = 7;
    std::string msg;
    if (!ReadGuestString(runtime, _mem, ptr, len, kMaxMessageBytes, msg))
        m3ApiTrap("invalid message pointer");
    Buddy_BroadcastPrintf(static_cast<int>(level), "%s", msg.c_str());
    m3ApiSuccess();
}

static m3ApiRawFunction(host_client_print) {
    m3ApiGetArg(uint32_t, handle)
    m3ApiGetArg(uint32_t, level)
    m3ApiGetArg(uint32_t, ptr)
    m3ApiGetArg(uint32_t, len)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_PRINT))
        m3ApiTrap("permission denied: print");
    void* ent = nullptr;
    char* client = nullptr;
    if (!ResolvePlayerHandle(handle, &ent, &client))
        m3ApiTrap("invalid player handle");
    if (level > 7)
        level = 7;
    std::string msg;
    if (!ReadGuestString(runtime, _mem, ptr, len, kMaxMessageBytes, msg))
        m3ApiTrap("invalid message pointer");
    Buddy_ClientPrintf(ent, static_cast<int>(level), "%s", msg.c_str());
    m3ApiSuccess();
}

static m3ApiRawFunction(host_center_print) {
    m3ApiGetArg(uint32_t, handle)
    m3ApiGetArg(uint32_t, ptr)
    m3ApiGetArg(uint32_t, len)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_PRINT))
        m3ApiTrap("permission denied: print");
    void* ent = nullptr;
    char* client = nullptr;
    if (!ResolvePlayerHandle(handle, &ent, &client))
        m3ApiTrap("invalid player handle");
    std::string msg;
    if (!ReadGuestString(runtime, _mem, ptr, len, kMaxMessageBytes, msg))
        m3ApiTrap("invalid message pointer");
    Buddy_CenterPrintf(ent, "%s", msg.c_str());
    m3ApiSuccess();
}

static m3ApiRawFunction(host_stufftext) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, handle)
    m3ApiGetArg(uint32_t, ptr)
    m3ApiGetArg(uint32_t, len)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_STUFFTEXT))
        m3ApiTrap("permission denied: stufftext");
    void* ent = nullptr;
    char* client = nullptr;
    if (!ResolvePlayerHandle(handle, &ent, &client))
        m3ApiTrap("invalid player handle");
    std::string text;
    if (!ReadGuestString(runtime, _mem, ptr, len, kMaxMessageBytes, text))
        m3ApiTrap("invalid text pointer");
    if (text.empty() || text.find('\0') != std::string::npos)
        m3ApiTrap("text must be 1-1024 bytes with no NUL");
    m3ApiReturn(Buddy_StuffText(ent, text.c_str()) ? 1 : 0);
}

static m3ApiRawFunction(host_stufftext_all) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, ptr)
    m3ApiGetArg(uint32_t, len)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_STUFFTEXT))
        m3ApiTrap("permission denied: stufftext");
    std::string text;
    if (!ReadGuestString(runtime, _mem, ptr, len, kMaxMessageBytes, text))
        m3ApiTrap("invalid text pointer");
    if (text.empty() || text.find('\0') != std::string::npos)
        m3ApiTrap("text must be 1-1024 bytes with no NUL");
    ArrayInfo ai;
    int maxClients = static_cast<int>(Buddy_GetCvarValue("maxclients", 4.0f));
    if (maxClients < 1) maxClients = 4;
    if (maxClients > 64) maxClients = 64;
    int delivered = 0;
    if (ReadArrayInfo(ai)) {
        for (int slot = 1; slot <= maxClients && slot < ai.maxEdicts; ++slot) {
            char* ent = ai.edicts + static_cast<std::size_t>(slot) * static_cast<std::size_t>(ai.stride);
            if (!SafeRead(ent, 0x80))
                continue;
            int inuse = *reinterpret_cast<const int*>(ent + kEdictInuseOfs);
            void* client = *reinterpret_cast<void* const*>(ent + kEdictClientOfs);
            if (!inuse || !client || !SafeRead(client, kClientMinBytes))
                continue;
            if (Buddy_StuffText(ent, text.c_str()))
                ++delivered;
        }
    }
    m3ApiReturn(delivered);
}

static m3ApiRawFunction(host_players) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, outPtr)
    m3ApiGetArg(uint32_t, outCap)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_ENTITIES))
        m3ApiTrap("permission denied: entities");
    ArrayInfo ai;
    int total = 0;
    std::vector<uint8_t> records;
    if (ReadArrayInfo(ai)) {
        int maxClients = static_cast<int>(Buddy_GetCvarValue("maxclients", 4.0f));
        if (maxClients < 1) maxClients = 4;
        if (maxClients > 64) maxClients = 64;
        for (int slot = 1; slot <= maxClients && slot < ai.maxEdicts; ++slot) {
            char* ent = ai.edicts + static_cast<std::size_t>(slot) * static_cast<std::size_t>(ai.stride);
            if (!SafeRead(ent, 0x80))
                continue;
            int inuse = *reinterpret_cast<const int*>(ent + kEdictInuseOfs);
            void* clientPtr = *reinterpret_cast<void* const*>(ent + kEdictClientOfs);
            if (!inuse || !clientPtr || !SafeRead(clientPtr, kClientMinBytes))
                continue;
            char* client = static_cast<char*>(clientPtr);
            uint8_t rec[kPlayerInfoSize] = {};
            uint32_t h = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ent));
            int32_t slotIdx = slot - 1;
            int32_t team = *reinterpret_cast<const int*>(client + kClientTeamOfs);
            int32_t health = *reinterpret_cast<const int*>(client + kClientHealthOfs);
            char name[32] = {};
            std::size_t nameLen = 0;
            CopyClientString(client, kClientNetnameOfs, name, sizeof(name), &nameLen);
            std::memcpy(rec + 0, &h, 4);
            std::memcpy(rec + 4, &slotIdx, 4);
            std::memcpy(rec + 8, &team, 4);
            std::memcpy(rec + 12, &health, 4);
            std::memcpy(rec + 16, name, sizeof(name));
            ++total;
            if (records.size() * kPlayerInfoSize < outCap)
                records.insert(records.end(), rec, rec + kPlayerInfoSize);
        }
    }
    if (!records.empty() && outPtr != 0) {
        void* dst = nullptr;
        if (!GuestRange(runtime, _mem, outPtr, static_cast<uint32_t>(records.size()), &dst))
            m3ApiTrap("invalid output buffer");
        std::memcpy(dst, records.data(), records.size());
    }
    m3ApiReturn(total);
}

static m3ApiRawFunction(host_client_name) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, handle)
    m3ApiGetArg(uint32_t, outPtr)
    m3ApiGetArg(uint32_t, outCap)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_ENTITIES))
        m3ApiTrap("permission denied: entities");
    void* ent = nullptr;
    char* client = nullptr;
    if (!ResolvePlayerHandle(handle, &ent, &client))
        m3ApiTrap("invalid player handle");
    char name[64] = {};
    std::size_t len = 0;
    CopyClientString(client, kClientNetnameOfs, name, sizeof(name), &len);
    int32_t r = WriteGuestOut(runtime, _mem, outPtr, outCap, name, len);
    if (r == -2)
        m3ApiTrap("invalid output buffer");
    m3ApiReturn(r);
}

static m3ApiRawFunction(host_client_team) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, handle)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_ENTITIES))
        m3ApiTrap("permission denied: entities");
    void* ent = nullptr;
    char* client = nullptr;
    if (!ResolvePlayerHandle(handle, &ent, &client))
        m3ApiTrap("invalid player handle");
    m3ApiReturn(*reinterpret_cast<const int*>(client + kClientTeamOfs));
}

static m3ApiRawFunction(host_client_health) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, handle)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_ENTITIES))
        m3ApiTrap("permission denied: entities");
    void* ent = nullptr;
    char* client = nullptr;
    if (!ResolvePlayerHandle(handle, &ent, &client))
        m3ApiTrap("invalid player handle");
    m3ApiReturn(*reinterpret_cast<const int*>(client + kClientHealthOfs));
}

static m3ApiRawFunction(host_client_slot) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, handle)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_ENTITIES))
        m3ApiTrap("permission denied: entities");
    void* ent = nullptr;
    char* client = nullptr;
    if (!ResolvePlayerHandle(handle, &ent, &client))
        m3ApiTrap("invalid player handle");
    ArrayInfo ai;
    if (!ReadArrayInfo(ai))
        m3ApiTrap("game state is not ready");
    auto base = reinterpret_cast<uintptr_t>(ai.edicts);
    auto addr = reinterpret_cast<uintptr_t>(ent);
    std::size_t index = static_cast<std::size_t>(addr - base) / static_cast<std::size_t>(ai.stride);
    m3ApiReturn(static_cast<int32_t>(index) - 1);
}

static m3ApiRawFunction(host_client_userinfo) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, handle)
    m3ApiGetArg(uint32_t, keyPtr)
    m3ApiGetArg(uint32_t, keyLen)
    m3ApiGetArg(uint32_t, outPtr)
    m3ApiGetArg(uint32_t, outCap)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_ENTITIES))
        m3ApiTrap("permission denied: entities");
    void* ent = nullptr;
    char* client = nullptr;
    if (!ResolvePlayerHandle(handle, &ent, &client))
        m3ApiTrap("invalid player handle");
    std::string key;
    if (!ReadGuestString(runtime, _mem, keyPtr, keyLen, 64, key) || key.empty())
        m3ApiTrap("invalid userinfo key");
    char userinfo[1024] = {};
    CopyClientString(client, kClientUserinfoOfs, userinfo, sizeof(userinfo));
    char value[1024] = {};
    std::size_t valueLen = 0;
    if (!InfoValueForKeyC(userinfo, key.c_str(), value, sizeof(value), &valueLen))
        m3ApiReturn(-1);
    int32_t r = WriteGuestOut(runtime, _mem, outPtr, outCap, value, valueLen);
    if (r == -2)
        m3ApiTrap("invalid output buffer");
    m3ApiReturn(r);
}

static m3ApiRawFunction(host_hud) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, handle)
    m3ApiGetArg(uint32_t, ptr)
    m3ApiGetArg(uint32_t, len)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_PRINT))
        m3ApiTrap("permission denied: print");
    void* ent = nullptr;
    char* client = nullptr;
    if (!ResolvePlayerHandle(handle, &ent, &client))
        m3ApiTrap("invalid player handle");
    if (len > 1024)
        m3ApiTrap("hud layout exceeds 1024 bytes");
    std::string layout;
    if (len > 0 && !ReadGuestString(runtime, _mem, ptr, len, 1024, layout))
        m3ApiTrap("invalid hud layout pointer");
    ArrayInfo ai;
    if (!ReadArrayInfo(ai))
        m3ApiTrap("game state is not ready");
    auto base = reinterpret_cast<uintptr_t>(ai.edicts);
    auto addr = reinterpret_cast<uintptr_t>(ent);
    std::size_t index = (addr - base) / static_cast<std::size_t>(ai.stride);
    if (index == 0 || index > 64)
        m3ApiTrap("invalid player slot");
    int slot = static_cast<int>(index) - 1;
    if (len == 0) {
        ClearHudSlot(slot, true);
        m3ApiReturn(1);
    }
    HudSlot& h = g_hudSlots[slot];
    h.owner = m;
    h.layout = layout;
    h.edict = ent;
    h.dirty = true;
    SendHudLayout(ent, h.layout.c_str());
    h.dirty = false;
    m3ApiReturn(1);
}

static m3ApiRawFunction(host_player_origin) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, handle)
    m3ApiGetArg(uint32_t, outPtr)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_ENTITIES))
        m3ApiTrap("permission denied: entities");
    void* ent = nullptr;
    char* client = nullptr;
    if (!ResolvePlayerHandle(handle, &ent, &client))
        m3ApiTrap("invalid player handle");
    if (!SafeRead(static_cast<char*>(ent) + 4, 12))
        m3ApiTrap("player origin unavailable");
    void* dst = nullptr;
    if (!GuestRange(runtime, _mem, outPtr, 12, &dst))
        m3ApiTrap("invalid output buffer");
    std::memcpy(dst, static_cast<char*>(ent) + 4, 12);
    m3ApiReturn(1);
}

static m3ApiRawFunction(host_player_angles) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, handle)
    m3ApiGetArg(uint32_t, outPtr)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_ENTITIES))
        m3ApiTrap("permission denied: entities");
    void* ent = nullptr;
    char* client = nullptr;
    if (!ResolvePlayerHandle(handle, &ent, &client))
        m3ApiTrap("invalid player handle");
    if (!SafeRead(static_cast<char*>(ent) + 16, 12))
        m3ApiTrap("player angles unavailable");
    void* dst = nullptr;
    if (!GuestRange(runtime, _mem, outPtr, 12, &dst))
        m3ApiTrap("invalid output buffer");
    std::memcpy(dst, static_cast<char*>(ent) + 16, 12);
    m3ApiReturn(1);
}

static m3ApiRawFunction(host_cvar_get) {
    m3ApiReturnType(double)
    m3ApiGetArg(uint32_t, keyPtr)
    m3ApiGetArg(uint32_t, keyLen)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_CVAR))
        m3ApiTrap("permission denied: cvar");
    std::string key;
    if (!ReadGuestString(runtime, _mem, keyPtr, keyLen, 64, key))
        m3ApiTrap("invalid cvar key");
    ModCvar* c = FindModCvar(m, key);
    if (!c || !c->cv)
        m3ApiTrap("cvar is not declared in mod.yaml");
    m3ApiReturn(static_cast<double>(Buddy_ReadCvarValue(c->cv, 0.0f)));
}

static m3ApiRawFunction(host_cvar_set) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, keyPtr)
    m3ApiGetArg(uint32_t, keyLen)
    m3ApiGetArg(double, value)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_CVAR))
        m3ApiTrap("permission denied: cvar");
    std::string key;
    if (!ReadGuestString(runtime, _mem, keyPtr, keyLen, 64, key))
        m3ApiTrap("invalid cvar key");
    ModCvar* c = FindModCvar(m, key);
    if (!c || !c->cv)
        m3ApiTrap("cvar is not declared in mod.yaml");
    if (!(value == value) || value > 1e30 || value < -1e30)
        m3ApiTrap("cvar value is out of range");
    WriteModCvar(*c, value);
    m3ApiReturn(1);
}

static m3ApiRawFunction(host_engine_cvar) {
    m3ApiReturnType(double)
    m3ApiGetArg(uint32_t, namePtr)
    m3ApiGetArg(uint32_t, nameLen)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_CVAR))
        m3ApiTrap("permission denied: cvar");
    std::string name;
    if (!ReadGuestString(runtime, _mem, namePtr, nameLen, 96, name) || name.empty())
        m3ApiTrap("invalid engine cvar name");
    m3ApiReturn(static_cast<double>(Buddy_GetCvarValue(name.c_str(), 0.0f)));
}

static m3ApiRawFunction(host_storage_get) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, keyPtr)
    m3ApiGetArg(uint32_t, keyLen)
    m3ApiGetArg(uint32_t, outPtr)
    m3ApiGetArg(uint32_t, outCap)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_STORAGE))
        m3ApiTrap("permission denied: storage");
    std::string key;
    if (!ReadGuestString(runtime, _mem, keyPtr, keyLen, 64, key) || !StorageKeyValid(key))
        m3ApiTrap("invalid storage key");
    auto it = m->storage.find(key);
    if (it == m->storage.end())
        m3ApiReturn(-1);
    int32_t r = WriteGuestOut(runtime, _mem, outPtr, outCap, it->second.data(), it->second.size());
    if (r == -2)
        m3ApiTrap("invalid output buffer");
    m3ApiReturn(r);
}

static m3ApiRawFunction(host_storage_set) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, keyPtr)
    m3ApiGetArg(uint32_t, keyLen)
    m3ApiGetArg(uint32_t, valPtr)
    m3ApiGetArg(uint32_t, valLen)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_STORAGE))
        m3ApiTrap("permission denied: storage");
    std::string key, value;
    if (!ReadGuestString(runtime, _mem, keyPtr, keyLen, 64, key) || !StorageKeyValid(key))
        m3ApiTrap("invalid storage key");
    if (!ReadGuestString(runtime, _mem, valPtr, valLen, kMaxStorageValue, value))
        m3ApiTrap("storage value too long or invalid");
    if (m->storage.find(key) == m->storage.end() && m->storage.size() >= kMaxStorageKeys)
        m3ApiTrap("storage key limit reached");
    m->storage[key] = value;
    m->storageDirty = true;
    m3ApiReturn(1);
}

static m3ApiRawFunction(host_storage_delete) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, keyPtr)
    m3ApiGetArg(uint32_t, keyLen)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_STORAGE))
        m3ApiTrap("permission denied: storage");
    std::string key;
    if (!ReadGuestString(runtime, _mem, keyPtr, keyLen, 64, key) || !StorageKeyValid(key))
        m3ApiTrap("invalid storage key");
    bool removed = m->storage.erase(key) != 0;
    if (removed)
        m->storageDirty = true;
    m3ApiReturn(removed ? 1 : 0);
}

void AddTimerFromGuest(Mod* m, uint32_t ms, uint32_t callbackId, bool repeating, int32_t& out) {
    out = -1;
    if (!HasPerm(m, PERM_TIMERS))
        return;
    if (m->timerCount >= kMaxTimersPerMod)
        return;
    uint64_t interval = ms;
    if (interval > kTimerMaxMs)
        interval = kTimerMaxMs;
    if (repeating && interval < kMinTimerMs)
        interval = kMinTimerMs;
    uint64_t now = GetTickCount64();
    uint64_t handle = NextHandle();
    TimerEntry t;
    t.mod = m;
    t.callbackId = callbackId;
    t.nextMs = now + interval;
    t.intervalMs = repeating ? interval : 0;
    g_timers[handle] = t;
    ++m->timerCount;
    out = static_cast<int32_t>(handle);
}

static m3ApiRawFunction(host_after) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, ms)
    m3ApiGetArg(uint32_t, callbackId)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_TIMERS))
        m3ApiTrap("permission denied: timers");
    int32_t out = -1;
    AddTimerFromGuest(m, ms, callbackId, false, out);
    m3ApiReturn(out);
}

static m3ApiRawFunction(host_every) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, ms)
    m3ApiGetArg(uint32_t, callbackId)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_TIMERS))
        m3ApiTrap("permission denied: timers");
    int32_t out = -1;
    AddTimerFromGuest(m, ms, callbackId, true, out);
    m3ApiReturn(out);
}

static m3ApiRawFunction(host_cancel) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, handle)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_TIMERS))
        m3ApiTrap("permission denied: timers");
    auto it = g_timers.find(handle);
    if (it == g_timers.end() || it->second.mod != m)
        m3ApiReturn(0);
    if (it->second.mod && it->second.mod->timerCount > 0)
        --it->second.mod->timerCount;
    g_timers.erase(it);
    m3ApiReturn(1);
}

static m3ApiRawFunction(host_subscribe) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, eventId)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_EVENTS))
        m3ApiTrap("permission denied: events");
    if (eventId >= static_cast<uint32_t>(EventId::Count))
        m3ApiReturn(0);
    m->eventMask |= (1u << eventId);
    m3ApiReturn(1);
}

static m3ApiRawFunction(host_register_command) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, namePtr)
    m3ApiGetArg(uint32_t, nameLen)
    Mod* m = HostMod(runtime);
    if (!HasPerm(m, PERM_COMMANDS))
        m3ApiTrap("permission denied: commands");
    std::string name;
    if (!ReadGuestString(runtime, _mem, namePtr, nameLen, 32, name) || name.empty())
        m3ApiTrap("invalid command name");
    for (char c : name) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_'))
            m3ApiTrap("command names are letters, digits and _");
    }
    if (m->nextCommandId >= kMaxCommandsPerMod)
        m3ApiReturn(-1);
    for (const auto& b : g_commands) {
        if (b.mod == m && b.name == name)
            m3ApiReturn(-1);
    }
    uint32_t id = static_cast<uint32_t>(m->nextCommandId++);
    CommandBinding b;
    b.mod = m;
    b.name = name;
    b.id = id;
    g_commands.push_back(b);
    m3ApiReturn(static_cast<int32_t>(id));
}

static m3ApiRawFunction(host_command_arg) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, index)
    m3ApiGetArg(uint32_t, outPtr)
    m3ApiGetArg(uint32_t, outCap)
    Mod* m = HostMod(runtime);
    if (!m || g_currentCommandMod != m || index >= g_currentCommandArgs.size())
        m3ApiReturn(-1);
    const std::string& arg = g_currentCommandArgs[index];
    int32_t r = WriteGuestOut(runtime, _mem, outPtr, outCap, arg.data(), arg.size());
    if (r == -2)
        m3ApiTrap("invalid output buffer");
    m3ApiReturn(r);
}

static m3ApiRawFunction(host_event_string) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(uint32_t, index)
    m3ApiGetArg(uint32_t, outPtr)
    m3ApiGetArg(uint32_t, outCap)
    Mod* m = HostMod(runtime);
    if (!m || g_currentEventMod != m || !g_hasCurrentEventString || index != 0)
        m3ApiReturn(-1);
    int32_t r = WriteGuestOut(runtime, _mem, outPtr, outCap,
                              g_currentEventString.data(), g_currentEventString.size());
    if (r == -2)
        m3ApiTrap("invalid output buffer");
    m3ApiReturn(r);
}

static m3ApiRawFunction(host_now_ms) {
    m3ApiReturnType(double)
    m3ApiReturn(static_cast<double>(GetTickCount64()));
}

static m3ApiRawFunction(host_tick) {
    m3ApiReturnType(int32_t)
    m3ApiReturn(static_cast<int32_t>(g_tickCount));
}

struct ImportDef {
    const char* name;
    const char* signature;
    M3RawCall fn;
};

const ImportDef kImports[] = {
    {"log", "v(ii)", host_log},
    {"server_print", "v(ii)", host_server_print},
    {"broadcast", "v(iii)", host_broadcast},
    {"client_print", "v(iiii)", host_client_print},
    {"center_print", "v(iii)", host_center_print},
    {"stufftext", "i(iii)", host_stufftext},
    {"stufftext_all", "i(ii)", host_stufftext_all},
    {"players", "i(ii)", host_players},
    {"client_name", "i(iii)", host_client_name},
    {"client_team", "i(i)", host_client_team},
    {"client_health", "i(i)", host_client_health},
    {"client_slot", "i(i)", host_client_slot},
    {"client_userinfo", "i(iiiii)", host_client_userinfo},
    {"hud", "i(iii)", host_hud},
    {"player_origin", "i(ii)", host_player_origin},
    {"player_angles", "i(ii)", host_player_angles},
    {"cvar_get", "F(ii)", host_cvar_get},
    {"cvar_set", "i(iiF)", host_cvar_set},
    {"engine_cvar", "F(ii)", host_engine_cvar},
    {"storage_get", "i(iiii)", host_storage_get},
    {"storage_set", "i(iiii)", host_storage_set},
    {"storage_delete", "i(ii)", host_storage_delete},
    {"after", "i(ii)", host_after},
    {"every", "i(ii)", host_every},
    {"cancel", "i(i)", host_cancel},
    {"subscribe", "i(i)", host_subscribe},
    {"register_command", "i(ii)", host_register_command},
    {"command_arg", "i(iii)", host_command_arg},
    {"event_string", "i(iii)", host_event_string},
    {"now_ms", "F()", host_now_ms},
    {"tick", "i()", host_tick},
};

// ---------------------------------------------------------------------------
// Calling into a module
// ---------------------------------------------------------------------------
void SetBudgetDeadline(uint64_t deadlineMs) {
    g_budgetDeadlineMs = deadlineMs;
    sb_mod_yield_count = 0;
}

M3Result CallExportAbs(Mod* m, IM3Function fn, const int32_t* args, uint32_t nargs,
                       int32_t* ret, uint64_t deadlineMs) {
    if (!m || !m->runtime || !fn)
        return "missing function";
    SetBudgetDeadline(deadlineMs);
    const void* argPtrs[8] = {};
    for (uint32_t i = 0; i < nargs && i < 8; ++i)
        argPtrs[i] = &args[i];
    M3Result r = m3_Call(fn, nargs, nargs ? argPtrs : nullptr);
    if (!r && ret)
        r = m3_GetResultsV(fn, ret);
    return r;
}

M3Result CallExport(Mod* m, IM3Function fn, const int32_t* args, uint32_t nargs,
                    int32_t* ret, const char* what, uint64_t budgetMs) {
    M3Result r = CallExportAbs(m, fn, args, nargs, ret, GetTickCount64() + budgetMs);
    if (r && r != m3Err_trapExit)
        ReportWasmError(m, what, r);
    return r;
}

bool ValidateSignature(IM3Function fn, uint32_t args, uint32_t rets,
                       const char* exportName, std::string& err) {
    if (m3_GetArgCount(fn) != args || m3_GetRetCount(fn) != rets) {
        err = std::string("export '") + exportName + "' has wrong argument/return count";
        return false;
    }
    for (uint32_t i = 0; i < args; ++i) {
        if (m3_GetArgType(fn, i) != c_m3Type_i32) {
            err = std::string("export '") + exportName + "' argument must be i32";
            return false;
        }
    }
    for (uint32_t i = 0; i < rets; ++i) {
        if (m3_GetRetType(fn, i) != c_m3Type_i32) {
            err = std::string("export '") + exportName + "' return must be i32";
            return false;
        }
    }
    return true;
}

bool FindExport(Mod* m, const char* name, bool required, uint32_t args, uint32_t rets,
                IM3Function& out, std::string& err) {
    out = nullptr;
    if (!v_FindFunction(m->module, name)) {
        if (required) {
            err = std::string("missing export '") + name + "'";
            return false;
        }
        return true;
    }
    IM3Function fn = nullptr;
    M3Result r = m3_FindFunction(&fn, m->runtime, name);
    if (r || !fn) {
        err = std::string("could not compile export '") + name + "': " + (r ? r : "unknown");
        return false;
    }
    if (!ValidateSignature(fn, args, rets, name, err))
        return false;
    out = fn;
    return true;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------
void RemoveModBindings(Mod* m) {
    for (auto it = g_timers.begin(); it != g_timers.end();) {
        if (it->second.mod == m && !it->second.cancelled)
            it = g_timers.erase(it);
        else
            ++it;
    }
    for (auto it = g_commands.begin(); it != g_commands.end();) {
        if (it->mod == m)
            it = g_commands.erase(it);
        else
            ++it;
    }
    if (m)
        m->timerCount = 0;
}

void CloseMod(Mod* m) {
    if (!m)
        return;
    if (m->loaded && m->runtime && m->fnShutdown) {
        SetBudgetDeadline(GetTickCount64() + 100);
        M3Result r = m3_Call(m->fnShutdown, 0, nullptr);
        if (r)
            ReportWasmError(m, "mod_shutdown", r);
    }
    m->loaded = false;
    ClearHudForMod(m);
    ClearHudForMod(m);
    RemoveModBindings(m);
    ReleaseModCvars(m);
    if (m->runtime) {
        m3_FreeRuntime(m->runtime);
        m->runtime = nullptr;
    }
    if (m->env) {
        m3_FreeEnvironment(m->env);
        m->env = nullptr;
    }
    m->module = nullptr;
    m->fnInit = m->fnShutdown = m->fnEvent = m->fnTimer = m->fnCommand = nullptr;
    m->wasmBytes.clear();
}

void FailLoad(Mod* m, const std::string& why) {
    m->error = why;
    m->loaded = false;
    if (m->module && m->runtime) {
        // runtime owns loaded module; CloseMod frees it.
    } else if (m->module) {
        m3_FreeModule(m->module);
        m->module = nullptr;
    }
    ClearHudForMod(m);
    RemoveModBindings(m);
    ReleaseModCvars(m);
    if (m->runtime) {
        m3_FreeRuntime(m->runtime);
        m->runtime = nullptr;
    }
    if (m->env) {
        m3_FreeEnvironment(m->env);
        m->env = nullptr;
    }
    m->module = nullptr;
    m->wasmBytes.clear();
}

bool LinkImports(Mod* m, std::string& err) {
    for (const auto& def : kImports) {
        M3Result r = m3_LinkRawFunction(m->module, "buddy", def.name, def.signature, def.fn);
        if (r && r != m3Err_functionLookupFailed) {
            err = std::string("import buddy.") + def.name + ": " + (r ? r : "failed");
            return false;
        }
    }
    // Reject any import that was not linked (unknown host module/function or
    // signature mismatch).
    for (uint32_t i = 0; i < m->module->numFunctions; ++i) {
        IM3Function fn = &m->module->functions[i];
        if (!fn->import.moduleUtf8 || !fn->import.fieldUtf8)
            continue;
        if (!fn->compiled) {
            err = std::string("unsupported import ") + fn->import.moduleUtf8 + "." +
                  fn->import.fieldUtf8;
            return false;
        }
    }
    return true;
}

bool LoadMod(Mod* m, bool allowCreateCvars) {
    if (!m->manifest.cvars.empty() && (m->permissions & PERM_CVAR) == 0)
        return (m->error = "cvars are declared but the 'cvar' permission is absent"), false;

    std::string err;
    if (!EnsureModCvars(m, allowCreateCvars, err)) {
        m->error = err;
        return false;
    }

    std::string wasmPath = JoinPath(m->dir, m->manifest.entry);
    if (!ReadFileBytes(wasmPath, kMaxWasmBytes, m->wasmBytes, err)) {
        FailLoad(m, err);
        return false;
    }

    m->env = m3_NewEnvironment();
    if (!m->env) {
        FailLoad(m, "could not allocate wasm environment");
        return false;
    }
    m->runtime = m3_NewRuntime(m->env, kRuntimeStackBytes, m);
    if (!m->runtime) {
        FailLoad(m, "could not allocate wasm runtime");
        return false;
    }

    M3Result r = m3_ParseModule(m->env, &m->module, m->wasmBytes.data(),
                                static_cast<uint32_t>(m->wasmBytes.size()));
    if (r) {
        m->module = nullptr;
        FailLoad(m, std::string("parse: ") + (r ? r : "failed"));
        return false;
    }

    const uint32_t limitPages = static_cast<uint32_t>(m->manifest.memory_mb) * 16u;
    if (m->module->memoryInfo.initPages > limitPages) {
        FailLoad(m, "wasm initial memory exceeds memory_mb");
        return false;
    }
    if (m->module->memoryInfo.maxPages == 0 || m->module->memoryInfo.maxPages > limitPages)
        m->module->memoryInfo.maxPages = limitPages;
    if (m->module->memoryInfo.initPages > m->module->memoryInfo.maxPages) {
        FailLoad(m, "wasm memory limits are inconsistent");
        return false;
    }

    r = m3_LoadModule(m->runtime, m->module);
    if (r) {
        m3_FreeModule(m->module);
        m->module = nullptr;
        FailLoad(m, std::string("load: ") + (r ? r : "failed"));
        return false;
    }
    if (!LinkImports(m, err)) {
        FailLoad(m, err);
        return false;
    }

    if (!FindExport(m, "mod_init", true, 0, 1, m->fnInit, err) ||
        !FindExport(m, "mod_shutdown", false, 0, 0, m->fnShutdown, err) ||
        !FindExport(m, "mod_event", false, 5, 1, m->fnEvent, err) ||
        !FindExport(m, "mod_timer", false, 1, 1, m->fnTimer, err) ||
        !FindExport(m, "mod_command", false, 2, 1, m->fnCommand, err)) {
        FailLoad(m, err);
        return false;
    }

    LoadStorage(m);

    int32_t initRet = 0;
    r = CallExportAbs(m, m->fnInit, nullptr, 0, &initRet,
                      GetTickCount64() + kLoadBudgetMs);
    if (r) {
        std::string why = std::string("mod_init: ") + (r ? r : "failed");
        FailLoad(m, why);
        return false;
    }
    if (initRet != 0) {
        FailLoad(m, "mod_init returned " + std::to_string(initRet));
        return false;
    }
    m->loaded = true;
    m->enabled = true;
    m->error.clear();
    return true;
}

// ---------------------------------------------------------------------------
// Events / timers
// ---------------------------------------------------------------------------
void DispatchEvent(EventId ev, int32_t a, int32_t b, int32_t c, int32_t d,
                   const std::string* text, uint64_t deadlineMs = 0) {
    if (!ModsEnabled())
        return;
    const uint32_t bit = 1u << static_cast<uint32_t>(ev);
    const char* what = kEventNames[static_cast<int>(ev)];
    for (auto& up : g_mods) {
        Mod* m = up.get();
        if (!m || !m->loaded || m->suspended || !m->runtime || !m->fnEvent)
            continue;
        if ((m->permissions & PERM_EVENTS) == 0 || (m->eventMask & bit) == 0)
            continue;
        uint64_t now = GetTickCount64();
        if (deadlineMs != 0 && now >= deadlineMs)
            break;
        uint64_t budgetDeadline = now + kCallbackBudgetMs;
        if (deadlineMs != 0 && deadlineMs < budgetDeadline)
            budgetDeadline = deadlineMs;
        g_currentEventMod = m;
        g_hasCurrentEventString = text != nullptr;
        if (text)
            g_currentEventString = *text;
        int32_t args[5] = {static_cast<int32_t>(ev), a, b, c, d};
        int32_t ret = 0;
        M3Result r = CallExportAbs(m, m->fnEvent, args, 5, &ret, budgetDeadline);
        g_currentEventMod = nullptr;
        g_hasCurrentEventString = false;
        g_currentEventString.clear();
        if (r)
            ReportWasmError(m, what, r);
    }
}

void DispatchNoArgs(EventId ev, uint64_t deadlineMs = 0) {
    DispatchEvent(ev, 0, 0, 0, 0, nullptr, deadlineMs);
}

// ---------------------------------------------------------------------------
// Discovery / dependency resolution
// ---------------------------------------------------------------------------
void TeardownMods(bool flushStorage = true) {
    for (auto& up : g_mods) {
        Mod* m = up.get();
        if (!m)
            continue;
        if (m->storageDirty && flushStorage)
            FlushStorage(m, true);
        CloseMod(m);
    }
    g_mods.clear();
    g_timers.clear();
    g_commands.clear();
    for (int i = 0; i < 64; ++i)
        ClearHudSlot(i, !g_detaching);
    g_tickCount = 0;
}

void LoadAllMods(bool allowCreateCvars) {
    TeardownMods();
    g_storeDir = JoinPath(UserDir(), "mod_store");
    std::string root = ModsRoot();
    EnsureDirTree(root);

    std::vector<std::string> folders;
    std::string pattern = JoinPath(root, "*");
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
                continue;
            std::string name = fd.cFileName;
            if (name == "." || name == ".." || name.empty() || name[0] == '.')
                continue;
            folders.push_back(name);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    std::sort(folders.begin(), folders.end());

    for (const auto& folder : folders) {
        auto m = std::make_unique<Mod>();
        m->dir = JoinPath(root, folder);
        std::string manifestPath = JoinPath(m->dir, "mod.yaml");
        if (!FileExists(manifestPath))
            continue;
        if (g_mods.size() >= kMaxMods) {
            PrintOut(PRINT_BAD, "[mods] too many mod folders (limit %u); skipping rest\n",
                     static_cast<unsigned>(kMaxMods));
            break;
        }
        std::string perr;
        if (!mods::LoadManifestFile(manifestPath, m->manifest, perr)) {
            m->manifest.id = mods::IsValidModId(folder) ? folder : "?";
            m->error = "manifest: " + perr;
            m->enabled = false;
            g_mods.push_back(std::move(m));
            continue;
        }
        if (m->manifest.id != folder) {
            m->error = "manifest id '" + m->manifest.id + "' must match folder name '" + folder + "'";
            m->manifest.id = mods::IsValidModId(folder) ? folder : m->manifest.id;
            m->enabled = false;
            g_mods.push_back(std::move(m));
            continue;
        }
        if (!m->manifest.enabled) {
            m->enabled = false;
            m->error = "disabled in mod.yaml";
            g_mods.push_back(std::move(m));
            continue;
        }
        m->permissions = PermissionsFromManifest(m->manifest);
        g_mods.push_back(std::move(m));
    }

    if (g_mods.empty()) {
        LogInfo("[mods] no mods found in %s", root.c_str());
        return;
    }

    std::unordered_map<std::string, Mod*> byId;
    for (auto& up : g_mods) {
        Mod* m = up.get();
        if (m->error.empty() && m->manifest.enabled)
            byId[m->manifest.id] = m;
    }

    for (auto& up : g_mods) {
        Mod* m = up.get();
        if (!m->error.empty())
            continue;
        for (const auto& c : m->manifest.conflicts) {
            auto it = byId.find(c);
            if (it == byId.end())
                continue;
            Mod* other = it->second;
            if (other == m)
                continue;
            if (m->error.empty())
                m->error = "conflicts with '" + other->manifest.id + "'";
            if (other->error.empty())
                other->error = "conflicts with '" + m->manifest.id + "'";
        }
    }

    std::unordered_map<std::string, std::vector<mods::Dependency>> deps;
    for (auto& up : g_mods) {
        Mod* m = up.get();
        if (!m->error.empty())
            continue;
        for (const auto& spec : m->manifest.requires) {
            mods::Dependency d;
            std::string derr;
            if (!mods::ParseDependency(spec, d, derr)) {
                m->error = derr;
                break;
            }
            auto it = byId.find(d.id);
            if (it == byId.end()) {
                bool present = false;
                for (auto& x : g_mods) {
                    if (x->manifest.id == d.id) {
                        present = true;
                        m->error = "requires '" + d.id + "' which is " +
                                   (x->error.empty() ? "disabled" : "invalid: " + x->error);
                        break;
                    }
                }
                if (!present)
                    m->error = "missing dependency '" + d.id + "'";
                break;
            }
            if (!mods::DependencySatisfied(d, it->second->manifest.version)) {
                m->error = "requires " + d.id + " " + d.op + " " + d.version +
                           " (found " + it->second->manifest.version + ")";
                break;
            }
            deps[m->manifest.id].push_back(d);
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& up : g_mods) {
            Mod* m = up.get();
            if (!m->error.empty())
                continue;
            for (const auto& d : deps[m->manifest.id]) {
                auto it = byId.find(d.id);
                if (it == byId.end()) {
                    m->error = "dependency '" + d.id + "' is unavailable";
                    changed = true;
                    break;
                }
                if (!it->second->error.empty()) {
                    m->error = "dependency '" + d.id + "' failed: " + it->second->error;
                    changed = true;
                    break;
                }
            }
        }
    }

    std::map<std::string, int> state;
    std::vector<Mod*> order;
    std::function<void(Mod*)> visit = [&](Mod* m) {
        std::string id = m->manifest.id;
        int& st = state[id];
        if (st == 2)
            return;
        if (st == 1) {
            if (m->error.empty())
                m->error = "dependency cycle involving '" + id + "'";
            return;
        }
        st = 1;
        for (const auto& d : deps[id]) {
            auto it = byId.find(d.id);
            if (it != byId.end() && it->second->error.empty())
                visit(it->second);
        }
        st = 2;
        if (m->error.empty())
            order.push_back(m);
    };
    for (auto& up : g_mods) {
        Mod* m = up.get();
        if (m->error.empty())
            visit(m);
    }

    if (!ModsEnabled()) {
        if (allowCreateCvars) {
            for (Mod* m : order) {
                std::string err;
                if (!EnsureModCvars(m, true, err))
                    m->error = err;
            }
        }
        LogInfo("[mods] disabled by _sofbuddy_mods 0 (%zu mod(s) discovered)", order.size());
        return;
    }

    int loaded = 0;
    for (Mod* m : order) {
        bool depsOk = true;
        for (const auto& d : deps[m->manifest.id]) {
            auto it = byId.find(d.id);
            if (it == byId.end() || !it->second->loaded) {
                m->error = "dependency '" + d.id + "' did not load";
                depsOk = false;
                break;
            }
        }
        if (!depsOk)
            continue;
        if (LoadMod(m, allowCreateCvars)) {
            ++loaded;
            LogInfo("[mods] loaded %s %s", m->manifest.id.c_str(), m->manifest.version.c_str());
        }
    }
    int failed = 0;
    for (auto& up : g_mods) {
        Mod* m = up.get();
        if (!m->loaded && !m->error.empty()) {
            ++failed;
            if (m->manifest.enabled)
                PrintOut(PRINT_BAD, "[mods] %s: %s\n", m->manifest.id.c_str(), m->error.c_str());
        }
    }
    LogInfo("[mods] %d loaded, %d failed/skipped (root: %s)", loaded, failed, root.c_str());

    DispatchNoArgs(EventId::GameLoaded, GetTickCount64() + 50);
}

// ---------------------------------------------------------------------------
// Console commands
// ---------------------------------------------------------------------------
bool EngineCmdReady() {
    return detour_Cmd_Argc::oCmd_Argc && detour_Cmd_Argv::oCmd_Argv &&
           IsExecutable(reinterpret_cast<const void*>(detour_Cmd_Argc::oCmd_Argc)) &&
           IsExecutable(reinterpret_cast<const void*>(detour_Cmd_Argv::oCmd_Argv));
}

std::string SafeArgv(int n) {
    const char* s = SOF_EP_Cmd_Argv(n);
    if (!s || !SafeRead(s, 1))
        return {};
    std::string out;
    for (std::size_t i = 0; i < 1024; ++i) {
        if (!SafeRead(s + i, 1))
            break;
        char c = s[i];
        if (!c)
            break;
        out.push_back(c);
    }
    return out;
}

void PrintModsList() {
    if (g_mods.empty()) {
        PrintOut(PRINT_LOG, "[mods] no mod folders found in %s\n", ModsRoot().c_str());
        return;
    }
    PrintOut(PRINT_LOG, "[mods] root: %s\n", ModsRoot().c_str());
    for (const auto& up : g_mods) {
        const Mod* m = up.get();
        const char* status = (!m->manifest.enabled || !ModsEnabled()) ? "disabled"
                            : (m->loaded ? (m->suspended ? "suspended" : "loaded")
                                         : (!m->error.empty() ? "failed" : "pending"));
        PrintOut(PRINT_LOG, "[mods] %-24s %-9s %-9s %s\n",
                 m->manifest.id.c_str(),
                 m->manifest.version.c_str(),
                 status,
                 m->error.empty() ? m->manifest.name.c_str() : m->error.c_str());
    }
}

extern "C" void __cdecl modloader_ConsoleMods_f() {
    if (!EngineCmdReady()) {
        PrintOut(PRINT_BAD, "[mods] engine command accessors unavailable\n");
        return;
    }
    int argc = SOF_EP_Cmd_Argc();
    std::string sub = argc >= 2 ? SafeArgv(1) : std::string("list");
    if (sub == "list" || sub.empty()) {
        PrintModsList();
        return;
    }
    if (sub == "reload") {
        if (argc >= 3) {
            std::string target = SafeArgv(2);
            if (target != "all")
                PrintOut(PRINT_LOG, "[mods] reload is all-or-nothing; reloading all mods\n");
        }
        LoadAllMods(false);
        PrintOut(PRINT_LOG, "[mods] reload complete\n");
        return;
    }
    if (sub == "help" || sub == "?") {
        PrintOut(PRINT_LOG, "[mods] sofbuddy_mods [list|reload]\n");
        return;
    }
    PrintOut(PRINT_BAD, "[mods] unknown subcommand '%s' (use list|reload)\n", sub.c_str());
}

extern "C" void __cdecl modloader_ConsoleMod_f() {
    if (!EngineCmdReady()) {
        PrintOut(PRINT_BAD, "[mods] engine command accessors unavailable\n");
        return;
    }
    int argc = SOF_EP_Cmd_Argc();
    if (argc < 3) {
        PrintOut(PRINT_BAD, "[mods] usage: sofbuddy_mod <mod-id> <command> [args...]\n");
        return;
    }
    if (!ModsEnabled()) {
        PrintOut(PRINT_BAD, "[mods] mod runtime is disabled (_sofbuddy_mods 0)\n");
        return;
    }
    std::string modId = SafeArgv(1);
    std::string cmd = SafeArgv(2);
    Mod* target = nullptr;
    for (auto& up : g_mods) {
        if (up->manifest.id == modId) {
            target = up.get();
            break;
        }
    }
    if (!target) {
        PrintOut(PRINT_BAD, "[mods] unknown mod '%s'\n", modId.c_str());
        return;
    }
    if (!target->loaded || target->suspended || !target->runtime) {
        PrintOut(PRINT_BAD, "[mods] mod '%s' is not active%s%s\n", modId.c_str(),
                 target->error.empty() ? "" : ": ", target->error.c_str());
        return;
    }
    if ((target->permissions & PERM_COMMANDS) == 0) {
        PrintOut(PRINT_BAD, "[mods] mod '%s' lacks the commands permission\n", modId.c_str());
        return;
    }
    CommandBinding* binding = nullptr;
    for (auto& b : g_commands) {
        if (b.mod == target && b.name == cmd) {
            binding = &b;
            break;
        }
    }
    if (!binding) {
        PrintOut(PRINT_BAD, "[mods] mod '%s' has no command '%s'\n", modId.c_str(), cmd.c_str());
        return;
    }
    if (!target->fnCommand) {
        PrintOut(PRINT_BAD, "[mods] mod '%s' does not export mod_command\n", modId.c_str());
        return;
    }
    if (argc - 3 > 32) {
        PrintOut(PRINT_BAD, "[mods] too many command arguments (limit 32)\n");
        return;
    }
    g_currentCommandMod = target;
    g_currentCommandArgs.clear();
    for (int i = 3; i < argc; ++i)
        g_currentCommandArgs.push_back(SafeArgv(i));
    int32_t args[2] = {static_cast<int32_t>(binding->id),
                       static_cast<int32_t>(g_currentCommandArgs.size())};
    int32_t ret = 0;
    CallExport(target, target->fnCommand, args, 2, &ret, "command",
               kCommandBudgetMs);
    g_currentCommandMod = nullptr;
    g_currentCommandArgs.clear();
}

void RegisterConsoleCommands() {
    if (g_commandsRegistered)
        return;
    if (!detour_Cmd_AddCommand::oCmd_AddCommand ||
        !IsExecutable(reinterpret_cast<const void*>(detour_Cmd_AddCommand::oCmd_AddCommand))) {
        PrintOut(PRINT_BAD, "[mods] Cmd_AddCommand unavailable - admin commands not registered\n");
        return;
    }
    SOF_EP_Cmd_AddCommand(const_cast<char*>("sofbuddy_mods"),
                          reinterpret_cast<void*>(&modloader_ConsoleMods_f));
    SOF_EP_Cmd_AddCommand(const_cast<char*>("sofbuddy_mod"),
                          reinterpret_cast<void*>(&modloader_ConsoleMod_f));
    g_commandsRegistered = true;
}

void RemoveConsoleCommands() {
    if (!g_commandsRegistered)
        return;
    if (detour_Cmd_RemoveCommand::oCmd_RemoveCommand &&
        IsExecutable(reinterpret_cast<const void*>(detour_Cmd_RemoveCommand::oCmd_RemoveCommand))) {
        SOF_EP_Cmd_RemoveCommand(const_cast<char*>("sofbuddy_mods"));
        SOF_EP_Cmd_RemoveCommand(const_cast<char*>("sofbuddy_mod"));
    }
    g_commandsRegistered = false;
}

}  // namespace

// Exported callbacks used by generated registrations.
void modloader_OnGameDllLoaded(void* game_export) {
    g_ge = game_export;
    if (!g_cvEnabled)
        g_cvEnabled = Buddy_GetEngineCvar("_sofbuddy_mods", "1", kCvarFlagArchive, nullptr);
    if (!g_cvDir)
        g_cvDir = Buddy_GetEngineCvar("_sofbuddy_mods_dir", "mods", kCvarFlagArchive, nullptr);
    g_storeDir = JoinPath(UserDir(), "mod_store");
    RegisterConsoleCommands();
    g_initialized = true;
    g_lastFlushMs = GetTickCount64();
    LoadAllMods(true);
}

void modloader_SvFramePost(int msec) {
    (void)msec;
    if (!g_initialized || !ModsEnabled() || !ServerTickGate_Ticked())
        return;
    ++g_tickCount;
    const uint64_t tickStart = GetTickCount64();
    const uint64_t deadline = tickStart + kTickBudgetMs;

    struct Due { uint64_t id; uint64_t next; };
    std::vector<Due> due;
    for (const auto& kv : g_timers) {
        if (!kv.second.cancelled && kv.second.nextMs <= tickStart)
            due.push_back(Due{kv.first, kv.second.nextMs});
    }
    std::sort(due.begin(), due.end(), [](const Due& a, const Due& b) {
        if (a.next != b.next) return a.next < b.next;
        return a.id < b.id;
    });
    for (const auto& d : due) {
        uint64_t now = GetTickCount64();
        if (now >= deadline)
            break;
        auto it = g_timers.find(d.id);
        if (it == g_timers.end() || it->second.cancelled)
            continue;
        TimerEntry t = it->second;
        Mod* m = t.mod;
        if (!m || !m->loaded || m->suspended || !m->runtime || !m->fnTimer)
            continue;
        if (t.intervalMs != 0) {
            it->second.nextMs = now + t.intervalMs;
        } else {
            g_timers.erase(it);
            if (m->timerCount > 0)
                --m->timerCount;
        }
        uint64_t budgetDeadline = now + kCallbackBudgetMs;
        if (deadline < budgetDeadline)
            budgetDeadline = deadline;
        int32_t args[1] = {static_cast<int32_t>(t.callbackId)};
        int32_t ret = 0;
        M3Result r = CallExportAbs(m, m->fnTimer, args, 1, &ret, budgetDeadline);
        if (r)
            ReportWasmError(m, "timer", r);
    }

    if (g_tickCount != 0)
        DispatchEvent(EventId::ServerTick, static_cast<int32_t>(g_tickCount), 0, 0, 0,
                      nullptr, deadline);

    ApplyHud();

    uint64_t now = GetTickCount64();
    if (now - g_lastFlushMs >= kStorageFlushIntervalMs) {
        g_lastFlushMs = now;
        for (auto& up : g_mods) {
            if (up->storageDirty)
                FlushStorage(up.get(), true);
        }
    }
}

void modloader_ClientBeginPost(void* ent) {
    if (!g_initialized)
        return;
    DispatchEvent(EventId::ClientBegin, static_cast<int32_t>(reinterpret_cast<uintptr_t>(ent)),
                  0, 0, 0, nullptr);
}

void modloader_ClientUserinfoPost(void* ent, char* userinfo, int not_first_time) {
    if (!g_initialized)
        return;
    std::string info;
    if (userinfo && SafeRead(userinfo, 1)) {
        char buf[1024];
        CopySafeCString(userinfo, buf, sizeof(buf));
        info = buf;
    }
    DispatchEvent(EventId::ClientUserinfo, static_cast<int32_t>(reinterpret_cast<uintptr_t>(ent)),
                  not_first_time ? 0 : 1, 0, 0, &info);
}

void modloader_ClientDisconnectPost(void* ent) {
    if (!g_initialized)
        return;
    DispatchEvent(EventId::ClientDisconnect,
                  static_cast<int32_t>(reinterpret_cast<uintptr_t>(ent)),
                  0, 0, 0, nullptr);
}

void modloader_PutClientInServerPost(void* ent) {
    if (!g_initialized)
        return;
    DispatchEvent(EventId::PlayerSpawn, static_cast<int32_t>(reinterpret_cast<uintptr_t>(ent)),
                  0, 0, 0, nullptr);
}

void modloader_PlayerDiePost(void* self, void* inflictor, void* attacker, int damage, float* point) {
    (void)point;
    if (!g_initialized)
        return;
    DispatchEvent(EventId::PlayerDie,
                  static_cast<int32_t>(reinterpret_cast<uintptr_t>(self)),
                  static_cast<int32_t>(reinterpret_cast<uintptr_t>(inflictor)),
                  static_cast<int32_t>(reinterpret_cast<uintptr_t>(attacker)),
                  damage, nullptr);
}

void modloader_FlagTouchPost(void* self, void* other, void* plane, void* surf) {
    (void)plane;
    (void)surf;
    if (!g_initialized)
        return;
    DispatchEvent(EventId::FlagTouch,
                  static_cast<int32_t>(reinterpret_cast<uintptr_t>(self)),
                  static_cast<int32_t>(reinterpret_cast<uintptr_t>(other)),
                  0, 0, nullptr);
}

static void ShutdownModsInternal(bool detach) {
    if (!g_initialized && g_mods.empty() && !g_commandsRegistered)
        return;
    g_detaching = detach;
    TeardownMods(!detach);
    g_detaching = false;
    if (!detach)
        RemoveConsoleCommands();
    g_commandsRegistered = false;
    g_initialized = false;
    g_ge = nullptr;
    g_cvarCache.clear();
    g_cvEnabled = nullptr;
    g_cvDir = nullptr;
}

extern "C" void Mods_Shutdown(void) {
    ShutdownModsInternal(false);
}

extern "C" void Mods_ShutdownDetach(void) {
    ShutdownModsInternal(true);
}
