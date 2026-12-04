// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Pure out-of-process Clean-Room System / End-to-End Tests (`ST`) for the
// packaged SakuraMoyu pipeline executables (`01_extract.exe`, `02_translate.exe`,
// `03_patch_ui.exe`).
//
// Strict `clean-room-st` Rule 1 isolation:
//   - Links ZERO production libraries (`fav_core`, `proxy_dll`) and recompiles
//     ZERO production `.cpp` files into the test binary.
//   - Invokes every pipeline executable out-of-process via `CreateProcessW`
//     inside self-cleaning RAII sandboxes and verifies all binary/JSON/TSV
//     outputs using independent Win32 OS codecs, `Boost::json`, and `zlib`.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <boost/json.hpp>
#include <gtest/gtest.h>
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iomanip>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
namespace bj = boost::json;

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr LCID kJaJpLocaleId = 0x0411u;
constexpr int kCompareStringEqual = CSTR_EQUAL;

constexpr std::uint32_t kByteMask = 0xFFu;
constexpr unsigned int kOneByteShift = 8u;
constexpr unsigned int kTwoBytesShift = 16u;
constexpr unsigned int kThreeBytesShift = 24u;
constexpr std::size_t kScriptHeaderBytes = 4u;
constexpr std::size_t kNulTerminatorBytes = 1u;
constexpr std::uint8_t kNulTerminatorByte = 0x00u;
constexpr std::uint8_t kFuncHeaderOp = 0x01u;
constexpr std::uint8_t kCallSubOp = 0x02u;
constexpr std::uint8_t kReturnOp = 0x04u;
constexpr std::uint8_t kPushStringOp = 0x0Eu;
constexpr std::uint8_t kFaceGraphicOp = 0x10u;
constexpr std::uint8_t kFaceGraphicSlot = 0x01u;
constexpr std::uint8_t kZeroOperand = 0x00u;
constexpr std::size_t kMaxShortPushPayloadBytes = 254u;

constexpr std::size_t kPipeChunkBytes = 4096u;
constexpr DWORD kBufferScaleFactor = 2u;
constexpr DWORD kProcessTimeoutMs = 660000u;
constexpr UINT kTimeoutTerminateCode = 1u;
constexpr std::size_t kEscapedBackslashScale = 2u;
constexpr std::size_t kEscapedQuoteBackslashes = 1u;
constexpr int kSuccessExitCode = 0;
constexpr int kRefusedExitCode = 2;

constexpr std::size_t kUtf8BomBytes = 3u;
constexpr std::size_t kUtf8FullwidthSpaceBytes = 3u;
constexpr std::size_t kExportPrefixLength = 7u;
constexpr std::size_t kPeMzMagicBytes = 2u;
constexpr std::int64_t kPoisonScriptBaseOffset = 0x10000;
constexpr std::int64_t kPoisonScriptOffsetStride = 32;
constexpr std::size_t kMinExpectedArchiveBins = 2u;
constexpr std::size_t kMinExpectedTotalArchiveTocEntries = 1700u;

constexpr std::size_t kMinExpectedSakuraHcbLines = 60000u;
constexpr std::uint32_t kExpectedGraphFileCount = 1146u;
constexpr std::uint32_t kExpectedGraphBsFileCount = 594u;
constexpr std::size_t kMinExpectedCorpusTsvRows = 18000u;
constexpr std::size_t kMinExpectedExtractedJpLines = 40000u;
constexpr std::size_t kMinVisibleJpForRatio = 20u;
constexpr std::size_t kMinRatioSampleCount = 1000u;
constexpr std::size_t kMinExpectedMaxVisibleJp = 50u;
constexpr std::size_t kMinProjectedEnChars = 200u;
constexpr std::size_t kP99Percent = 99u;
constexpr std::size_t kPercentileBase = 100u;
constexpr std::size_t kMaxDiagnosticSamples = 5u;
constexpr int kRatioDecimalPrecision = 3;
constexpr std::ptrdiff_t kExpectedTabsPerRow = 1;
constexpr unsigned char kAsciiCeiling = 0x80u;
constexpr unsigned char kNullByte = 0x00u;
constexpr char kContextKeySeparator = '\x1F';

// Live Tier-2 `gemini-4-carbon` baseline contract (`AGENTS.md` & `clean-room-st` Rule 2.4).
constexpr std::string_view kExpectedProductionModel = "gemini-4-carbon";
constexpr std::string_view kExpectedThinkingLevel = "MEDIUM";
constexpr std::int64_t kDefaultProductionBatchSize = 40;
constexpr std::int64_t kExpectedMultiSceneTotalBatches = 3;
constexpr std::int64_t kZeroThoughtTokens = 0;
constexpr std::int64_t kMinExpectedBatchThoughtTokens = 250;
constexpr double kMaxBatchLatencySeconds = 600.0;

constexpr std::size_t kChiwaShopInviteIdx = 7u;
constexpr std::size_t kYozukiSenpaiLineIdx = 15u;
constexpr std::size_t kHimeoriToTaigaIdx = 20u;
constexpr std::size_t kCastTrioPartyIdx = 30u;
constexpr std::size_t kHimeoriBirthdayIdx = 31u;
constexpr std::size_t kEmphasisRubyMilestoneIdx = 35u;
constexpr std::size_t kTomohitoCallsTaigaIdx = 38u;
constexpr std::size_t kAsahiIntroducesToyaIdx = 47u;
constexpr std::size_t kLandOfNightLineIdx = 52u;
constexpr std::size_t kSpeakerPlateCount = 6u;
constexpr std::size_t kDisplayLineOffset = 1u;
constexpr std::size_t kNewlineCharBytes = 1u;

// FVP `.bin` / `hzc1` / `NVSG` container specification constants.
constexpr std::size_t kArchiveHeaderBytes = 8u;
constexpr std::size_t kTocEntryBytes = 12u;
constexpr std::size_t kHzc1HeaderBytes = 12u;
constexpr std::size_t kNvsgHeaderBytes = 32u;
constexpr std::size_t kCompressedStreamHeaderBytes = kHzc1HeaderBytes + kNvsgHeaderBytes;
constexpr std::size_t kMagicFourBytes = 4u;

class ScopedTempDir {
public:
    explicit ScopedTempDir(const char* name) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() /
                fs::u8path(std::string(name) + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

class ScopedEnvUnset {
public:
    explicit ScopedEnvUnset(const wchar_t* name) : name_(name) {
        if (const wchar_t* cur = _wgetenv(name)) {
            had_prev_ = true;
            prev_ = cur;
        }
        _wputenv_s(name, L"");
    }

    ScopedEnvUnset(const ScopedEnvUnset&) = delete;
    ScopedEnvUnset& operator=(const ScopedEnvUnset&) = delete;

    ~ScopedEnvUnset() {
        _wputenv_s(name_.c_str(), had_prev_ ? prev_.c_str() : L"");
    }

private:
    std::wstring name_;
    bool had_prev_ = false;
    std::wstring prev_;
};

class ScopedWinHandle {
public:
    explicit ScopedWinHandle(HANDLE h = nullptr) noexcept : h_(h) {}
    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
    ~ScopedWinHandle() { reset(); }

    void reset(HANDLE next = nullptr) noexcept {
        if (h_ != nullptr && h_ != INVALID_HANDLE_VALUE) {
            CloseHandle(h_);
        }
        h_ = next;
    }

    HANDLE get() const noexcept { return h_; }

private:
    HANDLE h_ = nullptr;
};

struct CapturedProcessResult {
    int exit_code = -1;
    double elapsed_seconds = 0.0;
    std::string output;
};

Bytes read_binary_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("Cannot open file: " + path.u8string());
    }
    return Bytes((std::istreambuf_iterator<char>(in)),
                 std::istreambuf_iterator<char>());
}

void write_binary_file(const fs::path& path, const Bytes& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("Cannot write file: " + path.u8string());
    }
    if (!bytes.empty()) {
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    if (!out) {
        throw std::runtime_error("Failed writing file: " + path.u8string());
    }
}

bj::value parse_json_file(const fs::path& path) {
    const Bytes raw = read_binary_file(path);
    std::string_view sv(reinterpret_cast<const char*>(raw.data()), raw.size());
    if (sv.size() >= kUtf8BomBytes && sv.substr(0u, kUtf8BomBytes) == "\xEF\xBB\xBF") {
        sv.remove_prefix(kUtf8BomBytes);
    }
    return bj::parse(sv);
}

std::string wide_to_utf8_strict(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
        nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        throw std::runtime_error("Invalid UTF-16 sequence");
    }
    std::string utf8(static_cast<std::size_t>(needed), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
        utf8.data(), needed, nullptr, nullptr);
    if (written != needed) {
        throw std::runtime_error("UTF-16 to UTF-8 conversion failed");
    }
    return utf8;
}

std::wstring utf8_to_wide_strict(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
        nullptr, 0);
    if (needed <= 0) {
        throw std::runtime_error("Invalid UTF-8 sequence");
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    const int written = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
        wide.data(), needed);
    if (written != needed) {
        throw std::runtime_error("UTF-8 to UTF-16 conversion failed");
    }
    return wide;
}

bool utf8_to_cp932_strict_win32(std::string_view utf8, std::string& out_cp932) {
    out_cp932.clear();
    if (utf8.empty()) {
        return true;
    }
    const int wlen = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
        nullptr, 0);
    if (wlen <= 0) {
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(wlen), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
            wide.data(), wlen) != wlen) {
        return false;
    }
    BOOL used_default = FALSE;
    const int clen = WideCharToMultiByte(
        932u, WC_NO_BEST_FIT_CHARS, wide.data(), wlen, nullptr, 0, nullptr, &used_default);
    if (clen <= 0 || used_default != FALSE) {
        return false;
    }
    out_cp932.assign(static_cast<std::size_t>(clen), '\0');
    used_default = FALSE;
    if (WideCharToMultiByte(
            932u, WC_NO_BEST_FIT_CHARS, wide.data(), wlen,
            out_cp932.data(), clen, nullptr, &used_default) != clen ||
        used_default != FALSE) {
        out_cp932.clear();
        return false;
    }
    return true;
}

bool cp932_to_utf8_strict_win32(std::string_view cp932, std::string& out_utf8) {
    out_utf8.clear();
    if (cp932.empty()) {
        return true;
    }
    const int wlen = MultiByteToWideChar(
        932u, MB_ERR_INVALID_CHARS, cp932.data(), static_cast<int>(cp932.size()),
        nullptr, 0);
    if (wlen <= 0) {
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(wlen), L'\0');
    if (MultiByteToWideChar(
            932u, MB_ERR_INVALID_CHARS, cp932.data(), static_cast<int>(cp932.size()),
            wide.data(), wlen) != wlen) {
        return false;
    }
    out_utf8 = wide_to_utf8_strict(wide);
    return true;
}

std::wstring cp932_to_wide(const char* s, std::size_t len) {
    if (len == 0u) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        932u, 0, s, static_cast<int>(len), nullptr, 0);
    if (needed <= 0) {
        throw std::runtime_error("CP932 -> UTF-16 conversion failed");
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(932u, 0, s, static_cast<int>(len), out.data(), needed);
    return out;
}

bool contains_japanese_script(std::string_view utf8) {
    if (utf8.empty()) {
        return false;
    }
    const int wlen = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wlen <= 0) {
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(wlen), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), wlen);
    for (const wchar_t ch : wide) {
        if ((ch >= 0x3040u && ch <= 0x309Fu) ||
            (ch >= 0x30A0u && ch <= 0x30FFu) ||
            (ch >= 0x3400u && ch <= 0x4DBFu) ||
            (ch >= 0x4E00u && ch <= 0x9FFFu) ||
            (ch >= 0xF900u && ch <= 0xFAFFu) ||
            (ch >= 0xFF66u && ch <= 0xFF9Fu) ||
            ch == 0x3005u || ch == 0x30FCu || ch == 0xFF70u) {
            return true;
        }
    }
    return false;
}

