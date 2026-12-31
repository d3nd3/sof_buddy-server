#pragma once

#include <windows.h>

// Handle to the running SoF engine image, resolved once per process.
//
// The dedicated servers run as SoF-spsv.exe. Asking for "SoF.exe" first made
// Wine look for that file on every call, map the whole image and discard it
// again. Probe the server executable name first, then fall back to the other
// names; the module handle cannot change while this DLL is loaded, so cache it.
inline HMODULE Buddy_EngineModule() {
    static HMODULE h = [] {
        HMODULE m = GetModuleHandleA("SoF-spsv.exe");
        if (!m)
            m = GetModuleHandleA("SoF.exe");
        return m ? m : GetModuleHandleA(nullptr);
    }();
    return h;
}
