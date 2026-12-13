// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// driver_exe.cpp -- out-of-process host EXE for the FRATERNITE_HD SYSTEM test.
//
// Modes:
//   driver_exe <winmm.dll>
//     Loads winmm.dll and exercises forwarded timeBeginPeriod/timeGetTime/timeEndPeriod.
//   driver_exe <winmm.dll> --simulate-yuris-dialogue
//     Also maps fake YU-RIS dialogue state at exeBase + 0x4095F0, opens a real
//     visible 400x300 game window, drives 4-pass CP932 GDI32!TextOutA calls
//     through the hooked static IAT, deterministically waits for the
//     FraterniteOverlay window, and verifies IsHungAppWindow == FALSE on both.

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

// Reserve .bss span past RVA 0x4095F0 so *(char**)(exeBase + 0x4095F0) lies
// inside valid writable memory of fraternite_hd_driver.exe.
alignas(16) unsigned char g_yurisStateArena[0x440000];
volatile unsigned char* g_keepYurisArena = g_yurisStateArena;

namespace {

constexpr int         kExpectedMinArgc       = 2;
constexpr int         kDllPathArgIndex       = 1;
constexpr int         kModeArgIndex          = 2;
constexpr int         kExitOk                = 0;
constexpr int         kExitBadArgv           = 2;
constexpr int         kExitArgvParseFailed   = 3;
constexpr int         kExitLoadFailed        = 4;
constexpr int         kExitExportMissing     = 5;
constexpr int         kExitForwardCallError  = 6;
constexpr int         kExitArenaBoundsError  = 7;
constexpr int         kExitWindowSetupFailed = 8;
constexpr int         kExitOverlayMissing    = 9;
constexpr int         kExitWindowHung        = 10;

constexpr UINT        kTimerPeriodMs         = 1u;
constexpr UINT        kTimerrNoError         = 0u;
constexpr DWORD       kStatePpRva            = 0x008095F0u - 0x00400000u;  // 0x4095F0
constexpr std::size_t kOffBuf38              = 0x38u;
constexpr std::size_t kOffBuf3c              = 0x3Cu;
constexpr std::size_t kOffMsgLen             = 0x60u;
constexpr std::size_t kOffOpCount            = 0x64u;
constexpr int         kPassesPerGlyph        = 4;
constexpr DWORD       kOverlayWaitTimeoutMs  = 5000u;

using PfnTimeBeginPeriod = UINT(WINAPI*)(UINT);
using PfnTimeGetTime     = DWORD(WINAPI*)();
using PfnTimeEndPeriod   = UINT(WINAPI*)(UINT);

struct LocalFreeDeleter {
    void operator()(wchar_t** ptr) const noexcept {
        if (ptr != nullptr) {
            LocalFree(ptr);
        }
    }
};

void PumpPendingMessages() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

BOOL CALLBACK FindSelfOverlayProc(HWND hwnd, LPARAM lparam) {
    DWORD pid = 0u;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) {
        return TRUE;
    }
    wchar_t cls[64] = {0};
    if (GetClassNameW(hwnd, cls, 64) <= 0) {
        return TRUE;
    }
    if (std::wcscmp(cls, L"FraterniteOverlay") == 0) {
        *reinterpret_cast<HWND*>(lparam) = hwnd;
        return FALSE;
    }
    return TRUE;
}

HWND FindSelfOverlayWindow() {
    HWND found = nullptr;
    EnumWindows(&FindSelfOverlayProc, reinterpret_cast<LPARAM>(&found));
    return found;
}

// Marked noinline and invoked strictly AFTER LoadLibraryW so MSVC /O2 cannot
// cache __imp__TextOutA@20 in a register before winmm.dll patches the IAT.
__declspec(noinline) void EmitSimulatedDialogueTextOutA(
    HWND game_hwnd, const char* cp932_bytes, int glyph_count) {
    HDC hdc = GetDC(game_hwnd);
    for (int g = 0; g < glyph_count; ++g) {
        const char* glyph_ptr = cp932_bytes + (g * 2);
        for (int pass = 0; pass < kPassesPerGlyph; ++pass) {
            ::TextOutA(hdc, 16 + g * 24, 200, glyph_ptr, 2);
        }
    }
    ReleaseDC(game_hwnd, hdc);
}