bool is_seven_bit_ascii_no_nul(std::string_view text) noexcept {
    if (text.empty()) {
        return false;
    }
    for (const char ch : text) {
        const auto b = static_cast<unsigned char>(ch);
        if (b == kNullByte || b >= kAsciiCeiling) {
            return false;
        }
    }
    return true;
}

bool is_cp932_lead(unsigned char b) noexcept {
    return (b >= 0x81u && b <= 0x9Fu) || (b >= 0xE0u && b <= 0xFCu);
}

std::string normalize_cp932_runtime_key(std::string_view src) {
    struct Span {
        std::size_t off;
        std::size_t len;
    };
    std::vector<Span> spans;
    spans.reserve(src.size());
    for (std::size_t i = 0u; i < src.size();) {
        const auto b = static_cast<unsigned char>(src[i]);
        if (is_cp932_lead(b) && i + 1u < src.size()) {
            spans.push_back({i, 2u});
            i += 2u;
        } else {
            spans.push_back({i, 1u});
            ++i;
        }
    }
    auto is_ws = [&](const Span& sp) {
        if (sp.len == 1u) {
            const char c = src[sp.off];
            return c == ' ' || c == '\t' || c == '\r' || c == '\n';
        }
        return static_cast<unsigned char>(src[sp.off]) == 0x81u &&
               static_cast<unsigned char>(src[sp.off + 1u]) == 0x40u;
    };
    auto is_pair = [&](const Span& sp, unsigned char b0, unsigned char b1) {
        return sp.len == 2u &&
               static_cast<unsigned char>(src[sp.off]) == b0 &&
               static_cast<unsigned char>(src[sp.off + 1u]) == b1;
    };

    std::size_t lo = 0u;
    std::size_t hi = spans.size();
    auto trim = [&]() {
        while (lo < hi && is_ws(spans[lo])) ++lo;
        while (lo < hi && is_ws(spans[hi - 1u])) --hi;
    };
    trim();
    if (hi - lo >= 2u) {
        const bool kagi = is_pair(spans[lo], 0x81u, 0x75u) && is_pair(spans[hi - 1u], 0x81u, 0x76u);
        const bool nijuu = is_pair(spans[lo], 0x81u, 0x77u) && is_pair(spans[hi - 1u], 0x81u, 0x78u);
        if (kagi || nijuu) {
            ++lo;
            --hi;
            trim();
        }
    }
    if (lo >= hi) {
        return {};
    }
    return std::string(src.substr(spans[lo].off,
                                  spans[hi - 1u].off + spans[hi - 1u].len - spans[lo].off));
}

bool is_translatable_script_line(std::string_view raw_utf8) {
    if (raw_utf8.empty() || raw_utf8.find('/') != std::string_view::npos) {
        return false;
    }
    std::string cp932;
    if (!utf8_to_cp932_strict_win32(raw_utf8, cp932)) {
        return contains_japanese_script(raw_utf8);
    }
    const std::string norm = normalize_cp932_runtime_key(cp932);
    if (norm.empty() || norm.front() == '_') {
        return false;
    }
    return contains_japanese_script(raw_utf8);
}

void unescape_tsv_field(std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0u; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1u < s.size()) {
            const char c = s[i + 1u];
            if (c == 'r') {
                out.push_back('\r');
                ++i;
                continue;
            }
            if (c == 'n') {
                out.push_back('\n');
                ++i;
                continue;
            }
            if (c == 't') {
                out.push_back('\t');
                ++i;
                continue;
            }
            if (c == '\\') {
                out.push_back('\\');
                ++i;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    s.swap(out);
}

std::string flatten_utf8_newlines_and_trim(std::string_view text) {
    std::string replaced;
    replaced.reserve(text.size());
    for (std::size_t i = 0u; i < text.size(); ++i) {
        if (text[i] == '\r') {
            if (i + 1u < text.size() && text[i + 1u] == '\n') {
                ++i;
            }
            replaced.push_back(' ');
            continue;
        }
        if (text[i] == '\n') {
            replaced.push_back(' ');
            continue;
        }
        replaced.push_back(text[i]);
    }
    // Trim ASCII spaces and UTF-8 ideographic space U+3000 (`E3 80 80`).
    std::string_view sv(replaced);
    while (!sv.empty()) {
        if (sv.front() == ' ' || sv.front() == '\t') {
            sv.remove_prefix(1u);
        } else if (sv.size() >= kUtf8FullwidthSpaceBytes &&
                   sv.substr(0u, kUtf8FullwidthSpaceBytes) == "\xE3\x80\x80") {
            sv.remove_prefix(kUtf8FullwidthSpaceBytes);
        } else {
            break;
        }
    }
    while (!sv.empty()) {
        if (sv.back() == ' ' || sv.back() == '\t') {
            sv.remove_suffix(1u);
        } else if (sv.size() >= kUtf8FullwidthSpaceBytes &&
                   sv.substr(sv.size() - kUtf8FullwidthSpaceBytes) == "\xE3\x80\x80") {
            sv.remove_suffix(kUtf8FullwidthSpaceBytes);
        } else {
            break;
        }
    }
    return std::string(sv);
}

struct ParsedTsvCatalog {
    std::unordered_map<std::string, std::string> utf8_map;
    std::unordered_map<std::string, std::string> cp932_map;
    std::size_t non_empty_rows = 0u;
    std::size_t bad_tab_rows = 0u;
    std::size_t cp932_failures = 0u;
    std::size_t context_rows = 0u;
};

ParsedTsvCatalog parse_tsv_catalog_strict(const fs::path& tsv_path) {
    ParsedTsvCatalog cat;
    const Bytes raw = read_binary_file(tsv_path);
    std::string_view text(reinterpret_cast<const char*>(raw.data()), raw.size());
    if (text.size() >= kUtf8BomBytes && text.substr(0u, kUtf8BomBytes) == "\xEF\xBB\xBF") {
        text.remove_prefix(kUtf8BomBytes);
    }

    std::size_t pos = 0u;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        std::string_view line = text.substr(
            pos, nl == std::string_view::npos ? (text.size() - pos) : (nl - pos));
        pos = (nl == std::string_view::npos) ? text.size() : (nl + kNewlineCharBytes);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1u);
        }
        if (line.empty()) {
            continue;
        }
        ++cat.non_empty_rows;
        if (std::count(line.begin(), line.end(), '\t') != kExpectedTabsPerRow) {
            ++cat.bad_tab_rows;
            continue;
        }
        const std::size_t tab = line.find('\t');
        std::string k_u8(line.substr(0u, tab));
        std::string v_en(line.substr(tab + 1u));
        unescape_tsv_field(k_u8);
        unescape_tsv_field(v_en);
        if (k_u8.empty() || v_en.empty()) {
            ++cat.bad_tab_rows;
            continue;
        }
        if (k_u8.find(kContextKeySeparator) != std::string::npos) {
            ++cat.context_rows;
        }
        cat.utf8_map.emplace(k_u8, v_en);
        std::string k_cp932;
        if (!utf8_to_cp932_strict_win32(k_u8, k_cp932) || k_cp932.empty()) {
            ++cat.cp932_failures;
            continue;
        }
        cat.cp932_map.emplace(std::move(k_cp932), std::move(v_en));
    }
    return cat;
}

int compare_cp932_jajp_icase(std::string_view a_cp932, std::string_view b_cp932) {
    const std::wstring wa = cp932_to_wide(a_cp932.data(), a_cp932.size());
    const std::wstring wb = cp932_to_wide(b_cp932.data(), b_cp932.size());
    const int rc = CompareStringW(
        kJaJpLocaleId, NORM_IGNORECASE,
        wa.data(), static_cast<int>(wa.size()),
        wb.data(), static_cast<int>(wb.size()));
    if (rc == 0) {
        throw std::runtime_error("CompareStringW(0x0411) failed");
    }
    return rc - kCompareStringEqual;
}

