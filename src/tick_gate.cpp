#include "tick_gate.h"

#include <cstdint>
#include <windows.h>

namespace {

// sv.framenum: incremented once by SV_RunGameFrame for every game tick.
// Shared .text/.data layout of SoF.exe and SoF-spsv.exe (base 0x20000000).
constexpr unsigned kRvaSvFramenum = 0x3A1F30;

HMODULE ExeMod() {
    if (HMODULE h = GetModuleHandleA("SoF.exe"))
        return h;
    if (HMODULE h = GetModuleHandleA("SoF-spsv.exe"))
        return h;
    return nullptr;
}

volatile int* ResolveFramenum() {
    static bool resolved = false;
    static volatile int* ptr = nullptr;
    if (resolved)
        return ptr;
    resolved = true;
    HMODULE h = ExeMod();
    if (!h)
        return nullptr;
    void* addr = reinterpret_cast<char*>(h) + kRvaSvFramenum;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0 ||
        mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return nullptr;
    const auto end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (reinterpret_cast<std::uintptr_t>(addr) + sizeof(int) > end)
        return nullptr;
    ptr = reinterpret_cast<volatile int*>(addr);
    return ptr;
}

TickGateState g_gate;

}  // namespace

void ServerTickGate_SvFramePost(int msec) {
    (void)msec;
    volatile int* p = ResolveFramenum();
    if (!p) {
        g_gate.ticked = false;
        return;
    }
    g_gate.Observe(*p);
}

bool ServerTickGate_Ticked() {
    return g_gate.ticked;
}
