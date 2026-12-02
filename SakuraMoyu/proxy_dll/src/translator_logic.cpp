// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "translator_logic.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <filesystem>
#include <fstream>
#endif

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace translator_logic {

namespace {

constexpr unsigned char kUtf8Bom0 = 0xEFu;
constexpr unsigned char kUtf8Bom1 = 0xBBu;
constexpr unsigned char kUtf8Bom2 = 0xBFu;
constexpr std::size_t kUtf8BomByteCount = 3u;

constexpr unsigned char kCp932LeadLowMin = 0x81u;
constexpr unsigned char kCp932LeadLowMax = 0x9Fu;
constexpr unsigned char kCp932LeadHighMin = 0xE0u;
constexpr unsigned char kCp932LeadHighMax = 0xFCu;

constexpr unsigned char kCp932PunctLeadByte = 0x81u;
constexpr unsigned char kCp932FullwidthSpaceTrail = 0x40u;
constexpr unsigned char kCp932CornerOpenTrail = 0x75u;
constexpr unsigned char kCp932CornerCloseTrail = 0x76u;
constexpr unsigned char kCp932DoubleCornerOpenTrail = 0x77u;
constexpr unsigned char kCp932DoubleCornerCloseTrail = 0x78u;

constexpr std::size_t kWordWrapExtraReserve = 64u;
constexpr std::size_t kCp932SingleByteLength = 1u;
constexpr std::size_t kCp932DoubleByteLength = 2u;
constexpr std::size_t kSingleByteElementSize = 1u;
constexpr int kMinimumPositiveParsedCount = 0;
constexpr long kFileStartOffset = 0L;
constexpr long kEmptyOrFailedTellSize = 0L;

constexpr int kCompareEqual = 0;
constexpr int kCompareLess = -1;
constexpr int kCompareGreater = 1;

#ifdef _WIN32
constexpr UINT kCp932CodePage = 932u;
constexpr DWORD kNoConversionFlags = 0u;
constexpr LCID kJaJpLcid =
    MAKELCID(MAKELANGID(LANG_JAPANESE, SUBLANG_DEFAULT), SORT_DEFAULT);
constexpr std::size_t kCollationStackWideChars = 256u;
#endif

constexpr bool IsCp932LeadByte(unsigned char b) noexcept {
    return (b >= kCp932LeadLowMin && b <= kCp932LeadLowMax) ||
           (b >= kCp932LeadHighMin && b <= kCp932LeadHighMax);
}

constexpr bool IsAsciiWhitespace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

constexpr unsigned char FoldAsciiLower(unsigned char b) noexcept {
    if (b >= static_cast<unsigned char>('A') && b <= static_cast<unsigned char>('Z')) {
        return static_cast<unsigned char>(b + (static_cast<unsigned char>('a') -
                                               static_cast<unsigned char>('A')));
    }
    return b;
}

int FallbackByteCompare(const char* a, const char* b, bool ignore_case) noexcept {
    const auto* pa = reinterpret_cast<const unsigned char*>(a);
    const auto* pb = reinterpret_cast<const unsigned char*>(b);
    for (;;) {
        const unsigned char ca = ignore_case ? FoldAsciiLower(*pa) : *pa;
        const unsigned char cb = ignore_case ? FoldAsciiLower(*pb) : *pb;
        if (ca != cb) {
            return (ca < cb) ? kCompareLess : kCompareGreater;
        }
        if (ca == 0u) {
            return kCompareEqual;
        }
        ++pa;
        ++pb;
    }
}

#ifdef _WIN32
struct Cp932WideBuffer {
    wchar_t stack_buf[kCollationStackWideChars]{};
    std::vector<wchar_t> heap_buf;
    const wchar_t* data = L"";
    int length = 0;

    bool Convert(const char* src) noexcept {
        if (src[0] == '\0') {
            data = L"";
            length = 0;
            return true;
        }
        const std::size_t byte_len = std::strlen(src);
        if (byte_len > static_cast<std::size_t>(INT_MAX)) {
            return false;
        }
        const int src_len = static_cast<int>(byte_len);
        const int written = MultiByteToWideChar(
            kCp932CodePage,
            kNoConversionFlags,
            src,
            src_len,
            stack_buf,
            static_cast<int>(kCollationStackWideChars));
        if (written > 0) {
            data = stack_buf;
            length = written;
            return true;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            return false;
        }
        const int needed = MultiByteToWideChar(
            kCp932CodePage,
            kNoConversionFlags,
            src,
            src_len,
            nullptr,
            0);
        if (needed <= 0) {
            return false;
        }
        try {
            heap_buf.resize(static_cast<std::size_t>(needed));
        } catch (...) {
            return false;
        }
        const int heap_written = MultiByteToWideChar(
            kCp932CodePage,
            kNoConversionFlags,
            src,
            src_len,
            heap_buf.data(),
            needed);
        if (heap_written <= 0) {
            return false;
        }
        data = heap_buf.data();
        length = heap_written;
        return true;
    }
};
#endif

}  // namespace

bool IsSupportedHostCodePage(unsigned int acp) noexcept {
    return acp == kRequiredJapaneseCodePage;
}

std::wstring FormatUnsupportedCodePageMessage(unsigned int acp) {
    const std::wstring detected = std::to_wstring(acp);
    std::wstring msg;
    msg += L"Sakura, Moyu. requires Windows Japanese System Locale (CP932), "
           L"but this system is currently running ANSI code page CP";
    msg += detected;
    msg += L".\n\n";
    msg += L"Without CP932, Sakura.exe cannot create its Japanese save folder "
           L"or load Japanese fonts cleanly.\n\n";
    msg += L"Please choose one of the following fixes:\n";
    msg += L"  1. Launch Sakura.exe with Locale Emulator (\"Run in Japanese\").\n";
    msg += L"  2. Set Windows System Locale to Japanese (Japan):\n";
    msg += L"     Control Panel -> Region -> Administrative -> "
           L"Change system locale... -> Japanese (Japan), then restart Windows.\n\n";
    msg += L"Note: You can keep your Windows display language and regional format "
           L"(e.g. en-US or en-DE) as-is; this patch handles archive collation "
           L"automatically.";
    return msg;
}

void UnescapeInPlace(std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0u; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1u < s.size()) {
            const char c = s[i + 1u];
            if (c == 'r') {
                out += '\r';
                ++i;
                continue;
            }
            if (c == 'n') {
                out += '\n';
                ++i;
                continue;
            }
            if (c == 't') {
                out += '\t';
                ++i;
                continue;
            }
            if (c == '\\') {
                out += '\\';
                ++i;
                continue;
            }
        }
        out += s[i];
    }
    s = std::move(out);
}

