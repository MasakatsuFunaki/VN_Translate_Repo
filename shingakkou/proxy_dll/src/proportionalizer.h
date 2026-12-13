// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// Proportional text rendering for the DDSystem/PIL engine.
// Memory-patches the EXE at three locations (engine_layout.h) to use a
// proportional cell advance and adjusted half-width measurement.

#include <windows.h>
#include <cstddef>

struct ProportionalizerSiteOutcome {
    DWORD rva = 0;
    std::size_t len = 0;
    BYTE expected[4] = {};
    BYTE found[4] = {};
    DWORD protect_error = 0;
    bool bytes_matched = false;
    bool applied = false;
};

struct ProportionalizerPatchReport {
    BYTE* base = nullptr;
    ProportionalizerSiteOutcome sites[3] = {};
    bool all_ok = false;
};

// Applies the three .text patches with zero heap allocations, zero CRT locks,
// and zero Log() calls (safe while the main thread is suspended).
ProportionalizerPatchReport ProportionalizerApplyQuiet(BYTE* base) noexcept;

// Emits diagnostic Log() lines for a completed ProportionalizerApplyQuiet run
// (call after ResumeThread).
void ProportionalizerLogReport(const ProportionalizerPatchReport& report) noexcept;

// Convenience single-thread entry point: ApplyQuiet + LogReport.
bool ProportionalizerInstall(BYTE* base);

void ProportionalizerShutdown(bool process_terminating = false);
