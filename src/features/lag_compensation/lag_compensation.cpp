// lag_compensation: a person's shot meets the others where he saw them.
//
// Around one shot (FireServer / AltfireServer of the game DLL) every other
// living player is put back to the place of the picture on the shooter's
// screen. The game then works out traces, zones and pellets as always. While
// it hands out damage everybody stands at his place of NOW, so bodies, blood,
// dropped guns and deaths happen there. See README.md.
//
// Offsets: edict stride, client, inuse, health, velocity, g_edicts as in the
// other features; the rest is checked against game.h and the retail DLL:
//   area links +128/+132, svflags +280, mins..size +284..+344, solid +344,
//   targetEnt +0x340 (GetBuddyOwner, gamex86+0xF7430)
//   inventory: weapon number +0x2C; weapon table [gamex86+0x15D9B8]+0x10;
//   weapon: attack +0xB8, second attack +0xBC (FireServer / AltfireServer)

#include "cvar.h"
#include "lag_compensation_logic.h"

#include "buddy_import.h"
#include "buddy_module.h"
#include "generated_engine_pointers.h"
#include "log.h"
#include "tick_gate.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <windows.h>

namespace {

using lagcomp::Place;

static_assert(sizeof(void*) == 4, "game structures are 32 bit");

constexpr unsigned kRvaGEdicts = 0x15CCA0;
constexpr unsigned kRvaWeapons = 0x15D9B8;
constexpr unsigned kRvaBulletCheck = 0x100380;  // bulletTraceHitCheck, only for the test
constexpr unsigned kEdictStride = 0x464;
constexpr unsigned kOriginOfs = 4, kAnglesOfs = 16, kClientOfs = 0x74, kInuseOfs = 120;
constexpr unsigned kLinkcountOfs = 124, kAreaOfs = 128, kSvflagsOfs = 280;
constexpr unsigned kMinsOfs = 284, kMaxsOfs = 296, kSolidOfs = 344;
constexpr unsigned kVelocityOfs = 588, kHealthOfs = 748, kTargetEntOfs = 0x340;
constexpr unsigned kLinkedBytes = 412;  // everything up to movetype: all that linking writes
constexpr unsigned kBuddyFlag = 0x80;
constexpr unsigned kGclientUserinfoOfs = 0xCC;

constexpr unsigned kRvaSvsClients = 0x396EEC;
constexpr unsigned kClientStride = 0xD2AC;
constexpr unsigned kClientPingOfs = 0x264;
constexpr int kPingRing = 16;
constexpr int kCsSpawned = 3;

constexpr unsigned kSlotTrace = 52, kSlotPolyTrace = 53, kSlotLink = 78, kSlotUnlink = 79;
constexpr int kShotMask = 0x6000081;
constexpr int kMaxSlots = 64;
constexpr int kMaxMoved = kMaxSlots * 4;

template <typename T>
T& Field(void* base, unsigned ofs) {
    return *reinterpret_cast<T*>(static_cast<char*>(base) + ofs);
}

HMODULE g_game = nullptr;

double NowMs() {
    static const double scale = [] {
        LARGE_INTEGER f;
        return QueryPerformanceFrequency(&f) && f.QuadPart > 0
                   ? 1000.0 / static_cast<double>(f.QuadPart)
                   : 0.0;
    }();
    LARGE_INTEGER c;
    if (scale == 0.0 || !QueryPerformanceCounter(&c))
        return static_cast<double>(GetTickCount());
    return static_cast<double>(c.QuadPart) * scale;
}

void Say(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = '\0';
    SOF_EP_Com_Printf("%s", buf);
}

// --------------------------------------------------------------------------- players

int MaxClients() {
    static void* cv = nullptr;
    if (!cv)
        cv = Buddy_GetEngineCvar("maxclients", "4", 0, nullptr);
    const int n = static_cast<int>(Buddy_ReadCvarValue(cv, 4.0f));
    return n < 1 ? 1 : n > kMaxSlots ? kMaxSlots : n;
}

char* Edicts() { return g_game ? Field<char*>(g_game, kRvaGEdicts) : nullptr; }

char* Edict(int slot) {
    char* e = Edicts();
    return e ? e + slot * kEdictStride : nullptr;
}

/** 1-based player slot of an edict, 0 = not a player. */
int SlotOf(void* ent) {
    char* e = Edicts();
    if (!ent || !e || static_cast<char*>(ent) <= e)
        return 0;
    const std::size_t d = static_cast<std::size_t>(static_cast<char*>(ent) - e);
    if (d % kEdictStride != 0 || d / kEdictStride > static_cast<std::size_t>(MaxClients()))
        return 0;
    return static_cast<int>(d / kEdictStride);
}

/** Alive, solid and in the lists that a trace looks at. */
bool Stands(char* ent) {
    return Field<int>(ent, kInuseOfs) && Field<void*>(ent, kClientOfs) &&
           Field<int>(ent, kHealthOfs) > 0 && Field<int>(ent, kSolidOfs) == 2 &&
           Field<void*>(ent, kAreaOfs);
}

char* EngineClient(int slot) {
    HMODULE h = Buddy_EngineModule();
    char* base = h ? Field<char*>(h, kRvaSvsClients) : nullptr;
    return base ? base + (slot - 1) * kClientStride : nullptr;
}

/** A person, not a bot: bots have no "\\key\\value" userinfo. */
bool IsPerson(int slot, char* ent) {
    char* gclient = Field<char*>(ent, kClientOfs);
    char* cl = EngineClient(slot);
    return gclient && cl && Field<int>(cl, 0) == kCsSpawned &&
           Field<char>(gclient, kGclientUserinfoOfs) == '\\';
}

double PingOf(int slot) {
    char* cl = EngineClient(slot);
    if (!cl)
        return 0;
    return lagcomp::SteadyPing(
        reinterpret_cast<int*>(cl + kClientPingOfs - kPingRing * sizeof(int)), kPingRing,
        Field<int>(cl, kClientPingOfs));
}

Place PlaceOf(char* ent) {
    Place p;
    std::memcpy(p.origin, ent + kOriginOfs, 12);
    std::memcpy(p.angles, ent + kAnglesOfs, 12);
    std::memcpy(p.mins, ent + kMinsOfs, 12);
    std::memcpy(p.maxs, ent + kMaxsOfs, 12);
    return p;
}

struct Player {
    lagcomp::History history;
    lagcomp::Commands commands;
    int shots = 0, hits = 0;
    double back = 0, backSum = 0;
};
Player g_players[kMaxSlots + 1];
double g_lastPicture = 0;
bool g_recording = false;

// --------------------------------------------------------------------------- there and back

using link_fn = void(__cdecl*)(void*);
using trace_fn = int(__cdecl*)(float*, float*, float*, float*, void*, int, void*);
using polytrace_fn = int(__cdecl*)(float*, float*, float*, float*, void*, int, void*, void*);
link_fn g_link = nullptr;
link_fn g_unlink = nullptr;

template <typename Fn>
Fn GiSlot(unsigned slot) {
    void* gi = Buddy_GetGameImport();
    return gi ? reinterpret_cast<Fn>(Field<void*>(gi, slot * 4)) : nullptr;
}

struct Moved {
    char* ent;
    lagcomp::Link* prev;
    lagcomp::Link* next;
    Place now, past;
    unsigned char before[kLinkedBytes];
    unsigned char after[kLinkedBytes];
};
Moved g_moved[kMaxMoved];
int g_movedCount = 0;

// The shot that is being worked out.
void* g_shooter = nullptr;
double g_seen = 0;
bool g_shotHit = false;
int g_damageDepth = 0;  // > 0: inside T_Damage, everybody at his place of now

// Counters for the command.
unsigned g_foreign = 0;   // words that somebody else changed during a shot
unsigned g_relinked = 0;  // old neighbours gone: linked by the engine instead

lagcomp::Link* LinkOf(char* ent) { return &Field<lagcomp::Link>(ent, kAreaOfs); }

void MoveEdict(char* ent, const Place& now, const Place& past) {
    if (g_movedCount >= kMaxMoved)
        return;
    Moved& m = g_moved[g_movedCount++];
    m.ent = ent;
    m.prev = LinkOf(ent)->prev;
    m.next = LinkOf(ent)->next;
    m.now = now;
    m.past = past;
    std::memcpy(m.before, ent, kLinkedBytes);
    g_unlink(ent);
    std::memcpy(ent + kOriginOfs, past.origin, 12);
    std::memcpy(ent + kAnglesOfs, past.angles, 12);
    std::memcpy(ent + kMinsOfs, past.mins, 12);
    std::memcpy(ent + kMaxsOfs, past.maxs, 12);
    g_link(ent);
    std::memcpy(m.after, ent, kLinkedBytes);
}

/** Everybody but the shooter to where he was at that time. */
void TurnBack(void* shooter, double seen) {
    const int n = MaxClients();
    for (int slot = 1; slot <= n; ++slot) {
        char* ent = Edict(slot);
        if (!ent || ent == shooter || !Stands(ent))
            continue;
        const Place now = PlaceOf(ent);
        Place past;
        if (!g_players[slot].history.At(seen, now, &past) ||
            std::memcmp(&now, &past, sizeof(now)) == 0)
            continue;
        MoveEdict(ent, now, past);
        // The extra boxes for leaning and crouching hang on the player.
        char* part = Field<char*>(ent, kTargetEntOfs);
        for (int i = 0; i < 4 && part && part != ent; ++i) {
            if (!Field<int>(part, kInuseOfs) ||
                !(Field<unsigned>(part, kSvflagsOfs) & kBuddyFlag))
                break;
            if (Field<int>(part, kSolidOfs) && Field<void*>(part, kAreaOfs)) {
                const Place partNow = PlaceOf(part);
                Place partPast = partNow;
                for (int k = 0; k < 3; ++k)
                    partPast.origin[k] += past.origin[k] - now.origin[k];
                MoveEdict(part, partNow, partPast);
            }
            part = Field<char*>(part, kTargetEntOfs);
        }
    }
}

/** Everybody to his place of now, last one first, so that each finds the same
 *  neighbours in the engine's lists as before. */
void TurnForward() {
    while (g_movedCount > 0) {
        Moved& m = g_moved[--g_movedCount];
        unsigned char* cur = reinterpret_cast<unsigned char*>(m.ent);
        g_unlink(m.ent);
        constexpr unsigned afterArea = kAreaOfs + sizeof(lagcomp::Link);
        g_foreign += static_cast<unsigned>(
            lagcomp::RestoreWords(cur, m.before, m.after, kAreaOfs) +
            lagcomp::RestoreWords(cur + afterArea, m.before + afterArea, m.after + afterArea,
                                  kLinkedBytes - afterArea));
        if (lagcomp::Relink(LinkOf(m.ent), m.prev, m.next))
            continue;
        const int linkcount = Field<int>(m.ent, kLinkcountOfs);
        g_link(m.ent);
        Field<int>(m.ent, kLinkcountOfs) = linkcount;
        ++g_relinked;
    }
}

const Moved* FindMoved(void* ent) {
    for (int i = 0; i < g_movedCount; ++i)
        if (g_moved[i].ent == ent)
            return &g_moved[i];
    return nullptr;
}

// --------------------------------------------------------------------------- shots

struct Timing {
    double startMs = 0, sumMs = 0, maxMs = 0;
    unsigned count = 0;
    void Add(double ms) {
        sumMs += ms;
        ++count;
        if (ms > maxMs)
            maxMs = ms;
    }
};
Timing g_shotTime;       // moving there and back, without the game's own work
int g_fakePing = -1;     // test: bots count as persons with this ping

int AttackOf(void* inventory, unsigned attackOfs) {
    if (!inventory || !g_game)
        return 0;
    const int weapon = Field<int>(inventory, 0x2C);
    char* owner = Field<char*>(g_game, kRvaWeapons);
    char** table = owner ? Field<char**>(owner, 0x10) : nullptr;
    if (!table || weapon < 0 || weapon > 63 || !table[weapon])
        return 0;
    return Field<int>(table[weapon], attackOfs);
}

void EndShot() {
    g_damageDepth = 0;
    TurnForward();
    g_shooter = nullptr;
}

void BeginShot(void* ent, void* inventory, unsigned attackOfs) {
    if (g_shooter)
        EndShot();
    if (!LagComp_Enabled() || !g_link || !g_unlink)
        return;
    const int slot = SlotOf(ent);
    if (!slot || Field<int>(ent, kHealthOfs) <= 0 ||
        !lagcomp::HitsAtOnce(AttackOf(inventory, attackOfs)))
        return;
    Player& p = g_players[slot];
    const double now = NowMs();
    double ping, aim;
    if (IsPerson(slot, static_cast<char*>(ent))) {
        ping = PingOf(slot);
        aim = p.commands.TakeAim(g_lastPicture);
    } else if (g_fakePing >= 0) {
        ping = g_fakePing;
        aim = now - 50;
    } else {
        return;  // a bot aims at the real place
    }
    g_seen = lagcomp::SeenTime(now, aim, ping, LagComp_MaxMs());
    g_shooter = ent;
    g_shotHit = false;
    ++p.shots;
    p.back = now - g_seen;
    p.backSum += p.back;
    TurnBack(ent, g_seen);
    g_shotTime.startMs = NowMs() - now;
}

void FinishShot(void* ent) {
    if (!g_shooter || g_shooter != ent)
        return;
    const double start = NowMs();
    EndShot();
    g_shotTime.Add(g_shotTime.startMs + NowMs() - start);
    if (g_shotHit)
        ++g_players[SlotOf(ent)].hits;
}

}  // namespace

