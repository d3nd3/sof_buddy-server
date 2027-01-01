#include "cvar.h"
#include "buddy_import.h"

namespace {

void* g_cvOn = nullptr;
void* g_cvMax = nullptr;

}  // namespace

void LagComp_InitCvars() {
    // Not archived: an experiment that a restart ends, unless the server's own
    // config switches it on.
    if (!g_cvOn)
        g_cvOn = Buddy_GetEngineCvar("_sofbuddy_unlag", "0", 0, nullptr);
    if (!g_cvMax)
        g_cvMax = Buddy_GetEngineCvar("_sofbuddy_unlag_max", "250", 0, nullptr);
}

bool LagComp_Enabled() { return g_cvOn && Buddy_ReadCvarValue(g_cvOn, 0.0f) != 0.0f; }

double LagComp_MaxMs() {
    const double v = Buddy_ReadCvarValue(g_cvMax, 250.0f);
    return !(v > 0.0) ? 0.0 : v > 400.0 ? 400.0 : v;
}