int ParseTsvBuffer(const char* data, std::size_t len, TranslationMap& out) {
    if (data == nullptr || len == 0u) {
        return 0;
    }

    std::size_t start = 0u;
    if (len >= kUtf8BomByteCount &&
        static_cast<unsigned char>(data[0]) == kUtf8Bom0 &&
        static_cast<unsigned char>(data[1]) == kUtf8Bom1 &&
        static_cast<unsigned char>(data[2]) == kUtf8Bom2) {
        start = kUtf8BomByteCount;
    }

    int count = 0;
    std::size_t i = start;
    while (i < len) {
        const std::size_t line_start = i;
        while (i < len && data[i] != '\n' && data[i] != '\r') {
            ++i;
        }
        const std::size_t line_end = i;
        while (i < len && (data[i] == '\r' || data[i] == '\n')) {
            ++i;
        }

        std::size_t tab = line_start;
        while (tab < line_end && data[tab] != '\t') {
            ++tab;
        }
        if (tab == line_start || tab >= line_end) {
            continue;
        }

        std::string jp(data + line_start, tab - line_start);
        std::string en(data + tab + 1u, line_end - (tab + 1u));
        UnescapeInPlace(jp);
        UnescapeInPlace(en);
        if (jp.empty() || en.empty()) {
            continue;
        }
        out[jp] = en;
        ++count;
    }
    return count;
}

