// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "proportionalizer.h"
#include "engine_layout.h"
#include "patcher_logic.h"
#include "log.h"

// ==========================================================================
// Proportionalizer v2: EXE memory patches for proportional text rendering.
//
// The DDSystem/PIL engine uses THREE width systems that must all agree:
//   1. Rendering (FUN_00401700, RVA 0x1700): glyph bitmap cell width
//      Original: [edi+18h]=21 → cell_advance = 21 * [edi+04h]=24 = 504
//   2. Measurement (FUN_00402860, RVA 0x2860): used by bytecode interpreter
//      for line-break calculation and name-box sizing.
//      Original: half-width = [edi+20h]/2 = 21/2 = 10
//   3. Text-loop advance (FUN_00401840, RVA 0x1840): returned per-character
//      to the rendering loop (FUN_00404a40) which accumulates X cursor.
//      Original: [esi+20h] = 21 (fullwidth), sar → 10 (halfwidth)
//
// If these three don't match, the name box is sized by measurement (#2)
// but filled by text-loop advance (#3). A mismatch causes the last
// character(s) of speaker names to be clipped (e.g. "Michae" not "Michael").
//
// Patch #1 (RVA 0x178C): Rendering cell width 21 → 8
// Patch #2 (RVA 0x2901): Measurement half-width 10 → 8
// Patch #3 (RVA 0x27D9): Text-loop advance base 21 → 16 (→ sar → 8 half)
//
// NOTE on line spacing: do NOT patch it here. The render loop's
// 0x0D-newline advance (RVA 0x4A6C, mov eax,[esi+24h]) never runs for
// dialogue -- the message window draws one glyph per bytecode call with
// per-char x/y computed in the Bootup.dat system scripts. The spacing
// lives in script data (global var 0x2D1) and is patched at decrypt time
// by translator_logic::PatchMessageLineSpacing.
// ==========================================================================

namespace {

BYTE* g_patchedBase = nullptr;
bool g_siteApplied[3] = {false, false, false};

constexpr BYTE kRenderAdvanceRepl[] = {0x6A, 0x08, 0x5B};
constexpr BYTE kMeasureHalfRepl[] = {0xB0, 0x08};
constexpr BYTE kLoopAdvanceRepl[] = {0x6A, 0x10, 0x5E};

static_assert(sizeof(kRenderAdvanceRepl) == sizeof(engine_layout::kRenderAdvanceOrig),
              "render advance patch length");
static_assert(sizeof(kMeasureHalfRepl) == sizeof(engine_layout::kMeasureHalfOrig),
              "measure half-width patch length");
static_assert(sizeof(kLoopAdvanceRepl) == sizeof(engine_layout::kLoopAdvanceOrig),
              "loop advance patch length");

// Quiet in-memory code patch: VirtualProtect + memcpy + FlushInstructionCache
// ONLY (zero heap, zero CRT formatting, zero Log() calls) so it is safe to
// execute while another thread is suspended.
ProportionalizerSiteOutcome PatchCodeQuiet(BYTE* base,
                                           DWORD rva,
                                           const BYTE* expected,
                                           const BYTE* replacement,
                                           std::size_t len) noexcept {
    ProportionalizerSiteOutcome out{};
    out.rva = rva;
    out.len = len;
    for (std::size_t i = 0; i < len && i < sizeof(out.expected); ++i) {
        out.expected[i] = expected[i];
    }

    if (base == nullptr) {
        return out;
    }

    BYTE* addr = base + rva;
    for (std::size_t i = 0; i < len && i < sizeof(out.found); ++i) {
        out.found[i] = addr[i];
    }
    if (!patcher_logic::BytesMatch(addr, expected, len)) {
        return out;
    }
    out.bytes_matched = true;

    DWORD oldProtect = 0;
    if (!VirtualProtect(addr, len, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        out.protect_error = GetLastError();
        return out;
    }
    patcher_logic::EmitBytes(addr, replacement, len);
    VirtualProtect(addr, len, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), addr, len);
    out.applied = true;
    return out;
}

void RestoreCodeQuiet(BYTE* base,
                      DWORD rva,
                      const BYTE* current_repl,
                      const BYTE* original,
                      std::size_t len) noexcept {
    if (base == nullptr) {
        return;
    }
    BYTE* addr = base + rva;
    if (!patcher_logic::BytesMatch(addr, current_repl, len)) {
        return;
    }
    DWORD oldProtect = 0;
    if (!VirtualProtect(addr, len, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return;
    }
    patcher_logic::EmitBytes(addr, original, len);
    VirtualProtect(addr, len, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), addr, len);
}

}  // namespace

