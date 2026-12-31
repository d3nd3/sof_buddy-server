// sof-db-backend public player lookup cache.
//
// Network I/O is isolated on one worker thread. The game thread scans player
// aliases once per server tick, queues exact alias lookups, and reads cached
// LookupResult/ProfileDetail snapshots under a short critical section. No
// blocking HTTP call can run in the tick or render paths.
//
// Endpoints:
//   GET /v1/public/player-lookup?alias=<raw name bytes percent-encoded>
//   GET /v1/public/community-player?player=<slug or api_url>
// ETag + If-None-Match revalidation follows the backend's public max-age=60.

#include "backend.h"

#include "buddy_import.h"
#include "log.h"
#include "tick_gate.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

#ifndef WINHTTP_OPTION_SECURE_PROTOCOLS
#define WINHTTP_OPTION_SECURE_PROTOCOLS 84
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 0x00000800
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_1
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_1 0x00000200
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1 0x00000080
#endif

namespace {

constexpr int kMaxClients = 64;
constexpr unsigned kEdictStrideDefault = 0x464;
constexpr unsigned kEdictClientOfs = 0x74;
constexpr unsigned kEdictInuseOfs = 0x78;
constexpr unsigned kClientUserinfoOfs = 0xCC;
constexpr unsigned kClientNeedBytes = 0x2CC;
constexpr unsigned kExportEdictsOfs = 0x60;
constexpr unsigned kExportEdictSizeOfs = 0x64;
constexpr int kCvarFlagArchive = 1;
constexpr unsigned kCvarStringOfs = 0x04;
constexpr unsigned kCvarValueOfs = 0x18;
constexpr std::size_t kMaxQueue = 256;
constexpr std::size_t kMaxLookups = 512;
constexpr std::size_t kMaxDetails = 256;
constexpr std::size_t kMaxBodyBytes = 512 * 1024;
constexpr DWORD kRetryMs = 15000;
constexpr char kDefaultBaseUrl[] = "https://sof1stats.servequake.com";

bool Readable(const void* p, std::size_t n) {
    if (!p || n == 0)
        return false;
    const auto addr = reinterpret_cast<std::uintptr_t>(p);
    if (addr + n < addr || addr > 0x7FFFFFFF)
        return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT)
        return false;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return false;
    const auto end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return addr + n <= end;
}

std::string CvarString(void* cv, const char* fallback) {
    if (!cv || !Readable(static_cast<char*>(cv) + kCvarStringOfs, sizeof(char*)))
        return fallback ? fallback : "";
    char* s = *reinterpret_cast<char**>(static_cast<char*>(cv) + kCvarStringOfs);
    if (!s || !Readable(s, 1))
        return fallback ? fallback : "";
    std::size_t n = 0;
    while (n < 512 && Readable(s + n, 1) && s[n])
        ++n;
    return std::string(s, n);
}

bool CvarBool(void* cv, bool fallback) {
    if (!cv || !Readable(static_cast<char*>(cv) + kCvarValueOfs, sizeof(float)))
        return fallback;
    return *reinterpret_cast<const float*>(static_cast<char*>(cv) + kCvarValueOfs) != 0.0f;
}

float CvarFloat(void* cv, float fallback) {
    if (!cv || !Readable(static_cast<char*>(cv) + kCvarValueOfs, sizeof(float)))
        return fallback;
    return *reinterpret_cast<const float*>(static_cast<char*>(cv) + kCvarValueOfs);
}

void* g_cvEnabled = nullptr;
void* g_cvBaseUrl = nullptr;
void* g_cvCacheSec = nullptr;
void* g_cvMaxClients = nullptr;

void InitCvars() {
    if (!g_cvEnabled) {
        g_cvEnabled = Buddy_GetEngineCvar("_sofbuddy_sofdb", "1", kCvarFlagArchive, nullptr);
        g_cvBaseUrl =
            Buddy_GetEngineCvar("_sofbuddy_sofdb_url", kDefaultBaseUrl, kCvarFlagArchive, nullptr);
        g_cvCacheSec =
            Buddy_GetEngineCvar("_sofbuddy_sofdb_cache_sec", "60", kCvarFlagArchive, nullptr);
    }
    if (!g_cvMaxClients)
        g_cvMaxClients = Buddy_GetEngineCvar("maxclients", "8", 0, nullptr);
}

