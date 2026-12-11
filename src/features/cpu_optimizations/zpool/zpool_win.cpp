// Platform glue: locating the engine image. Kept apart from zpool.cpp so the
// pool logic stays free of <windows.h> and can be exercised host-side.

#include "zpool.h"
#include "engine.h"

#include <cstddef>
#include <cstdint>
#include <windows.h>

namespace zpool {
namespace {

HMODULE EngineModule() {
    // The dedicated server ships under several names, and in every case the
    // engine *is* the process image - so the unnamed handle is the reliable
    // answer; the named lookups just make the common cases obvious.
    if (HMODULE h = GetModuleHandleA("SoF.exe"))
        return h;
    if (HMODULE h = GetModuleHandleA("SoF-spsv.exe"))
        return h;
    return GetModuleHandleA(nullptr);
}

bool IsSafeMemoryBlock(const void* ptr, std::size_t size) {
    auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    if (!ptr || size == 0 || addr + size < addr)
        return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT)
        return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))
        return false;
    return addr + size <=
           reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

bool IsValidModuleRva(HMODULE h, unsigned rva, unsigned size) {
    if (!h || size == 0)
        return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(h);
    if (!IsSafeMemoryBlock(dos, sizeof(IMAGE_DOS_HEADER)) ||
        dos->e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        reinterpret_cast<const char*>(dos) + dos->e_lfanew);
    if (!IsSafeMemoryBlock(nt, sizeof(IMAGE_NT_HEADERS)) ||
        nt->Signature != IMAGE_NT_SIGNATURE)
        return false;
    return rva <= nt->OptionalHeader.SizeOfImage &&
           rva + size <= nt->OptionalHeader.SizeOfImage;
}

}  // namespace

bool Bind() {
    HMODULE mod = EngineModule();
    if (!mod)
        return false;
    // Validate every engine global before BindAt dereferences it. zpool is
    // opt-in, but enabling it on a different build must fail closed rather
    // than poke unrelated memory.
    if (!IsValidModuleRva(mod, kRvaZChainSentinel,
                          kOfsNext + sizeof(void*)) ||
        !IsValidModuleRva(mod, kRvaZCount, sizeof(std::int32_t)) ||
        !IsValidModuleRva(mod, kRvaZBytes, sizeof(std::int32_t)))
        return false;
    return BindAt(reinterpret_cast<unsigned char*>(mod));
}

}  // namespace zpool