int fvp_toc_binary_search(const std::vector<std::string>& raw_cp932_names,
                          std::string_view target_cp932) {
    int lo = 0;
    int hi = static_cast<int>(raw_cp932_names.size()) - 1;
    while (lo <= hi) {
        const int mid = lo + (hi - lo) / 2;
        const int cmp = compare_cp932_jajp_icase(
            raw_cp932_names[static_cast<std::size_t>(mid)], target_cp932);
        if (cmp == 0) return mid;
        if (cmp < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

std::uint16_t read_u16_le(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(p[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << kOneByteShift);
}

std::uint32_t read_u32_le(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << kOneByteShift) |
           (static_cast<std::uint32_t>(p[2]) << kTwoBytesShift) |
           (static_cast<std::uint32_t>(p[3]) << kThreeBytesShift);
}

// Independent FVP `.bin` / `hzc1` / `NVSG` container reader (`zlib::uncompress`).
struct SpecTocEntry {
    std::uint32_t name_offset = 0u;
    std::uint32_t data_offset = 0u;
    std::uint32_t data_size = 0u;
    std::string raw_cp932_name;
    std::string utf8_name;
};

struct SpecArchive {
    fs::path path;
    std::uint32_t file_count = 0u;
    std::uint32_t name_pool_size = 0u;
    Bytes raw_name_pool;
    std::vector<SpecTocEntry> entries;
    std::unordered_map<std::string, std::size_t> by_utf8_name;

    std::vector<std::string> raw_names() const {
        std::vector<std::string> out;
        out.reserve(entries.size());
        for (const auto& e : entries) {
            out.push_back(e.raw_cp932_name);
        }
        return out;
    }

    bool contains(const std::string& name) const {
        return by_utf8_name.find(name) != by_utf8_name.end();
    }

    Bytes extract_raw(const std::string& name) const {
        const auto& e = entries.at(by_utf8_name.at(name));
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            throw std::runtime_error("Cannot open archive: " + path.u8string());
        }
        in.seekg(static_cast<std::streamoff>(e.data_offset), std::ios::beg);
        Bytes buf(e.data_size);
        if (e.data_size > 0u) {
            in.read(reinterpret_cast<char*>(buf.data()),
                    static_cast<std::streamsize>(e.data_size));
        }
        return buf;
    }
};

SpecArchive open_fvp_archive_spec(const fs::path& bin_path) {
    std::ifstream in(bin_path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("Cannot open FVP archive: " + bin_path.u8string());
    }
    std::uint8_t hdr[kArchiveHeaderBytes]{};
    in.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (in.gcount() != static_cast<std::streamsize>(sizeof(hdr))) {
        throw std::runtime_error("Truncated FVP archive header: " + bin_path.u8string());
    }

    SpecArchive ar;
    ar.path = bin_path;
    ar.file_count = read_u32_le(hdr);
    ar.name_pool_size = read_u32_le(hdr + 4u);

    Bytes toc_buf(static_cast<std::size_t>(ar.file_count) * kTocEntryBytes);
    if (!toc_buf.empty()) {
        in.read(reinterpret_cast<char*>(toc_buf.data()),
                static_cast<std::streamsize>(toc_buf.size()));
    }
    ar.raw_name_pool.resize(ar.name_pool_size);
    if (ar.name_pool_size > 0u) {
        in.read(reinterpret_cast<char*>(ar.raw_name_pool.data()),
                static_cast<std::streamsize>(ar.name_pool_size));
    }

    ar.entries.resize(ar.file_count);
    for (std::uint32_t i = 0u; i < ar.file_count; ++i) {
        const std::uint8_t* p = toc_buf.data() + static_cast<std::size_t>(i) * kTocEntryBytes;
        SpecTocEntry& e = ar.entries[i];
        e.name_offset = read_u32_le(p);
        e.data_offset = read_u32_le(p + 4u);
        e.data_size = read_u32_le(p + 8u);
        if (e.name_offset >= ar.raw_name_pool.size()) {
            throw std::runtime_error("TOC name_offset out of bounds");
        }
        const char* start =
            reinterpret_cast<const char*>(ar.raw_name_pool.data() + e.name_offset);
        const std::size_t len = strnlen(start, ar.raw_name_pool.size() - e.name_offset);
        e.raw_cp932_name.assign(start, len);
        e.utf8_name = wide_to_utf8_strict(cp932_to_wide(start, len));
        ar.by_utf8_name.emplace(e.utf8_name, i);
    }
    return ar;
}

struct DecodedNvsgSpec {
    std::uint16_t format = 0u;
    std::uint16_t width = 0u;
    std::uint16_t height = 0u;
    std::uint16_t offset_x = 0u;
    std::uint16_t offset_y = 0u;
    std::uint32_t frame_count = 1u;
    Bytes pixels;

    std::size_t expected_pixel_bytes() const noexcept {
        const std::size_t bpp = (format == 0u) ? 3u : ((format == 1u) ? 4u : 0u);
        const std::size_t frames = (frame_count > 0u) ? frame_count : 1u;
        return static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * bpp * frames;
    }
};

DecodedNvsgSpec decode_nvsg_spec(const Bytes& raw_entry) {
    if (raw_entry.size() < kCompressedStreamHeaderBytes ||
        std::memcmp(raw_entry.data(), "hzc1", kMagicFourBytes) != 0 ||
        read_u32_le(raw_entry.data() + 8u) != kNvsgHeaderBytes ||
        std::memcmp(raw_entry.data() + kHzc1HeaderBytes, "NVSG", kMagicFourBytes) != 0) {
        throw std::runtime_error("Invalid hzc1/NVSG header");
    }
    const std::uint32_t uncompressed_len = read_u32_le(raw_entry.data() + 4u);
    DecodedNvsgSpec img;
    img.format = read_u16_le(raw_entry.data() + 18u);
    img.width = read_u16_le(raw_entry.data() + 20u);
    img.height = read_u16_le(raw_entry.data() + 22u);
    img.offset_x = read_u16_le(raw_entry.data() + 24u);
    img.offset_y = read_u16_le(raw_entry.data() + 26u);
    img.frame_count = read_u32_le(raw_entry.data() + 32u);

    img.pixels.resize(uncompressed_len);
    uLongf dest_len = static_cast<uLongf>(uncompressed_len);
    const Bytef* comp_ptr =
        reinterpret_cast<const Bytef*>(raw_entry.data() + kCompressedStreamHeaderBytes);
    const uLong comp_len =
        static_cast<uLong>(raw_entry.size() - kCompressedStreamHeaderBytes);
    if (uncompress(reinterpret_cast<Bytef*>(img.pixels.data()), &dest_len,
                   comp_ptr, comp_len) != Z_OK ||
        dest_len != static_cast<uLongf>(uncompressed_len)) {
        throw std::runtime_error("zlib uncompress failed on NVSG entry");
    }
    return img;
}

struct ExternalGameDir {
    bool env_set = false;
    fs::path path;
};

ExternalGameDir resolve_external_game_dir() {
    const wchar_t* env_dir = _wgetenv(L"VN_GAME_DIR");
    if (env_dir == nullptr || *env_dir == L'\0') {
        return {false, {}};
    }
    return {true, fs::path(env_dir)};
}

std::string resolve_gemini_api_key_for_st() {
    if (const wchar_t* env_key = _wgetenv(L"GEMINI_API_KEY");
        env_key != nullptr && *env_key != L'\0') {
        return wide_to_utf8_strict(env_key);
    }
    const wchar_t* user_profile = _wgetenv(L"USERPROFILE");
    if (user_profile == nullptr || *user_profile == L'\0') {
        return {};
    }
    const fs::path dotenv_path = fs::path(user_profile) / ".gemini" / ".env";
    if (!fs::is_regular_file(dotenv_path)) {
        return {};
    }
    const Bytes raw = read_binary_file(dotenv_path);
    std::string_view text(reinterpret_cast<const char*>(raw.data()), raw.size());
    std::size_t pos = 0u;
    std::string found;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view line = text.substr(pos, nl - pos);
        pos = (nl < text.size()) ? (nl + 1u) : text.size();
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1u);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
            line.remove_prefix(1u);
        }
        if (line.rfind("export ", 0u) == 0u) {
            line.remove_prefix(kExportPrefixLength);
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        std::string_view key = line.substr(0u, eq);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.remove_suffix(1u);
        if (key != "GEMINI_API_KEY") continue;
        std::string_view val = line.substr(eq + 1u);
        while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1u);
        if (val.size() >= 2u &&
            ((val.front() == '"' && val.back() == '"') ||
             (val.front() == '\'' && val.back() == '\''))) {
            val = val.substr(1u, val.size() - 2u);
        }
        if (!val.empty()) {
            found.assign(val.data(), val.size());
        }
    }
    return found;
}

fs::path current_test_binary_dir() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n =
            GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) {
            return {};
        }
        if (n < buf.size()) {
            buf.resize(n);
            return fs::path(buf).parent_path();
        }
        buf.resize(buf.size() * kBufferScaleFactor);
    }
}

fs::path resolve_pipeline_exe(const char* exe_name) {
    std::error_code ec;
    const fs::path bin_dir = current_test_binary_dir();
    const fs::path candidates[] = {
        bin_dir / exe_name,
        bin_dir.parent_path().parent_path() / bin_dir.filename() / exe_name,
        fs::u8path(FAV_PROJECT_DIR) / "build" / "install" / "bin" / exe_name,
        fs::u8path(FAV_PROJECT_DIR) / "build" / "pipeline" / "Release" / exe_name,
    };
    for (const fs::path& candidate : candidates) {
        if (!candidate.empty() && fs::exists(candidate, ec)) {
            return candidate;
        }
    }
    return {};
}

fs::path resolve_built_proxy_dll() {
    std::error_code ec;
    const fs::path candidates[] = {
        fs::u8path(FAV_PROJECT_DIR) / "build" / "proxy" / "Release" / "winmm.dll",
        fs::u8path(FAV_PROJECT_DIR) / "build" / "install" / "game" / "winmm.dll",
    };
    for (const fs::path& candidate : candidates) {
        if (fs::exists(candidate, ec)) {
            return candidate;
        }
    }
    return {};
}

std::wstring quote_wide_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out = L"\"";
    std::size_t backslashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            out.append(
                backslashes * kEscapedBackslashScale + kEscapedQuoteBackslashes, L'\\');
            out.push_back(L'"');
            backslashes = 0;
            continue;
        }
        out.append(backslashes, L'\\');
        out.push_back(ch);
        backslashes = 0;
    }
    out.append(backslashes * kEscapedBackslashScale, L'\\');
    out.push_back(L'"');
    return out;
}

CapturedProcessResult run_process_captured(
    const fs::path& exe_path, const std::vector<std::string>& args) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE raw_read = nullptr;
    HANDLE raw_write = nullptr;
    if (!CreatePipe(&raw_read, &raw_write, &sa, 0)) {
        throw std::runtime_error("CreatePipe failed");
    }
    ScopedWinHandle read_pipe(raw_read);
    ScopedWinHandle write_pipe(raw_write);
    SetHandleInformation(read_pipe.get(), HANDLE_FLAG_INHERIT, 0);

    const std::wstring app_wide = exe_path.native();
    std::wstring cmd_wide = L"\"" + app_wide + L"\"";
    for (const std::string& a : args) {
        cmd_wide.push_back(L' ');
        cmd_wide += quote_wide_arg(utf8_to_wide_strict(a));
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = write_pipe.get();
    si.hStdError = write_pipe.get();

    const auto start = std::chrono::steady_clock::now();
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        app_wide.c_str(), cmd_wide.data(), nullptr, nullptr, TRUE, 0,
        nullptr, nullptr, &si, &pi);
    write_pipe.reset();
    if (!ok) {
        throw std::runtime_error("CreateProcessW failed for " + exe_path.u8string());
    }
    ScopedWinHandle proc_handle(pi.hProcess);
    ScopedWinHandle thread_handle(pi.hThread);

    CapturedProcessResult res;
    std::thread reader([&]() {
        char chunk[kPipeChunkBytes];
        for (;;) {
            DWORD n_read = 0;
            const BOOL read_ok =
                ReadFile(read_pipe.get(), chunk, sizeof(chunk), &n_read, nullptr);
            if (!read_ok || n_read == 0) {
                break;
            }
            res.output.append(chunk, n_read);
        }
    });

    const DWORD wait_rc = WaitForSingleObject(proc_handle.get(), kProcessTimeoutMs);
    if (wait_rc == WAIT_TIMEOUT) {
        TerminateProcess(proc_handle.get(), kTimeoutTerminateCode);
        WaitForSingleObject(proc_handle.get(), INFINITE);
        reader.join();
        throw std::runtime_error(
            "Process timed out after " + std::to_string(kProcessTimeoutMs) +
            "ms: " + exe_path.u8string() + "\n" + res.output);
    }
    reader.join();
    if (wait_rc != WAIT_OBJECT_0) {
        throw std::runtime_error("WaitForSingleObject failed for " + exe_path.u8string());
    }

    res.elapsed_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    DWORD exit_code = 1;
    GetExitCodeProcess(proc_handle.get(), &exit_code);
    res.exit_code = static_cast<int>(exit_code);
    return res;
}

void append_hcb_u32(Bytes& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kOneByteShift) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kTwoBytesShift) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kThreeBytesShift) & kByteMask));
}

void append_hcb_push_string(Bytes& out, const std::string& utf8) {
    std::string cp932;
    if (!utf8_to_cp932_strict_win32(utf8, cp932)) {
        throw std::runtime_error("Synthetic FVP string is not strictly CP932-clean: " + utf8);
    }
    if (cp932.size() > kMaxShortPushPayloadBytes) {
        throw std::runtime_error("Synthetic FVP string exceeds 1-byte push length");
    }
    out.push_back(kPushStringOp);
    out.push_back(static_cast<std::uint8_t>(cp932.size() + kNulTerminatorBytes));
    out.insert(out.end(),
               reinterpret_cast<const std::uint8_t*>(cp932.data()),
               reinterpret_cast<const std::uint8_t*>(cp932.data() + cp932.size()));
    out.push_back(kNulTerminatorByte);
}

std::uint32_t append_speaker_subroutine(Bytes& body,
                                        std::initializer_list<const char*> padded_jp_names) {
    const std::uint32_t sub_offset =
        static_cast<std::uint32_t>(kScriptHeaderBytes + body.size());
    body.push_back(kFuncHeaderOp);
    body.push_back(kFaceGraphicSlot);
    body.push_back(kFaceGraphicSlot);
    for (const char* name : padded_jp_names) {
        body.push_back(kFaceGraphicOp);
        body.push_back(kFaceGraphicSlot);
        append_hcb_push_string(body, name);
    }
    body.push_back(kReturnOp);
    return sub_offset;
}

void append_spoken_line(Bytes& body, std::uint32_t speaker_sub, const std::string& jp_line) {
    body.push_back(kCallSubOp);
    append_hcb_u32(body, speaker_sub);
    append_hcb_push_string(body, jp_line);
}

std::string to_ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

bool is_github_actions_ci() noexcept {
    const wchar_t* gha = _wgetenv(L"GITHUB_ACTIONS");
    return gha != nullptr && std::wcscmp(gha, L"true") == 0;
}

bool is_ui_entry_name(std::string_view name) noexcept {
    return name.rfind("menu_", 0) == 0 ||
           name.rfind("opt_", 0) == 0 ||
           name.rfind("fc_", 0) == 0 ||
           name.rfind("sys_", 0) == 0;
}

bool has_pe_mz_magic(const fs::path& file_path) {
    std::ifstream in(file_path, std::ios::binary);
    char magic[kPeMzMagicBytes]{};
    return static_cast<bool>(in.read(magic, sizeof(magic))) &&
           magic[0] == 'M' && magic[1] == 'Z';
}

