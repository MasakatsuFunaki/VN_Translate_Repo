// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include <windows.h>
#include "hook_gate.h"
#include "proxy.h"
#include "proportionalizer.h"
#include "translator.h"
#include "log.h"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hModule);
        LogInit(hModule);
        Log("=== Shingakkou Proxy DLL loaded ===");
        ProxyInit();
        TranslatorInit();      // VEH reentrancy TLS + (silent) crash logger
        hook_gate::Start();    // menu auto-patch + engine patches (now or once unpacked)
        break;

    case DLL_PROCESS_DETACH: {
        const bool process_terminating = (lpReserved != nullptr);
        hook_gate::Stop(process_terminating);
        TranslatorShutdown(process_terminating);
        ProportionalizerShutdown(process_terminating);
        ProxyShutdown(process_terminating);
        Log("=== Shingakkou Proxy DLL unloaded ===");
        LogClose();
        break;
    }
    }
    return TRUE;
}