bool BackendEnabled() {
    return CvarBool(g_cvEnabled, true);
}

std::string BaseUrlNow() {
    std::string base = CvarString(g_cvBaseUrl, kDefaultBaseUrl);
    std::size_t b = 0;
    while (b < base.size() && (base[b] == ' ' || base[b] == '\t'))
        ++b;
    std::size_t e = base.size();
    while (e > b && (base[e - 1] == ' ' || base[e - 1] == '\t'))
        --e;
    base = base.substr(b, e - b);
    while (!base.empty() && (base.back() == '/' || base.back() == '\\'))
        base.pop_back();
    if (base.compare(0, 7, "http://") != 0 && base.compare(0, 8, "https://") != 0)
        return std::string();
    for (unsigned char c : base) {
        if (c <= 0x20 || c == 0x7F)
            return std::string();
    }
    return base;
}

int CacheSeconds() {
    int n = static_cast<int>(CvarFloat(g_cvCacheSec, 60.0f));
    if (n < 5)
        n = 5;
    if (n > 3600)
        n = 3600;
    return n;
}

int MaxClientsNow() {
    int n = static_cast<int>(Buddy_ReadCvarValue(g_cvMaxClients, 8.0f));
    if (n < 1)
        n = 1;
    if (n > kMaxClients)
        n = kMaxClients;
    return n;
}

struct Request {
    enum class Kind { Lookup, Detail };
    Kind kind = Kind::Lookup;
    std::string key;
    std::string url;
    std::string etag;
};

struct LookupEntry {
    bool hasData = false;
    sofdb::LookupResult data;
    std::string etag;
    DWORD fetchedTick = 0;
    DWORD attemptedTick = 0;
    bool inFlight = false;
};

struct DetailEntry {
    bool hasData = false;
    sofdb::ProfileDetail data;
    std::string etag;
    DWORD fetchedTick = 0;
    DWORD attemptedTick = 0;
    bool inFlight = false;
};

struct State {
    CRITICAL_SECTION lock = {};
    bool lockInit = false;
    HANDLE thread = nullptr;
    HANDLE wake = nullptr;
    HANDLE finished = nullptr;
    bool stopping = false;
    std::deque<Request> queue;
    std::map<std::string, LookupEntry> lookups;
    std::map<std::string, DetailEntry> details;
};

State g_state;

struct SlotAlias {
    std::string alias;
    std::string key;
};

SlotAlias g_slots[kMaxClients];
void* g_gameExport = nullptr;
char* g_edicts = nullptr;
int g_edictStride = 0;
bool g_initialized = false;

bool EnsureLock() {
    if (g_state.lockInit)
        return true;
    InitializeCriticalSection(&g_state.lock);
    g_state.lockInit = true;
    return true;
}

bool SameAgeOrOlder(DWORD a, DWORD b) {
    return static_cast<long>(a - b) <= 0;
}

template <typename Map>
void PruneMapLocked(Map& map, std::size_t cap, const std::string& keepKey) {
    while (map.size() >= cap) {
        auto victim = map.end();
        DWORD best = 0;
        bool have = false;
        for (auto it = map.begin(); it != map.end(); ++it) {
            if (it->second.inFlight || it->first == keepKey)
                continue;
            const DWORD stamp = it->second.fetchedTick ? it->second.fetchedTick
                                                       : it->second.attemptedTick;
            if (!have || SameAgeOrOlder(stamp, best)) {
                best = stamp;
                victim = it;
                have = true;
            }
        }
        if (victim == map.end())
            break;
        map.erase(victim);
    }
}