std::string strip_fvp_ruby_tags(std::string_view utf8) {
    std::string out;
    out.reserve(utf8.size());
    std::size_t i = 0u;
    while (i < utf8.size()) {
        if (utf8[i] == '[') {
            const std::size_t close = utf8.find(']', i + 1u);
            if (close != std::string_view::npos) {
                const std::string_view inner = utf8.substr(i + 1u, close - i - 1u);
                const std::size_t pipe = inner.find('|');
                if (pipe != std::string_view::npos &&
                    inner.find('[') == std::string_view::npos) {
                    out.append(inner.substr(pipe + 1u));
                    i = close + 1u;
                    continue;
                }
            }
        }
        if (utf8[i] == '<') {
            const std::size_t close = utf8.find('>', i + 1u);
            if (close != std::string_view::npos) {
                const std::string_view inner = utf8.substr(i + 1u, close - i - 1u);
                const std::size_t pipe = inner.find('|');
                if (pipe != std::string_view::npos &&
                    inner.find('<') == std::string_view::npos) {
                    out.append(inner.substr(0u, pipe));
                    i = close + 1u;
                    continue;
                }
            }
        }
        out.push_back(utf8[i]);
        ++i;
    }
    return out;
}

std::size_t count_visible_jp_codepoints(const std::string& utf8) {
    const std::wstring wide = utf8_to_wide_strict(strip_fvp_ruby_tags(utf8));
    std::size_t count = 0u;
    for (const wchar_t ch : wide) {
        if (ch != L'\r' && ch != L'\n') {
            ++count;
        }
    }
    return count;
}

template <typename T>
T nearest_rank_percentile(const std::vector<T>& sorted_values, std::size_t pct) {
    if (sorted_values.empty()) {
        return T{};
    }
    const std::size_t n = sorted_values.size();
    const std::size_t rank = (n * pct + (kPercentileBase - 1u)) / kPercentileBase;
    const std::size_t idx = (rank == 0u) ? 0u : std::min(n - 1u, rank - 1u);
    return sorted_values[idx];
}

std::string format_fixed_decimal(double value, int precision) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(precision) << value;
    return oss.str();
}

std::string join_samples(const std::vector<std::string>& samples) {
    std::string out;
    for (const std::string& s : samples) {
        out += "\n  ";
        out += s;
    }
    return out;
}

}  // namespace

TEST(FvpSystem, RepoCorpusEveryTranslatableJapaneseLineResolvesInRebuiltRuntimeTable) {
    const fs::path repo_translated =
        fs::u8path(FAV_PROJECT_DIR) / "script_output" / "translated_text.json";
    if (!fs::exists(repo_translated)) {
        if (is_github_actions_ci()) {
            GTEST_SKIP() << "Skipping full-corpus runtime TSV coverage check on GitHub Actions "
                            "without decrypted script_output/translated_text.json: "
                         << repo_translated.u8string();
        }
        FAIL() << "Missing script_output/translated_text.json locally (run decrypt_translations.bat): "
               << repo_translated.u8string();
    }

    const fs::path translate_exe = resolve_pipeline_exe("02_translate.exe");
    ASSERT_FALSE(translate_exe.empty()) << "Built 02_translate.exe not found";

    const ScopedTempDir sandbox("fav_st_repo_corpus_complete_tsv_coverage");
    const fs::path staged_tsv = sandbox.path() / "rebuilt_table.tsv";
    const CapturedProcessResult rebuild_res = run_process_captured(
        translate_exe,
        {
            "--rebuild-table",
            "--dir", fs::u8path(FAV_PROJECT_DIR).u8string(),
            "--game-dir", sandbox.path().u8string(),
            "--out", staged_tsv.u8string(),
        });
    ASSERT_EQ(rebuild_res.exit_code, kSuccessExitCode) << rebuild_res.output;
    EXPECT_EQ(rebuild_res.output.find("[ERROR]"), std::string::npos) << rebuild_res.output;
    ASSERT_TRUE(fs::exists(staged_tsv));

    const ParsedTsvCatalog catalog = parse_tsv_catalog_strict(staged_tsv);
    EXPECT_EQ(catalog.bad_tab_rows, 0u);
    EXPECT_EQ(catalog.cp932_failures, 0u);
    ASSERT_GE(catalog.cp932_map.size(), kMinExpectedCorpusTsvRows);

    const bj::value root = parse_json_file(repo_translated);
    ASSERT_TRUE(root.is_object());
    const bj::array& lines =
        root.as_object().at("Sakura.hcb").as_object().at("lines").as_array();
    ASSERT_GE(lines.size(), kMinExpectedSakuraHcbLines);

    std::size_t translatable_jp_lines = 0u;
    std::size_t missing_in_tsv = 0u;
    std::size_t dirty_en_lines = 0u;
    std::vector<std::string> failure_samples;

    for (const bj::value& item : lines) {
        const bj::object& row = item.as_object();
        const std::int64_t idx = row.at("idx").as_int64();
        const std::int64_t off = row.at("offset").as_int64();
        const std::string raw_jp(row.at("content").as_string());
        if (!is_translatable_script_line(raw_jp)) {
            continue;
        }
        ++translatable_jp_lines;

        std::string raw_cp932;
        if (!utf8_to_cp932_strict_win32(raw_jp, raw_cp932)) {
            ++missing_in_tsv;
            if (failure_samples.size() < kMaxDiagnosticSamples) {
                failure_samples.push_back(
                    "CP932 encode failed idx=" + std::to_string(idx) +
                    " off=" + std::to_string(off));
            }
            continue;
        }

        const std::string* en_ptr = nullptr;
        if (const auto eit = catalog.cp932_map.find(raw_cp932);
            eit != catalog.cp932_map.end()) {
            en_ptr = &eit->second;
        } else {
            const std::string norm_cp932 = normalize_cp932_runtime_key(raw_cp932);
            if (const auto nit = catalog.cp932_map.find(norm_cp932);
                nit != catalog.cp932_map.end()) {
                en_ptr = &nit->second;
            }
        }

        if (en_ptr == nullptr) {
            ++missing_in_tsv;
            if (failure_samples.size() < kMaxDiagnosticSamples) {
                std::string json_en;
                if (const auto* tv = row.if_contains("translated");
                    tv != nullptr && tv->is_string()) {
                    json_en = std::string(tv->get_string());
                }
                failure_samples.push_back(
                    "MISSING in TSV idx=" + std::to_string(idx) +
                    " off=" + std::to_string(off) +
                    " jp=[" + raw_jp + "] json_en=[" + json_en + "]");
            }
            continue;
        }

        if (!is_seven_bit_ascii_no_nul(*en_ptr) || contains_japanese_script(*en_ptr)) {
            ++dirty_en_lines;
            if (failure_samples.size() < kMaxDiagnosticSamples) {
                failure_samples.push_back(
                    "DIRTY EN idx=" + std::to_string(idx) +
                    " off=" + std::to_string(off) +
                    " en=[" + *en_ptr + "]");
            }
        }
    }

    EXPECT_GT(translatable_jp_lines, kMinExpectedExtractedJpLines);
    EXPECT_EQ(missing_in_tsv, 0u)
        << "Found " << missing_in_tsv
        << " translatable Japanese bytecode lines missing from rebuilt translation_table.tsv:"
        << join_samples(failure_samples);
    EXPECT_EQ(dirty_en_lines, 0u) << join_samples(failure_samples);

    for (const auto& [jp_pin, expected_substr] :
         std::initializer_list<std::pair<const char*, const char*>>{
             {"夜月神社", "Yozuki Shrine"},
             {"大通りを散策", "Stroll down the main street"},
             {"小さな石橋", "The small stone bridge"},
             {"？クロ", "?Kuro"},
         }) {
        std::string cp_key;
        ASSERT_TRUE(utf8_to_cp932_strict_win32(jp_pin, cp_key)) << jp_pin;
        const auto hit = catalog.cp932_map.find(cp_key);
        ASSERT_NE(hit, catalog.cp932_map.end()) << "Missing key in runtime TSV: " << jp_pin;
        EXPECT_NE(hit->second.find(expected_substr), std::string::npos)
            << jp_pin << " -> " << hit->second;
    }

    // `clean-room-st` Rule 2.3(e): Prove pre-cache guards are wired into the shipped
    // `02_translate.exe --rebuild-table` binary out-of-process rather than test-only helpers.
    {
        const fs::path poison_proj = sandbox.path() / "poison_project";
        const fs::path poison_out = poison_proj / "script_output";
        const fs::path poison_tsv = sandbox.path() / "poison_rebuilt.tsv";
        fs::create_directories(poison_out);

        bj::array poison_lines;
        auto push_row = [&](std::int64_t idx, const char* jp, const char* en) {
            bj::object r;
            r["idx"] = idx;
            r["offset"] = kPoisonScriptBaseOffset + idx * kPoisonScriptOffsetStride;
            r["type"] = "STRING";
            r["content"] = jp;
            r["translated"] = en;
            poison_lines.emplace_back(std::move(r));
        };
        push_row(1, "夜月神社", "Yotsuki Shrine");
        push_row(2, "兎蛙あず咲は微笑んだ。", "Togawa Azusaki smiled.");
        push_row(3, "ぼくの部屋だ。", "It is boku's room.");
        push_row(4, "「おはよう」", "\"Good morning.");
        push_row(5, "こんにちは", "Hello あ");
        push_row(6, "　誰かが、“なるほどクリアできるわけか。", "Someone sneered, \"Oh, you can clear this.");
        push_row(7, "　ならば苦労にも耐えて見せろよ”と……。", "Then endure a bigger hardship,\" and...");
        push_row(8, "大通りを散策", "Stroll down the main street");
        push_row(9, "「大丈夫かい？」", "\"Are you okay?\"");
        push_row(10, "「……え？」", "\"...Are you sure?\"");
        push_row(11, "「もう春だよ」", "\"It is spring already.\"");
        push_row(12, "「……え？」", "\"...Huh?\"");
        push_row(13, "「時計が止まった」", "\"The clock stopped.\"");
        push_row(14, "「……え？」", "\"...Huh?\"");

        bj::object hcb_obj;
        hcb_obj["lines"] = std::move(poison_lines);
        bj::object doc;
        doc["Sakura.hcb"] = std::move(hcb_obj);
        const std::string dumped = bj::serialize(doc);
        write_binary_file(
            poison_out / "translated_text.json",
            Bytes(reinterpret_cast<const std::uint8_t*>(dumped.data()),
                  reinterpret_cast<const std::uint8_t*>(dumped.data() + dumped.size())));

        const CapturedProcessResult poison_res = run_process_captured(
            translate_exe,
            {
                "--rebuild-table",
                "--dir", poison_proj.u8string(),
                "--game-dir", sandbox.path().u8string(),
                "--out", poison_tsv.u8string(),
            });
        ASSERT_EQ(poison_res.exit_code, kSuccessExitCode) << poison_res.output;

        const ParsedTsvCatalog poison_cat = parse_tsv_catalog_strict(poison_tsv);
        EXPECT_EQ(poison_cat.utf8_map.find("夜月神社"), poison_cat.utf8_map.end());
        EXPECT_EQ(poison_cat.utf8_map.find("兎蛙あず咲は微笑んだ。"), poison_cat.utf8_map.end());
        EXPECT_EQ(poison_cat.utf8_map.find("ぼくの部屋だ。"), poison_cat.utf8_map.end());
        EXPECT_EQ(poison_cat.utf8_map.find("「おはよう」"), poison_cat.utf8_map.end());
        EXPECT_EQ(poison_cat.utf8_map.find("こんにちは"), poison_cat.utf8_map.end());
        EXPECT_NE(poison_cat.utf8_map.find("誰かが、“なるほどクリアできるわけか。"),
                  poison_cat.utf8_map.end());
        EXPECT_NE(poison_cat.utf8_map.find("ならば苦労にも耐えて見せろよ”と……。"),
                  poison_cat.utf8_map.end());
        EXPECT_NE(poison_cat.utf8_map.find("大通りを散策"), poison_cat.utf8_map.end());
        EXPECT_EQ(poison_cat.context_rows, 1u);
        const std::string expected_ctx_key =
            std::string("大丈夫かい？") + kContextKeySeparator + "……え？";
        ASSERT_NE(poison_cat.utf8_map.find(expected_ctx_key), poison_cat.utf8_map.end());
        EXPECT_EQ(poison_cat.utf8_map.at(expected_ctx_key), "\"...Are you sure?\"");
    }
}