bool LoadTsvFile(const std::string& path, TranslationMap& out) {
    if (path.empty()) {
        return false;
    }
#ifdef _WIN32
    const int wide_len = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        path.data(),
        static_cast<int>(path.size()),
        nullptr,
        0);
    if (wide_len <= 0) {
        return false;
    }
    std::wstring wpath(static_cast<std::size_t>(wide_len), L'\0');
    const int converted = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        path.data(),
        static_cast<int>(path.size()),
        wpath.data(),
        wide_len);
    if (converted != wide_len) {
        return false;
    }

    using ScopedFile = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
    ScopedFile file(_wfopen(wpath.c_str(), L"rb"), &std::fclose);
    if (!file) {
        return false;
    }
    if (std::fseek(file.get(), kFileStartOffset, SEEK_END) != 0) {
        return false;
    }
    const long sz = std::ftell(file.get());
    if (sz <= kEmptyOrFailedTellSize) {
        return false;
    }
    if (std::fseek(file.get(), kFileStartOffset, SEEK_SET) != 0) {
        return false;
    }
    std::vector<char> buf(static_cast<std::size_t>(sz));
    const std::size_t bytes_read =
        std::fread(buf.data(), kSingleByteElementSize, buf.size(), file.get());
    if (bytes_read == 0u) {
        return false;
    }
    return ParseTsvBuffer(buf.data(), bytes_read, out) > kMinimumPositiveParsedCount;
#else
    std::ifstream file(std::filesystem::u8path(path), std::ios::binary | std::ios::ate);
    if (!file) {
        return false;
    }
    const std::streamsize sz = file.tellg();
    if (sz <= 0) {
        return false;
    }
    file.seekg(0, std::ios::beg);
    std::vector<char> buf(static_cast<std::size_t>(sz));
    if (!file.read(buf.data(), sz)) {
        return false;
    }
    return ParseTsvBuffer(buf.data(), buf.size(), out) > kMinimumPositiveParsedCount;
#endif
}

bool Utf8ToCp932Strict(std::string_view utf8, std::string& out) {
    out.clear();
    if (utf8.empty()) {
        return true;
    }
#ifdef _WIN32
    if (utf8.size() > static_cast<std::size_t>(INT_MAX)) {
        return false;
    }
    const int utf8_len = static_cast<int>(utf8.size());
    const int wlen = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), utf8_len, nullptr, 0);
    if (wlen <= 0) {
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(wlen), L'\0');
    const int wwritten = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), utf8_len, wide.data(), wlen);
    if (wwritten != wlen) {
        return false;
    }

    BOOL used_default = FALSE;
    const int cp_len = WideCharToMultiByte(
        kCp932CodePage,
        WC_NO_BEST_FIT_CHARS,
        wide.data(),
        wlen,
        nullptr,
        0,
        nullptr,
        &used_default);
    if (cp_len <= 0 || used_default != FALSE) {
        return false;
    }

    std::string cp932(static_cast<std::size_t>(cp_len), '\0');
    used_default = FALSE;
    const int cp_written = WideCharToMultiByte(
        kCp932CodePage,
        WC_NO_BEST_FIT_CHARS,
        wide.data(),
        wlen,
        cp932.data(),
        cp_len,
        nullptr,
        &used_default);
    if (cp_written != cp_len || used_default != FALSE) {
        return false;
    }
    out = std::move(cp932);
    return true;
#else
    (void)utf8;
    return false;
#endif
}

int CompareCp932JaJp(const char* a, const char* b, bool ignore_case) noexcept {
    if (a == b) {
        return kCompareEqual;
    }
    if (a == nullptr) {
        return kCompareLess;
    }
    if (b == nullptr) {
        return kCompareGreater;
    }
#ifdef _WIN32
    Cp932WideBuffer wa;
    Cp932WideBuffer wb;
    if (wa.Convert(a) && wb.Convert(b)) {
        const DWORD flags = ignore_case ? NORM_IGNORECASE : kNoConversionFlags;
        const int cmp = CompareStringW(
            kJaJpLcid, flags, wa.data, wa.length, wb.data, wb.length);
        if (cmp != 0) {
            return cmp - CSTR_EQUAL;
        }
    }
#endif
    return FallbackByteCompare(a, b, ignore_case);
}

