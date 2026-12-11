#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "windows.h"
#include "buddy_import.h"
#include "log.h"

namespace fake {
std::int64_t qpc = 0;
constexpr std::int64_t kHz = 1000000;
void AdvanceMs(double ms) { if (ms > 0) qpc += static_cast<std::int64_t>(ms * 1000.0 + 0.5); }

struct Cvar {
    char* name; char* string; char* latched; int flags; int unknown; int modified;
    float value; void* next;
};
static_assert(sizeof(Cvar) == 0x20, "cvar_t stub");
std::vector<Cvar*> cvars;
Cvar* Find(const char* name) {
    for (Cvar* c : cvars)
        if (std::strcmp(c->name, name) == 0) return c;
    return nullptr;
}
}

BOOL QueryPerformanceCounter(LARGE_INTEGER* out) {
    out->QuadPart = fake::qpc;
    return 1;
}
BOOL QueryPerformanceFrequency(LARGE_INTEGER* out) {
    out->QuadPart = fake::kHz;
    return 1;
}

extern "C" void* Buddy_GetEngineCvar(const char* name, const char* value, int flags, void*) {
    if (fake::Cvar* e = fake::Find(name)) return e;
    auto* c = static_cast<fake::Cvar*>(std::calloc(1, sizeof(fake::Cvar)));
    c->name = strdup(name);
    c->string = strdup(value);
    c->flags = flags;
    c->value = static_cast<float>(std::atof(value));
    fake::cvars.push_back(c);
    return c;
}
extern "C" float Buddy_ReadCvarValue(void* cv, float def) {
    if (!cv) return def;
    return *reinterpret_cast<float*>(static_cast<char*>(cv) + 0x18);
}

bool CpuOpt_Enabled() { return true; }

void cmdcost_RegisterAddonsCmd() {}
void cmdcost_RegisterEventsCmd() {}
void cmdcost_RegisterSofplusCmds() {}

#include "../../../src/features/cpu_optimizations/cmd_cost/cvar.cpp"
#include "../../../src/features/cpu_optimizations/cmd_cost/cmd_cost.cpp"

