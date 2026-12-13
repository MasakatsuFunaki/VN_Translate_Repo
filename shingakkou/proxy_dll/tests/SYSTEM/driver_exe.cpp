// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// driver_exe.cpp -- out-of-process host EXE for the SYSTEM gtest.
//
// Loads the staged winmm.dll proxy via LoadLibraryW, resolves and invokes the
// game's three forwarded winmm exports (timeBeginPeriod, timeGetTime,
// timeEndPeriod) to verify real System32 winmm forwarding + hook_gate
// pass-through, and exits normally without FreeLibrary so the OS runs
// DllMain(DLL_PROCESS_DETACH, lpReserved != nullptr) as in real game exit.
//
// Exit codes:
//   0   -- clean LoadLibrary + forwarded winmm calls succeeded
//   2   -- bad argv
//   3   -- CommandLineToArgvW failed
//   4   -- LoadLibraryW failed
//   5   -- missing timeBeginPeriod export
//   6   -- missing timeGetTime export
//   7   -- missing timeEndPeriod export
//   8   -- timeBeginPeriod(1) returned non-zero
//   9   -- timeGetTime() non-monotonic wrap fault
//   10  -- timeEndPeriod(1) returned non-zero
//   11  -- --simulate-protected-pe PE header mutation failed

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>

namespace {

// Ensures shingakkou_driver.exe's mapped virtual image spans > 0x98000 bytes
// so --simulate-protected-pe exercises hook_gate's protected-edition path
// against genuinely mapped memory. Without --simulate-protected-pe, the first
// section remains ".text", so ClassifyImageEdition still classifies normal
// runs as kUnknown (treated as plain).
alignas(4096) volatile unsigned char g_protectedImagePadding[0xA0000] = {1u};

constexpr int kExpectedMinArgc = 2;
constexpr int kExitOk = 0;
constexpr int kExitBadArgv = 2;
constexpr int kExitArgvParseFailed = 3;
constexpr int kExitLoadFailed = 4;
constexpr int kExitMissingTimeBeginPeriod = 5;
constexpr int kExitMissingTimeGetTime = 6;
constexpr int kExitMissingTimeEndPeriod = 7;
constexpr int kExitTimeBeginFailed = 8;
constexpr int kExitTimeGetTimeFailed = 9;
constexpr int kExitTimeEndFailed = 10;
constexpr int kExitSimulateProtectedFailed = 11;

constexpr DWORD kOriginalGameImageSize = 0x98000u;
constexpr DWORD kSimulatedProtectedImageSize = 0xB0000u;

using TimePeriodFn = UINT(WINAPI*)(UINT);
using TimeGetTimeFn = DWORD(WINAPI*)();

struct LocalFreeDeleter {
    void operator()(wchar_t** ptr) const noexcept {
        if (ptr != nullptr) {
            LocalFree(ptr);
        }
    }
};

bool SimulateProtectedMainModuleHeader() noexcept {
    auto* const base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    if (base == nullptr) {
        return false;
    }
    auto* const dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return false;
    }
    auto* const nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.NumberOfSections == 0u) {
        return false;
    }
    IMAGE_SECTION_HEADER* const first_sec = IMAGE_FIRST_SECTION(nt);
    const auto header_span = static_cast<std::size_t>(
        reinterpret_cast<BYTE*>(first_sec + 1) - base);

    DWORD old_protect = 0u;
    if (!VirtualProtect(base, header_span, PAGE_READWRITE, &old_protect)) {
        return false;
    }

    if (nt->OptionalHeader.SizeOfImage <= kOriginalGameImageSize) {
        nt->OptionalHeader.SizeOfImage = kSimulatedProtectedImageSize;
    }
    std::memset(first_sec->Name, 0, IMAGE_SIZEOF_SHORT_NAME);
    if (first_sec->Misc.VirtualSize == 0u) {
        first_sec->Misc.VirtualSize = 0x1000u;
    }
    first_sec->SizeOfRawData = first_sec->Misc.VirtualSize - 1u;

    DWORD dummy = 0u;
    VirtualProtect(base, header_span, old_protect, &dummy);
    return true;
}

}  // namespace

