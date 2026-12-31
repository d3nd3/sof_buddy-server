#pragma once

// Tick gate for SV_Frame Post callbacks.
//
// SV_Frame runs on every host loop (up to ~1000 Hz with qpc_timer), but the
// game tick itself runs at 10 Hz. Hooks that do slot scans, cvar reads or
// network pacing must only run on the ticks where sv.framenum advanced.
//
// A core SV_Frame Post hook (highest priority) observes sv.framenum before
// any feature callback runs. Feature callbacks then simply ask
// ServerTickGate_Ticked() and return early on non-tick frames.

#include <cstdint>

struct TickGateState {
    int lastFrame = 0;
    bool seen = false;
    bool ticked = false;

    // Observe one SV_Frame Post. Returns true only when sv.framenum advanced
    // by exactly one (a real game tick). A map load resets sv.framenum to 0;
    // that reset is not a tick, and the next real tick (0 -> 1) is.
    bool Observe(int frame) {
        const bool first = !seen;
        seen = true;
        if (first) {
            ticked = true;
        } else {
            ticked = static_cast<std::uint32_t>(frame) ==
                     static_cast<std::uint32_t>(lastFrame) + 1u;
        }
        lastFrame = frame;
        return ticked;
    }
};

/** Core SV_Frame Post hook (priority 100): samples sv.framenum once per frame. */
void ServerTickGate_SvFramePost(int msec);

/** True when the current SV_Frame executed a game tick. Valid in SV_Frame
 *  Post callbacks that run after the core tick gate hook. */
bool ServerTickGate_Ticked();
