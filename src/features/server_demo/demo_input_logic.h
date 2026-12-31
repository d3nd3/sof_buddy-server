#pragma once

// Pure helpers for demomap viewer input (host-testable).

#include <cstddef>
#include <vector>

namespace svdemo {

constexpr unsigned char kButtonUse = 2;  // q_shared.h: BUTTON_USE

// Updates `was_held` and returns true on a released-to-pressed edge.
inline bool UsePressed(unsigned char buttons, bool* was_held) {
    if (!was_held)
        return false;
    const bool held = (buttons & kButtonUse) != 0;
    const bool pressed = held && !*was_held;
    *was_held = held;
    return pressed;
}

// Next/previous slot in recorded group order, wrapping. When `current` is
// absent from the group, scanning starts from the first slot (the existing
// svdemo_pov_next/prev behavior).
inline int CycledSlot(const std::vector<int>& slots, int current, int step) {
    if (slots.empty() || step == 0)
        return 0;
    int pos = 0;
    for (int i = 0; i < static_cast<int>(slots.size()); ++i) {
        if (slots[static_cast<std::size_t>(i)] == current) {
            pos = i;
            break;
        }
    }
    int next = pos + (step > 0 ? 1 : -1);
    if (next < 0)
        next = static_cast<int>(slots.size()) - 1;
    if (next >= static_cast<int>(slots.size()))
        next = 0;
    return slots[static_cast<std::size_t>(next)];
}

}  // namespace svdemo
