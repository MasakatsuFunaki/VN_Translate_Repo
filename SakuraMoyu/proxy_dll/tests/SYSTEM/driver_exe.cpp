// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Isolated host executable for FAVORITE proxy DLL system tests.
//
// Usage: favorite_driver <staged_winmm_dll_path> <sandbox_mmio_filename>
//
// Verifies end-to-end runtime behavior inside a real process:
//   1. LoadLibraryW loads the staged sandbox winmm.dll (not System32).
//   2. Export forwarding for timeBeginPeriod(1)/timeEndPeriod(1) and
//      timeGetTime() works against real WinMM.
//   3. Export forwarding for mmioOpenA() + mmioClose() opens a real file in
//      the sandbox (exercising EnsureEngineHooksInstalledForArchiveOpen).
//   4. Explicit FreeLibrary() completes without hang or crash.
//
// Exit codes:
//   0  -- all runtime checks passed
//   2  -- missing or invalid command-line arguments
//   4  -- LoadLibraryW failed
//   5  -- unhandled exception
//   6  -- loaded module path did not match the staged sandbox DLL
//   7  -- timeGetTime export missing or forwarding failed
//   8  -- mmioOpenA/mmioClose export missing or file open/close failed
//   9  -- FreeLibrary failed
//   10 -- timeBeginPeriod/timeEndPeriod export missing or forwarding failed
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <shellapi.h>

#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

constexpr int kExitSuccess = 0;
constexpr int kExitBadArgs = 2;
constexpr int kExitLoadLibraryFailed = 4;
constexpr int kExitException = 5;
constexpr int kExitWrongLoadedModule = 6;
constexpr int kExitTimeGetTimeFailed = 7;
constexpr int kExitMmioForwardFailed = 8;
constexpr int kExitFreeLibraryFailed = 9;
constexpr int kExitTimePeriodFailed = 10;

constexpr int kRequiredArgs = 3;
constexpr int kDllPathArgIndex = 1;
constexpr int kMmioFileArgIndex = 2;
constexpr std::size_t kMaxWidePathChars = 32768u;
constexpr wchar_t kAsciiMaxChar = 0x7Fu;
constexpr UINT kTimerPeriodMs = 1u;
constexpr UINT kMmioCloseFlags = 0u;
constexpr MMRESULT kMmioSuccess = 0u;

using TimePeriodFn = MMRESULT(WINAPI*)(UINT);
using TimeGetTimeFn = DWORD(WINAPI*)();
using MmioOpenAFn = HMMIO(WINAPI*)(LPSTR, LPMMIOINFO, DWORD);
using MmioCloseFn = MMRESULT(WINAPI*)(HMMIO, UINT);

struct LocalFreeDeleter {
    void operator()(wchar_t** argv) const noexcept {
        if (argv != nullptr) {
            LocalFree(argv);
        }
    }
};

bool WideToAscii(const wchar_t* wide, std::string& out) {
    out.clear();
    if (wide == nullptr || *wide == L'\0') {
        return false;
    }
    for (const wchar_t* p = wide; *p != L'\0'; ++p) {
        if (*p > kAsciiMaxChar) {
            out.clear();
            return false;
        }
        out.push_back(static_cast<char>(*p));
    }
    return true;
}

bool VerifyModuleMatchesPath(HMODULE module, const wchar_t* expected_path) {
    std::wstring loaded_buf(kMaxWidePathChars, L'\0');
    const DWORD len = GetModuleFileNameW(
        module, loaded_buf.data(), static_cast<DWORD>(loaded_buf.size()));
    if (len == 0u || len >= loaded_buf.size()) {
        return false;
    }
    loaded_buf.resize(len);

    std::error_code ec1;
    std::error_code ec2;
    const fs::path actual = fs::weakly_canonical(fs::path(loaded_buf), ec1);
    const fs::path expected = fs::weakly_canonical(fs::path(expected_path), ec2);
    if (ec1 || ec2) {
        return _wcsicmp(loaded_buf.c_str(), expected_path) == 0;
    }
    return _wcsicmp(actual.c_str(), expected.c_str()) == 0;
}

}  // namespace