int RunSimulatedDialogueVerification() {
    g_keepYurisArena[0] = 0u;
    auto* exe_base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    unsigned char* state_pp_addr = exe_base + kStatePpRva;
    unsigned char* arena_begin = g_yurisStateArena;
    unsigned char* arena_end = g_yurisStateArena + sizeof(g_yurisStateArena);
    if (state_pp_addr < arena_begin ||
        state_pp_addr + sizeof(void*) > arena_end) {
        std::fprintf(stderr,
                     "STATE_PP_RVA (%p) fell outside g_yurisStateArena [%p, %p)\n",
                     state_pp_addr, arena_begin, arena_end);
        return kExitArenaBoundsError;
    }

    // CP932 for 大智「噂―本当…？」 (10 double-byte glyphs = 20 bytes).
    static constexpr char kSimulatedJp[21] =
        "\x91\xE5\x92\x71\x81\x75\x89\x5C\x81\x5C"
        "\x96\x7B\x93\x96\x81\x63\x81\x48\x81\x76";
    static constexpr int kGlyphCount = 10;
    static constexpr int kMsgBytes   = 20;
    alignas(16) unsigned char fake_state[0x100] = {};
    char fake_buf38[32] = {};
    char fake_buf3c[16] = {};
    std::memcpy(fake_buf38, kSimulatedJp, static_cast<std::size_t>(kMsgBytes));
    std::memset(fake_buf3c, 0x32, static_cast<std::size_t>(kGlyphCount));

    char* buf38_ptr = fake_buf38;
    char* buf3c_ptr = fake_buf3c;
    const int msg_len = kMsgBytes;
    const int opc_len = kGlyphCount;
    std::memcpy(fake_state + kOffBuf38, &buf38_ptr, sizeof(buf38_ptr));
    std::memcpy(fake_state + kOffBuf3c, &buf3c_ptr, sizeof(buf3c_ptr));
    std::memcpy(fake_state + kOffMsgLen, &msg_len, sizeof(msg_len));
    std::memcpy(fake_state + kOffOpCount, &opc_len, sizeof(opc_len));

    void* state_ptr = fake_state;
    std::memcpy(state_pp_addr, &state_ptr, sizeof(state_ptr));

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = &DefWindowProcW;
    wc.hInstance = hinst;
    wc.lpszClassName = L"FratDriverHostWnd";
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return kExitWindowSetupFailed;
    }

    HWND game_hwnd = CreateWindowExW(
        0, L"FratDriverHostWnd", L"Fraternite HD Driver Host",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        40, 40, 640, 480,
        nullptr, nullptr, hinst, nullptr);
    if (!game_hwnd) {
        return kExitWindowSetupFailed;
    }
    ShowWindow(game_hwnd, SW_SHOWNORMAL);
    UpdateWindow(game_hwnd);
    PumpPendingMessages();

    EmitSimulatedDialogueTextOutA(game_hwnd, kSimulatedJp, kGlyphCount);

    HWND ovl_hwnd = nullptr;
    const DWORD start_tick = GetTickCount();
    while (GetTickCount() - start_tick < kOverlayWaitTimeoutMs) {
        PumpPendingMessages();
        ovl_hwnd = FindSelfOverlayWindow();
        if (ovl_hwnd != nullptr && IsWindow(ovl_hwnd)) {
            break;
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 10u, QS_ALLINPUT);
    }

    // Clear state_pp before tearing down local stack buffers.
    void* null_state = nullptr;
    std::memcpy(state_pp_addr, &null_state, sizeof(null_state));

    if (ovl_hwnd == nullptr || !IsWindow(ovl_hwnd)) {
        DestroyWindow(game_hwnd);
        std::fprintf(stderr, "Timed out waiting for FraterniteOverlay window\n");
        return kExitOverlayMissing;
    }

    PumpPendingMessages();
    const BOOL ovl_hung = IsHungAppWindow(ovl_hwnd);
    const BOOL game_hung = IsHungAppWindow(game_hwnd);
    DestroyWindow(game_hwnd);
    PumpPendingMessages();

    if (ovl_hung || game_hung) {
        std::fprintf(stderr, "Hung window detected (ovl=%d game=%d)\n",
                     static_cast<int>(ovl_hung), static_cast<int>(game_hung));
        return kExitWindowHung;
    }
    return kExitOk;
}

}  // namespace

int main() {
    int argc = 0;
    std::unique_ptr<wchar_t*, LocalFreeDeleter> wargv(
        CommandLineToArgvW(GetCommandLineW(), &argc));
    if (!wargv) {
        std::fprintf(stderr, "CommandLineToArgvW failed gle=%lu\n", GetLastError());
        return kExitArgvParseFailed;
    }
    if (argc < kExpectedMinArgc) {
        std::fwprintf(stderr, L"usage: %ls <proxy_dll_path> [--simulate-yuris-dialogue]\n",
                      wargv.get()[0]);
        return kExitBadArgv;
    }

    const bool simulate_dialogue =
        (argc > kModeArgIndex) &&
        (std::wcscmp(wargv.get()[kModeArgIndex], L"--simulate-yuris-dialogue") == 0);

    const wchar_t* dll_path = wargv.get()[kDllPathArgIndex];
    const HMODULE module = LoadLibraryW(dll_path);
    if (!module) {
        std::fwprintf(stderr, L"LoadLibraryW(\"%ls\") failed gle=%lu\n",
                      dll_path, GetLastError());
        return kExitLoadFailed;
    }

    auto fn_begin = reinterpret_cast<PfnTimeBeginPeriod>(
        GetProcAddress(module, "timeBeginPeriod"));
    auto fn_get = reinterpret_cast<PfnTimeGetTime>(
        GetProcAddress(module, "timeGetTime"));
    auto fn_end = reinterpret_cast<PfnTimeEndPeriod>(
        GetProcAddress(module, "timeEndPeriod"));
    if (!fn_begin || !fn_get || !fn_end) {
        std::fprintf(stderr, "Missing forwarded winmm timer exports\n");
        return kExitExportMissing;
    }

    if (fn_begin(kTimerPeriodMs) != kTimerrNoError) {
        std::fprintf(stderr, "Forwarded timeBeginPeriod(1) failed\n");
        return kExitForwardCallError;
    }
    const DWORD tick = fn_get();
    if (fn_end(kTimerPeriodMs) != kTimerrNoError || tick == 0u) {
        std::fprintf(stderr, "Forwarded timeGetTime/timeEndPeriod failed (tick=%lu)\n",
                     static_cast<unsigned long>(tick));
        return kExitForwardCallError;
    }

    if (simulate_dialogue) {
        return RunSimulatedDialogueVerification();
    }
    return kExitOk;
}
