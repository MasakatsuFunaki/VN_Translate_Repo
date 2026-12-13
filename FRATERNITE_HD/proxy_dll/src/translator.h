// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// IAT-hooks GDI32!TextOutA to substitute EN render-plan chunks.

#include <windows.h>

void TranslatorInit(HMODULE hModule = nullptr);
void TranslatorShutdown(bool process_terminating = false);
