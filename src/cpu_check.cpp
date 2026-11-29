// The process entry point: checks that the CPU runs what the rest of sludgemu is built for (x86-64-v3,
// the AVX2 generation; titles we run require AVX2 too) before any of it runs, then starts the C runtime.
//
// This file alone is built for baseline x86-64 and without stack cookies (see src/CMakeLists.txt): it
// runs before the C runtime, which sets the cookie this function's frame would be checked against.

#include <windows.h>
#include <intrin.h>

#include "common/types.h"

extern "C" DWORD wWinMainCRTStartup(void* peb);

static bool has_bit(u32 value, u32 bit) {
    return (value >> bit) & 1;
}

static bool cpu_supported() {
    int r[4];
    __cpuid(r, 0);
    if ((u32)r[0] < 7)
        return false;
    __cpuid(r, 1);
    u32 ecx1 = (u32)r[2];
    // FMA, MOVBE, OSXSAVE (the OS saves AVX state: checked below), AVX, F16C.
    if (!has_bit(ecx1, 12) || !has_bit(ecx1, 22) || !has_bit(ecx1, 27) || !has_bit(ecx1, 28) ||
        !has_bit(ecx1, 29))
        return false;
    // The OS saves SSE and AVX registers across context switches.
    if ((_xgetbv(0) & 6) != 6)
        return false;
    __cpuidex(r, 7, 0);
    u32 ebx7 = (u32)r[1];
    // BMI1, AVX2, BMI2.
    if (!has_bit(ebx7, 3) || !has_bit(ebx7, 5) || !has_bit(ebx7, 8))
        return false;
    __cpuid(r, 0x80000000);
    if ((u32)r[0] < 0x80000001)
        return false;
    __cpuid(r, 0x80000001);
    return has_bit((u32)r[2], 5); // LZCNT
}

extern "C" DWORD sludge_entry(void* peb) {
    if (!cpu_supported()) {
        MessageBoxW(nullptr,
                    L"sludgemu needs a CPU with AVX2 (x86-64-v3: AVX2, FMA, BMI1/2, F16C, LZCNT and MOVBE), "
                    L"as the titles it runs do.",
                    L"sludgemu", MB_OK | MB_ICONERROR);
        ExitProcess(1);
    }
    return wWinMainCRTStartup(peb);
}