bool EnqueueLookup(const std::string& rawAlias, DWORD now) {
    if (!BackendEnabled() || !g_state.lockInit)
        return false;
    const std::string key = sofdb::AliasKey(rawAlias);
    if (key.empty())
        return false;
    const std::string base = BaseUrlNow();
    if (base.empty())
        return false;
    const std::string path = sofdb::BuildLookupPath(rawAlias);
    if (path.empty())
        return false;
    const std::string url = sofdb::JoinUrl(base, path);
    const DWORD ttlMs = static_cast<DWORD>(CacheSeconds()) * 1000u;

    bool enqueued = false;
    EnterCriticalSection(&g_state.lock);
    auto existing = g_state.lookups.find(key);
    if (existing == g_state.lookups.end() || !existing->second.inFlight) {
        const bool fresh = existing != g_state.lookups.end() &&
                           existing->second.hasData && existing->second.fetchedTick &&
                           (now - existing->second.fetchedTick) < ttlMs;
        const bool retryWait = existing != g_state.lookups.end() &&
                               existing->second.attemptedTick &&
                               (now - existing->second.attemptedTick) < kRetryMs;
        if (!fresh && !retryWait && g_state.queue.size() < kMaxQueue) {
            PruneMapLocked(g_state.lookups, kMaxLookups, key);
            LookupEntry& stored = g_state.lookups[key];
            Request req;
            req.kind = Request::Kind::Lookup;
            req.key = key;
            req.url = url;
            req.etag = stored.etag;
            stored.inFlight = true;
            stored.attemptedTick = now;
            g_state.queue.push_back(std::move(req));
            enqueued = true;
        }
    }
    LeaveCriticalSection(&g_state.lock);
    if (enqueued && g_state.wake)
        SetEvent(g_state.wake);
    return enqueued;
}

bool EnqueueDetail(const std::string& apiPath, DWORD now) {
    if (!BackendEnabled() || !g_state.lockInit)
        return false;
    if (!sofdb::SafeRelativeApiPath(apiPath))
        return false;
    const std::string base = BaseUrlNow();
    if (base.empty())
        return false;
    const std::string url = sofdb::JoinUrl(base, apiPath);
    const DWORD ttlMs = static_cast<DWORD>(CacheSeconds()) * 1000u;

    bool enqueued = false;
    EnterCriticalSection(&g_state.lock);
    auto existing = g_state.details.find(apiPath);
    if (existing == g_state.details.end() || !existing->second.inFlight) {
        const bool fresh = existing != g_state.details.end() &&
                           existing->second.hasData && existing->second.fetchedTick &&
                           (now - existing->second.fetchedTick) < ttlMs;
        const bool retryWait = existing != g_state.details.end() &&
                               existing->second.attemptedTick &&
                               (now - existing->second.attemptedTick) < kRetryMs;
        if (!fresh && !retryWait && g_state.queue.size() < kMaxQueue) {
            PruneMapLocked(g_state.details, kMaxDetails, apiPath);
            DetailEntry& stored = g_state.details[apiPath];
            Request req;
            req.kind = Request::Kind::Detail;
            req.key = apiPath;
            req.url = url;
            req.etag = stored.etag;
            stored.inFlight = true;
            stored.attemptedTick = now;
            g_state.queue.push_back(std::move(req));
            enqueued = true;
        }
    }
    LeaveCriticalSection(&g_state.lock);
    if (enqueued && g_state.wake)
        SetEvent(g_state.wake);
    return enqueued;
}

// ---------------------------------------------------------------------------
// WinHTTP GET (worker thread only).
// ---------------------------------------------------------------------------
bool NarrowToWide(const std::string& text, std::wstring* out) {
    if (!out)
        return false;
    out->clear();
    if (text.empty())
        return true;
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                      static_cast<int>(text.size()), nullptr, 0);
    const int used_n = n > 0 ? n
                             : MultiByteToWideChar(CP_ACP, 0, text.data(),
                                                   static_cast<int>(text.size()), nullptr, 0);
    if (used_n <= 0)
        return false;
    out->resize(static_cast<std::size_t>(used_n));
    const UINT cp = n > 0 ? CP_UTF8 : CP_ACP;
    const DWORD flags = n > 0 ? MB_ERR_INVALID_CHARS : 0;
    return MultiByteToWideChar(cp, flags, text.data(), static_cast<int>(text.size()),
                               &(*out)[0], used_n) == used_n;
}

std::string WideToNarrow(const wchar_t* text, int len) {
    if (!text || len <= 0)
        return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, len, nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return std::string();
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, len, &out[0], n, nullptr, nullptr);
    return out;
}

struct ParsedUrl {
    bool https = false;
    std::string host;
    INTERNET_PORT port = 0;
    std::string path;
};