const std::string* FindTranslation(const TranslationMap& map,
                                   const std::string& src) {
    const auto it = map.find(src);
    return (it != map.end()) ? &it->second : nullptr;
}

std::string_view DialogueContextRing::ObserveMainDialogueTurn(
    std::string_view norm_key) {
    if (norm_key.empty() ||
        norm_key.front() == '_' ||
        norm_key.find('/') != std::string_view::npos ||
        norm_key.find(kContextKeySeparator) != std::string_view::npos) {
        return prev_before_cur;
    }
    if (norm_key != cur) {
        prev_before_cur = std::move(cur);
        cur.assign(norm_key.data(), norm_key.size());
    }
    return prev_before_cur;
}

std::string MakeCompositeLookupKey(std::string_view prev_norm,
                                   std::string_view cur_norm) {
    if (prev_norm.empty() || cur_norm.empty()) {
        return {};
    }
    std::string composite;
    composite.reserve(prev_norm.size() + 1u + cur_norm.size());
    composite.append(prev_norm.data(), prev_norm.size());
    composite.push_back(kContextKeySeparator);
    composite.append(cur_norm.data(), cur_norm.size());
    return composite;
}

const std::string* FindTranslationContextual(
    const TranslationMap& map,
    std::string_view prev_norm,
    const std::string& raw_src,
    std::string_view cur_norm,
    bool* out_was_context_hit,
    bool* out_was_norm_hit) {
    if (out_was_context_hit != nullptr) {
        *out_was_context_hit = false;
    }
    if (out_was_norm_hit != nullptr) {
        *out_was_norm_hit = false;
    }

    if (!prev_norm.empty() && !cur_norm.empty()) {
        const std::string composite = MakeCompositeLookupKey(prev_norm, cur_norm);
        const auto cit = map.find(composite);
        if (cit != map.end()) {
            if (out_was_context_hit != nullptr) {
                *out_was_context_hit = true;
            }
            if (out_was_norm_hit != nullptr) {
                *out_was_norm_hit = (cur_norm != raw_src);
            }
            return &cit->second;
        }
    }

    const auto eit = map.find(raw_src);
    if (eit != map.end()) {
        return &eit->second;
    }

    if (!cur_norm.empty() && cur_norm != raw_src) {
        const auto nit = map.find(std::string(cur_norm));
        if (nit != map.end()) {
            if (out_was_norm_hit != nullptr) {
                *out_was_norm_hit = true;
            }
            return &nit->second;
        }
    }

    return nullptr;
}

