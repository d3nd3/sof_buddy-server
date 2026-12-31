#include <climits>
#include <cstdio>

#include "tick_gate.h"

static int g_fails = 0;
#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::printf("FAIL %d: %s\n", __LINE__, #cond);                     \
            ++g_fails;                                                         \
        }                                                                      \
    } while (0)

int main() {
    TickGateState gate;
    // First observation counts as a change so startup work can run.
    CHECK(gate.Observe(1));
    CHECK(gate.ticked);
    // Subsequent host frames with no game tick stay gated off.
    CHECK(!gate.Observe(1));
    CHECK(!gate.Observe(1));
    // One tick advances sv.framenum exactly once.
    CHECK(gate.Observe(2));
    CHECK(!gate.Observe(2));
    CHECK(gate.Observe(3));
    // A map load resets sv.framenum to 0; the reset frame is not a tick, and
    // the next real tick (0 -> 1) is.
    CHECK(!gate.Observe(0));
    CHECK(!gate.Observe(0));
    CHECK(gate.Observe(1));
    // A skipped frame is not a tick either (must be exactly +1).
    CHECK(!gate.Observe(5));
    CHECK(gate.Observe(6));
    // 32-bit wrap must be detected as +1, not ignored.
    TickGateState wrap;
    CHECK(wrap.Observe(INT32_MAX));
    CHECK(!wrap.Observe(INT32_MAX));
    CHECK(wrap.Observe(INT32_MIN));
    CHECK(!wrap.Observe(INT32_MIN));
    CHECK(wrap.Observe(INT32_MIN + 1));
    if (g_fails) {
        std::printf("tick_gate: %d failure(s)\n", g_fails);
        return 1;
    }
    std::printf("tick_gate: all checks passed\n");
    return 0;
}
