// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// hook_gate -- decides WHEN the engine patches go in, and installs them
// exactly once.
//
// The plain exe is readable at DLL_PROCESS_ATTACH, so everything installs
// synchronously there. The DLsite edition's exe is Enigma-protected: our
// winmm.dll is loaded while the code is still encrypted, and the real code
// only appears once the protector has unpacked it. For that case the gate
// arms two triggers that both funnel into one serialized, idempotent
// TryInstall():
//   1. The game's own winmm imports (timeBeginPeriod / timeEndPeriod /
//      timeGetTime), which only run after unpacking -- typically well
//      before the first script is loaded, and on the game's own thread,
//      so the install is ordered before the engine continues.
//   2. A bounded waiter thread that loads translation_table.tsv and then
//      polls the readiness probes (engine_layout.h) until they match or a
//      timeout expires (after which trigger 1 alone remains armed).
// Nothing is ever patched until every readiness probe matches in the live
// image (right build, decrypted, relocated).
//
// The edition is decided once at load from the main module's PE layout
// (patcher_logic::ClassifyImageEdition), never from probe failures:
//   * protected (unnamed, packed first section; SizeOfImage larger than the
//     plain build): Data\sin_sysd.dat-only menu patch + the deferred install
//     above;
//   * plain or unrecognized: full menu patch (sin_sysd.dat + Bootup.dat),
//     then install immediately if the probes match, otherwise log
//     "UNKNOWN EXE BUILD -- hooks NOT installed" and leave the game alone.
// The menu patch runs at load, before the engine can open the archives.

#include "menu_autopatch.h"

#include <windows.h>

#include <cstdint>
#include <memory>

namespace hook_gate {

struct QuietInstallOutcome {
    bool proportionalizer_ok = false;
    bool translator_ok = false;
};

// Outer OS and sibling-subsystem seam callbacks for HookGateController.
// Every pointer defaults via MakeDefault() to the real Win32 / proxy runtime
// operations; plain function pointers + `context` keep the suspended commit
// phase 100% free of heap allocations and CRT locks.
struct HookGateDeps {
    void* context = nullptr;

    BYTE* (*get_main_module_base)(void* ctx) noexcept = nullptr;
    void (*pin_self_module)(void* ctx) noexcept = nullptr;

    DWORD (*get_tick_count)(void* ctx) noexcept = nullptr;
    void (*sleep_ms)(void* ctx, DWORD ms) noexcept = nullptr;

    DWORD (*get_current_thread_id)(void* ctx) noexcept = nullptr;
    HANDLE (*open_current_thread_handle)(void* ctx) noexcept = nullptr;
    void (*close_thread_handle)(void* ctx, HANDLE thread) noexcept = nullptr;
    DWORD (*suspend_thread)(void* ctx, HANDLE thread) noexcept = nullptr;
    DWORD (*resume_thread)(void* ctx, HANDLE thread) noexcept = nullptr;
    bool (*get_thread_eip)(void* ctx, HANDLE thread, DWORD* out_eip) noexcept = nullptr;
    DWORD (*query_page_protect)(void* ctx, const void* addr) noexcept = nullptr;

    void (*patch_menu_archives)(void* ctx, menu_autopatch::ArchiveSet set) = nullptr;
    bool (*load_translation_table)(void* ctx) = nullptr;
    bool (*prepare_hooks)(void* ctx, BYTE* base) noexcept = nullptr;
    QuietInstallOutcome (*apply_patches_quiet)(void* ctx, BYTE* base) noexcept = nullptr;
    void (*finalize_install)(void* ctx,
                             BYTE* base,
                             const QuietInstallOutcome& outcome) noexcept = nullptr;

    DWORD waiter_timeout_ms = 120000u;
    DWORD poll_interval_ms = 1u;

    static HookGateDeps MakeDefault() noexcept;
};

// PIMPL-insulated hook-installation gate state machine.
class HookGateController {
public:
    explicit HookGateController(HookGateDeps deps = HookGateDeps::MakeDefault());
    ~HookGateController();

    HookGateController(const HookGateController&) = delete;
    HookGateController& operator=(const HookGateController&) = delete;
    HookGateController(HookGateController&&) noexcept;
    HookGateController& operator=(HookGateController&&) noexcept;

    void Start();
    void OnGameWinmmCall() noexcept;
    void Stop(bool process_terminating = false) noexcept;
    bool IsInstalled() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// DllMain(DLL_PROCESS_ATTACH). Pins this module (hooks point into it), then
// installs immediately if the image is already unpacked, otherwise arms the
// deferred triggers. Blocks for the menu auto-patch (and, for the plain
// exe, the table load + install); never waits on the protector.
void Start();

// Called on every forwarded game-facing winmm call. A no-op unless the
// protected edition's install is still deferred; then it serializes with
// the waiter thread and may block for the remainder of the table load.
void OnGameWinmmCall() noexcept;

// DllMain(DLL_PROCESS_DETACH). Signals the waiter to stop; when
// process_terminating is true (ExitProcess), does not block or acquire locks.
void Stop(bool process_terminating = false) noexcept;

}  // namespace hook_gate