bool ParseHttpUrl(const std::string& url, ParsedUrl* out) {
    if (url.empty() || !out)
        return false;
    std::string rest;
    if (url.compare(0, 8, "https://") == 0) {
        out->https = true;
        out->port = 443;
        rest = url.substr(8);
    } else if (url.compare(0, 7, "http://") == 0) {
        out->https = false;
        out->port = 80;
        rest = url.substr(7);
    } else {
        return false;
    }
    const std::size_t slash = rest.find('/');
    std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    out->path = slash == std::string::npos ? "/" : rest.substr(slash);
    if (authority.empty() || authority.find('@') != std::string::npos)
        return false;
    std::string host;
    std::string portText;
    if (authority[0] == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string::npos || close == 1)
            return false;
        host = authority.substr(1, close - 1);
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':')
                return false;
            portText = authority.substr(close + 2);
        }
    } else {
        const std::size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            host = authority.substr(0, colon);
            portText = authority.substr(colon + 1);
            if (portText.empty())
                return false;
        } else {
            host = authority;
        }
    }
    if (host.empty())
        return false;
    for (unsigned char c : host) {
        if (c <= 0x20 || c == 0x7F || c == '/' || c == '\\')
            return false;
    }
    for (unsigned char c : out->path) {
        if (c <= 0x20 || c == 0x7F)
            return false;
    }
    if (!portText.empty()) {
        char* end = nullptr;
        const long p = std::strtol(portText.c_str(), &end, 10);
        if (!end || *end != '\0' || p < 1 || p > 65535)
            return false;
        out->port = static_cast<INTERNET_PORT>(p);
    }
    out->host = host;
    return true;
}

struct WinHandle {
    HINTERNET handle = nullptr;
    explicit WinHandle(HINTERNET h = nullptr) : handle(h) {}
    ~WinHandle() {
        if (handle)
            WinHttpCloseHandle(handle);
    }
    WinHandle(const WinHandle&) = delete;
    WinHandle& operator=(const WinHandle&) = delete;
    HINTERNET get() const { return handle; }
};

struct HttpResult {
    bool transportOk = false;
    DWORD status = 0;
    std::string body;
    std::string etag;
};

bool HttpGet(const std::string& url, const std::string& etag, HttpResult* out) {
    if (!out)
        return false;
    *out = HttpResult();
    ParsedUrl parsed;
    if (!ParseHttpUrl(url, &parsed))
        return false;
    std::wstring host;
    std::wstring path;
    if (!NarrowToWide(parsed.host, &host) || !NarrowToWide(parsed.path, &path))
        return false;

    WinHandle session(WinHttpOpen(L"SoFBuddyServer/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.get())
        return false;
    WinHttpSetTimeouts(session.get(), 1500, 2000, 2000, 2000);
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 |
                      WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_1 |
                      WINHTTP_FLAG_SECURE_PROTOCOL_TLS1;
    WinHttpSetOption(session.get(), WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols,
                     sizeof(protocols));

    WinHandle connect(WinHttpConnect(session.get(), host.c_str(), parsed.port, 0));
    if (!connect.get())
        return false;
    WinHandle request(WinHttpOpenRequest(connect.get(), L"GET", path.c_str(), nullptr,
                                         WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         parsed.https ? WINHTTP_FLAG_SECURE : 0));
    if (!request.get())
        return false;

    if (!etag.empty()) {
        bool clean = true;
        for (unsigned char c : etag) {
            if (c < 0x20 || c == 0x7F) {
                clean = false;
                break;
            }
        }
        if (clean) {
            std::wstring etagW;
            if (NarrowToWide(etag, &etagW)) {
                std::wstring header = L"If-None-Match: " + etagW + L"\r\n";
                WinHttpAddRequestHeaders(request.get(), header.c_str(),
                                         static_cast<DWORD>(-1),
                                         WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
            }
        }
    }

    if (!WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
        return false;
    if (!WinHttpReceiveResponse(request.get(), nullptr))
        return false;

    DWORD status = 0;
    DWORD statusLen = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(),
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen,
                             WINHTTP_NO_HEADER_INDEX))
        return false;
    out->status = status;
    out->transportOk = true;

    wchar_t etagBuf[512] = {};
    DWORD etagLen = sizeof(etagBuf);
    if (WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_ETAG,
                            WINHTTP_HEADER_NAME_BY_INDEX, etagBuf, &etagLen,
                            WINHTTP_NO_HEADER_INDEX)) {
        int chars = static_cast<int>(etagLen / sizeof(wchar_t));
        while (chars > 0 &&
               (etagBuf[chars - 1] == L'\0' || etagBuf[chars - 1] == L'\r' ||
                etagBuf[chars - 1] == L'\n' || etagBuf[chars - 1] == L' '))
            --chars;
        if (chars > 0)
            out->etag = WideToNarrow(etagBuf, chars);
    }

    if (status != 304) {
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(request.get(), &avail) || avail == 0)
                break;
            char buf[8192];
            const DWORD want =
                avail > sizeof(buf) ? static_cast<DWORD>(sizeof(buf)) : avail;
            DWORD read = 0;
            if (!WinHttpReadData(request.get(), buf, want, &read) || read == 0)
                break;
            if (out->body.size() + read > kMaxBodyBytes) {
                out->transportOk = false;
                out->body.clear();
                return false;
            }
            out->body.append(buf, read);
        }
    }
    return true;
}