void LagComp_FirePre(void*& shared, void*& ent, void*& inventory) {
    (void)shared;
    BeginShot(ent, inventory, 0xB8);
}

void LagComp_FirePost(void* shared, void* ent, void* inventory) {
    (void)shared;
    (void)inventory;
    FinishShot(ent);
}

void LagComp_AltfirePre(void*& shared, void*& ent, void*& inventory) {
    (void)shared;
    BeginShot(ent, inventory, 0xBC);
}

void LagComp_AltfirePost(void* shared, void* ent, void* inventory) {
    (void)shared;
    (void)inventory;
    FinishShot(ent);
}

// --------------------------------------------------------------------------- damage
//
// The game looks for the zone of the hit again from point and fire point, and
// for a head under a mask it traces once more against the body's place. So both
// move with the body from then to now, and the direction turns as he turned.

namespace {

float g_dir[3], g_point[3], g_firePoint[3];
float g_speed[3];
Place g_hitNow, g_hitPast;
char* g_turnedVictim = nullptr;  // the push must go the way the shot went

bool InsideOrZero(const float* v, const char* ent) {
    const char* p = reinterpret_cast<const char*>(v);
    return !v || (p >= ent && p < ent + kEdictStride) ||
           (v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f);
}

}  // namespace

void LagComp_DamagePre(void*& targ, void*& inflictor, void*& attacker, float*& dir,
                       float*& point, float*& normal, int& damage, int& knockback, int& dflags,
                       int& mod, float& penetrate, float& absorb) {
    (void)inflictor;
    (void)knockback;
    (void)dflags;
    (void)mod;
    (void)penetrate;
    (void)absorb;
    if (!g_shooter)
        return;
    if (g_damageDepth++ > 0)
        return;
    g_turnedVictim = nullptr;
    if (attacker == g_shooter && targ != attacker && damage > 0 && SlotOf(targ))
        g_shotHit = true;
    const Moved* m = attacker == g_shooter ? FindMoved(targ) : nullptr;
    if (m) {
        char* ent = m->ent;
        g_hitNow = m->now;
        g_hitPast = m->past;
        if (!InsideOrZero(point, ent)) {
            lagcomp::MovePoint(g_hitPast, g_hitNow, point, g_point);
            point = g_point;
        }
        if (!InsideOrZero(normal, ent)) {
            lagcomp::MovePoint(g_hitPast, g_hitNow, normal, g_firePoint);
            normal = g_firePoint;
        }
        if (!lagcomp::SameAngles(g_hitPast, g_hitNow) && !InsideOrZero(dir, ent)) {
            lagcomp::TurnVector(g_hitPast, g_hitNow, dir, g_dir);
            dir = g_dir;
            std::memcpy(g_speed, ent + kVelocityOfs, sizeof(g_speed));
            g_turnedVictim = ent;
        }
    }
    TurnForward();
}

