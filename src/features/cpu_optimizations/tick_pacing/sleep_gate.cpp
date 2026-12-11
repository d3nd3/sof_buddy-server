// Sleep-skip gate for WinMain's dedicated-server Sleep(1).
//
// retail disassembly, SoF.exe base 0x20000000 (SoF-spsv.exe shares .text):
//   0x2006639D  push 1                  ; dwMilliseconds
//   0x2006639F  call ds:Sleep           ; IAT slot @0x2011114C (FF 15 disp32)
//   0x200663A5  ...                     ; return address
// Reached only when the `dedicated` cvar exists and is nonzero; the client
// loop (quit path) never sleeps here.
//
// Mechanism: patch the IAT slot to our gate. The gate skips the sleep only
// for that one return address, only for 1ms sleeps, and only while a tick is
// due within the spin window on a running dedicated map. Everything else
// falls through to the real Sleep. `_sofbuddy_tickpace_spin_ms 0` is
// bit-identical stock for the spin path (default is 2).
//
// Reload safety: spsv FreeLibrary/reloads this DLL between game restarts, so
// a previous instance may have left our gate address in the slot. Install
// writes the gate unconditionally (after proving the slot readable and noting
// what it held), and remove writes the real Sleep back. We are the only
// writer of this slot - spsv hooks WinMain's *other* call (its
// Sys_Millisec_Hook patches the Sys_Milliseconds call at 0x20066412).

#include "sleep_gate.h"
#include "cvar.h"
#include "engine.h"
#include "../cpuopt.h"
#include "../cmdtext_parking/cmdpark.h"

#include "buddy_import.h"
#include "log.h"

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace tickpace {
namespace {

// IAT slot of Sleep in the engine image, the WinMain call that uses it, and
// the return address past that call.
constexpr unsigned kRvaSleepIAT = 0x11114C;      // ds:Sleep @0x2011114C
constexpr unsigned kRvaWinMainSleepCall = 0x6639D;  // push 1 / call ds:Sleep
constexpr unsigned kRvaWinMainSleepRet = 0x663A5;   // past `call ds:Sleep`

typedef void(WINAPI* SleepFn)(DWORD);

void WINAPI SleepGate(DWORD ms);

SleepFn g_origSleep = nullptr;
void** g_slot = nullptr;
void*  g_originalSlot = nullptr;
bool   g_installed = false;

/** True when p lies in this DLL's loaded image. Used to recognise a gate left
 *  behind by a previous generation (spsv unloads/reloads us) while leaving a
 *  third-party IAT hook untouched. */
bool InOurImage(const void* p) {
    if (!p)
        return false;
    MEMORY_BASIC_INFORMATION self = {};
    if (VirtualQuery(reinterpret_cast<const void*>(&SleepGate), &self, sizeof(self)) == 0)
        return false;
    const auto addr = reinterpret_cast<std::uintptr_t>(p);
    const auto base = reinterpret_cast<std::uintptr_t>(self.AllocationBase);
    const auto end  = base + self.RegionSize;
    return addr >= base && addr < end;
}

bool MappedCode(const void* p) {
    if (!p)
        return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT)
        return false;
    return !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}

HMODULE SleepGateExeMod() {
    if (HMODULE h = GetModuleHandleA("SoF.exe"))
        return h;
    if (HMODULE h = GetModuleHandleA("SoF-spsv.exe"))
        return h;
    return GetModuleHandleA(nullptr);
}

bool Readable(const void* p, std::size_t n) {
    if (!p || n == 0)
        return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT)
        return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))
        return false;
    const auto addr = reinterpret_cast<std::uintptr_t>(p);
    return addr + n <=
           reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

/** True when [rva, rva+len) is inside the module's mapped image. */
bool RvaInImage(HMODULE mod, unsigned rva, unsigned len) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(mod);
    if (!Readable(dos, sizeof(*dos)) || dos->e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        reinterpret_cast<const char*>(dos) + dos->e_lfanew);
    if (!Readable(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE)
        return false;
    const DWORD size = nt->OptionalHeader.SizeOfImage;
    return rva < size && len <= size - rva;
}

bool WritableDword(void* p) {
    if (!p)
        return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT)
        return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))
        return false;
    const auto addr = reinterpret_cast<std::uintptr_t>(p);
    return addr + sizeof(void*) <=
           reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

bool WriteSlot(void** slot, void* value) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
        return false;
    *slot = value;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

inline void* CallerReturnAddress() {
#if defined(_MSC_VER)
    return _ReturnAddress();
#else
    return __builtin_return_address(0);
#endif
}

void WINAPI SleepGate(DWORD ms) {
    void* ret = CallerReturnAddress();
    if (ret != nullptr && ret == SleepGate_WinMainSleepRet() &&
        SleepGate_ShouldSkip(ms, ret)) {
        return;
    }
    SleepFn orig = g_origSleep;
    if (orig)
        orig(ms);
}

}  // namespace

void* SleepGate_WinMainSleepRet() {
    HMODULE exe = SleepGateExeMod();
    if (!exe)
        return nullptr;
    return reinterpret_cast<char*>(exe) + kRvaWinMainSleepRet;
}