TEST(FvpSystem, PackagedPipelineExtractsAndRebuildsTableFromRealGameCorpus) {
    const ExternalGameDir ext = resolve_external_game_dir();
    if (!ext.env_set) {
        GTEST_SKIP() << "VN_GAME_DIR env var is not set; skipping retail Sakura.hcb system test";
    }
    ASSERT_TRUE(fs::is_directory(ext.path))
        << "VN_GAME_DIR does not point to an existing directory: "
        << wide_to_utf8_strict(ext.path.native());

    const fs::path hcb_src = ext.path / "Sakura.hcb";
    ASSERT_TRUE(fs::exists(hcb_src))
        << "Sakura.hcb missing under VN_GAME_DIR: " << wide_to_utf8_strict(hcb_src.native());

    const fs::path extract_exe = resolve_pipeline_exe("01_extract.exe");
    const fs::path translate_exe = resolve_pipeline_exe("02_translate.exe");
    ASSERT_FALSE(extract_exe.empty()) << "Built 01_extract.exe not found";
    ASSERT_FALSE(translate_exe.empty()) << "Built 02_translate.exe not found";

    const ScopedTempDir sandbox("fav_st_real_corpus_extract_and_tsv");
    const fs::path project_dir = sandbox.path() / "project";
    const fs::path script_out = project_dir / "script_output";
    fs::create_directories(script_out);

    // 1. Spawn real `01_extract.exe` reading retail `Sakura.hcb` strictly read-only.
    const std::string game_dir_u8 = wide_to_utf8_strict(ext.path.native());
    const CapturedProcessResult ex_res = run_process_captured(
        extract_exe, {"--dir", project_dir.u8string(), "--game-dir", game_dir_u8});
    ASSERT_EQ(ex_res.exit_code, kSuccessExitCode) << ex_res.output;
    EXPECT_EQ(ex_res.output.find("[ERROR]"), std::string::npos) << ex_res.output;

    const fs::path extracted_json = script_out / "extracted_text.json";
    ASSERT_TRUE(fs::exists(extracted_json));

    const bj::value root = parse_json_file(extracted_json);
    ASSERT_TRUE(root.is_object());
    const bj::array& lines =
        root.as_object().at("Sakura.hcb").as_object().at("lines").as_array();
    ASSERT_GE(lines.size(), kMinExpectedSakuraHcbLines);

    std::int64_t prev_off = -1;
    std::size_t jp_count = 0u;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const bj::object& row = lines[i].as_object();
        const std::int64_t off = row.at("offset").as_int64();
        ASSERT_GT(off, prev_off) << "Non-increasing offset at line " << i;
        prev_off = off;
        if (contains_japanese_script(std::string_view(
                row.at("content").as_string().data(),
                row.at("content").as_string().size()))) {
            ++jp_count;
        }
    }
    EXPECT_GT(jp_count, kMinExpectedExtractedJpLines);

    // 2. When repo `translated_text.json` and `translation_cache_gemini.json` are present,
    //    copy them into the sandbox and spawn the real `02_translate.exe` (full non-rebuild
    //    entry point!) against retail `Sakura.hcb` out-of-process:
    //      - Executes the real shipped cast-roster speaker gate (`Check 1..4`, including all
    //        27 leading `？<CastName>` plates in retail `Sakura.hcb`),
    //      - Verifies `uncached: 0` (`0` live API calls),
    //      - Materializes `translated_text.json` (`"　？クロ　　"` -> `"?Kuro"`, `"　　ぼく　　"` -> `"Me"`),
    //      - Writes `rebuilt_table.tsv` and proves byte-for-byte idempotence on `--rebuild-table`.
    const fs::path repo_script_out = fs::u8path(FAV_PROJECT_DIR) / "script_output";
    const fs::path repo_translated = repo_script_out / "translated_text.json";
    const fs::path repo_cache = repo_script_out / "translation_cache_gemini.json";
    if (!fs::exists(repo_translated) || !fs::exists(repo_cache)) {
        if (is_github_actions_ci()) {
            GTEST_SKIP() << "Skipping full 02_translate.exe 0-call corpus check on GitHub Actions "
                            "without decrypted script_output JSONs: "
                         << repo_translated.u8string() << ", " << repo_cache.u8string();
        }
        FAIL() << "Missing decrypted script_output JSONs locally (run decrypt_translations.bat): "
               << repo_translated.u8string() << ", " << repo_cache.u8string();
    }
    {
        fs::copy_file(repo_translated, script_out / "translated_text.json",
                      fs::copy_options::overwrite_existing);
        fs::copy_file(repo_cache, script_out / "translation_cache_gemini.json",
                      fs::copy_options::overwrite_existing);

        const fs::path staged_tsv = sandbox.path() / "rebuilt_table.tsv";
        const CapturedProcessResult full_zero_uncached = run_process_captured(
            translate_exe,
            {
                "--dir", project_dir.u8string(),
                "--game-dir", game_dir_u8,
                "--out", staged_tsv.u8string(),
            });
        ASSERT_EQ(full_zero_uncached.exit_code, kSuccessExitCode) << full_zero_uncached.output;
        EXPECT_EQ(full_zero_uncached.output.find("[ERROR]"), std::string::npos)
            << full_zero_uncached.output;
        EXPECT_NE(full_zero_uncached.output.find("uncached: 0"), std::string::npos)
            << full_zero_uncached.output;
        EXPECT_NE(full_zero_uncached.output.find("Everything is cached -- skipping API calls."),
                  std::string::npos) << full_zero_uncached.output;
        EXPECT_EQ(full_zero_uncached.output.find("Tokens: in="), std::string::npos)
            << full_zero_uncached.output;
        ASSERT_TRUE(fs::exists(staged_tsv));

        const ParsedTsvCatalog cat = parse_tsv_catalog_strict(staged_tsv);
        EXPECT_GE(cat.non_empty_rows, kMinExpectedCorpusTsvRows);
        EXPECT_EQ(cat.bad_tab_rows, 0u);
        EXPECT_EQ(cat.cp932_failures, 0u);

        std::size_t non_ascii_en_rows = 0u;
        std::size_t leaked_asset_keys = 0u;
        std::size_t leaked_ruby_rows = 0u;
        for (const auto& [k_u8, v_en] : cat.utf8_map) {
            if (!k_u8.empty() && (k_u8.front() == '_' || k_u8.find('/') != std::string::npos)) {
                ++leaked_asset_keys;
            }
            if (!is_seven_bit_ascii_no_nul(v_en)) {
                ++non_ascii_en_rows;
            }
            if (v_en.find('|') != std::string::npos) {
                ++leaked_ruby_rows;
            }
        }
        EXPECT_EQ(non_ascii_en_rows, 0u);
        EXPECT_EQ(leaked_asset_keys, 0u);
        EXPECT_EQ(leaked_ruby_rows, 0u);
        ASSERT_NE(cat.utf8_map.find("？クロ"), cat.utf8_map.end());
        EXPECT_EQ(cat.utf8_map.at("？クロ"), "?Kuro");

        const Bytes tsv_bytes1 = read_binary_file(staged_tsv);
        const CapturedProcessResult tsv_pass2 = run_process_captured(
            translate_exe,
            {
                "--rebuild-table",
                "--dir", project_dir.u8string(),
                "--game-dir", game_dir_u8,
                "--out", staged_tsv.u8string(),
            });
        ASSERT_EQ(tsv_pass2.exit_code, kSuccessExitCode) << tsv_pass2.output;
        EXPECT_EQ(read_binary_file(staged_tsv), tsv_bytes1);

        // Expansion ratio pre-flight telemetry across 100% of extracted JP lines.
        std::size_t max_visible_jp = 0u;
        std::unordered_set<std::string> seen_ratio_keys;
        std::vector<double> expansion_ratios;
        expansion_ratios.reserve(cat.utf8_map.size());
        for (const bj::value& item : lines) {
            const std::string raw_jp(item.as_object().at("content").as_string());
            if (!is_translatable_script_line(raw_jp)) {
                continue;
            }
            const std::size_t vis_jp = count_visible_jp_codepoints(raw_jp);
            max_visible_jp = std::max(max_visible_jp, vis_jp);
            if (vis_jp < kMinVisibleJpForRatio) {
                continue;
            }
            const std::string flat_jp = flatten_utf8_newlines_and_trim(raw_jp);
            if (!seen_ratio_keys.insert(flat_jp).second) {
                continue;
            }
            const auto hit = cat.utf8_map.find(flat_jp);
            if (hit != cat.utf8_map.end() && !hit->second.empty()) {
                expansion_ratios.push_back(
                    static_cast<double>(hit->second.size()) / static_cast<double>(vis_jp));
            }
        }
        ASSERT_GE(max_visible_jp, kMinExpectedMaxVisibleJp);
        ASSERT_GE(expansion_ratios.size(), kMinRatioSampleCount);
        std::sort(expansion_ratios.begin(), expansion_ratios.end());
        const double p99_ratio = nearest_rank_percentile(expansion_ratios, kP99Percent);
        const auto projected_max_en = static_cast<std::size_t>(
            std::ceil(static_cast<double>(max_visible_jp) * p99_ratio));
        EXPECT_GE(projected_max_en, kMinProjectedEnChars);
        RecordProperty("max_visible_jp", static_cast<int>(max_visible_jp));
        RecordProperty("p99_expansion_ratio",
                       format_fixed_decimal(p99_ratio, kRatioDecimalPrecision));
        RecordProperty("projected_max_en_chars", static_cast<int>(projected_max_en));
    }
}

