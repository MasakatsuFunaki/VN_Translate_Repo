// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// Thread-safe file-based logging for the FAVORITE proxy DLL.
//
// Writes UTF-8 (with BOM) to "proxy_log.txt" in the current working directory.
// Format strings and %s arguments are CP932 (Shift-JIS) and transcoded to
// UTF-8 before writing.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <mutex>

namespace proxy_log_detail {

constexpr UINT kCp932CodePage = 932u;
constexpr std::size_t kFormatBufferBytes = 4096u;
constexpr std::size_t kUtf8BufferBytes = 8192u;
constexpr std::size_t kUtf8BomBytes = 3u;

inline std::mutex& LogMutex() {
    static std::mutex mutex;
    return mutex;
}

inline std::FILE*& LogFileSlot() {
    static std::FILE* file = nullptr;
    return file;
}

}  // namespace proxy_log_detail

inline void LogInit() {
    std::lock_guard<std::mutex> lock(proxy_log_detail::LogMutex());
    std::FILE*& log_file = proxy_log_detail::LogFileSlot();
    if (log_file != nullptr) {
        return;
    }
    log_file = _wfopen(L"proxy_log.txt", L"wb");
    if (log_file != nullptr) {
        std::fwrite("\xEF\xBB\xBF", 1u, proxy_log_detail::kUtf8BomBytes, log_file);
        std::fflush(log_file);
    }
}

inline void LogClose() {
    std::lock_guard<std::mutex> lock(proxy_log_detail::LogMutex());
    std::FILE*& log_file = proxy_log_detail::LogFileSlot();
    if (log_file != nullptr) {
        std::fclose(log_file);
        log_file = nullptr;
    }
}

inline void Log(const char* fmt, ...) {
    char buf[proxy_log_detail::kFormatBufferBytes];
    va_list args;
    va_start(args, fmt);
    int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n < 0) {
        return;
    }
    if (n > static_cast<int>(sizeof(buf) - 1u)) {
        n = static_cast<int>(sizeof(buf) - 1u);
    }

    wchar_t wbuf[proxy_log_detail::kFormatBufferBytes];
    const int wlen = MultiByteToWideChar(
        proxy_log_detail::kCp932CodePage,
        0,
        buf,
        n,
        wbuf,
        static_cast<int>(sizeof(wbuf) / sizeof(wbuf[0])));

    char u8buf[proxy_log_detail::kUtf8BufferBytes];
    const char* write_ptr = buf;
    std::size_t write_len = static_cast<std::size_t>(n);
    if (wlen > 0) {
        const int u8len = WideCharToMultiByte(
            CP_UTF8, 0, wbuf, wlen, u8buf, static_cast<int>(sizeof(u8buf)),
            nullptr, nullptr);
        if (u8len > 0) {
            write_ptr = u8buf;
            write_len = static_cast<std::size_t>(u8len);
        }
    }

    std::lock_guard<std::mutex> lock(proxy_log_detail::LogMutex());
    std::FILE* const log_file = proxy_log_detail::LogFileSlot();
    if (log_file == nullptr) {
        return;
    }
    std::fwrite(write_ptr, 1u, write_len, log_file);
    std::fputc('\r', log_file);
    std::fputc('\n', log_file);
    std::fflush(log_file);
}