char LagComp_DamagePost(char result, void* targ, void* inflictor, void* attacker, float* dir,
                        float* point, float* normal, int damage, int knockback, int dflags,
                        int mod, float penetrate, float absorb) {
    (void)targ;
    (void)inflictor;
    (void)attacker;
    (void)dir;
    (void)point;
    (void)normal;
    (void)damage;
    (void)knockback;
    (void)dflags;
    (void)mod;
    (void)penetrate;
    (void)absorb;
    if (!g_shooter || g_damageDepth == 0 || --g_damageDepth > 0)
        return result;
    if (g_turnedVictim && Field<int>(g_turnedVictim, kInuseOfs)) {
        float* v = &Field<float>(g_turnedVictim, kVelocityOfs);
        float push[3] = {v[0] - g_speed[0], v[1] - g_speed[1], v[2] - g_speed[2]};
        if (push[0] != 0.0f || push[1] != 0.0f || push[2] != 0.0f) {
            lagcomp::TurnVector(g_hitNow, g_hitPast, push, push);
            for (int k = 0; k < 3; ++k)
                v[k] = g_speed[k] + push[k];
        }
    }
    g_turnedVictim = nullptr;
    TurnBack(g_shooter, g_seen);  // for the next pellet, or what is behind the glass
    return result;
}