void CompleteRequest(const Request& req, const HttpResult& res) {
    const DWORD now = GetTickCount();
    EnterCriticalSection(&g_state.lock);
    if (req.kind == Request::Kind::Lookup) {
        auto it = g_state.lookups.find(req.key);
        if (it != g_state.lookups.end()) {
            LookupEntry& e = it->second;
            e.inFlight = false;
            e.attemptedTick = now;
            if (res.transportOk && res.status == 304) {
                if (e.hasData)
                    e.fetchedTick = now;
            } else if (res.transportOk && res.status == 200) {
                sofdb::LookupResult parsed;
                if (sofdb::ParseLookupJson(res.body, &parsed)) {
                    e.data = std::move(parsed);
                    e.hasData = true;
                    e.fetchedTick = now;
                    e.etag = res.etag;
                }
            }
        }
    } else {
        auto it = g_state.details.find(req.key);
        if (it != g_state.details.end()) {
            DetailEntry& e = it->second;
            e.inFlight = false;
            e.attemptedTick = now;
            if (res.transportOk && res.status == 304) {
                if (e.hasData)
                    e.fetchedTick = now;
            } else if (res.transportOk && res.status == 404) {
                e.data = sofdb::ProfileDetail();
                e.hasData = true;
                e.fetchedTick = now;
                e.etag.clear();
            } else if (res.transportOk && res.status == 200) {
                sofdb::ProfileDetail parsed;
                if (sofdb::ParseProfileDetailJson(res.body, &parsed)) {
                    e.data = std::move(parsed);
                    e.hasData = true;
                    e.fetchedTick = now;
                    e.etag = res.etag;
                }
            }
        }
    }
    LeaveCriticalSection(&g_state.lock);
}

DWORD WINAPI WorkerThreadProc(LPVOID) {
    for (;;) {
        Request req;
        bool have = false;
        bool stopping = false;
        EnterCriticalSection(&g_state.lock);
        stopping = g_state.stopping;
        if (!stopping && !g_state.queue.empty()) {
            req = std::move(g_state.queue.front());
            g_state.queue.pop_front();
            have = true;
        }
        LeaveCriticalSection(&g_state.lock);
        if (stopping)
            break;
        if (!have) {
            if (g_state.wake)
                WaitForSingleObject(g_state.wake, 100);
            continue;
        }
        HttpResult res;
        const bool ok = HttpGet(req.url, req.etag, &res);
        if (!ok)
            res = HttpResult();
        CompleteRequest(req, res);
    }
    if (g_state.finished)
        SetEvent(g_state.finished);
    return 0;
}

bool StartWorker() {
    EnsureLock();
    if (g_state.thread)
        return true;
    g_state.wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_state.finished = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_state.stopping = false;
    g_state.queue.clear();
    if (!g_state.wake || !g_state.finished) {
        if (g_state.wake) {
            CloseHandle(g_state.wake);
            g_state.wake = nullptr;
        }
        if (g_state.finished) {
            CloseHandle(g_state.finished);
            g_state.finished = nullptr;
        }
        return false;
    }
    g_state.thread =
        CreateThread(nullptr, 0, WorkerThreadProc, nullptr, 0, nullptr);
    if (!g_state.thread) {
        CloseHandle(g_state.wake);
        g_state.wake = nullptr;
        CloseHandle(g_state.finished);
        g_state.finished = nullptr;
        return false;
    }
    return true;
}

