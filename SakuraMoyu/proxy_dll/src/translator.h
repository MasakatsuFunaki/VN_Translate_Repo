// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// Runtime translator and locale-collation IAT hook facade for FAVORITE / FVP
// (Sakura.exe).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "fvp_text_layout.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace favorite_runtime {

// Verified RVAs inside Sakura.exe's runtime-decrypted image (canonical base 0x00400000).
inline constexpr DWORD kCanonicalSakuraImageBase = 0x00400000u;
inline constexpr DWORD kTextPrintHookRva = 0x00033610u;
inline constexpr DWORD kArchiveCacheCmpCallRva = 0x0004203Du;
inline constexpr DWORD kArchiveBsearchCmpCallRva = 0x0004220Bu;
inline constexpr DWORD kLstrcmpiAIatRva = 0x0005D0DCu;
inline constexpr DWORD kSyscallBsearchCmpCallRva = 0x0003434Du;
inline constexpr DWORD kLstrcmpAIatRva = 0x0005D088u;
inline constexpr DWORD kEngineGlobalPtrRva = 0x00081368u;
inline constexpr std::size_t kEngineGlobalFaceOffset = 0x006A6B1Cu;
inline constexpr std::size_t kEngineFontListOffset = 0x00000094u;
inline constexpr std::size_t kFontListVecBeginOffset = 0x00000010u;
inline constexpr std::size_t kFontListVecEndOffset = 0x00000014u;

// Calling-convention-compatible signature for FUN_00433610 (__thiscall with
// ECX = TextObj*, [ESP+4] = const char* src, callee cleans 4 bytes via ret 4).
// FUN_00433610 never reads EDX on entry, so __fastcall matches the x86 ABI.
using OriginalTextPrintFn = void(__fastcall*)(void* text_obj,
                                              void* unused_edx,
                                              const char* src);

inline constexpr std::size_t kTransPoolSlotCount = 64u;
inline constexpr std::size_t kTransPoolSlotBytes = 4096u;
inline constexpr std::uintptr_t kMinResolvedFunctionAddress = 0x00100000u;

inline constexpr UINT kUnsupportedCodePageExitCode = 1u;
inline constexpr const wchar_t* kSimulateAcpEnvVar = L"VN_TEST_SIMULATE_ACP";
inline constexpr const wchar_t* kNoUiDialogEnvVar = L"VN_NO_UI_DIALOG";

struct TranslationLoadStats {
    int parsed_rows = 0;
    int dropped_rows = 0;
    std::size_t unique_cp932_keys = 0u;
};

struct TranslationCounters {
    int hook_hits = 0;
    int translation_hits = 0;
    int exact_hits = 0;
    int norm_hits = 0;
    int context_hits = 0;
    int miss_hits = 0;
    int tier_stepdowns = 0;
    int layout_overflows = 0;
};

struct LocaleIatHookResult {
    bool lstrcmpi_patched = false;
    bool lstrcmp_patched = false;

    bool ok() const noexcept { return lstrcmpi_patched && lstrcmp_patched; }
};

// Load a UTF-8 translation_table.tsv file, strictly re-key every JP key to
// CP932 (rejecting invalid UTF-8 and unmappable characters), and replace the
// active runtime translation catalog on success. Thread-safe.
// Strong rollback guarantee: returns true iff at least one CP932 key was
// loaded; on any failure (null/empty path, missing/empty/unreadable file, or
// zero valid CP932 keys), leaves any previously loaded active catalog
// unmodified and returns false. Call ResetTranslatorState() to clear state.
bool LoadTranslationsFromPath(const wchar_t* tsv_path,
                              TranslationLoadStats* stats_out = nullptr);

// Clear the active runtime translation catalog and zero all translation
// counters. Thread-safe.
void ResetTranslatorState();

// Return a thread-safe snapshot of runtime translation counters.
TranslationCounters GetTranslationCounters() noexcept;

// IAT hook replacement for Sakura.exe's KERNEL32!lstrcmpiA slot (0x0045D0DC).
// Compares CP932 strings using ja-JP (LCID 0x0411) case-insensitive collation.
int WINAPI HookedFvpArchiveStrcmpiA(LPCSTR a, LPCSTR b) noexcept;