// --------------------------------------------------------------------------- self test
//
// sofbuddy_unlag test [shots]: a made-up shooter with ping 0, 35, 110 and 250
// shoots at the living players, straight at the place he must have seen and 30
// units beside it. That place comes from a log of its own, not from History.

namespace {

struct TraceResult {
    bool allsolid, startsolid;
    float fraction;
    float endpos[3];
    unsigned char plane[20];
    void* surface;
    int contents;
    void* ent;
    int leaf;
    unsigned char spare[64];
};

struct Log {
    double time[8];
    float origin[8][3];
    int count;
};

struct Test {
    int left = 0, done = 0, slot = 0;
    int shots[4] = {}, hit[4] = {}, body[4] = {}, beside[4] = {}, bodyBeside[4] = {};
    int nowHit[4] = {}, capped[4] = {};
    int fast = 0, noPlace = 0, wall = 0, changed = 0;
    Timing time;
    int pictures = 0;
};

const int kTestPings[4] = {0, 35, 110, 250};
Log g_log[kMaxSlots + 1];
Test g_test;
unsigned char* g_testCopy = nullptr;
int g_testEdicts = 0;

void WriteLog(double now) {
    const int n = MaxClients();
    for (int slot = 1; slot <= n; ++slot) {
        char* ent = Edict(slot);
        Log& l = g_log[slot];
        if (!ent || !Stands(ent)) {
            l.count = 0;
            continue;
        }
        const float* o = &Field<float>(ent, kOriginOfs);
        if (l.count && lagcomp::Distance(l.origin[0], o) > lagcomp::kJumpUnits)
            l.count = 0;
        for (int i = 7; i > 0; --i) {
            l.time[i] = l.time[i - 1];
            std::memcpy(l.origin[i], l.origin[i - 1], 12);
        }
        l.time[0] = now;
        std::memcpy(l.origin[0], o, 12);
        if (l.count < 8)
            ++l.count;
    }
}

bool LogPlace(const Log& l, double t, float* out) {
    if (!l.count)
        return false;
    if (t >= l.time[0]) {
        std::memcpy(out, l.origin[0], 12);
        return true;
    }
    for (int i = 1; i < l.count && i < lagcomp::kPictures; ++i) {
        if (t < l.time[i])
            continue;
        const double f = (t - l.time[i]) / (l.time[i - 1] - l.time[i]);
        for (int k = 0; k < 3; ++k)
            out[k] = static_cast<float>(l.origin[i][k] * (1 - f) + l.origin[i - 1][k] * f);
        return true;
    }
    return false;
}

enum class Ray { Miss, Hit, Wall };

/** A shot across one point, from 44 units beside it. */
Ray Shoot(char* target, const float* at, const float* side, bool body) {
    float a[3], b[3];
    for (int k = 0; k < 3; ++k) {
        a[k] = at[k] + side[k] * 44;
        b[k] = at[k] - side[k] * 44;
    }
    TraceResult tr;
    std::memset(&tr, 0, sizeof(tr));
    if (body)
        GiSlot<polytrace_fn>(kSlotPolyTrace)(a, nullptr, nullptr, b, Edicts(), kShotMask, &tr,
                                             reinterpret_cast<char*>(g_game) + kRvaBulletCheck);
    else
        GiSlot<trace_fn>(kSlotTrace)(a, nullptr, nullptr, b, Edicts(), kShotMask, &tr);
    if (tr.ent == target)
        return Ray::Hit;
    return tr.startsolid || tr.allsolid || tr.fraction < 1.0f ? Ray::Wall : Ray::Miss;
}

void TestShot(double now) {
    const int n = MaxClients();
    char* ent = nullptr;
    for (int i = 0; i < n; ++i) {
        g_test.slot = g_test.slot % n + 1;
        ent = Edict(g_test.slot);
        if (ent && Stands(ent))
            break;
        ent = nullptr;
    }
    if (!ent)
        return;
    const int slot = g_test.slot;
    const int k = g_test.done % 4;
    const double wait = std::rand() % 100;
    const double seen = lagcomp::SeenTime(now, now - wait, kTestPings[k], LagComp_MaxMs());
    const bool capped = kTestPings[k] + wait + lagcomp::kPictureMs > LagComp_MaxMs();
    --g_test.left;
    ++g_test.done;

    // What the shooter really saw: without any limit.
    const double wanted = now - wait - kTestPings[k] - lagcomp::kPictureMs;
    float at[3];
    if (!LogPlace(g_log[slot], wanted, at)) {
        ++g_test.noPlace;
        return;
    }
    const float* here = &Field<float>(ent, kOriginOfs);
    float way[3] = {here[0] - at[0], here[1] - at[1], 0};
    float len = lagcomp::Distance(here, at);
    const float flat = std::sqrt(way[0] * way[0] + way[1] * way[1]);
    if (flat > 1.0f) {
        way[0] /= flat;
        way[1] /= flat;
    } else {
        way[0] = 1;
        way[1] = 0;
    }
    float side[3] = {-way[1], way[0], 0};
    const float next[3] = {at[0] + way[0] * 30, at[1] + way[1] * 30, at[2]};
    const bool fast = len / (now - wanted) * 1000 > 250;

    const Ray before = Shoot(ent, at, side, false);
    const double t0 = NowMs();
    TurnBack(nullptr, seen);
    const double t1 = NowMs();
    const Ray straight = Shoot(ent, at, side, false);
    const Ray beside = Shoot(ent, next, side, false);
    const Ray body = Shoot(ent, at, side, true);
    const Ray bodyBeside = Shoot(ent, next, side, true);
    const double t2 = NowMs();
    TurnForward();
    g_test.time.Add(t1 - t0 + NowMs() - t2);

    char* edicts = Edicts();
    for (int i = 0; i < g_testEdicts; ++i)
        if (std::memcmp(edicts + i * kEdictStride, g_testCopy + i * kLinkedBytes, kLinkedBytes))
            ++g_test.changed;
    if (straight == Ray::Wall) {
        ++g_test.wall;
        return;
    }
    if (capped) {  // further back than allowed: counted apart
        ++g_test.capped[k];
        return;
    }
    g_test.fast += fast;
    ++g_test.shots[k];
    g_test.hit[k] += straight == Ray::Hit;
    g_test.body[k] += body == Ray::Hit;
    g_test.beside[k] += beside == Ray::Hit;
    g_test.bodyBeside[k] += bodyBeside == Ray::Hit;
    g_test.nowHit[k] += before == Ray::Hit;
}

void TestReport() {
    Say("[unlag] test: %d shots in %d pictures, %d at targets faster than 250 units/s\n",
        g_test.done, g_test.pictures, g_test.fast);
    for (int k = 0; k < 4; ++k)
        Say("[unlag] ping %3d: %5d shots, hit %5d (body %5d), 30 beside hit %d (body %d), "
            "without it %5d, over the limit %d\n",
            kTestPings[k], g_test.shots[k], g_test.hit[k], g_test.body[k], g_test.beside[k],
            g_test.bodyBeside[k], g_test.nowHit[k], g_test.capped[k]);
    Say("[unlag] no place then %d, wall between %d, edicts changed %d, relinked %u\n",
        g_test.noPlace, g_test.wall, g_test.changed, g_relinked);
    Say("[unlag] there and back: mean %.4f ms, longest %.4f ms\n",
        g_test.time.count ? g_test.time.sumMs / g_test.time.count : 0.0, g_test.time.maxMs);
}

void TestPicture(double now) {
    char* edicts = Edicts();
    if (!edicts || !GiSlot<trace_fn>(kSlotTrace) || !GiSlot<polytrace_fn>(kSlotPolyTrace))
        return;
    if (!g_testCopy) {
        void* cv = Buddy_GetEngineCvar("maxentities", "1024", 0, nullptr);
        g_testEdicts = static_cast<int>(Buddy_ReadCvarValue(cv, 1024.0f));
        if (g_testEdicts < 1 || g_testEdicts > 1024)
            g_testEdicts = 1024;
        g_testCopy = static_cast<unsigned char*>(std::malloc(g_testEdicts * kLinkedBytes));
        if (!g_testCopy)
            return;
    }
    for (int i = 0; i < g_testEdicts; ++i)
        std::memcpy(g_testCopy + i * kLinkedBytes, edicts + i * kEdictStride, kLinkedBytes);
    ++g_test.pictures;
    for (int i = 0; i < 50 && g_test.left > 0; ++i)
        TestShot(now);
    if (g_test.left > 0 && g_test.pictures < 3000)
        return;
    g_test.left = 0;
    TestReport();
    std::free(g_testCopy);
    g_testCopy = nullptr;
}

}  // namespace