int g_failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { ++g_failures; \
    std::printf("  FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); \
    std::printf("\n"); } } while (0)

static void Run(const char* line, double ms) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%s", line);
    char* p = buf;
    cmdcost_CmdPre(p);
    fake::AdvanceMs(ms);
    cmdcost_CmdPost(p);
}

static void MarkerFn() {}
static void OtherFn() {}

static void Test_RemovedNodeIsNotTouched() {
    using namespace cmdcost;
    struct Node {
        void* next;
        const char* name;
        CmdFn fn;
    };
    Node a = {nullptr, "test_removed", &MarkerFn};
    Node b = {nullptr, "test_live", &MarkerFn};
    a.next = &b;
    void* head = &a;

    void** savedHead = g.cmdHead;
    const int savedWraps = g.wraps;
    const bool savedPatched = g.patched;
    g.cmdHead = &head;
    g.wraps = 0;
    g.patched = false;

    WrapAll();
    CHECK(a.fn == &::TimedCmd, "removed-test node a not wrapped");
    CHECK(b.fn == &::TimedCmd, "removed-test node b not wrapped");

    // Simulate Cmd_RemoveCommand: unlink a, leave its storage poisoned.
    head = &b;
    a.fn = &OtherFn;
    UnwrapAll();
    CHECK(a.fn == &OtherFn, "unlinked node was written after removal");
    CHECK(b.fn == &MarkerFn, "live node was not restored");

    g.cmdHead = savedHead;
    g.wraps = savedWraps;
    g.patched = savedPatched;
}

static void Test_LongCommandName() {
    using namespace cmdcost;
    const char* name =
        "sp_sc_this_is_a_very_long_command_name_that_exceeds_thirty_two_characters";
    InstallOrig(name, &MarkerFn);
    CHECK(FindOrig(name) == &MarkerFn, "long command name was truncated");
}

static void Test_DuplicateNameRemovalDoesNotStrandOldNode() {
    using namespace cmdcost;
    struct Node {
        void* next;
        const char* name;
        CmdFn fn;
    };
    Node oldNode = {nullptr, "test_duplicate", &MarkerFn};
    Node newNode = {nullptr, "test_duplicate", &OtherFn};
    void* head = &oldNode;

    void** savedHead = g.cmdHead;
    const int savedWraps = g.wraps;
    const bool savedPatched = g.patched;
    g.cmdHead = &head;
    g.wraps = 0;
    g.patched = false;

    WrapAll();
    CHECK(oldNode.fn == &::TimedCmd, "duplicate: old node not wrapped");

    // Add a newer command with the same folded name. The engine will execute
    // the newer one; the older one must be restored, not left in TimedCmd with
    // no wrap after the name entry moves.
    newNode.next = &oldNode;
    head = &newNode;
    WrapAll();
    CHECK(oldNode.fn == &MarkerFn, "duplicate: old node stranded in TimedCmd");
    CHECK(newNode.fn == &::TimedCmd, "duplicate: newer node not wrapped");

    // Removing the newer one makes the old one visible again; it must have a
    // usable original.
    oldNode.next = nullptr;
    head = &oldNode;
    UnwrapAll();
    CHECK(oldNode.fn == &MarkerFn, "duplicate: old node not restored");

    g.cmdHead = savedHead;
    g.wraps = savedWraps;
    g.patched = savedPatched;
}

static void MutatingTokenFn() {
    // What Cmd_TokenizeString does to cmd_argv[0] when a handler executes a
    // nested command: the old string is freed/replaced.
    std::strcpy(cmdcost::g.cmdArgv[0], "wait");
    fake::AdvanceMs(0.25);
}

static void Test_TimedCmdCopiesNameBeforeHandler() {
    using namespace cmdcost;
    char token[64] = "sp_sc_cvar_math_add";
    char* argv[1] = {token};
    char** savedArgv = g.cmdArgv;
    g.cmdArgv = argv;
    InstallOrig("sp_sc_cvar_math_add", &MutatingTokenFn);

    const int add = Find("sp_sc_cvar_math_add");
    const int sub = Find("wait");
    CHECK(add != kCmdCount && sub != kCmdCount, "test names missing from catalog");
    g.slot[add] = Slot{};
    g.slot[sub] = Slot{};

    TimedCmd();
    CHECK(g.slot[add].n == 1, "TimedCmd did not record the invoked name");
    CHECK(g.slot[sub].n == 0, "TimedCmd attributed the sample to the nested token");

    g.cmdArgv = savedArgv;
}

static int g_mapSpins = 0;
static void MapSpy() { ++g_mapSpins; }

static void Test_SpinSkipIsCaseInsensitive() {
    using namespace cmdcost;
    InstallOrig("map", &MapSpy);
    g_mapSpins = 0;
    Spin("MAP", 1, 0);
    CHECK(g_mapSpins == 0, "uppercase MAP bypassed the spin skip list");

    InstallOrig("quit", &MapSpy);
    Spin("QUIT", 1, 0);
    CHECK(g_mapSpins == 0, "quit was not skipped");

    InstallOrig("svdemo_start", &MapSpy);
    Spin("SVDEMO_START", 1, 0);
    CHECK(g_mapSpins == 0, "svdemo_ prefix was not skipped");
}

int main() {
    cmdcost_OnGameDllLoaded(nullptr);
    if (fake::Cvar* on = fake::Find("_sofbuddy_cmdcost"))
        on->value = 1.f;
    CHECK(cmdcost::g.ready, "clock not ready");
    CHECK(cmdcost::PredictMs("sp_sc_cvar_math_add") == 0.f, "predicted before samples");

    for (int i = 0; i < 4; ++i)
        Run("sp_sc_cvar_math_add wcnt 1", 2.0);
    float p = cmdcost::PredictMs("sp_sc_cvar_math_add extra");
    CHECK(p > 1.5f && p < 2.5f, "ema %.3f not ~2ms", p);
    float pu = cmdcost::PredictMs("SP_SC_CVAR_MATH_ADD extra");
    CHECK(pu > 1.5f && pu < 2.5f, "uppercase command did not predict (%.3f)", pu);
    CHECK(cmdcost::g.maxMs > 1.9 && cmdcost::g.maxMs < 2.1, "max %.3f", cmdcost::g.maxMs);

    Run("wait", 8.0);
    CHECK(cmdcost::g.maxMs > 7.5, "wait did not become worst (%.3f)", cmdcost::g.maxMs);
    CHECK(cmdcost::PredictMs("nope") == 0.f, "unknown predicted");

    cmdcost::Dump();
    cmdcost::Reset();
    CHECK(cmdcost::g.maxMs == 0, "reset max");
    CHECK(cmdcost::PredictMs("wait") == 0.f, "reset wait ema");

    static int g_spins = 0;
    g_spins = 0;
    cmdcost::InstallOrig("sp_sc_cvar_math_add", []() {
        ++g_spins;
        fake::AdvanceMs(0.001);
    });
    cmdcost::Spin("sp_sc_cvar_math_add", 0);
    CHECK(g_spins >= 1000, "adaptive spin too few (%d)", g_spins);
    CHECK(cmdcost::g.maxMs > 0.0005, "spin per-call low %.6f", cmdcost::g.maxMs);
    CHECK(cmdcost::g.maxMs < 0.002, "spin per-call high %.6f", cmdcost::g.maxMs);

    Test_RemovedNodeIsNotTouched();
    Test_LongCommandName();
    Test_DuplicateNameRemovalDoesNotStrandOldNode();
    Test_TimedCmdCopiesNameBeforeHandler();
    Test_SpinSkipIsCaseInsensitive();

    if (g_failures == 0)
        std::printf("All cmd_cost tests passed.\n");
    else
        std::printf("%d failure(s).\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