// IAT hook replacement for Sakura.exe's KERNEL32!lstrcmpA slot (0x0045D088).
// Compares CP932 strings using ja-JP (LCID 0x0411) case-sensitive collation.
int WINAPI HookedFvpStrcmpA(LPCSTR a, LPCSTR b) noexcept;

// Verify decrypted indirect call-site signatures in `module_base` (bounded by
// `image_size` bytes when non-zero; 0 validates page readability via
// VirtualQuery) and patch the IAT slots for lstrcmpiA (0x5D0DC) and lstrcmpA
// (0x5D088) when their current values are resolved function addresses
// (>= kMinResolvedFunctionAddress) or already equal our hook functions.
// Never crashes on unreadable memory or signature mismatch; restores original
// page protections.
LocaleIatHookResult InstallLocaleIatHooks(BYTE* module_base,
                                          std::size_t image_size = 0u);

// Thread-safe, idempotent engine hook installer for the live host process.
// Installs both the TextPrint inline hook (0x33610) and the locale IAT hooks
// (0x5D0DC, 0x5D088) once Sakura.exe's runtime-decrypted bytes and resolved
// IAT entries are present. Never latches installed state before unpacking
// completes.
bool EnsureEngineHooksInstalled();

// Synchronously enforces the host CP932 requirement (outside DllMain) and
// verifies/installs engine hooks on WinMM entry points (timeBeginPeriod,
// timeGetTime, mmioOpenA) before FUN_00441F60 performs its first archive TOC
// binary search. Uses a single atomic-acquire fast path once confirmed.
void EnsureEngineHooksInstalledForArchiveOpen();

// Return the effective host ANSI code page: the valid unsigned base-10 value
// from VN_TEST_SIMULATE_ACP when set, otherwise GetACP().
unsigned int ResolveEffectiveHostCodePage() noexcept;

// Enforce the host CP932 code page requirement.
//   - If `acp` is supported (932), clears `message_out` (if provided) and
//     returns true without logging or terminating.
//   - If `acp` is unsupported, logs a `FATAL:` line, stores the formatted
//     message into `message_out` (if provided), displays a modal MessageBoxW
//     when `show_ui` is true, terminates the process with
//     `kUnsupportedCodePageExitCode` when `terminate_process` is true, and
//     returns false.
// Never call with `show_ui == true` or `terminate_process == true` inside
// DllMain.
bool EnforceHostCodePage(unsigned int acp,
                         bool show_ui,
                         bool terminate_process,
                         std::wstring* message_out = nullptr);

// Look up `src_cp932` in the loaded runtime catalog and, on hit, compute the
// pixel-accurate wrapped CP932 string and tightened FvpTextStyle for `box`.
// When `custom_measurer` is nullptr, uses the lazily-initialized thread-safe
// Win32 GDI measurer. Returns true iff a translation was found and `out` was
// populated; returns false on miss/null/empty/unloaded without mutating `out`.
bool FavoriteLayoutTextForBox(
    const char* src_cp932,
    const translator_logic::FvpTextBoxMetrics& box,
    translator_logic::FvpLayoutResult& out,
    translator_logic::IFvpGlyphMeasurer* custom_measurer = nullptr);

// Full FUN_00433610 text-print handler usable by both the live inline detour
// and component tests with a synthetic TextObj buffer and spy `orig_fn`.
// On translation hit, snapshots [text_obj + 0x590], applies chosen_style,
// invokes `orig_fn(text_obj, nullptr, wrapped_cp932)`, and unconditionally
// restores [text_obj + 0x590] before returning. On miss, forwards `src`
// straight to `orig_fn` without touching `text_obj`.
void FavoriteOnTextPrint(
    void* text_obj,
    const char* src,
    OriginalTextPrintFn orig_fn,
    translator_logic::IFvpGlyphMeasurer* custom_measurer = nullptr);

// Release the lazily-created runtime GDI measurer (safe to call on FreeLibrary
// or between tests; skip during process termination inside DllMain).
void ReleaseRuntimeGdiResources() noexcept;

}  // namespace favorite_runtime

// C-linkage lookup + legacy fixed-grid helper preserved for component tests.
extern "C" const char* __cdecl FavoriteTranslateText(const char* src);

// Live inline detour target installed at RVA 0x033610 (FUN_00433610).
extern "C" void __fastcall FavoriteTextPrintDetour(void* text_obj,
                                                   void* unused_edx,
                                                   const char* src);

void TranslatorInit();
void TranslatorShutdown();