// --------------------------------------------------------------------------- pictures and commands

void LagComp_SvFramePost(int msec) {
    (void)msec;
    if (!ServerTickGate_Ticked())
        return;
    if (g_shooter || g_movedCount)
        EndShot();
    if (!LagComp_Enabled()) {
        if (g_recording)
            for (Player& p : g_players)
                p.history.Clear();
        g_recording = false;
        g_test.left = 0;
        return;
    }
    g_recording = true;
    const double now = NowMs();
    if (g_test.left > 0)
        TestPicture(now);
    const int n = MaxClients();
    for (int slot = 1; slot <= n; ++slot) {
        char* ent = Edict(slot);
        if (!ent)
            return;
        g_players[slot].history.Push(now, PlaceOf(ent), Stands(ent));
    }
    WriteLog(now);
    g_lastPicture = now;
}

void LagComp_ClientThinkPre(void*& client, void*& cmd) {
    if (!LagComp_Enabled() || !client || !cmd)
        return;
    char* first = EngineClient(1);
    const std::size_t d = static_cast<std::size_t>(static_cast<char*>(client) - first);
    if (!first || d % kClientStride != 0 || d / kClientStride >= kMaxSlots)
        return;
    g_players[d / kClientStride + 1].commands.Note(
        NowMs(), (Field<unsigned char>(cmd, 1) & 1) != 0, Field<std::int16_t>(cmd, 4),
        Field<std::int16_t>(cmd, 6));
}