int main() {
    try {
        const wchar_t* const cmdline = GetCommandLineW();
        if (cmdline == nullptr || *cmdline == L'\0') {
            std::fwprintf(stderr, L"usage: favorite_driver <dll_path> <mmio_file>\n");
            return kExitBadArgs;
        }

        int wargc = 0;
        const std::unique_ptr<wchar_t*, LocalFreeDeleter> wargv(
            CommandLineToArgvW(cmdline, &wargc));
        if (!wargv || wargc < kRequiredArgs) {
            std::fwprintf(stderr, L"usage: favorite_driver <dll_path> <mmio_file>\n");
            return kExitBadArgs;
        }

        const wchar_t* const dll_path = wargv.get()[kDllPathArgIndex];
        std::string mmio_file_ascii;
        if (!WideToAscii(wargv.get()[kMmioFileArgIndex], mmio_file_ascii)) {
            std::fwprintf(stderr, L"invalid ASCII mmio probe filename\n");
            return kExitBadArgs;
        }

        const HMODULE loaded = LoadLibraryW(dll_path);
        if (loaded == nullptr) {
            std::fwprintf(stderr, L"LoadLibraryW(\"%ls\") failed gle=%lu\n",
                          dll_path, GetLastError());
            return kExitLoadLibraryFailed;
        }

        if (!VerifyModuleMatchesPath(loaded, dll_path)) {
            std::fwprintf(stderr, L"Loaded module path did not match staged DLL\n");
            FreeLibrary(loaded);
            return kExitWrongLoadedModule;
        }

        const auto fn_time_begin_period =
            reinterpret_cast<TimePeriodFn>(GetProcAddress(loaded, "timeBeginPeriod"));
        const auto fn_time_end_period =
            reinterpret_cast<TimePeriodFn>(GetProcAddress(loaded, "timeEndPeriod"));
        if (fn_time_begin_period == nullptr || fn_time_end_period == nullptr) {
            std::fwprintf(stderr, L"GetProcAddress(timeBeginPeriod/timeEndPeriod) failed\n");
            FreeLibrary(loaded);
            return kExitTimePeriodFailed;
        }
        if (fn_time_begin_period(kTimerPeriodMs) != TIMERR_NOERROR) {
            std::fwprintf(stderr, L"timeBeginPeriod(1) failed\n");
            FreeLibrary(loaded);
            return kExitTimePeriodFailed;
        }
        if (fn_time_end_period(kTimerPeriodMs) != TIMERR_NOERROR) {
            std::fwprintf(stderr, L"timeEndPeriod(1) failed\n");
            FreeLibrary(loaded);
            return kExitTimePeriodFailed;
        }

        const auto fn_time_get_time =
            reinterpret_cast<TimeGetTimeFn>(GetProcAddress(loaded, "timeGetTime"));
        if (fn_time_get_time == nullptr) {
            std::fwprintf(stderr, L"GetProcAddress(timeGetTime) failed\n");
            FreeLibrary(loaded);
            return kExitTimeGetTimeFailed;
        }
        const DWORD t1 = fn_time_get_time();
        const DWORD t2 = fn_time_get_time();
        if (t1 == 0u && t2 == 0u) {
            std::fwprintf(stderr, L"timeGetTime returned 0 twice\n");
            FreeLibrary(loaded);
            return kExitTimeGetTimeFailed;
        }

        const auto fn_mmio_open_a =
            reinterpret_cast<MmioOpenAFn>(GetProcAddress(loaded, "mmioOpenA"));
        const auto fn_mmio_close =
            reinterpret_cast<MmioCloseFn>(GetProcAddress(loaded, "mmioClose"));
        if (fn_mmio_open_a == nullptr || fn_mmio_close == nullptr) {
            std::fwprintf(stderr, L"GetProcAddress(mmioOpenA/mmioClose) failed\n");
            FreeLibrary(loaded);
            return kExitMmioForwardFailed;
        }

        const HMMIO hmmio = fn_mmio_open_a(mmio_file_ascii.data(), nullptr, MMIO_READ);
        if (hmmio == nullptr) {
            std::fwprintf(stderr, L"mmioOpenA(\"%hs\") returned NULL\n",
                          mmio_file_ascii.c_str());
            FreeLibrary(loaded);
            return kExitMmioForwardFailed;
        }
        if (fn_mmio_close(hmmio, kMmioCloseFlags) != kMmioSuccess) {
            std::fwprintf(stderr, L"mmioClose failed\n");
            FreeLibrary(loaded);
            return kExitMmioForwardFailed;
        }

        if (!FreeLibrary(loaded)) {
            std::fwprintf(stderr, L"FreeLibrary failed gle=%lu\n", GetLastError());
            return kExitFreeLibraryFailed;
        }
        return kExitSuccess;
    } catch (...) {
        return kExitException;
    }
}
