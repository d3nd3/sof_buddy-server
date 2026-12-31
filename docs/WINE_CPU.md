# Less processor use on the Wine servers

Measured on node2 on 31 December 2026 with the installed `gamex86.dll` (SoF Buddy) under Wine 6.0.3.

## What happens

An empty server uses about half a processor core, day and night: about 32% in `SoF-spsv.exe` and 20% in its `wineserver`.
Most of it is one question that is asked in the frame code:

```cpp
if (HMODULE h = GetModuleHandleA("SoF.exe")) return h;
if (HMODULE h = GetModuleHandleA("SoF-spsv.exe")) return h;
```

Our servers run as `SoF-spsv.exe`, so the first question always fails. When a name is not among the loaded modules,
Wine looks for the file, finds `SoF.exe` in the server folder, opens it, maps all 4 MB of it and throws it away again.
It does that several hundred times a second. (`strace -c` on an empty server shows it: `statx` and `mmap2` on `SoF.exe`.)

## The fix

Ask for the name that is there first, and remember the answer. The program file never changes while it runs:

```cpp
inline HMODULE Buddy_EngineModule() {
    static HMODULE h = [] {
        HMODULE m = GetModuleHandleA("SoF-spsv.exe");
        if (!m) m = GetModuleHandleA("SoF.exe");
        return m ? m : GetModuleHandleA(nullptr);
    }();
    return h;
}
```

The shared helper lives in `include/buddy_module.h`. Every former `GetModuleHandleA("SoF.exe")`
call site in `src/` and `include/` uses it, including the engine-module lookup in
`src/detours.cpp`; there is no per-call named module lookup left.

## What it gives

Tried in the memory of two running servers, by pointing the 61 places that use the name `SoF.exe` to `SoF-spsv.exe`:

| Server | Before | After |
|---|---|---|
| test server, empty | 32.2% + 20.5% wineserver | 14.2% + 2.5% |
| private bomb mode server, 10 bots | 35.3% + 20.3% wineserver | 18.3% + 2.3% |

That is about a third of a core for each server, more than one core for the three public ones together. Nothing changes in the game.

## Where it stands

- The source fix is in this repository.
- The public servers still run the old DLL until it is deployed and restarted.
- The earlier in-memory change on the private bomb mode server was lost when that server restarted.