void StopWorker(bool detach) {
    if (!g_state.lockInit)
        return;
    bool haveThread = false;
    EnterCriticalSection(&g_state.lock);
    haveThread = g_state.thread != nullptr;
    g_state.stopping = true;
    g_state.queue.clear();
    for (auto& kv : g_state.lookups)
        kv.second.inFlight = false;
    for (auto& kv : g_state.details)
        kv.second.inFlight = false;
    LeaveCriticalSection(&g_state.lock);
    if (haveThread) {
        if (g_state.wake)
            SetEvent(g_state.wake);
        bool done = true;
        if (detach) {
            const DWORD wait = g_state.finished
                                   ? WaitForSingleObject(g_state.finished, 15000)
                                   : WAIT_FAILED;
            done = wait == WAIT_OBJECT_0;
        } else {
            WaitForSingleObject(g_state.thread, INFINITE);
        }
        if (done) {
            CloseHandle(g_state.thread);
            g_state.thread = nullptr;
            if (g_state.wake) {
                CloseHandle(g_state.wake);
                g_state.wake = nullptr;
            }
            if (g_state.finished) {
                CloseHandle(g_state.finished);
                g_state.finished = nullptr;
            }
        }
    }
    if (!g_state.thread) {
        if (g_state.lockInit) {
            EnterCriticalSection(&g_state.lock);
            g_state.lookups.clear();
            g_state.details.clear();
            g_state.queue.clear();
            g_state.stopping = false;
            LeaveCriticalSection(&g_state.lock);
            DeleteCriticalSection(&g_state.lock);
            g_state.lockInit = false;
        }
    }
}

std::string ExtractNameFromUserinfo(const char* userinfo, std::size_t maxLen) {
    if (!userinfo)
        return std::string();
    std::size_t n = 0;
    while (n < maxLen && userinfo[n])
        ++n;
    if (n == 0)
        return std::string();
    const std::string text(userinfo, n);
    std::size_t p = 0;
    while (p < text.size()) {
        if (text[p] == '\\')
            ++p;
        if (p >= text.size())
            break;
        const std::size_t keyStart = p;
        while (p < text.size() && text[p] != '\\')
            ++p;
        if (p >= text.size())
            break;
        const std::string key = text.substr(keyStart, p - keyStart);
        ++p;  // separator
        const std::size_t valStart = p;
        while (p < text.size() && text[p] != '\\')
            ++p;
        if (key == "name") {
            std::string value = text.substr(valStart, p - valStart);
            if (value.size() > 190)
                value.resize(190);
            return value;
        }
    }
    return std::string();
}

void ClearSlotAliases() {
    for (int i = 0; i < kMaxClients; ++i)
        g_slots[i] = SlotAlias();
}

void SyncSlots() {
    const int maxClients = MaxClientsNow();
    bool seen[kMaxClients] = {};
    if (g_edicts && g_edictStride >= 0x100) {
        for (int slot0 = 0; slot0 < maxClients; ++slot0) {
            char* ent = g_edicts +
                        static_cast<std::size_t>(slot0 + 1) *
                            static_cast<std::size_t>(g_edictStride);
            if (!Readable(ent, kEdictInuseOfs + sizeof(int)))
                continue;
            if (*reinterpret_cast<const int*>(ent + kEdictInuseOfs) == 0)
                continue;
            if (!Readable(ent + kEdictClientOfs, sizeof(void*)))
                continue;
            void* client = *reinterpret_cast<void* const*>(ent + kEdictClientOfs);
            if (!client || !Readable(client, kClientNeedBytes))
                continue;
            seen[slot0] = true;
            const char* ui =
                static_cast<const char*>(client) + kClientUserinfoOfs;
            const std::string alias = ExtractNameFromUserinfo(ui, 512);
            const std::string key = sofdb::AliasKey(alias);
            if (key.empty()) {
                g_slots[slot0] = SlotAlias();
                continue;
            }
            if (g_slots[slot0].alias != alias) {
                g_slots[slot0].alias = alias;
                g_slots[slot0].key = key;
            }
        }
    }
    for (int slot0 = 0; slot0 < kMaxClients; ++slot0) {
        if (!seen[slot0])
            g_slots[slot0] = SlotAlias();
    }
}