void LagComp_SpawnPost(void* ent) {
    if (const int slot = SlotOf(ent)) {
        g_players[slot].history.Clear();
        g_log[slot].count = 0;
    }
}

// --------------------------------------------------------------------------- command

namespace {

void Report() {
    Say("[unlag] %s, at most %.0f ms back%s\n", LagComp_Enabled() ? "ON" : "off",
        LagComp_MaxMs(), g_fakePing >= 0 ? ", TEST: bots count as persons" : "");
    Say("[unlag]  sl name             ping  back mean  shots   hits\n");
    const int n = MaxClients();
    for (int slot = 1; slot <= n; ++slot) {
        char* ent = Edict(slot);
        if (!ent || !Field<int>(ent, kInuseOfs) || !Field<char*>(ent, kClientOfs))
            continue;
        const Player& p = g_players[slot];
        const bool person = IsPerson(slot, ent);
        Say("[unlag]  %2d %-16.16s %4.0f  %4.0f %4.0f %6d %6d%s\n", slot - 1,
            Field<char*>(ent, kClientOfs) + 0x2CC, person ? PingOf(slot) : 0.0, p.back,
            p.shots ? p.backSum / p.shots : 0.0, p.shots, p.hits, person ? "" : "  bot");
    }
    Say("[unlag] there and back: %u shots, mean %.4f ms, longest %.4f ms; foreign %u, "
        "relinked %u\n",
        g_shotTime.count, g_shotTime.count ? g_shotTime.sumMs / g_shotTime.count : 0.0,
        g_shotTime.maxMs, g_foreign, g_relinked);
}

const char* Arg(int i) {
    if (!detour_Cmd_Argc::oCmd_Argc || !detour_Cmd_Argv::oCmd_Argv || SOF_EP_Cmd_Argc() <= i)
        return "";
    const char* s = SOF_EP_Cmd_Argv(i);
    return s ? s : "";
}

}  // namespace