bool SleepGate_ShouldSkip(DWORD ms, void* retaddr) {
    if (ms != 1)
        return false;
    if (retaddr == nullptr || retaddr != SleepGate_WinMainSleepRet())
        return false;
    if (!EngineReady())
        return false;
    if (!IsDedicated() || !ServerRunning())
        return false;

    const Config cfg = ReadConfig();

    // `_sofbuddy_tickpace` master (also off when `_sofbuddy_cpuopt 0`): drain-
    // boundary one-shot from SvFramePre (skip Sleep only, no msec credit).
    if (cfg.enabled && ConsumeSkipNextSleep())
        return true;

    const std::int64_t realtime =
        static_cast<std::int64_t>(*Engine().svsRealtime) -
        static_cast<std::int64_t>(CurrentSettleMs());
    const std::int32_t until = static_cast<std::int32_t>(
        static_cast<std::int64_t>(*Engine().svTime) - realtime);
    const float window = SpinWindowMs();

    // `cmdtext_parking`: strict only drips parked bytes on a fired game tick
    // (SvFramePost). Skipping Sleep for any non-empty park between ticks
    // would spin WinMain at 100% with no drain — connect storms fill the park
    // from SV_ReadPackets and trigger exactly that. Only skip when a tick is
    // due soon (same window as spin) so the loop can reach the post-tick drip.
    if (cmdpark::HoldArmed() && cmdpark::ParkBytes() > 0 && window > 0.0f &&
        static_cast<double>(until) <= static_cast<double>(window))
        return true;

    // Spin window: `_sofbuddy_tickpace` master && `_sofbuddy_tickpace_spin_ms` > 0.
    if (!cfg.enabled)
        return false;
    if (!(window > 0.0f))
        return false;
    return static_cast<double>(until) <= static_cast<double>(window);
}

void SleepGate_Install() {
    if (g_installed)
        return;
    HMODULE exe = SleepGateExeMod();
    if (!exe) {
        PrintOut(PRINT_BAD, "[tick_pacing] sleep gate: engine module not found - off\n");
        return;
    }
    // Do not trust the RVAs on an unrecognised image. The call-site bytes are
    // the exact stock `push 1 / call ds:Sleep`; the IAT address is encoded in
    // them. Without this, a different build could make us write a random
    // writable dword that happens to sit at the same RVA.
    static const unsigned char kSleepCall[8] = {
        0x6A, 0x01, 0xFF, 0x15, 0x4C, 0x11, 0x11, 0x20};
    if (!RvaInImage(exe, kRvaSleepIAT, sizeof(void*)) ||
        !RvaInImage(exe, kRvaWinMainSleepCall, sizeof(kSleepCall)) ||
        std::memcmp(reinterpret_cast<char*>(exe) + kRvaWinMainSleepCall, kSleepCall,
                    sizeof(kSleepCall)) != 0) {
        PrintOut(PRINT_BAD, "[tick_pacing] sleep gate: WinMain Sleep call not recognised - off\n");
        return;
    }
    void** slot = reinterpret_cast<void**>(reinterpret_cast<char*>(exe) + kRvaSleepIAT);
    if (!WritableDword(slot)) {
        PrintOut(PRINT_BAD, "[tick_pacing] sleep gate: IAT slot not writable - off\n");
        return;
    }
    HMODULE kernel = GetModuleHandleA("kernel32");
    void* realSleep = kernel ? reinterpret_cast<void*>(GetProcAddress(kernel, "Sleep")) : nullptr;
    if (!realSleep) {
        PrintOut(PRINT_BAD, "[tick_pacing] sleep gate: kernel32 Sleep not found - off\n");
        return;
    }
    // Wine/Windows may bind the IAT to kernelbase's Sleep while kernel32's
    // export is only a forwarder. Both are stock, neither is a foreign hook.
    HMODULE kernelbase = GetModuleHandleA("kernelbase");
    void* realSleepBase = kernelbase
        ? reinterpret_cast<void*>(GetProcAddress(kernelbase, "Sleep"))
        : nullptr;
    // Never clobber another module's IAT hook. A previous generation of this
    // DLL is recognised by its address range and is safe to replace; anything
    // else leaves the feature off.
    void* current = *slot;
    const bool stockSleep = current == realSleep ||
                            (realSleepBase && current == realSleepBase);
    if (!stockSleep && !InOurImage(current) && MappedCode(current)) {
        PrintOut(PRINT_BAD,
                 "[tick_pacing] sleep gate: IAT slot already hooked (%p) - off\n",
                 current);
        return;
    }
    g_originalSlot = current;
    g_origSleep = reinterpret_cast<SleepFn>(stockSleep ? current : realSleep);
    g_slot = slot;
    if (!WriteSlot(slot, reinterpret_cast<void*>(&SleepGate))) {
        PrintOut(PRINT_BAD, "[tick_pacing] sleep gate: patch failed - off\n");
        g_originalSlot = nullptr;
        g_origSleep = nullptr;
        g_slot = nullptr;
        return;
    }
    g_installed = true;
}

void SleepGate_Remove() {
    if (!g_installed || !g_slot)
        return;
    // If another module replaced our gate after install, their hook is now the
    // live one. Restoring our saved stock pointer would silently destroy it.
    // Leave the slot alone and just forget our state.
    void* current = *g_slot;
    if (current != reinterpret_cast<void*>(&SleepGate)) {
        PrintOut(PRINT_BAD,
                 "[tick_pacing] sleep gate: slot changed under us (%p) - leaving it\n",
                 current);
        g_installed = false;
        g_originalSlot = nullptr;
        g_origSleep = nullptr;
        g_slot = nullptr;
        return;
    }
    HMODULE kernel = GetModuleHandleA("kernel32");
    void* realSleep = kernel ? reinterpret_cast<void*>(GetProcAddress(kernel, "Sleep")) : nullptr;
    void* restore = g_originalSlot;
    // A stale gate from a previous generation of this DLL points into our
    // (possibly remapped) image; restore the real Sleep instead. A foreign
    // hook is preserved exactly.
    if (!restore || !MappedCode(restore) || InOurImage(restore))
        restore = realSleep;
    if (restore)
        WriteSlot(g_slot, restore);
    g_installed = false;
    g_originalSlot = nullptr;
    g_origSleep = nullptr;
    g_slot = nullptr;
}

}  // namespace tickpace