void EnsureSlotLookup(int slot0, DWORD now) {
    if (slot0 < 0 || slot0 >= kMaxClients)
        return;
    if (g_slots[slot0].alias.empty())
        return;
    EnqueueLookup(g_slots[slot0].alias, now);
}

}  // namespace

// ---------------------------------------------------------------------------
// Public lifecycle / tick.
// ---------------------------------------------------------------------------
void BackendProfiles_OnGameDllLoaded(void* gameExport) {
    g_gameExport = gameExport;
    g_edicts = nullptr;
    g_edictStride = static_cast<int>(kEdictStrideDefault);
    g_initialized = false;
    ClearSlotAliases();
    InitCvars();
    if (gameExport && Readable(gameExport, kExportEdictSizeOfs + sizeof(int))) {
        if (Readable(static_cast<char*>(gameExport) + kExportEdictsOfs, sizeof(void*))) {
            void* edicts =
                *reinterpret_cast<void* const*>(
                    static_cast<char*>(gameExport) + kExportEdictsOfs);
            if (edicts && Readable(edicts, 1))
                g_edicts = static_cast<char*>(edicts);
        }
        const int stride =
            *reinterpret_cast<const int*>(
                static_cast<char*>(gameExport) + kExportEdictSizeOfs);
        if (stride >= 0x100 && stride <= 0x1000)
            g_edictStride = stride;
    }
    StartWorker();
    g_initialized = true;
}

void BackendProfiles_SvFramePost(int msec) {
    (void)msec;
    if (!g_initialized || !ServerTickGate_Ticked())
        return;
    SyncSlots();
    const DWORD now = GetTickCount();
    for (int slot0 = 0; slot0 < MaxClientsNow(); ++slot0)
        EnsureSlotLookup(slot0, now);
}

extern "C" void BackendProfiles_Shutdown(void) {
    if (!g_initialized && !g_state.lockInit)
        return;
    StopWorker(false);
    ClearSlotAliases();
    g_gameExport = nullptr;
    g_edicts = nullptr;
    g_edictStride = 0;
    g_initialized = false;
}

extern "C" void BackendProfiles_ShutdownDetach(void) {
    if (!g_initialized && !g_state.lockInit)
        return;
    StopWorker(true);
    ClearSlotAliases();
    g_gameExport = nullptr;
    g_edicts = nullptr;
    g_edictStride = 0;
    g_initialized = false;
}

// ---------------------------------------------------------------------------
// Public query/cache API (game thread).
// ---------------------------------------------------------------------------
bool BackendProfiles_IsEnabled() {
    return BackendEnabled() && !BaseUrlNow().empty();
}

bool BackendProfiles_SlotAlias(int slot0, char* aliasOut, int aliasCap) {
    if (aliasOut && aliasCap > 0)
        aliasOut[0] = '\0';
    if (slot0 < 0 || slot0 >= kMaxClients || !aliasOut || aliasCap < 2)
        return false;
    const std::string& alias = g_slots[slot0].alias;
    if (alias.empty())
        return false;
    std::size_t n = alias.size();
    if (n >= static_cast<std::size_t>(aliasCap))
        n = static_cast<std::size_t>(aliasCap - 1);
    std::memcpy(aliasOut, alias.data(), n);
    aliasOut[n] = '\0';
    return n > 0;
}

bool BackendProfiles_SlotLookup(int slot0, sofdb::LookupResult* out, bool* ready,
                                bool* pending) {
    if (out)
        *out = sofdb::LookupResult();
    if (ready)
        *ready = false;
    if (pending)
        *pending = false;
    if (slot0 < 0 || slot0 >= kMaxClients || g_slots[slot0].alias.empty())
        return false;
    const DWORD now = GetTickCount();
    EnsureSlotLookup(slot0, now);
    const std::string key = g_slots[slot0].key;
    if (key.empty() || !g_state.lockInit)
        return true;
    EnterCriticalSection(&g_state.lock);
    auto it = g_state.lookups.find(key);
    if (it != g_state.lookups.end()) {
        if (ready)
            *ready = it->second.hasData;
        if (pending)
            *pending = it->second.inFlight;
        if (out && it->second.hasData)
            *out = it->second.data;
    }
    LeaveCriticalSection(&g_state.lock);
    return true;
}