extern "C" void __cdecl sofbuddy_unlag_f() {
    const char* what = Arg(1);
    if (!what[0]) {
        Report();
    } else if (!std::strcmp(what, "reset")) {
        for (Player& p : g_players) {
            p.shots = p.hits = 0;
            p.back = p.backSum = 0;
        }
        g_shotTime = Timing();
        g_foreign = g_relinked = 0;
        Say("[unlag] numbers cleared\n");
    } else if (!std::strcmp(what, "test")) {
        if (!LagComp_Enabled()) {
            Say("[unlag] set _sofbuddy_unlag 1 first\n");
            return;
        }
        int n = std::atoi(Arg(2));
        if (n < 1 || n > 100000)
            n = 10000;
        g_test = Test();
        g_test.left = n;
        Say("[unlag] test with %d shots starts\n", n);
    } else if (!std::strcmp(what, "bots")) {
        const char* ms = Arg(2);
        g_fakePing = ms[0] >= '0' && ms[0] <= '9' ? std::atoi(ms) : -1;
        Say(g_fakePing >= 0 ? "[unlag] TEST: bots shoot as persons with ping %d\n"
                            : "[unlag] bots shoot as bots\n",
            g_fakePing);
    } else {
        Say("[unlag] sofbuddy_unlag [reset | test [shots] | bots <ping>|off]\n");
    }
}

