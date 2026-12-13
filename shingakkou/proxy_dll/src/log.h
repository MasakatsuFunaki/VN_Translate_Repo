// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// Atomic Win32 file-based logging for the proxy DLL.
// Writes to "<dll_dir>\proxy_log.txt" using a FILE_APPEND_DATA handle and a
// single WriteFile call per line so multi-threaded logging, process exit, and
// crash-handler (VEH) logging never touch UCRT FILE* locks.

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <string>

inline std::atomic<HANDLE> g_logHandle{INVALID_HANDLE_VALUE};

namespace log_detail {

constexpr std::size_t kMaxModulePathChars = 32768u;
constexpr std::size_t kBannerBufferBytes = 128u;
constexpr std::size_t kLineBufferBytes = 2048u;

inline std::wstring ResolveLogPathW(HMODULE hModule) {
    if (hModule == nullptr) {
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ResolveLogPathW),
            &hModule);
    }
    if (hModule != nullptr) {
        std::wstring buf(MAX_PATH, L'\0');
        for (;;) {
            const DWORD len = GetModuleFileNameW(
                hModule, buf.data(), static_cast<DWORD>(buf.size()));
            if (len == 0u) {
                break;
            }
            if (len < buf.size() - 1u) {
                buf.resize(len);
                const std::size_t slash = buf.find_last_of(L"\\/");
                if (slash != std::wstring::npos) {
                    return buf.substr(0u, slash + 1u) + L"proxy_log.txt";
                }
                break;
            }
            if (buf.size() >= kMaxModulePathChars) {
                break;
            }
            buf.resize(std::min<std::size_t>(buf.size() * 2u, kMaxModulePathChars));
        }
    }
    return L"proxy_log.txt";
}

}  // namespace log_detail

inline void LogInit(HMODULE hModule = nullptr) {
    if (g_logHandle.load(std::memory_order_acquire) != INVALID_HANDLE_VALUE) {
        return;
    }

    const std::wstring logPath = log_detail::ResolveLogPathW(hModule);
    // Append, not truncate: an engine bounds-check warning (the engine's own
    // "範囲外バッファアクセス" dialog) does not crash the process, and the user
    // restarts after it -- a truncating open would wipe the misbehaving
    // session. Keep prior sessions; the timestamp banner delimits them.
    const HANDLE h = CreateFileW(
        logPath.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE || h == nullptr) {
        return;
    }

    HANDLE expected = INVALID_HANDLE_VALUE;
    if (!g_logHandle.compare_exchange_strong(
            expected, h, std::memory_order_acq_rel)) {
        CloseHandle(h);
        return;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char banner[log_detail::kBannerBufferBytes];
    const int n = std::snprintf(
        banner,
        sizeof(banner),
        "\r\n========== session start %04d-%02d-%02d %02d:%02d:%02d ==========\r\n",
        st.wYear,
        st.wMonth,
        st.wDay,
        st.wHour,
        st.wMinute,
        st.wSecond);
    if (n > 0) {
        const std::size_t len =
            static_cast<std::size_t>(n) < sizeof(banner)
                ? static_cast<std::size_t>(n)
                : sizeof(banner) - 1u;
        DWORD written = 0u;
        WriteFile(h, banner, static_cast<DWORD>(len), &written, nullptr);
    }
}

inline void LogClose() noexcept {
    const HANDLE h =
        g_logHandle.exchange(INVALID_HANDLE_VALUE, std::memory_order_acq_rel);
    if (h != INVALID_HANDLE_VALUE && h != nullptr) {
        CloseHandle(h);
    }
}

inline void Log(const char* fmt, ...) noexcept {
    const HANDLE h = g_logHandle.load(std::memory_order_acquire);
    if (h == INVALID_HANDLE_VALUE || h == nullptr || fmt == nullptr) {
        return;
    }
    const DWORD savedErr = GetLastError();

    char buf[log_detail::kLineBufferBytes];
    va_list args;
    va_start(args, fmt);
    const int formatted = std::vsnprintf(buf, sizeof(buf) - 2u, fmt, args);
    va_end(args);
    if (formatted < 0) {
        SetLastError(savedErr);
        return;
    }

    std::size_t len = static_cast<std::size_t>(formatted);
    if (len > sizeof(buf) - 3u) {
        len = sizeof(buf) - 3u;
    }
    buf[len++] = '\r';
    buf[len++] = '\n';
    buf[len] = '\0';

    DWORD written = 0u;
    WriteFile(h, buf, static_cast<DWORD>(len), &written, nullptr);
    SetLastError(savedErr);
}