int main() {
    (void)g_protectedImagePadding[0];

    int argc = 0;
    std::unique_ptr<wchar_t*, LocalFreeDeleter> wargv(
        CommandLineToArgvW(GetCommandLineW(), &argc));
    if (!wargv) {
        std::fprintf(stderr, "CommandLineToArgvW failed gle=%lu\n", GetLastError());
        return kExitArgvParseFailed;
    }
    if (argc < kExpectedMinArgc) {
        std::fwprintf(stderr,
                      L"usage: %ls [--simulate-protected-pe] <proxy_dll_path>\n",
                      wargv.get()[0]);
        return kExitBadArgv;
    }

    bool simulate_protected = false;
    int arg_idx = 1;
    if (std::wcscmp(wargv.get()[arg_idx], L"--simulate-protected-pe") == 0) {
        simulate_protected = true;
        ++arg_idx;
    }
    if (arg_idx >= argc) {
        std::fwprintf(stderr,
                      L"usage: %ls [--simulate-protected-pe] <proxy_dll_path>\n",
                      wargv.get()[0]);
        return kExitBadArgv;
    }

    if (simulate_protected && !SimulateProtectedMainModuleHeader()) {
        std::fprintf(stderr, "SimulateProtectedMainModuleHeader failed gle=%lu\n",
                     GetLastError());
        return kExitSimulateProtectedFailed;
    }

    const wchar_t* dll_path = wargv.get()[arg_idx];
    const HMODULE module = LoadLibraryW(dll_path);
    if (!module) {
        std::fwprintf(stderr, L"LoadLibraryW(\"%ls\") failed gle=%lu\n",
                      dll_path, GetLastError());
        return kExitLoadFailed;
    }

    const auto fn_begin =
        reinterpret_cast<TimePeriodFn>(GetProcAddress(module, "timeBeginPeriod"));
    if (!fn_begin) {
        std::fprintf(stderr, "GetProcAddress(timeBeginPeriod) failed gle=%lu\n",
                     GetLastError());
        return kExitMissingTimeBeginPeriod;
    }
    const auto fn_get_time =
        reinterpret_cast<TimeGetTimeFn>(GetProcAddress(module, "timeGetTime"));
    if (!fn_get_time) {
        std::fprintf(stderr, "GetProcAddress(timeGetTime) failed gle=%lu\n",
                     GetLastError());
        return kExitMissingTimeGetTime;
    }
    const auto fn_end =
        reinterpret_cast<TimePeriodFn>(GetProcAddress(module, "timeEndPeriod"));
    if (!fn_end) {
        std::fprintf(stderr, "GetProcAddress(timeEndPeriod) failed gle=%lu\n",
                     GetLastError());
        return kExitMissingTimeEndPeriod;
    }

    if (fn_begin(1u) != 0u) {
        std::fprintf(stderr, "timeBeginPeriod(1) failed\n");
        return kExitTimeBeginFailed;
    }
    const DWORD t1 = fn_get_time();
    const DWORD t2 = fn_get_time();
    if ((t2 - t1) >= 0x80000000u) {
        std::fprintf(stderr, "timeGetTime() moved backwards (%lu -> %lu)\n", t1, t2);
        fn_end(1u);
        return kExitTimeGetTimeFailed;
    }
    if (fn_end(1u) != 0u) {
        std::fprintf(stderr, "timeEndPeriod(1) failed\n");
        return kExitTimeEndFailed;
    }

    // Deliberately exit without FreeLibrary so process teardown exercises
    // DllMain(DLL_PROCESS_DETACH, lpReserved != nullptr).
    return kExitOk;
}