std::string NormalizeCp932LookupKey(const char* src, std::size_t len) {
    if (src == nullptr || len == 0u) {
        return {};
    }

    struct Span {
        std::size_t offset = 0u;
        std::size_t length = 0u;
    };

    std::vector<Span> spans;
    spans.reserve(len);
    std::size_t i = 0u;
    while (i < len) {
        const unsigned char b = static_cast<unsigned char>(src[i]);
        if (IsCp932LeadByte(b) && i + 1u < len) {
            spans.push_back({i, kCp932DoubleByteLength});
            i += kCp932DoubleByteLength;
            continue;
        }
        spans.push_back({i, kCp932SingleByteLength});
        i += kCp932SingleByteLength;
    }

    auto is_space = [&](const Span& sp) -> bool {
        if (sp.length == kCp932SingleByteLength) {
            return IsAsciiWhitespace(src[sp.offset]);
        }
        if (sp.length == kCp932DoubleByteLength) {
            const unsigned char b0 = static_cast<unsigned char>(src[sp.offset]);
            const unsigned char b1 = static_cast<unsigned char>(src[sp.offset + 1u]);
            return b0 == kCp932PunctLeadByte && b1 == kCp932FullwidthSpaceTrail;
        }
        return false;
    };

    auto is_pair = [&](const Span& sp, unsigned char b0, unsigned char b1) -> bool {
        return sp.length == kCp932DoubleByteLength &&
               static_cast<unsigned char>(src[sp.offset]) == b0 &&
               static_cast<unsigned char>(src[sp.offset + 1u]) == b1;
    };

    std::size_t lo = 0u;
    std::size_t hi = spans.size();
    auto trim_spaces = [&]() {
        while (lo < hi && is_space(spans[lo])) {
            ++lo;
        }
        while (lo < hi && is_space(spans[hi - 1u])) {
            --hi;
        }
    };

    trim_spaces();

    if (hi - lo >= kCp932DoubleByteLength) {
        const bool kagi =
            is_pair(spans[lo], kCp932PunctLeadByte, kCp932CornerOpenTrail) &&
            is_pair(spans[hi - 1u], kCp932PunctLeadByte, kCp932CornerCloseTrail);
        const bool nijuu =
            is_pair(spans[lo], kCp932PunctLeadByte, kCp932DoubleCornerOpenTrail) &&
            is_pair(spans[hi - 1u], kCp932PunctLeadByte, kCp932DoubleCornerCloseTrail);
        if (kagi || nijuu) {
            ++lo;
            --hi;
            trim_spaces();
        }
    }

    if (lo >= hi) {
        return {};
    }
    const std::size_t byte_start = spans[lo].offset;
    const std::size_t byte_end = spans[hi - 1u].offset + spans[hi - 1u].length;
    return std::string(src + byte_start, byte_end - byte_start);
}

std::string WrapAsciiToColumnGrid(const std::string& text, std::size_t max_cols) {
    if (text.empty() || max_cols == 0u) {
        return text;
    }

    std::string out;
    out.reserve(text.size() + kWordWrapExtraReserve);
    std::size_t col = 0u;
    std::size_t i = 0u;
    const std::size_t n = text.size();

    while (i < n) {
        if (IsAsciiWhitespace(text[i])) {
            bool has_newline = false;
            std::size_t sp = 0u;
            while (i < n && IsAsciiWhitespace(text[i])) {
                if (text[i] == '\n') {
                    has_newline = true;
                }
                if (text[i] == ' ') {
                    ++sp;
                }
                ++i;
            }
            if (i >= n) {
                for (std::size_t k = 0u; k < sp; ++k) {
                    out += ' ';
                    col = (col >= max_cols) ? 1u : (col + 1u);
                }
                break;
            }

            std::size_t wend = i;
            while (wend < n && !IsAsciiWhitespace(text[wend])) {
                ++wend;
            }
            const std::size_t wlen = wend - i;

            if (has_newline) {
                if (col > 0u && col < max_cols) {
                    out.append(max_cols - col, ' ');
                }
                col = 0u;
                continue;
            }
            if (col > 0u) {
                const std::size_t sep = (sp > 0u) ? sp : 1u;
                if (wlen <= max_cols && col + sep + wlen > max_cols) {
                    if (col < max_cols) {
                        out.append(max_cols - col, ' ');
                    }
                    col = 0u;
                    continue;
                }
                for (std::size_t k = 0u; k < sep; ++k) {
                    out += ' ';
                    col = (col >= max_cols) ? 1u : (col + 1u);
                }
                continue;
            }
            for (std::size_t k = 0u; k < sp; ++k) {
                out += ' ';
                col = (col >= max_cols) ? 1u : (col + 1u);
            }
            continue;
        }

        std::size_t wend = i;
        while (wend < n && !IsAsciiWhitespace(text[wend])) {
            ++wend;
        }
        const std::size_t wlen = wend - i;
        out.append(text, i, wlen);
        const std::size_t total = col + wlen;
        if (total == 0u) {
            col = 0u;
        } else {
            const std::size_t rem = total % max_cols;
            col = (rem == 0u) ? max_cols : rem;
        }
        i = wend;
    }

    return out;
}

}  // namespace translator_logic