ProportionalizerPatchReport ProportionalizerApplyQuiet(BYTE* base) noexcept {
    using namespace engine_layout;

    ProportionalizerPatchReport report{};
    report.base = base;

    // Patch #1: Rendering advance -- use fixed 8 instead of fixed cell width 21
    // RVA 0x178C: 8B 5F 18 (mov ebx,[edi+18h]) -> 6A 08 5B (push 8; pop ebx)
    report.sites[0] = PatchCodeQuiet(
        base, kRenderAdvanceRva, kRenderAdvanceOrig, kRenderAdvanceRepl, sizeof(kRenderAdvanceRepl));

    // Patch #2: Measurement -- EN half-width = 8 instead of 10
    // RVA 0x2901: D1 F8 (sar eax,1) -> B0 08 (mov al,8)
    report.sites[1] = PatchCodeQuiet(
        base, kMeasureHalfRva, kMeasureHalfOrig, kMeasureHalfRepl, sizeof(kMeasureHalfRepl));

    // Patch #3: Text-loop advance -- load 16 instead of [esi+20h]=21
    // RVA 0x27D9: 8B 76 20 (mov esi,[esi+20h]) -> 6A 10 5E (push 16; pop esi)
    report.sites[2] = PatchCodeQuiet(
        base, kLoopAdvanceRva, kLoopAdvanceOrig, kLoopAdvanceRepl, sizeof(kLoopAdvanceRepl));

    g_patchedBase = base;
    g_siteApplied[0] = report.sites[0].applied;
    g_siteApplied[1] = report.sites[1].applied;
    g_siteApplied[2] = report.sites[2].applied;
    report.all_ok =
        report.sites[0].applied && report.sites[1].applied && report.sites[2].applied;
    return report;
}

void ProportionalizerLogReport(const ProportionalizerPatchReport& report) noexcept {
    Log("Proportionalizer: ImageBase=0x%X",
        static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(report.base)));
    for (const ProportionalizerSiteOutcome& site : report.sites) {
        if (site.applied) {
            Log("PATCH OK at RVA 0x%X (%zu bytes)",
                static_cast<unsigned>(site.rva), site.len);
            continue;
        }
        if (!site.bytes_matched) {
            Log("PATCH FAIL at RVA 0x%X: bytes mismatch", static_cast<unsigned>(site.rva));
            Log("  Expected: %02X %02X %02X",
                site.expected[0], site.expected[1], site.len > 2 ? site.expected[2] : 0);
            Log("  Found:    %02X %02X %02X",
                site.found[0], site.found[1], site.len > 2 ? site.found[2] : 0);
            continue;
        }
        Log("PATCH FAIL at RVA 0x%X: VirtualProtect error %lu",
            static_cast<unsigned>(site.rva), site.protect_error);
    }
}

bool ProportionalizerInstall(BYTE* base) {
    const ProportionalizerPatchReport report = ProportionalizerApplyQuiet(base);
    ProportionalizerLogReport(report);
    return report.all_ok;
}

void ProportionalizerShutdown(bool process_terminating) {
    if (process_terminating || g_patchedBase == nullptr) {
        return;
    }
    using namespace engine_layout;
    if (g_siteApplied[0]) {
        RestoreCodeQuiet(g_patchedBase, kRenderAdvanceRva,
                         kRenderAdvanceRepl, kRenderAdvanceOrig, sizeof(kRenderAdvanceRepl));
        g_siteApplied[0] = false;
    }
    if (g_siteApplied[1]) {
        RestoreCodeQuiet(g_patchedBase, kMeasureHalfRva,
                         kMeasureHalfRepl, kMeasureHalfOrig, sizeof(kMeasureHalfRepl));
        g_siteApplied[1] = false;
    }
    if (g_siteApplied[2]) {
        RestoreCodeQuiet(g_patchedBase, kLoopAdvanceRva,
                         kLoopAdvanceRepl, kLoopAdvanceOrig, sizeof(kLoopAdvanceRepl));
        g_siteApplied[2] = false;
    }
    g_patchedBase = nullptr;
}
