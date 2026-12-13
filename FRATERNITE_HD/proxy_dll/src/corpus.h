// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// Opt-in developer corpus capture (enabled ONLY when VN_FRAT_CAPTURE_CORPUS is
// set to a non-empty value other than "0"). Normal player runs write zero files.

#include "log.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_set>

inline FILE*                        g_corpusFile = nullptr;
inline std::unordered_set<uint32_t> g_corpusSeen;
inline std::mutex                   g_corpusMutex;

inline bool IsCorpusCaptureEnabled() noexcept {
    const wchar_t* env = _wgetenv(L"VN_FRAT_CAPTURE_CORPUS");
    return env != nullptr && env[0] != L'\0' &&
           !(env[0] == L'0' && env[1] == L'\0');
}

inline void CorpusInit(HMODULE hModule = nullptr) {
    if (g_corpusFile != nullptr || !IsCorpusCaptureEnabled()) {
        return;
    }
    const std::wstring dir = detail_log::ResolveLogModuleDir(hModule);
    const std::wstring path = dir.empty() ? std::wstring(L"corpus_buf38.txt")
                                          : (dir + L"\\corpus_buf38.txt");
    g_corpusFile = _wfopen(path.c_str(), L"ab");
}

inline void CorpusClose(bool process_terminating = false) {
    if (process_terminating) {
        g_corpusFile = nullptr;
        return;
    }
    if (g_corpusFile != nullptr) {
        std::fclose(g_corpusFile);
        g_corpusFile = nullptr;
    }
    g_corpusSeen.clear();
}

// Thread-safe. Hex-encodes so the file is encoding-tool-robust.
inline void CorpusCapture(const std::string& jp, uint32_t hash) {
    if (g_corpusFile == nullptr || jp.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_corpusMutex);
    if (!g_corpusSeen.insert(hash).second) {
        return;
    }
    for (unsigned char c : jp) {
        std::fprintf(g_corpusFile, "%02x", c);
    }
    std::fputc('\n', g_corpusFile);
    std::fflush(g_corpusFile);
}