bool BackendProfiles_SlotDetail(int slot0, sofdb::ProfileDetail* out, bool* ready,
                                bool* pending) {
    if (out)
        *out = sofdb::ProfileDetail();
    if (ready)
        *ready = false;
    if (pending)
        *pending = false;
    if (slot0 < 0 || slot0 >= kMaxClients || g_slots[slot0].alias.empty())
        return false;
    sofdb::LookupResult lookup;
    bool lookupReady = false;
    bool lookupPending = false;
    if (!BackendProfiles_SlotLookup(slot0, &lookup, &lookupReady, &lookupPending))
        return false;
    if (!lookupReady) {
        if (pending)
            *pending = lookupPending;
        return true;
    }
    const std::string path = sofdb::DetailPathForLookup(lookup);
    if (path.empty() || !g_state.lockInit)
        return true;
    const DWORD now = GetTickCount();
    EnqueueDetail(path, now);
    EnterCriticalSection(&g_state.lock);
    auto it = g_state.details.find(path);
    if (it != g_state.details.end()) {
        if (ready)
            *ready = it->second.hasData;
        if (pending)
            *pending = it->second.inFlight;
        if (out && it->second.hasData)
            *out = it->second.data;
    }
    LeaveCriticalSection(&g_state.lock);
    return true;
}

bool BackendProfiles_RequestDetailForSlot(int slot0) {
    if (slot0 < 0 || slot0 >= kMaxClients || g_slots[slot0].alias.empty())
        return false;
    sofdb::LookupResult lookup;
    bool ready = false;
    bool pending = false;
    BackendProfiles_SlotLookup(slot0, &lookup, &ready, &pending);
    if (!ready)
        return false;
    const std::string path = sofdb::DetailPathForLookup(lookup);
    if (path.empty())
        return false;
    EnqueueDetail(path, GetTickCount());
    return true;
}

bool BackendProfiles_RequestAlias(const char* rawAlias) {
    if (!rawAlias || !rawAlias[0])
        return false;
    return EnqueueLookup(std::string(rawAlias), GetTickCount());
}

bool BackendProfiles_LookupAlias(const char* rawAlias, sofdb::LookupResult* out,
                                 bool* ready, bool* pending) {
    if (out)
        *out = sofdb::LookupResult();
    if (ready)
        *ready = false;
    if (pending)
        *pending = false;
    if (!rawAlias || !rawAlias[0])
        return false;
    const std::string raw(rawAlias);
    const std::string key = sofdb::AliasKey(raw);
    if (key.empty())
        return false;
    EnqueueLookup(raw, GetTickCount());
    if (!g_state.lockInit)
        return true;
    EnterCriticalSection(&g_state.lock);
    auto it = g_state.lookups.find(key);
    if (it != g_state.lookups.end()) {
        if (ready)
            *ready = it->second.hasData;
        if (pending)
            *pending = it->second.inFlight;
        if (out && it->second.hasData)
            *out = it->second.data;
    }
    LeaveCriticalSection(&g_state.lock);
    return true;
}

bool BackendProfiles_RequestDetailPath(const char* apiPath) {
    if (!apiPath || !apiPath[0])
        return false;
    return EnqueueDetail(std::string(apiPath), GetTickCount());
}

bool BackendProfiles_DetailByPath(const char* apiPath, sofdb::ProfileDetail* out,
                                  bool* ready, bool* pending) {
    if (out)
        *out = sofdb::ProfileDetail();
    if (ready)
        *ready = false;
    if (pending)
        *pending = false;
    if (!apiPath || !apiPath[0])
        return false;
    const std::string path(apiPath);
    EnqueueDetail(path, GetTickCount());
    if (!g_state.lockInit)
        return true;
    EnterCriticalSection(&g_state.lock);
    auto it = g_state.details.find(path);
    if (it != g_state.details.end()) {
        if (ready)
            *ready = it->second.hasData;
        if (pending)
            *pending = it->second.inFlight;
        if (out && it->second.hasData)
            *out = it->second.data;
    }
    LeaveCriticalSection(&g_state.lock);
    return true;
}

void BackendProfiles_BaseUrl(char* out, int cap) {
    if (!out || cap <= 0)
        return;
    const std::string base = BaseUrlNow();
    std::size_t n = base.size();
    if (n >= static_cast<std::size_t>(cap))
        n = static_cast<std::size_t>(cap - 1);
    if (n)
        std::memcpy(out, base.data(), n);
    out[n] = '\0';
}
