// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// Runtime translator: loads the JP->EN translation table and hooks the
// script decryptor (decrypt_hxb, engine_layout::kDecryptHxbRva) to swap
// Japanese strings for English in each decrypted script buffer. Eliminates
// the need for patching the DDP3 archives on disk.

#include <windows.h>
#include <cstddef>

// RAII guard marking the current thread as inside a benign SEH memory probe
// so TranslatorVEH immediately returns EXCEPTION_CONTINUE_SEARCH without
// burning the fatal-exception cap or re-entering on an unreadable pointer.
class ScopedTranslatorProbeGuard {
public:
    ScopedTranslatorProbeGuard() noexcept;
    ~ScopedTranslatorProbeGuard();
    ScopedTranslatorProbeGuard(const ScopedTranslatorProbeGuard&) = delete;
    ScopedTranslatorProbeGuard& operator=(const ScopedTranslatorProbeGuard&) = delete;

private:
    LPVOID prev_ = nullptr;
    DWORD saved_error_ = 0;
};

struct TranslatorPrepReport {
    bool translations_loaded = false;
    bool decrypt_tramp_ready = false;
    bool jump_tramp_ready = false;
    bool reporter_tramp_ready = false;
};

struct TranslatorPatchReport {
    HANDLE game_heap = nullptr;
    BYTE decrypt_found[7] = {};
    BYTE reporter_found[8] = {};
    bool decrypt_bytes_matched = false;
    bool decrypt_protect_ok = false;
    bool decrypt_installed = false;
    bool jump_dispatch_matched = false;
    bool jump_protect_ok = false;
    bool jump_installed = false;
    bool reporter_bytes_matched = false;
    bool reporter_protect_ok = false;
    bool reporter_installed = false;
};

// DllMain(DLL_PROCESS_ATTACH): allocates the VEH reentrancy TLS slot and
// registers the crash-logging VEH (which stays silent until finalized).
void TranslatorInit();

// Loads translation_table.tsv from <exe_dir> (or <dll_dir> fallback).
// Idempotent: returns true at once if already loaded. Not thread-safe
// (hook_gate serializes).
bool TranslatorLoadTable();

// Step 1 (unsuspended): allocates W^X trampolines (PAGE_READWRITE -> emit ->
// PAGE_EXECUTE_READ + FlushInstructionCache). Safe to retry across polls.
bool TranslatorPrepareHooks(BYTE* base, TranslatorPrepReport& out_report) noexcept;

// Step 2 (quiet / safe while main thread is suspended): zero heap, zero CRT
// formatting, zero Log() calls; patches .text + opcode dispatch table.
TranslatorPatchReport TranslatorApplyHooksQuiet(BYTE* base) noexcept;

// Step 3 (unsuspended / post-ResumeThread): emits all Log() diagnostics and
// arms the crash logger.
bool TranslatorFinalizeHooks(BYTE* base,
                             const TranslatorPrepReport& prep,
                             const TranslatorPatchReport& patch) noexcept;

// Single-thread convenience wrapper (Prepare + ApplyQuiet + Finalize).
bool TranslatorInstallHooks(BYTE* base);

void TranslatorShutdown(bool process_terminating = false);