TEST(FvpSystem, RealArchivesVerifyJaJpCollationAndNvsgIntegrityAcrossAllBins) {
    const ExternalGameDir ext = resolve_external_game_dir();
    if (!ext.env_set) {
        GTEST_SKIP() << "VN_GAME_DIR env var is not set; skipping retail .bin archive collation ST";
    }
    ASSERT_TRUE(fs::is_directory(ext.path))
        << "VN_GAME_DIR does not point to an existing directory: "
        << wide_to_utf8_strict(ext.path.native());

    const fs::path graph_bin = ext.path / "graph.bin";
    const fs::path graph_bs_bin = ext.path / "graph_bs.bin";
    ASSERT_TRUE(fs::exists(graph_bin)) << "graph.bin missing in VN_GAME_DIR";
    ASSERT_TRUE(fs::exists(graph_bs_bin)) << "graph_bs.bin missing in VN_GAME_DIR";

    std::vector<fs::path> bin_files;
    for (const auto& entry : fs::directory_iterator(ext.path)) {
        if (!entry.is_regular_file()) continue;
        if (to_ascii_lower(entry.path().extension().u8string()) != ".bin") continue;
        if (has_pe_mz_magic(entry.path())) continue;
        bin_files.push_back(entry.path());
    }
    ASSERT_GE(bin_files.size(), kMinExpectedArchiveBins);

    std::size_t total_entries_checked = 0u;
    for (const fs::path& bin_path : bin_files) {
        SCOPED_TRACE(bin_path.u8string());
        const SpecArchive ar = open_fvp_archive_spec(bin_path);
        ASSERT_GT(ar.file_count, 0u);
        ASSERT_EQ(ar.entries.size(), ar.file_count);
        const std::vector<std::string> raw_names = ar.raw_names();

        std::size_t inversions = 0u;
        for (std::size_t i = 1u; i < raw_names.size(); ++i) {
            if (compare_cp932_jajp_icase(raw_names[i - 1u], raw_names[i]) > 0) {
                ++inversions;
            }
        }
        EXPECT_EQ(inversions, 0u) << bin_path.u8string();

        std::size_t misses = 0u;
        for (std::size_t i = 0u; i < raw_names.size(); ++i) {
            if (fvp_toc_binary_search(raw_names, raw_names[i]) != static_cast<int>(i)) {
                ++misses;
            }
        }
        EXPECT_EQ(misses, 0u) << bin_path.u8string();
        total_entries_checked += raw_names.size();
    }
    EXPECT_GT(total_entries_checked, kMinExpectedTotalArchiveTocEntries);

    {
        const SpecArchive bs = open_fvp_archive_spec(graph_bs_bin);
        ASSERT_EQ(bs.file_count, kExpectedGraphBsFileCount);
        const std::vector<std::string> bs_raw = bs.raw_names();

        std::string kuro_u_cp932;
        std::string kuro_lower_cp932;
        ASSERT_TRUE(utf8_to_cp932_strict_win32("CHR_クロ_基_私服ネコU", kuro_u_cp932));
        ASSERT_TRUE(utf8_to_cp932_strict_win32("chr_クロ_基_私服ネコu", kuro_lower_cp932));
        const int idx_exact = fvp_toc_binary_search(bs_raw, kuro_u_cp932);
        ASSERT_GE(idx_exact, 0);
        EXPECT_EQ(fvp_toc_binary_search(bs_raw, kuro_lower_cp932), idx_exact);

        const DecodedNvsgSpec kuro_img =
            decode_nvsg_spec(bs.extract_raw("CHR_クロ_基_私服ネコU"));
        EXPECT_GT(kuro_img.width, 0u);
        EXPECT_GT(kuro_img.height, 0u);
        EXPECT_EQ(kuro_img.pixels.size(), kuro_img.expected_pixel_bytes());

        std::size_t invalid_headers = 0u;
        for (const auto& entry : bs.entries) {
            const Bytes raw = bs.extract_raw(entry.utf8_name);
            if (raw.size() < kCompressedStreamHeaderBytes ||
                std::memcmp(raw.data(), "hzc1", kMagicFourBytes) != 0 ||
                std::memcmp(raw.data() + kHzc1HeaderBytes, "NVSG", kMagicFourBytes) != 0) {
                ++invalid_headers;
            }
        }
        EXPECT_EQ(invalid_headers, 0u);
    }

    {
        const SpecArchive gr = open_fvp_archive_spec(graph_bin);
        ASSERT_EQ(gr.file_count, kExpectedGraphFileCount);
        const std::vector<std::string> gr_raw = gr.raw_names();

        const int idx_line_c = fvp_toc_binary_search(gr_raw, "line_c");
        const int idx_line2_a = fvp_toc_binary_search(gr_raw, "line2_a");
        ASSERT_GE(idx_line_c, 0);
        EXPECT_LT(idx_line_c, idx_line2_a);

        const int idx_staff_frame2 = fvp_toc_binary_search(gr_raw, "staff_frame2");
        const int idx_staff1 = fvp_toc_binary_search(gr_raw, "staff1");
        ASSERT_GE(idx_staff_frame2, 0);
        EXPECT_LT(idx_staff_frame2, idx_staff1);

        std::string xkinshi_cp932;
        ASSERT_TRUE(utf8_to_cp932_strict_win32("x禁止", xkinshi_cp932));
        EXPECT_GE(fvp_toc_binary_search(gr_raw, xkinshi_cp932), 0);
    }
}

TEST(FvpSystem, PackagedPatchUiExecutablePreservesTocOrderUntouchedEntriesAndIdempotence) {
    const ExternalGameDir ext = resolve_external_game_dir();
    if (!ext.env_set) {
        GTEST_SKIP() << "VN_GAME_DIR env var is not set; skipping packaged 03_patch_ui.exe ST";
    }
    ASSERT_TRUE(fs::is_directory(ext.path))
        << "VN_GAME_DIR does not point to an existing directory: "
        << wide_to_utf8_strict(ext.path.native());

    const fs::path patch_ui_exe = resolve_pipeline_exe("03_patch_ui.exe");
    ASSERT_FALSE(patch_ui_exe.empty()) << "Built 03_patch_ui.exe not found";

    const fs::path backup_src = ext.path / "graph.bin.backup";
    const fs::path orig_src = fs::exists(backup_src) ? backup_src : (ext.path / "graph.bin");
    ASSERT_TRUE(fs::exists(orig_src)) << "Neither graph.bin.backup nor graph.bin found";

    const ScopedTempDir sandbox("fav_st_packaged_patch_ui");
    const fs::path sandbox_graph = sandbox.path() / "graph.bin";
    const fs::path sandbox_backup = sandbox.path() / "graph.bin.backup";
    fs::copy_file(orig_src, sandbox_graph, fs::copy_options::overwrite_existing);

    const SpecArchive orig_archive = open_fvp_archive_spec(sandbox_graph);
    ASSERT_EQ(orig_archive.file_count, kExpectedGraphFileCount);

    const CapturedProcessResult pass1 = run_process_captured(
        patch_ui_exe, {"--game-dir", sandbox.path().u8string()});
    ASSERT_EQ(pass1.exit_code, kSuccessExitCode) << pass1.output;
    EXPECT_EQ(pass1.output.find("[ERROR]"), std::string::npos) << pass1.output;
    ASSERT_TRUE(fs::exists(sandbox_backup));

    const SpecArchive patched1 = open_fvp_archive_spec(sandbox_graph);
    const SpecArchive backup_archive = open_fvp_archive_spec(sandbox_backup);
    ASSERT_EQ(patched1.file_count, kExpectedGraphFileCount);
    EXPECT_EQ(patched1.raw_name_pool, orig_archive.raw_name_pool);

    const std::vector<std::string> patched_raw_names = patched1.raw_names();
    std::size_t untouched_diffs = 0u;
    std::size_t ui_entries_modified = 0u;
    for (std::size_t i = 0u; i < patched1.entries.size(); ++i) {
        const auto& e_new = patched1.entries[i];
        const auto& e_old = backup_archive.entries[i];
        ASSERT_EQ(e_new.utf8_name, e_old.utf8_name) << "TOC order drifted at index " << i;
        ASSERT_EQ(fvp_toc_binary_search(patched_raw_names, patched_raw_names[i]),
                  static_cast<int>(i)) << e_new.utf8_name;

        const Bytes bytes_new = patched1.extract_raw(e_new.utf8_name);
        const Bytes bytes_old = backup_archive.extract_raw(e_old.utf8_name);
        if (!is_ui_entry_name(e_new.utf8_name)) {
            if (bytes_new != bytes_old) {
                ++untouched_diffs;
            }
        } else if (bytes_new != bytes_old) {
            ++ui_entries_modified;
        }
    }
    EXPECT_EQ(untouched_diffs, 0u);
    EXPECT_GT(ui_entries_modified, 0u);

    constexpr const char* kRequiredUiEntries[] = {
        "opt_sheet1", "opt_sheet2", "opt_sheet3", "opt_parts", "menu_bg",
        "menu_exit_mes", "menu_yes_1", "menu_no_1", "opt_s_pts1", "opt_m_pts2",
        "opt_001", "opt_117", "opt_201", "fc_back_help", "sys_config_M",
    };
    for (const char* req : kRequiredUiEntries) {
        ASSERT_TRUE(patched1.contains(req)) << "Missing UI entry: " << req;
        const DecodedNvsgSpec img_new = decode_nvsg_spec(patched1.extract_raw(req));
        const DecodedNvsgSpec img_old = decode_nvsg_spec(backup_archive.extract_raw(req));
        EXPECT_EQ(img_new.format, img_old.format) << req;
        EXPECT_EQ(img_new.width, img_old.width) << req;
        EXPECT_EQ(img_new.height, img_old.height) << req;
        EXPECT_EQ(img_new.offset_x, img_old.offset_x) << req;
        EXPECT_EQ(img_new.offset_y, img_old.offset_y) << req;
        EXPECT_EQ(img_new.pixels.size(), img_new.expected_pixel_bytes()) << req;
    }

    const Bytes backup_bytes_after_pass1 = read_binary_file(sandbox_backup);
    const Bytes graph_bytes_after_pass1 = read_binary_file(sandbox_graph);
    const CapturedProcessResult pass2 = run_process_captured(
        patch_ui_exe, {"--game-dir", sandbox.path().u8string()});
    ASSERT_EQ(pass2.exit_code, kSuccessExitCode) << pass2.output;
    EXPECT_EQ(pass2.output.find("[ERROR]"), std::string::npos) << pass2.output;
    EXPECT_EQ(read_binary_file(sandbox_backup), backup_bytes_after_pass1);
    EXPECT_EQ(read_binary_file(sandbox_graph), graph_bytes_after_pass1);
}

TEST(FvpSystem, PackagedRunAllOrchestratorExecutesAllFourStagesAndGuardsPaidCache) {
    const ExternalGameDir ext = resolve_external_game_dir();
    if (!ext.env_set) {
        GTEST_SKIP() << "VN_GAME_DIR env var is not set; skipping packaged 00_run_all.exe ST";
    }
    ASSERT_TRUE(fs::is_directory(ext.path))
        << "VN_GAME_DIR does not point to an existing directory: "
        << wide_to_utf8_strict(ext.path.native());

    const fs::path repo_script_out = fs::u8path(FAV_PROJECT_DIR) / "script_output";
    const fs::path repo_translated = repo_script_out / "translated_text.json";
    const fs::path repo_cache = repo_script_out / "translation_cache_gemini.json";
    if (!fs::exists(repo_translated) || !fs::exists(repo_cache)) {
        if (is_github_actions_ci()) {
            GTEST_SKIP() << "Skipping packaged 00_run_all.exe ST on GitHub Actions without "
                            "decrypted script_output JSONs";
        }
        FAIL() << "Missing decrypted script_output JSONs locally (run decrypt_translations.bat): "
               << repo_translated.u8string() << ", " << repo_cache.u8string();
    }

    const fs::path run_all_exe = resolve_pipeline_exe("00_run_all.exe");
    const fs::path built_proxy_dll = resolve_built_proxy_dll();
    ASSERT_FALSE(run_all_exe.empty()) << "Built 00_run_all.exe not found";
    ASSERT_FALSE(built_proxy_dll.empty())
        << "Built winmm.dll not found under build/proxy/Release or build/install/game";

    const fs::path hcb_src = ext.path / "Sakura.hcb";
    const fs::path backup_src = ext.path / "graph.bin.backup";
    const fs::path graph_src = fs::exists(backup_src) ? backup_src : (ext.path / "graph.bin");
    ASSERT_TRUE(fs::is_regular_file(hcb_src)) << "Sakura.hcb missing in VN_GAME_DIR";
    ASSERT_TRUE(fs::is_regular_file(graph_src)) << "graph.bin missing in VN_GAME_DIR";

    const ScopedEnvUnset clear_dist_build(L"VN_DIST_BUILD");
    const ScopedTempDir sandbox("fav_st_packaged_run_all");
    const fs::path project_dir = sandbox.path() / "project";
    const fs::path script_out = project_dir / "script_output";
    const fs::path staged_proxy_dir = project_dir / "build" / "proxy" / "Release";
    const fs::path sandbox_game = sandbox.path() / "game";
    fs::create_directories(script_out);
    fs::create_directories(staged_proxy_dir);
    fs::create_directories(sandbox_game);

    fs::copy_file(repo_translated, script_out / "translated_text.json",
                  fs::copy_options::overwrite_existing);
    fs::copy_file(repo_cache, script_out / "translation_cache_gemini.json",
                  fs::copy_options::overwrite_existing);
    fs::copy_file(built_proxy_dll, staged_proxy_dir / "winmm.dll",
                  fs::copy_options::overwrite_existing);
    fs::copy_file(hcb_src, sandbox_game / "Sakura.hcb",
                  fs::copy_options::overwrite_existing);
    fs::copy_file(graph_src, sandbox_game / "graph.bin",
                  fs::copy_options::overwrite_existing);

    // 1. `--clean` without `--discard-cache` refuses to delete a paid cache (`rc == 2`).
    const CapturedProcessResult refused = run_process_captured(
        run_all_exe,
        {
            "--clean",
            "--dir", project_dir.u8string(),
            "--game-dir", sandbox_game.u8string(),
        });
    EXPECT_EQ(refused.exit_code, kRefusedExitCode) << refused.output;
    EXPECT_NE(refused.output.find("--clean deletes the translation cache"), std::string::npos)
        << refused.output;
    ASSERT_TRUE(fs::exists(script_out / "translation_cache_gemini.json"));

    // 2. Full 4-stage `00_run_all.exe` orchestration (`01_extract` -> `02_translate` ->
    //    `03_patch_ui` -> `deploy`) into the hermetic sandbox game directory.
    const CapturedProcessResult ok_run = run_process_captured(
        run_all_exe,
        {
            "--dir", project_dir.u8string(),
            "--game-dir", sandbox_game.u8string(),
        });
    ASSERT_EQ(ok_run.exit_code, kSuccessExitCode) << ok_run.output;
    EXPECT_EQ(ok_run.output.find("[ERROR]"), std::string::npos) << ok_run.output;
    EXPECT_NE(ok_run.output.find("STEP 1:"), std::string::npos) << ok_run.output;
    EXPECT_NE(ok_run.output.find("STEP 2:"), std::string::npos) << ok_run.output;
    EXPECT_NE(ok_run.output.find("STEP 3:"), std::string::npos) << ok_run.output;
    EXPECT_NE(ok_run.output.find("STEP 4:"), std::string::npos) << ok_run.output;
    EXPECT_NE(ok_run.output.find("uncached: 0"), std::string::npos) << ok_run.output;
    EXPECT_NE(ok_run.output.find("PIPELINE DONE."), std::string::npos) << ok_run.output;

    ASSERT_TRUE(fs::is_regular_file(script_out / "extracted_text.json"));
    ASSERT_TRUE(fs::is_regular_file(sandbox_game / "translation_table.tsv"));
    ASSERT_TRUE(fs::is_regular_file(sandbox_game / "graph.bin.backup"));
    ASSERT_TRUE(fs::is_regular_file(sandbox_game / "winmm.dll"));

    const ParsedTsvCatalog deployed_cat =
        parse_tsv_catalog_strict(sandbox_game / "translation_table.tsv");
    EXPECT_GE(deployed_cat.non_empty_rows, kMinExpectedCorpusTsvRows);
    EXPECT_EQ(deployed_cat.bad_tab_rows, 0u);
    EXPECT_EQ(deployed_cat.cp932_failures, 0u);

    const SpecArchive patched_graph = open_fvp_archive_spec(sandbox_game / "graph.bin");
    EXPECT_EQ(patched_graph.file_count, kExpectedGraphFileCount);
    EXPECT_EQ(read_binary_file(sandbox_game / "winmm.dll"), read_binary_file(built_proxy_dll));
}