// --------------------------------------------------------------------------- start and end

namespace {

void InstallCommand(const char* name, void* fn) {
    constexpr unsigned kRvaCmdFunctions = 0x241840;
    HMODULE h = Buddy_EngineModule();
    for (void* node = h ? Field<void*>(h, kRvaCmdFunctions) : nullptr; node;
         node = Field<void*>(node, 0)) {
        const char* have = Field<const char*>(node, 4);
        if (have && !std::strcmp(have, name)) {
            Field<void*>(node, 8) = fn;
            return;
        }
    }
    SOF_EP_Cmd_AddCommand(const_cast<char*>(name), fn);
}

}  // namespace

void LagComp_OnGameDllLoaded(void* game_export) {
    (void)game_export;
    LagComp_InitCvars();
    g_game = GetModuleHandleA("oldgamex86.dll");
    g_link = GiSlot<link_fn>(kSlotLink);
    g_unlink = GiSlot<link_fn>(kSlotUnlink);
    if (!detour_Cmd_AddCommand::oCmd_AddCommand) {
        PrintOut(PRINT_BAD, "[unlag] Cmd_AddCommand unavailable - no command\n");
        return;
    }
    InstallCommand("sofbuddy_unlag", reinterpret_cast<void*>(&sofbuddy_unlag_f));
}
