// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// Thread-safe, GetLastError-preserving Win32 HANDLE logger writing to
// <dll_dir>\proxy_log.txt via single atomic FILE_APPEND_DATA WriteFile calls,
// plus shared <= 32768-wchar module path helpers.

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

namespace detail_log {

constexpr std::size_t kMaxModulePathChars = 32768u;
constexpr std::size_t kLogLineBufBytes    = 2048u;

class ScopedLastError {
public:
    ScopedLastError() noexcept : err_(GetLastError()) {}
    ScopedLastError(const ScopedLastError&) = delete;
    ScopedLastError& operator=(const ScopedLastError&) = delete;
    ~ScopedLastError() { SetLastError(err_); }

private:
    DWORD err_;
};

// Returns this module's (winmm.dll / test binary) own HMODULE without bumping refcount.
inline HMODULE GetSelfModuleHandle() noexcept {
    HMODULE mod = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&GetSelfModuleHandle),
        &mod);
    return mod;
}

// Returns the full path of `mod` (nullptr => main process .exe) up to 32,768 wchars.
inline std::wstring GetModuleFullPath(HMODULE mod) {
    std::wstring buf(MAX_PATH, L'\0');
    while (buf.size() <= kMaxModulePathChars) {
        const DWORD len = GetModuleFileNameW(
            mod, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0u) {
            return {};
        }
        if (len < buf.size() - 1u) {
            buf.resize(len);
            return buf;
        }
        if (buf.size() == kMaxModulePathChars) {
            break;
        }
        buf.resize(std::min<std::size_t>(buf.size() * 2u, kMaxModulePathChars));
    }
    return {};
}

inline std::wstring ParentDirOfPath(std::wstring_view full_path) {
    const std::size_t slash = full_path.find_last_of(L"\\/");
    return (slash == std::wstring_view::npos)
               ? std::wstring{}
               : std::wstring(full_path.substr(0u, slash));
}

inline std::wstring BasenameOfPath(std::wstring_view full_path) {
    const std::size_t slash = full_path.find_last_of(L"\\/");
    return (slash == std::wstring_view::npos)
               ? std::wstring(full_path)
               : std::wstring(full_path.substr(slash + 1u));
}

// Returns parent directory of `mod` (nullptr => main .exe dir; non-null => module dir).
inline std::wstring GetModuleParentDir(HMODULE mod) {
    return ParentDirOfPath(GetModuleFullPath(mod));
}

inline std::wstring ResolveLogModuleDir(HMODULE hModule) {
    HMODULE mod = (hModule != nullptr) ? hModule : GetSelfModuleHandle();
    return (mod != nullptr) ? GetModuleParentDir(mod) : std::wstring{};
}

inline void WriteRawLine(HANDLE h, const char* text, std::size_t len) noexcept {
    if (h == nullptr || h == INVALID_HANDLE_VALUE || len == 0u) {
        return;
    }
    DWORD written = 0u;
    WriteFile(h, text, static_cast<DWORD>(len), &written, nullptr);
}

}  // namespace detail_log

inline std::atomic<HANDLE> g_logHandle{INVALID_HANDLE_VALUE};

inline void LogInit(HMODULE hModule = nullptr) {
    detail_log::ScopedLastError preserve_err;
    if (g_logHandle.load(std::memory_order_acquire) != INVALID_HANDLE_VALUE) {
        return;
    }

    const std::wstring dir = detail_log::ResolveLogModuleDir(hModule);
    const std::wstring path = dir.empty() ? std::wstring(L"proxy_log.txt")
                                          : (dir + L"\\proxy_log.txt");

    HANDLE opened = CreateFileW(
        path.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (opened == INVALID_HANDLE_VALUE) {
        return;
    }

    HANDLE expected = INVALID_HANDLE_VALUE;
    if (!g_logHandle.compare_exchange_strong(
            expected, opened, std::memory_order_acq_rel)) {
        CloseHandle(opened);
        return;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char banner[128];
    const int n = std::snprintf(
        banner, sizeof(banner),
        "--- Session %04u-%02u-%02u %02u:%02u:%02u.%03u (PID=%lu) ---\n",
        static_cast<unsigned>(st.wYear),
        static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond),
        static_cast<unsigned>(st.wMilliseconds),
        GetCurrentProcessId());
    if (n > 0) {
        const std::size_t clamped = std::min<std::size_t>(
            static_cast<std::size_t>(n), sizeof(banner) - 1u);
        detail_log::WriteRawLine(opened, banner, clamped);
    }
}

inline void LogClose(bool process_terminating = false) {
    detail_log::ScopedLastError preserve_err;
    HANDLE h = g_logHandle.exchange(INVALID_HANDLE_VALUE, std::memory_order_acq_rel);
    if (h != nullptr && h != INVALID_HANDLE_VALUE && !process_terminating) {
        CloseHandle(h);
    }
}

inline void Log(const char* fmt, ...) {
    const HANDLE h = g_logHandle.load(std::memory_order_acquire);
    if (h == nullptr || h == INVALID_HANDLE_VALUE || fmt == nullptr) {
        return;
    }
    detail_log::ScopedLastError preserve_err;

    char buf[detail_log::kLogLineBufBytes];
    va_list args;
    va_start(args, fmt);
    const int formatted = std::vsnprintf(buf, sizeof(buf) - 1u, fmt, args);
    va_end(args);
    if (formatted < 0) {
        return;
    }
    std::size_t len = std::min<std::size_t>(
        static_cast<std::size_t>(formatted), sizeof(buf) - 2u);
    buf[len++] = '\n';
    detail_log::WriteRawLine(h, buf, len);
}