TEST(FvpSystem, live_carbon_sakuramoyu_pipeline_and_resume_idempotency) {
    if (resolve_gemini_api_key_for_st().empty()) {
        if (is_github_actions_ci()) {
            GTEST_SKIP() << "Skipping live Gemini SYSTEM test on GitHub Actions without GEMINI_API_KEY";
        }
        FAIL() << "GEMINI_API_KEY is missing locally (neither environment variable nor ~/.gemini/.env provided a key)";
    }

    const fs::path extract_exe = resolve_pipeline_exe("01_extract.exe");
    const fs::path translate_exe = resolve_pipeline_exe("02_translate.exe");
    ASSERT_FALSE(extract_exe.empty()) << "Built 01_extract.exe binary not found";
    ASSERT_FALSE(translate_exe.empty()) << "Built 02_translate.exe binary not found";

    const ScopedTempDir temp("fav_st_live_sakuramoyu_e2e");
    const fs::path project_dir = temp.path() / "project";
    const fs::path script_out_dir = project_dir / "script_output";
    const fs::path game_dir = temp.path() / "game";
    fs::create_directories(script_out_dir);
    fs::create_directories(game_dir);

    enum class SpeakerKind { Narration, Chiwa, Taiga, Himeori, Tomohito, Asahi };
    struct RealScriptEntry {
        std::size_t scene_id;
        SpeakerKind speaker;
        const char* jp;
    };

    static constexpr const char* kNonDialogueAssets[] = {
        "graph_bs/CHR_クロ_基_私服ネコU",
        "_私服めがね_吹出R",
    };

    // Unaltered verbatim contiguous script slices directly from retail `Sakura.hcb`
    // (`idx 5891..5935` = 45 lines in Scene 0 so Batch 1 of 40 lines exercises 5 real
    // `<context_after>` lookahead lines and leaves 5 trailing lines before `0x01`,
    // followed by `idx 9623..9630` = 8 lines in Scene 1 after `0x01` -> 53 total lines,
    // `estimated_total_batches == 3`). Preserves `Sakura.hcb`'s authentic unquoted spoken
    // strings, `[・|...]` emphasis ruby, and locked cast/place terms (`夜月`, `奏大雅`, `冬月十夜`,
    // `夜の国`).
    static constexpr RealScriptEntry kRealSlices[] = {
        // Scene 0: Cafe birthday surprise (`Sakura.hcb` `idx 5891..5935`, 45 contiguous lines)
        {0u, SpeakerKind::Taiga, "……少し寄り道するくらいなら、平気だ"},
        {0u, SpeakerKind::Chiwa, "そうですか。よかったです"},
        {0u, SpeakerKind::Narration, "にこりと千和が笑った。"},
        {0u, SpeakerKind::Narration, "まっすぐな笑顔だった。"},
        {0u, SpeakerKind::Narration, "どきりとする。不覚にも。"},
        {0u, SpeakerKind::Narration, "いつも俺にはあまり見せてくれない表情だ。"},
        {0u, SpeakerKind::Narration, "それはまあ、あんまりにも自業自得な話ではあるのだけれど……。"},
        {0u, SpeakerKind::Chiwa, "それではみなさん、一緒に私のお店に寄り道して行ってください。今日の放課後は予定通りそれでいきます"},
        {0u, SpeakerKind::Taiga, "みんな？"},
        {0u, SpeakerKind::Himeori, "一緒に"},
        {0u, SpeakerKind::Taiga, "予定通り？"},
        {0u, SpeakerKind::Himeori, "千和のお店でれっつぱーちー……！"},
        {0u, SpeakerKind::Taiga, "え……"},
        {0u, SpeakerKind::Chiwa, "そうです。パーティーです"},
        {0u, SpeakerKind::Narration, "千和。ばつの悪そうな苦笑い。"},
        {0u, SpeakerKind::Chiwa, "やっぱり私たちに隠し事とか無理でした。主に夜月先輩には"},
        {0u, SpeakerKind::Narration, "ちょっと意地悪そうな笑顔を見せた。"},
        {0u, SpeakerKind::Himeori, "むむむ。なんだか意地悪されてる気がするよ"},
        {0u, SpeakerKind::Narration, "頬を膨らませ抗議の言葉――"},
        {0u, SpeakerKind::Narration, "だけど姫織はなぜだかすぐに不安そうな顔つきになり、"},
        {0u, SpeakerKind::Himeori, "ねえ大雅。正直者には福があるんだよ。そうだよね？"},
        {0u, SpeakerKind::Narration, "小さな身体をすり寄せてきていた。"},
        {0u, SpeakerKind::Narration, "そんな姫織の頭を撫でる。"},
        {0u, SpeakerKind::Taiga, "そうだな、うん、残り物とおんなじくらいにね"},
        {0u, SpeakerKind::Chiwa, "そうですね。だから私も正直に言いますね"},
        {0u, SpeakerKind::Narration, "苦笑いの千和がそう言った。"},
        {0u, SpeakerKind::Taiga, "正直に"},
        {0u, SpeakerKind::Chiwa, "はい"},
        {0u, SpeakerKind::Chiwa, "寄り道先の私のお店で、奏先輩に“お祝い”ができたらいいなって、そう、思っています"},
        {0u, SpeakerKind::Narration, "お祝い――"},
        {0u, SpeakerKind::Narration, "千和と姫織と智仁が、俺には内緒で用意してくれていたパーティー。"},
        {0u, SpeakerKind::Himeori, "はっぴはっぴばーすでーなんです、奏大雅くん"},
        {0u, SpeakerKind::Taiga, "お、おう。ありがとう……"},
        {0u, SpeakerKind::Narration, "今日はこの俺、奏大雅の産まれた日。"},
        {0u, SpeakerKind::Narration, "つまり誕生日だ。"},
        {0u, SpeakerKind::Narration, "[・|こ][・|の][・|俺][・|が][・|自][・|由][・|を][・|獲][・|得][・|で][・|き][・|る][・|節][・|目][・|の][・|年]。"},
        {0u, SpeakerKind::Narration, "目の前にしたテーブルには、『おめでとう』の文字が乗せられたケーキがひとつ。"},
        {0u, SpeakerKind::Narration, "…………"},
        {0u, SpeakerKind::Tomohito, "大雅"},
        {0u, SpeakerKind::Taiga, "ん？"},
        {0u, SpeakerKind::Himeori, "あんまりうれしそうじゃない……？"},
        {0u, SpeakerKind::Taiga, "いやそんなことはないよ。うれしい。とっても。……だけど"},
        {0u, SpeakerKind::Chiwa, "だけど？"},
        {0u, SpeakerKind::Taiga, "ああ。えっと、この歳になって友人たちに誕生日を祝って貰えるだなんて……"},
        {0u, SpeakerKind::Narration, "それもこんな盛大に、とも言える形で。"},

        // Scene 1 (`0x01` scene boundary): Night flashback (`Sakura.hcb` `idx 9623..9630`, 8 contiguous lines)
        {1u, SpeakerKind::Narration, "いつしか自分と同じくらいの歳に見える女の子も加わった。"},
        {1u, SpeakerKind::Narration, "私の妹だと“魔法使い”は紹介した。微笑んで。"},
        {1u, SpeakerKind::Asahi, "名前は十夜だ。冬月十夜。わけあって名字は違うがれっきとした私の妹だ。[・|今]はちょうど君と同じくらいだな。仲良くしてくれたらうれしいよ"},
        {1u, SpeakerKind::Narration, "“魔法使い”の妹はなんだかひどく人見知りで、いつも姉の背中に隠れていた。"},
        {1u, SpeakerKind::Narration, "だけど、『かわいい名前だね。お耳もとってもかわいいよ』とそう言うと、照れたように、そしてうれしそうに笑ってくれるようになった。"},
        {1u, SpeakerKind::Narration, "三人で色々なことをしたように思う。"},
        {1u, SpeakerKind::Narration, "色々な場所に出かけたように、思う。"},
        {1u, SpeakerKind::Narration, "夢の世界は。そして[・|死][・|者][・|の][・|世][・|界]は……“夜の国”は、どこまでも広大で。"},
    };
    static_assert(std::size(kRealSlices) >
                      static_cast<std::size_t>(kDefaultProductionBatchSize),
                  "Live ST slice must exceed 1 batch to exercise <context_after> and trailing scene boundaries");

    {
        Bytes body;
        // Include retail `Sakura.hcb`'s leading `？<CastName>` mystery plate alongside active speakers.
        (void)append_speaker_subroutine(body, {"　？クロ　　", "　　クロ　　"});
        const std::uint32_t chiwa_sub = append_speaker_subroutine(body, {"　　千和　　"});
        const std::uint32_t taiga_sub = append_speaker_subroutine(body, {"　　大雅　　"});
        const std::uint32_t himeori_sub = append_speaker_subroutine(body, {"　　姫織　　"});
        const std::uint32_t tomohito_sub = append_speaker_subroutine(body, {"　　智仁　　"});
        const std::uint32_t asahi_sub = append_speaker_subroutine(body, {"　 あさひ 　"});

        std::size_t open_scene = static_cast<std::size_t>(-1);
        for (std::size_t i = 0u; i < std::size(kRealSlices); ++i) {
            const auto& entry = kRealSlices[i];
            if (entry.scene_id != open_scene) {
                if (open_scene != static_cast<std::size_t>(-1)) {
                    body.push_back(kReturnOp);
                }
                body.push_back(kFuncHeaderOp);
                body.push_back(kZeroOperand);
                body.push_back(kZeroOperand);
                if (entry.scene_id == 0u) {
                    for (const char* asset : kNonDialogueAssets) {
                        append_hcb_push_string(body, asset);
                    }
                }
                open_scene = entry.scene_id;
            }
            switch (entry.speaker) {
            case SpeakerKind::Narration:
                append_hcb_push_string(body, entry.jp);
                break;
            case SpeakerKind::Chiwa:
                append_spoken_line(body, chiwa_sub, entry.jp);
                break;
            case SpeakerKind::Taiga:
                append_spoken_line(body, taiga_sub, entry.jp);
                break;
            case SpeakerKind::Himeori:
                append_spoken_line(body, himeori_sub, entry.jp);
                break;
            case SpeakerKind::Tomohito:
                append_spoken_line(body, tomohito_sub, entry.jp);
                break;
            case SpeakerKind::Asahi:
                append_spoken_line(body, asahi_sub, entry.jp);
                break;
            }
        }
        body.push_back(kReturnOp);

        Bytes hcb;
        append_hcb_u32(
            hcb, static_cast<std::uint32_t>(kScriptHeaderBytes + body.size()));
        hcb.insert(hcb.end(), body.begin(), body.end());
        write_binary_file(game_dir / "Sakura.hcb", hcb);
    }

    const std::string default_batch_arg = std::to_string(kDefaultProductionBatchSize);

    const CapturedProcessResult extract_proc = run_process_captured(
        extract_exe,
        {"--dir", project_dir.u8string(), "--game-dir", game_dir.u8string()});
    ASSERT_EQ(extract_proc.exit_code, kSuccessExitCode)
        << "01_extract.exe failed:\n" << extract_proc.output;
    ASSERT_TRUE(fs::exists(script_out_dir / "extracted_text.json"));

    // Pass 1: Capped 1-batch run (`40` lines of Scene 0 with `5` real `<context_after>`
    // lookahead lines; `estimated_total_batches == 3` across trailing Scene 0 + Scene 1).
    const CapturedProcessResult pass1 = run_process_captured(
        translate_exe,
        {
            "--dir", project_dir.u8string(),
            "--game-dir", game_dir.u8string(),
            "--batch", default_batch_arg,
            "--max-batches", "1",
        });

    ASSERT_EQ(pass1.exit_code, kSuccessExitCode)
        << "02_translate.exe Pass 1 failed:\n" << pass1.output;
    EXPECT_EQ(pass1.output.find("[ERROR]"), std::string::npos) << pass1.output;
    EXPECT_EQ(pass1.output.find("spend="), std::string::npos) << pass1.output;
    EXPECT_LT(pass1.elapsed_seconds, kMaxBatchLatencySeconds);

    const fs::path telemetry_file =
        script_out_dir / "last_gemini_translate" /
        std::string(kExpectedProductionModel) / "last_batch_telemetry.json";
    ASSERT_TRUE(fs::exists(telemetry_file))
        << "Missing batch telemetry file: " << telemetry_file.u8string();

    const bj::object telemetry = parse_json_file(telemetry_file).as_object();
    const std::int64_t thought_tokens = telemetry.at("thought_tokens").as_int64();
    EXPECT_EQ(std::string(telemetry.at("model").as_string()), kExpectedProductionModel);
    EXPECT_EQ(std::string(telemetry.at("thinking_level").as_string()), kExpectedThinkingLevel);
    EXPECT_EQ(telemetry.at("batch_lines").as_int64(), kDefaultProductionBatchSize);
    EXPECT_EQ(telemetry.at("estimated_total_batches").as_int64(), kExpectedMultiSceneTotalBatches);
    EXPECT_FALSE(telemetry.contains("cumulative_cost_usd"));
    EXPECT_FALSE(telemetry.contains("cumulative_cost_eur"));
    EXPECT_GT(thought_tokens, kZeroThoughtTokens);
    EXPECT_GE(thought_tokens, kMinExpectedBatchThoughtTokens);
    EXPECT_NE(pass1.output.find("thoughts=" + std::to_string(thought_tokens)),
              std::string::npos) << pass1.output;

    // Pass 2: Resume and complete the remaining trailing window of Scene 0 (`5` lines)
    // and Scene 1 after the `0x01` scene boundary (`8` lines).
    const CapturedProcessResult pass2 = run_process_captured(
        translate_exe,
        {
            "--dir", project_dir.u8string(),
            "--game-dir", game_dir.u8string(),
            "--batch", default_batch_arg,
        });
    ASSERT_EQ(pass2.exit_code, kSuccessExitCode)
        << "02_translate.exe Pass 2 completion failed:\n" << pass2.output;
    EXPECT_EQ(pass2.output.find("[ERROR]"), std::string::npos) << pass2.output;
    EXPECT_EQ(pass2.output.find("spend="), std::string::npos) << pass2.output;

    const fs::path cache_path = script_out_dir / "translation_cache_gemini.json";
    const fs::path tsv_path = game_dir / "translation_table.tsv";
    ASSERT_TRUE(fs::exists(cache_path));
    ASSERT_TRUE(fs::exists(tsv_path));

    const bj::object cache_obj = parse_json_file(cache_path).as_object();
    for (const char* asset : kNonDialogueAssets) {
        EXPECT_FALSE(cache_obj.contains(asset)) << "Asset leaked into cache: " << asset;
    }

    const ParsedTsvCatalog live_cat = parse_tsv_catalog_strict(tsv_path);
    EXPECT_EQ(live_cat.bad_tab_rows, 0u);
    EXPECT_EQ(live_cat.cp932_failures, 0u);

    std::vector<std::string> scene_en;
    scene_en.reserve(std::size(kRealSlices));
    for (std::size_t i = 0u; i < std::size(kRealSlices); ++i) {
        if (!contains_japanese_script(kRealSlices[i].jp)) {
            // Punctuation-only lines (`"…………"`) bypass paid LLM caching and fold
            // deterministically into `translated_text.json` and `translation_table.tsv`.
            EXPECT_FALSE(cache_obj.contains(kRealSlices[i].jp)) << kRealSlices[i].jp;
            const auto tsv_it = live_cat.utf8_map.find(kRealSlices[i].jp);
            ASSERT_NE(tsv_it, live_cat.utf8_map.end()) << kRealSlices[i].jp;
            EXPECT_EQ(tsv_it->second, "............");
            scene_en.push_back(tsv_it->second);
            continue;
        }
        const auto* ptr = cache_obj.if_contains(kRealSlices[i].jp);
        ASSERT_NE(ptr, nullptr)
            << "Missing cached translation for line " << (i + kDisplayLineOffset);
        ASSERT_TRUE(ptr->is_string());
        const std::string en(ptr->as_string());
        ASSERT_FALSE(en.empty());

        EXPECT_FALSE(contains_japanese_script(en)) << "Leaked Japanese characters in: " << en;
        EXPECT_EQ(en.find('['), std::string::npos) << en;
        EXPECT_EQ(en.find(']'), std::string::npos) << en;
        EXPECT_EQ(en.find('<'), std::string::npos) << en;
        EXPECT_EQ(en.find('>'), std::string::npos) << en;
        EXPECT_EQ(en.find('|'), std::string::npos) << en;
        EXPECT_TRUE(is_seven_bit_ascii_no_nul(en)) << en;
        scene_en.push_back(en);
    }
    ASSERT_EQ(scene_en.size(), std::size(kRealSlices));

    // Unquoted spoken bytecode lines (`[Speaker]`-attributed) must be wrapped in `"..."`.
    for (const std::size_t spoken_idx : {kChiwaShopInviteIdx, kYozukiSenpaiLineIdx,
                                         kHimeoriToTaigaIdx, kHimeoriBirthdayIdx,
                                         kAsahiIntroducesToyaIdx}) {
        const std::string& spoken = scene_en[spoken_idx];
        EXPECT_EQ(spoken.front(), '"') << "Expected leading quote on spoken line: " << spoken;
        EXPECT_EQ(spoken.back(), '"') << "Expected trailing quote on spoken line: " << spoken;
    }

    EXPECT_NE(to_ascii_lower(scene_en[kYozukiSenpaiLineIdx]).find("yozuki"), std::string::npos);
    EXPECT_EQ(to_ascii_lower(scene_en[kYozukiSenpaiLineIdx]).find("yotsuki"), std::string::npos);
    EXPECT_NE(to_ascii_lower(scene_en[kHimeoriToTaigaIdx]).find("taiga"), std::string::npos);
    const std::string trio_low = to_ascii_lower(scene_en[kCastTrioPartyIdx]);
    EXPECT_NE(trio_low.find("chiwa"), std::string::npos);
    EXPECT_NE(trio_low.find("himeori"), std::string::npos);
    EXPECT_NE(trio_low.find("tomohito"), std::string::npos);
    EXPECT_NE(to_ascii_lower(scene_en[kHimeoriBirthdayIdx]).find("taiga"), std::string::npos);
    const std::string toya_low = to_ascii_lower(scene_en[kAsahiIntroducesToyaIdx]);
    EXPECT_NE(toya_low.find("fuyutsuki"), std::string::npos);
    EXPECT_NE(toya_low.find("toya"), std::string::npos);
    EXPECT_NE(to_ascii_lower(scene_en[kLandOfNightLineIdx]).find("land of night"), std::string::npos);

    const Bytes completed_cache_bytes = read_binary_file(cache_path);
    const Bytes completed_tsv_bytes = read_binary_file(tsv_path);
    ASSERT_FALSE(completed_tsv_bytes.empty());
    const std::string tsv_text(
        reinterpret_cast<const char*>(completed_tsv_bytes.data()), completed_tsv_bytes.size());

    for (const char* asset : kNonDialogueAssets) {
        EXPECT_EQ(tsv_text.find(asset), std::string::npos) << asset;
    }

    EXPECT_GE(live_cat.non_empty_rows, std::size(kRealSlices) + kSpeakerPlateCount);
    EXPECT_NE(tsv_text.find("？クロ\t?Kuro\n"), std::string::npos);
    EXPECT_NE(tsv_text.find("クロ\tKuro\n"), std::string::npos);
    EXPECT_NE(tsv_text.find("千和\tChiwa\n"), std::string::npos);
    // Because `"大雅"` is also a spoken dialogue line (`kTomohitoCallsTaigaIdx`),
    // `build_tsv` keeps `"大雅"` for the spoken line and preserves the nameplate
    // under its padded badge key `"　　大雅　　"`.
    EXPECT_NE(tsv_text.find("大雅\t" + scene_en[kTomohitoCallsTaigaIdx] + "\n"),
              std::string::npos);
    EXPECT_NE(tsv_text.find("　　大雅　　\tTaiga\n"), std::string::npos);
    EXPECT_NE(tsv_text.find("姫織\tHimeori\n"), std::string::npos);
    EXPECT_NE(tsv_text.find("智仁\tTomohito\n"), std::string::npos);
    EXPECT_NE(tsv_text.find("あさひ\tAsahi\n"), std::string::npos);
    EXPECT_NE(
        tsv_text.find(flatten_utf8_newlines_and_trim(kRealSlices[kEmphasisRubyMilestoneIdx].jp) +
                      "\t" + scene_en[kEmphasisRubyMilestoneIdx]),
        std::string::npos);

    // Pass 3: Immediate replay idempotency (`0` redundant API calls, byte-exact artifacts).
    fs::remove(telemetry_file);
    const CapturedProcessResult pass3 = run_process_captured(
        translate_exe,
        {
            "--dir", project_dir.u8string(),
            "--game-dir", game_dir.u8string(),
            "--batch", default_batch_arg,
            "--max-batches", "1",
        });

    ASSERT_EQ(pass3.exit_code, kSuccessExitCode)
        << "02_translate.exe Pass 3 resume failed:\n" << pass3.output;
    EXPECT_EQ(pass3.output.find("[ERROR]"), std::string::npos) << pass3.output;
    EXPECT_NE(pass3.output.find("uncached: 0"), std::string::npos) << pass3.output;
    EXPECT_NE(pass3.output.find("Everything is cached -- skipping API calls."),
              std::string::npos) << pass3.output;
    EXPECT_EQ(pass3.output.find("Tokens: in="), std::string::npos) << pass3.output;
    EXPECT_FALSE(fs::exists(telemetry_file));
    EXPECT_EQ(read_binary_file(cache_path), completed_cache_bytes);
    EXPECT_EQ(read_binary_file(tsv_path), completed_tsv_bytes);
}
