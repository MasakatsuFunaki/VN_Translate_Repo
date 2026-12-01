// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// End-to-end system tests for the built FAVORITE proxy DLL (`winmm.dll`):
//   1. Isolated staging test: copies built winmm.dll, favorite_driver.exe, a
//      realistic UTF-8 translation_table.tsv, and a probe file into an RAII
//      sandbox, runs favorite_driver with CWD = sandbox, asserts exit_code == 0,
//      verifies WinMM forwarding (timeGetTime, mmioOpenA/mmioClose), clean
//      FreeLibrary unload, exact TSV load telemetry, zero error log lines, and
//      absence of sakura_runtime.bin when VN_DUMP_RUNTIME is unset.
//   2. Real-game archive TOC collation test (gated on VN_GAME_DIR): parses 100%
//      of FVP .bin archive TOCs in VN_GAME_DIR read-only and executes the exact
//      FUN_00441F60 binary search through HookedFvpArchiveStrcmpiA, asserting 0
//      inversions and 0 misses across every entry.
//   3. Real-game corpus 2D rendered-fit test (gated on VN_GAME_DIR): loads 100%
//      of translation_table.tsv via LoadTranslationsFromPath and sweeps every
//      row across Dialogue (767x134) and Backlog (800x116) using real Win32 GDI
//      metrics, asserting 0 horizontal/vertical overflows and 0 truncations.
#include "translator.h"
#include "translator_logic.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#include <gtest/gtest.h>

#ifndef PROXY_DLL_PATH
#define PROXY_DLL_PATH ""
#endif
#ifndef DRIVER_EXE_PATH
#define DRIVER_EXE_PATH ""
#endif

namespace {

namespace fs = std::filesystem;

using favorite_runtime::FavoriteLayoutTextForBox;
using favorite_runtime::GetTranslationCounters;
using favorite_runtime::HookedFvpArchiveStrcmpiA;
using favorite_runtime::kNoUiDialogEnvVar;
using favorite_runtime::kSimulateAcpEnvVar;
using favorite_runtime::kUnsupportedCodePageExitCode;
using favorite_runtime::LoadTranslationsFromPath;
using favorite_runtime::ReleaseRuntimeGdiResources;
using favorite_runtime::ResetTranslatorState;
using favorite_runtime::TranslationCounters;
using favorite_runtime::TranslationLoadStats;

using translator_logic::ComputeNaturalEnglishCharSpace;
using translator_logic::FvpLayoutResult;
using translator_logic::FvpTextBoxMetrics;
using translator_logic::GdiFvpGlyphMeasurer;
using translator_logic::kCp932FaceMsGothic;
using translator_logic::kCp932FaceMsPGothic;
using translator_logic::kCp932WaveDashLead;
using translator_logic::kCp932WaveDashTrail;
using translator_logic::kEnglishStyleTiers;
using translator_logic::kFvpBacklogBufWidthPx;
using translator_logic::kFvpBacklogSafeHeightPx;
using translator_logic::kFvpDialogueSafeHeightPx;
using translator_logic::kFvpDialogueUsableWidthPx;
using translator_logic::kFvpFontIdGlobalDefault;
using translator_logic::kFvpFontIdMsGothic;
using translator_logic::kFvpHorizontalWrapGuardPx;
using translator_logic::kFvpModeDisabled;
using translator_logic::kFvpNewlineChar;
using translator_logic::MakeBacklogBoxMetrics;
using translator_logic::MakeDialogueBoxMetrics;
using translator_logic::UnescapeInPlace;
using translator_logic::Utf8ToCp932Strict;

constexpr DWORD kDriverTimeoutMs = 30000u;
constexpr UINT kTerminateTimeoutExitCode = 99u;
constexpr DWORD kInitialSentinelExitCode = 0xDEADBEEFu;
constexpr DWORD kExpectedCleanExitCode = 0u;
constexpr std::size_t kSurroundingQuoteCount = 2u;
constexpr std::size_t kEscapedBackslashMultiplier = 2u;
constexpr std::size_t kLiteralQuoteEscapeBackslashOffset = 1u;

constexpr std::size_t kFvpArchiveHeaderBytes = 8u;
constexpr std::size_t kFvpTocRecordBytes = 12u;
constexpr std::size_t kMinExpectedArchives = 2u;
constexpr std::size_t kMinExpectedTotalEntries = 1700u;
constexpr std::size_t kMinExpectedCorpusRows = 1000u;
constexpr std::size_t kMaxFailureSamplesToLog = 5u;
constexpr std::size_t kPercentile95Numerator = 95u;
constexpr std::size_t kPercentile99Numerator = 99u;
constexpr std::size_t kPercentileDenominator = 100u;
constexpr std::uint8_t kPrimaryEnglishTierSize = kEnglishStyleTiers[0].font_size;
constexpr int kPrimaryTierOutlinePx = static_cast<int>(kEnglishStyleTiers[0].outline_size);
constexpr int kPrimaryTierShadowPx = static_cast<int>(kEnglishStyleTiers[0].shadow_dist);
constexpr std::uint8_t kCp932LeadRange1Min = 0x81u;
constexpr std::uint8_t kCp932LeadRange1Max = 0x9Fu;
constexpr std::uint8_t kCp932LeadRange2Min = 0xE0u;
constexpr std::uint8_t kCp932LeadRange2Max = 0xFCu;
constexpr std::string_view kCp932FaceMeiryo = "\x83\x81\x83\x43\x83\x8A\x83\x49";
constexpr char kPeMagicByte0 = 'M';
constexpr char kPeMagicByte1 = 'Z';

constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";
constexpr std::string_view kExpectedLoadBanner =
    "=== FAVORITE (FVP/Yoru-Tomosu) Proxy DLL loaded ===";
constexpr std::string_view kExpectedProxyExportsLine =
    "Proxy: loaded real winmm.dll, resolved 181/181 exports";
constexpr std::string_view kExpectedTsvLoadLine =
    "Translator: loaded 5 translations from translation_table.tsv "
    "(re-keyed UTF-8->CP932 strict, 1 dropped, 4 unique CP932 keys)";
constexpr std::string_view kExpectedUnloadBanner =
    "=== FAVORITE Proxy DLL unloaded ===";
constexpr std::string_view kExpectedUnsupportedCp1252FatalLine =
    "FATAL: Unsupported Windows ANSI code page CP1252 (Japanese CP932 required). "
    "Launch Sakura.exe with Locale Emulator or set Windows System Locale to Japanese (Japan).";

// Pinned CP932 archive lookup keys for retail SakuraMoyu verification.
// CHR_クロ_基_私服ネコU
constexpr char kPinnedKuroCasualUpper[] =
    "\x43\x48\x52\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x8E\x84\x95\x9E\x83\x6C\x83\x52\x55";
// chr_クロ_基_私服ネコu
constexpr char kPinnedKuroCasualLower[] =
    "\x63\x68\x72\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x8E\x84\x95\x9E\x83\x6C\x83\x52\x75";
// CHR_クロ_基_制服_ネコ_表情
constexpr char kPinnedKuroUniformExpr[] =
    "\x43\x48\x52\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x90\xA7\x95\x9E\x5F\x83\x6C\x83\x52"
    "\x5F\x95\x5C\x8F\xEE";
// x禁止 (graph.bin non-ASCII entry)
constexpr char kPinnedGraphXProhibited[] = "\x78\x8B\xD6\x8E\x7E";

class ScopedHandle {
public:
    explicit ScopedHandle(HANDLE h = nullptr) noexcept : handle_(h) {}

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    ~ScopedHandle() {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }

    HANDLE get() const noexcept { return handle_; }

private:
    HANDLE handle_ = nullptr;
};

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() /
                fs::u8path(std::string(prefix) + "_" + std::to_string(stamp));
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

std::optional<std::wstring> ReadEnvVarWide(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0u);
    if (needed == 0u) {
        return std::nullopt;
    }
    std::wstring value(static_cast<std::size_t>(needed), L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    if (written == 0u || written >= needed) {
        return std::nullopt;
    }
    value.resize(written);
    return value;
}

class ScopedEnvVar {
public:
    ScopedEnvVar(const wchar_t* name, const wchar_t* value)
        : name_(name), prior_(ReadEnvVarWide(name)) {
        SetEnvironmentVariableW(name_.c_str(), value);
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

    ~ScopedEnvVar() {
        SetEnvironmentVariableW(
            name_.c_str(), prior_.has_value() ? prior_->c_str() : nullptr);
    }

private:
    std::wstring name_;
    std::optional<std::wstring> prior_;
};

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int size_needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
        static_cast<int>(utf8.size()), nullptr, 0);
    if (size_needed <= 0) {
        throw std::runtime_error("Invalid UTF-8 sequence in path");
    }
    std::wstring wide(static_cast<std::size_t>(size_needed), L'\0');
    const int written = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
        static_cast<int>(utf8.size()), wide.data(), size_needed);
    if (written != size_needed) {
        throw std::runtime_error("UTF-8 to UTF-16 path conversion failed");
    }
    return wide;
}

bool NeedsWindowsQuotesWide(std::wstring_view arg) noexcept {
    if (arg.empty()) {
        return true;
    }
    for (const wchar_t ch : arg) {
        if (ch == L' ' || ch == L'\t' || ch == L'\n' || ch == L'\v' || ch == L'"') {
            return true;
        }
    }
    return false;
}

std::wstring QuoteWindowsArgWide(std::wstring_view arg) {
    if (!NeedsWindowsQuotesWide(arg)) {
        return std::wstring(arg);
    }

    std::wstring out;
    out.reserve(arg.size() + kSurroundingQuoteCount);
    out.push_back(L'"');

    std::size_t backslashes = 0u;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            out.append(backslashes * kEscapedBackslashMultiplier +
                           kLiteralQuoteEscapeBackslashOffset,
                       L'\\');
            out.push_back(L'"');
            backslashes = 0u;
            continue;
        }
        out.append(backslashes, L'\\');
        out.push_back(ch);
        backslashes = 0u;
    }

    out.append(backslashes * kEscapedBackslashMultiplier, L'\\');
    out.push_back(L'"');
    return out;
}

std::wstring FormatDriverCommandLineWide(std::wstring_view exe_path,
                                         std::wstring_view dll_arg,
                                         std::wstring_view mmio_file_arg) {
    std::wstring cmdline;
    cmdline.push_back(L'"');
    cmdline.append(exe_path);
    cmdline.push_back(L'"');
    cmdline.push_back(L' ');
    cmdline.append(QuoteWindowsArgWide(dll_arg));
    cmdline.push_back(L' ');
    cmdline.append(QuoteWindowsArgWide(mmio_file_arg));
    return cmdline;
}

bool WriteAllBytes(const fs::path& file_path, std::string_view bytes) {
    std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

std::string ReadAllBytes(const fs::path& file_path) {
    std::ifstream file(file_path, std::ios::binary);
    if (!file) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(file),
                       std::istreambuf_iterator<char>());
}

std::size_t CountOccurrences(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return 0u;
    }
    std::size_t count = 0u;
    std::size_t pos = 0u;
    while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

bool RunDriverInSandbox(const fs::path& exe_path,
                        const fs::path& staged_dll_path,
                        std::wstring_view mmio_probe_name,
                        const fs::path& working_dir,
                        DWORD* out_exit_code) {
    std::wstring cmd_wide = FormatDriverCommandLineWide(
        exe_path.native(), staged_dll_path.native(), mmio_probe_name);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe_path.c_str(),
                        cmd_wide.data(),
                        nullptr,
                        nullptr,
                        FALSE,
                        CREATE_NO_WINDOW,
                        nullptr,
                        working_dir.c_str(),
                        &si,
                        &pi)) {
        return false;
    }
    const ScopedHandle proc_handle(pi.hProcess);
    const ScopedHandle thread_handle(pi.hThread);

    const DWORD wait_rc = WaitForSingleObject(proc_handle.get(), kDriverTimeoutMs);
    if (wait_rc != WAIT_OBJECT_0) {
        TerminateProcess(proc_handle.get(), kTerminateTimeoutExitCode);
        return false;
    }
    return GetExitCodeProcess(proc_handle.get(), out_exit_code) != FALSE;
}

std::wstring ToLowerWide(std::wstring s) {
    for (wchar_t& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

struct FvpTocEntry {
    std::uint32_t name_offset = 0u;
    std::uint32_t data_offset = 0u;
    std::uint32_t data_size = 0u;
};

struct ParsedFvpArchiveToc {
    std::vector<FvpTocEntry> entries;
    std::vector<char> name_pool;
    std::vector<const char*> names;
};

enum class ArchiveParseStatus {
    Ok,
    NotFvpArchive,
    CorruptFvpArchive,
};

ArchiveParseStatus ReadFvpArchiveToc(const fs::path& bin_path,
                                     ParsedFvpArchiveToc& out,
                                     std::string& error_detail) {
    out = {};
    error_detail.clear();

    std::error_code ec;
    const std::uintmax_t file_size = fs::file_size(bin_path, ec);
    if (ec || file_size < kFvpArchiveHeaderBytes) {
        error_detail = "file smaller than 8-byte FVP header";
        return ArchiveParseStatus::NotFvpArchive;
    }

    std::ifstream in(bin_path, std::ios::binary);
    if (!in) {
        error_detail = "failed to open archive file";
        return ArchiveParseStatus::CorruptFvpArchive;
    }

    std::array<char, kFvpArchiveHeaderBytes> hdr{};
    in.read(hdr.data(), static_cast<std::streamsize>(hdr.size()));
    if (!in) {
        error_detail = "failed to read 8-byte FVP header";
        return ArchiveParseStatus::CorruptFvpArchive;
    }

    // Skip PE runtime dumps (e.g., sakura_runtime.bin) that share the .bin suffix.
    if (hdr[0] == kPeMagicByte0 && hdr[1] == kPeMagicByte1) {
        return ArchiveParseStatus::NotFvpArchive;
    }

    std::uint32_t file_count = 0u;
    std::uint32_t name_pool_size = 0u;
    std::memcpy(&file_count, hdr.data(), sizeof(file_count));
    std::memcpy(&name_pool_size, hdr.data() + sizeof(file_count), sizeof(name_pool_size));
    if (file_count == 0u || name_pool_size == 0u) {
        error_detail = "zero file_count or name_pool_size";
        return ArchiveParseStatus::NotFvpArchive;
    }

    const std::uint64_t toc_bytes =
        static_cast<std::uint64_t>(file_count) * kFvpTocRecordBytes;
    const std::uint64_t header_end =
        kFvpArchiveHeaderBytes + toc_bytes + static_cast<std::uint64_t>(name_pool_size);
    if (header_end > static_cast<std::uint64_t>(file_size)) {
        error_detail = "TOC + name_pool exceeds file size";
        return ArchiveParseStatus::NotFvpArchive;
    }

    out.entries.resize(file_count);
    in.read(reinterpret_cast<char*>(out.entries.data()),
            static_cast<std::streamsize>(toc_bytes));
    if (!in) {
        error_detail = "failed to read TOC records";
        return ArchiveParseStatus::CorruptFvpArchive;
    }

    out.name_pool.resize(name_pool_size);
    in.read(out.name_pool.data(), static_cast<std::streamsize>(name_pool_size));
    if (!in) {
        error_detail = "failed to read CP932 name pool";
        return ArchiveParseStatus::CorruptFvpArchive;
    }

    out.names.reserve(file_count);
    for (std::uint32_t i = 0u; i < file_count; ++i) {
        const FvpTocEntry& e = out.entries[i];
        if (e.name_offset >= name_pool_size) {
            error_detail = "name_offset out of bounds at entry " + std::to_string(i);
            return ArchiveParseStatus::CorruptFvpArchive;
        }
        const char* const name_start = out.name_pool.data() + e.name_offset;
        const std::size_t max_len = name_pool_size - e.name_offset;
        if (std::memchr(name_start, '\0', max_len) == nullptr) {
            error_detail = "unterminated CP932 name at entry " + std::to_string(i);
            return ArchiveParseStatus::CorruptFvpArchive;
        }
        const std::uint64_t data_end =
            static_cast<std::uint64_t>(e.data_offset) + static_cast<std::uint64_t>(e.data_size);
        if (data_end > static_cast<std::uint64_t>(file_size)) {
            error_detail = "data slice exceeds archive size at entry " + std::to_string(i);
            return ArchiveParseStatus::CorruptFvpArchive;
        }
        out.names.push_back(name_start);
    }

    return ArchiveParseStatus::Ok;
}

// Mirrors FUN_00441F60's archive TOC binary search using HookedFvpArchiveStrcmpiA.
int BinarySearchArchiveToc(const std::vector<const char*>& names, const char* needle) {
    int lo = 0;
    int hi = static_cast<int>(names.size()) - 1;
    while (lo <= hi) {
        const int mid = lo + (hi - lo) / 2;
        const int cmp = HookedFvpArchiveStrcmpiA(names[static_cast<std::size_t>(mid)], needle);
        if (cmp == 0) {
            return mid;
        }
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

class ScopedRuntimeTranslatorReset {
public:
    ScopedRuntimeTranslatorReset() {
        ResetTranslatorState();
        ReleaseRuntimeGdiResources();
    }
    ScopedRuntimeTranslatorReset(const ScopedRuntimeTranslatorReset&) = delete;
    ScopedRuntimeTranslatorReset& operator=(const ScopedRuntimeTranslatorReset&) = delete;
    ~ScopedRuntimeTranslatorReset() {
        ResetTranslatorState();
        ReleaseRuntimeGdiResources();
    }
};

bool IsCp932LeadByte(unsigned char byte) noexcept {
    return (byte >= kCp932LeadRange1Min && byte <= kCp932LeadRange1Max) ||
           (byte >= kCp932LeadRange2Min && byte <= kCp932LeadRange2Max);
}

std::string EscapeTildesToCp932WaveDash(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        if (ch == kFvpNewlineChar) {
            out.push_back(static_cast<char>(kCp932WaveDashLead));
            out.push_back(static_cast<char>(kCp932WaveDashTrail));
            continue;
        }
        out.push_back(ch);
    }
    return out;
}

// Strips ASCII whitespace and wrap '~' newlines in a CP932-aware scan so every
// visible glyph (including escaped 0x81 0x60 wave dashes) is compared losslessly.
std::string StripWhitespaceAndWrapTildesCp932Aware(std::string_view cp932) {
    std::string out;
    out.reserve(cp932.size());
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto byte = static_cast<unsigned char>(cp932[i]);
        if (IsCp932LeadByte(byte) && i + 1u < cp932.size()) {
            out.push_back(cp932[i]);
            out.push_back(cp932[i + 1u]);
            ++i;
            continue;
        }
        const char ch = cp932[i];
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' && ch != kFvpNewlineChar) {
            out.push_back(ch);
        }
    }
    return out;
}

int CountWrapTildesCp932Aware(std::string_view cp932) noexcept {
    int count = 0;
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto byte = static_cast<unsigned char>(cp932[i]);
        if (IsCp932LeadByte(byte) && i + 1u < cp932.size()) {
            ++i;
            continue;
        }
        if (cp932[i] == kFvpNewlineChar) {
            ++count;
        }
    }
    return count;
}

struct CorpusEntry {
    std::string cp932_key;
    std::vector<std::string> expected_normalized_bodies;
};

// Parse every valid UTF-8 -> CP932 row from a translation_table.tsv buffer in order.
std::vector<CorpusEntry> LoadCorpusEntriesFromTsvBytes(std::string_view bytes) {
    std::size_t pos = 0u;
    if (bytes.size() >= kUtf8Bom.size() && bytes.substr(0u, kUtf8Bom.size()) == kUtf8Bom) {
        pos = kUtf8Bom.size();
    }

    std::unordered_map<std::string, std::size_t> key_to_index;
    std::vector<CorpusEntry> entries;

    while (pos < bytes.size()) {
        std::size_t eol = bytes.find('\n', pos);
        if (eol == std::string_view::npos) {
            eol = bytes.size();
        }
        std::size_t line_end = eol;
        if (line_end > pos && bytes[line_end - 1u] == '\r') {
            --line_end;
        }
        const std::string_view line = bytes.substr(pos, line_end - pos);
        pos = (eol < bytes.size()) ? (eol + 1u) : bytes.size();

        const std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos || tab == 0u || tab + 1u >= line.size()) {
            continue;
        }
        std::string jp_utf8(line.substr(0u, tab));
        std::string en_text(line.substr(tab + 1u));
        UnescapeInPlace(jp_utf8);
        UnescapeInPlace(en_text);
        if (jp_utf8.empty() || en_text.empty()) {
            continue;
        }

        std::string cp932_key;
        if (!Utf8ToCp932Strict(jp_utf8, cp932_key) || cp932_key.empty()) {
            continue;
        }

        const std::string expected_body =
            StripWhitespaceAndWrapTildesCp932Aware(EscapeTildesToCp932WaveDash(en_text));
        const auto [it, inserted] = key_to_index.emplace(cp932_key, entries.size());
        if (inserted) {
            entries.push_back(CorpusEntry{std::move(cp932_key), {expected_body}});
        } else {
            entries[it->second].expected_normalized_bodies.push_back(expected_body);
        }
    }
    return entries;
}

int ComputePercentile(const std::vector<int>& sorted_values, std::size_t pct_num) noexcept {
    if (sorted_values.empty()) {
        return 0;
    }
    const std::size_t idx = (sorted_values.size() - 1u) * pct_num / kPercentileDenominator;
    return sorted_values[idx];
}

}  // namespace

TEST(ProxyDllSystem, StagedProxyLoadsTsvForwardsWinMmAndUnloadsCleanly) {
    ASSERT_STRNE(PROXY_DLL_PATH, "") << "PROXY_DLL_PATH must be set at build time";
    ASSERT_STRNE(DRIVER_EXE_PATH, "") << "DRIVER_EXE_PATH must be set at build time";

    const fs::path built_dll(Utf8ToWide(PROXY_DLL_PATH));
    const fs::path built_driver(Utf8ToWide(DRIVER_EXE_PATH));
    ASSERT_TRUE(fs::is_regular_file(built_dll)) << "Missing built proxy DLL: " << PROXY_DLL_PATH;
    ASSERT_TRUE(fs::is_regular_file(built_driver))
        << "Missing built driver EXE: " << DRIVER_EXE_PATH;

    const ScopedEnvVar ensure_dump_disabled(L"VN_DUMP_RUNTIME", nullptr);
    const ScopedEnvVar ensure_sim_acp_unset(kSimulateAcpEnvVar, nullptr);
    const ScopedTempDir sandbox("fav_st_staged_proxy");

    const fs::path staged_dll = sandbox.path() / "winmm.dll";
    const fs::path staged_driver = sandbox.path() / "favorite_driver.exe";
    const fs::path staged_tsv = sandbox.path() / "translation_table.tsv";
    const fs::path staged_probe = sandbox.path() / "probe_archive.bin";
    const fs::path sandbox_log = sandbox.path() / "proxy_log.txt";
    const fs::path forbidden_dump = sandbox.path() / "sakura_runtime.bin";
    const fs::path cwd_log = fs::current_path() / "proxy_log.txt";
    const bool had_cwd_log_before = fs::exists(cwd_log);

    std::error_code ec;
    ASSERT_TRUE(fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing, ec))
        << "Failed to stage winmm.dll: " << ec.message();
    ASSERT_TRUE(
        fs::copy_file(built_driver, staged_driver, fs::copy_options::overwrite_existing, ec))
        << "Failed to stage favorite_driver.exe: " << ec.message();

    const std::string tsv_payload =
        "\xEF\xBB\xBF"
        "クロ\tKuro\r\n"
        "表と能\tSurface and ability\r\n"
        "魔法の噂を拭う\t\"Wipe away the magic rumor.\"\r\n"
        "「大丈夫。約束する、約束するよ。決してきみを独りにはしない」\t"
        "It's okay. I promise, I promise. I won't ever let you be alone.\r\n"
        "caf\xC3\xA9\tUnmappableDropped\r\n";
    const std::string probe_payload = "FVP_MMIO_PROBE_0";

    ASSERT_TRUE(WriteAllBytes(staged_tsv, tsv_payload));
    ASSERT_TRUE(WriteAllBytes(staged_probe, probe_payload));

    DWORD exit_code = kInitialSentinelExitCode;
    ASSERT_TRUE(RunDriverInSandbox(
        staged_driver, staged_dll, L"probe_archive.bin", sandbox.path(), &exit_code))
        << "Staged favorite_driver failed to launch or timed out; gle=" << GetLastError();
    ASSERT_EQ(exit_code, kExpectedCleanExitCode)
        << "favorite_driver exited non-zero (see driver_exe.cpp exit-code table)";

    EXPECT_FALSE(fs::exists(forbidden_dump))
        << "sakura_runtime.bin must not be dumped when VN_DUMP_RUNTIME is unset";
    if (!had_cwd_log_before) {
        EXPECT_FALSE(fs::exists(cwd_log))
            << "Runner CWD was polluted with proxy_log.txt outside the sandbox";
    }

    ASSERT_TRUE(fs::is_regular_file(sandbox_log))
        << "proxy_log.txt was not written inside the sandbox";
    const std::string log = ReadAllBytes(sandbox_log);
    ASSERT_GE(log.size(), kUtf8Bom.size());
    EXPECT_EQ(std::string_view(log.data(), kUtf8Bom.size()), kUtf8Bom);

    EXPECT_NE(log.find(kExpectedLoadBanner), std::string::npos) << log;
    EXPECT_NE(log.find(kExpectedProxyExportsLine), std::string::npos) << log;
    EXPECT_NE(log.find(kExpectedTsvLoadLine), std::string::npos) << log;
    EXPECT_NE(log.find(kExpectedUnloadBanner), std::string::npos) << log;

    constexpr std::string_view kForbiddenLogTokens[] = {
        "FATAL:",
        "EXCEPTION",
        "FAILED",
        "failed",
        "not found",
    };
    for (const std::string_view token : kForbiddenLogTokens) {
        EXPECT_EQ(log.find(token), std::string::npos)
            << "Unexpected error token \"" << token << "\" in proxy_log.txt:\n"
            << log;
    }

    EXPECT_EQ(ReadAllBytes(staged_tsv), tsv_payload);
    EXPECT_EQ(ReadAllBytes(staged_probe), probe_payload);
}

TEST(ProxyDllSystem, StagedProxyEnforcesSimulatedHostCodePageWithoutModalDialog) {
    ASSERT_STRNE(PROXY_DLL_PATH, "") << "PROXY_DLL_PATH must be set at build time";
    ASSERT_STRNE(DRIVER_EXE_PATH, "") << "DRIVER_EXE_PATH must be set at build time";

    const fs::path built_dll(Utf8ToWide(PROXY_DLL_PATH));
    const fs::path built_driver(Utf8ToWide(DRIVER_EXE_PATH));
    ASSERT_TRUE(fs::is_regular_file(built_dll)) << "Missing built proxy DLL: " << PROXY_DLL_PATH;
    ASSERT_TRUE(fs::is_regular_file(built_driver))
        << "Missing built driver EXE: " << DRIVER_EXE_PATH;

    const ScopedEnvVar ensure_dump_disabled(L"VN_DUMP_RUNTIME", nullptr);
    const ScopedEnvVar suppress_ui_dialog(kNoUiDialogEnvVar, L"1");

    // 1. Simulated CP1252 fails fast with kUnsupportedCodePageExitCode (1) and logs FATAL.
    {
        const ScopedEnvVar simulate_cp1252(kSimulateAcpEnvVar, L"1252");
        const ScopedTempDir sandbox("fav_st_failfast_cp1252");
        const fs::path staged_dll = sandbox.path() / "winmm.dll";
        const fs::path staged_driver = sandbox.path() / "favorite_driver.exe";
        const fs::path staged_tsv = sandbox.path() / "translation_table.tsv";
        const fs::path staged_probe = sandbox.path() / "probe_archive.bin";
        const fs::path sandbox_log = sandbox.path() / "proxy_log.txt";
        const fs::path forbidden_dump = sandbox.path() / "sakura_runtime.bin";

        std::error_code ec;
        ASSERT_TRUE(
            fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing, ec));
        ASSERT_TRUE(fs::copy_file(
            built_driver, staged_driver, fs::copy_options::overwrite_existing, ec));
        ASSERT_TRUE(WriteAllBytes(staged_tsv, "\xEF\xBB\xBFクロ\tKuro\r\n"));
        ASSERT_TRUE(WriteAllBytes(staged_probe, "FVP_MMIO_PROBE_1"));

        DWORD exit_code = kInitialSentinelExitCode;
        ASSERT_TRUE(RunDriverInSandbox(
            staged_driver, staged_dll, L"probe_archive.bin", sandbox.path(), &exit_code))
            << "Staged driver failed to spawn or hung on modal dialog; gle=" << GetLastError();
        EXPECT_EQ(exit_code, static_cast<DWORD>(kUnsupportedCodePageExitCode));
        EXPECT_FALSE(fs::exists(forbidden_dump));

        ASSERT_TRUE(fs::is_regular_file(sandbox_log));
        const std::string log = ReadAllBytes(sandbox_log);
        EXPECT_NE(log.find(kExpectedLoadBanner), std::string::npos) << log;
        EXPECT_EQ(CountOccurrences(log, kExpectedUnsupportedCp1252FatalLine), 1u) << log;
        EXPECT_EQ(CountOccurrences(log, "FATAL:"), 1u) << log;
    }

    // 2. Simulated CP932 passes cleanly with exit_code == 0 and zero FATAL log lines.
    {
        const ScopedEnvVar simulate_cp932(kSimulateAcpEnvVar, L"932");
        const ScopedTempDir sandbox("fav_st_allow_cp932");
        const fs::path staged_dll = sandbox.path() / "winmm.dll";
        const fs::path staged_driver = sandbox.path() / "favorite_driver.exe";
        const fs::path staged_tsv = sandbox.path() / "translation_table.tsv";
        const fs::path staged_probe = sandbox.path() / "probe_archive.bin";
        const fs::path sandbox_log = sandbox.path() / "proxy_log.txt";

        std::error_code ec;
        ASSERT_TRUE(
            fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing, ec));
        ASSERT_TRUE(fs::copy_file(
            built_driver, staged_driver, fs::copy_options::overwrite_existing, ec));
        ASSERT_TRUE(WriteAllBytes(staged_tsv, "\xEF\xBB\xBFクロ\tKuro\r\n"));
        ASSERT_TRUE(WriteAllBytes(staged_probe, "FVP_MMIO_PROBE_2"));

        DWORD exit_code = kInitialSentinelExitCode;
        ASSERT_TRUE(RunDriverInSandbox(
            staged_driver, staged_dll, L"probe_archive.bin", sandbox.path(), &exit_code))
            << "Staged driver failed to launch or timed out; gle=" << GetLastError();
        EXPECT_EQ(exit_code, kExpectedCleanExitCode);

        ASSERT_TRUE(fs::is_regular_file(sandbox_log));
        const std::string log = ReadAllBytes(sandbox_log);
        EXPECT_NE(log.find(kExpectedLoadBanner), std::string::npos) << log;
        EXPECT_NE(log.find(kExpectedProxyExportsLine), std::string::npos) << log;
        EXPECT_NE(log.find(kExpectedUnloadBanner), std::string::npos) << log;
        EXPECT_EQ(log.find("FATAL:"), std::string::npos) << log;
    }
}

TEST(ProxyDllSystem, RealGameArchiveTocsBinarySearchZeroMissesUnderHookedStrcmpi) {
    const std::optional<std::wstring> game_dir_env = ReadEnvVarWide(L"VN_GAME_DIR");
    if (!game_dir_env.has_value() || game_dir_env->empty()) {
        GTEST_SKIP()
            << "VN_GAME_DIR is not set; set VN_GAME_DIR to a retail SakuraMoyu install "
               "directory to verify 100% of real .bin archive TOCs via HookedFvpArchiveStrcmpiA.";
    }

    const fs::path game_dir(*game_dir_env);
    ASSERT_TRUE(fs::exists(game_dir) && fs::is_directory(game_dir))
        << "VN_GAME_DIR does not point to an existing directory";

    std::vector<fs::path> bin_files;
    for (const fs::directory_entry& entry : fs::directory_iterator(game_dir)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        if (ToLowerWide(entry.path().extension().native()) == L".bin") {
            bin_files.push_back(entry.path());
        }
    }
    std::sort(bin_files.begin(), bin_files.end(), [](const fs::path& a, const fs::path& b) {
        return ToLowerWide(a.filename().native()) < ToLowerWide(b.filename().native());
    });

    bool verified_graph_bs = false;
    bool verified_graph = false;
    std::size_t archives_verified = 0u;
    std::size_t total_entries_verified = 0u;
    std::size_t total_inversions = 0u;
    std::size_t total_misses = 0u;

    for (const fs::path& bin_path : bin_files) {
        const std::wstring lower_name = ToLowerWide(bin_path.filename().native());
        const bool is_required_archive =
            (lower_name == L"graph_bs.bin" || lower_name == L"graph.bin");

        ParsedFvpArchiveToc toc;
        std::string err;
        const ArchiveParseStatus status = ReadFvpArchiveToc(bin_path, toc, err);
        if (status == ArchiveParseStatus::NotFvpArchive) {
            ASSERT_FALSE(is_required_archive)
                << "Required archive " << bin_path.filename().u8string()
                << " failed FVP header check: " << err;
            continue;
        }
        ASSERT_EQ(status, ArchiveParseStatus::Ok)
            << "Corrupt FVP archive " << bin_path.filename().u8string() << ": " << err;

        ++archives_verified;
        ASSERT_FALSE(toc.names.empty()) << bin_path.filename().u8string();

        for (std::size_t i = 1u; i < toc.names.size(); ++i) {
            if (HookedFvpArchiveStrcmpiA(toc.names[i - 1u], toc.names[i]) >= 0) {
                ++total_inversions;
                ADD_FAILURE() << bin_path.filename().u8string()
                              << " TOC inversion at index " << i;
            }
        }

        for (std::size_t i = 0u; i < toc.names.size(); ++i) {
            const int found = BinarySearchArchiveToc(toc.names, toc.names[i]);
            if (found != static_cast<int>(i)) {
                ++total_misses;
                ADD_FAILURE() << bin_path.filename().u8string()
                              << " binary search miss at index " << i << " (found=" << found << ")";
            }
        }
        total_entries_verified += toc.names.size();

        if (lower_name == L"graph_bs.bin") {
            verified_graph_bs = true;
            const int kuro_upper_idx = BinarySearchArchiveToc(toc.names, kPinnedKuroCasualUpper);
            const int kuro_lower_idx = BinarySearchArchiveToc(toc.names, kPinnedKuroCasualLower);
            const int kuro_uniform_idx = BinarySearchArchiveToc(toc.names, kPinnedKuroUniformExpr);
            EXPECT_GE(kuro_upper_idx, 0) << "graph_bs.bin missing CHR_クロ_基_私服ネコU";
            EXPECT_EQ(kuro_lower_idx, kuro_upper_idx);
            EXPECT_GT(kuro_uniform_idx, kuro_upper_idx);
        }

        if (lower_name == L"graph.bin") {
            verified_graph = true;
            const int line_c_idx = BinarySearchArchiveToc(toc.names, "line_c");
            const int line2_a_idx = BinarySearchArchiveToc(toc.names, "line2_a");
            const int staff_frame2_idx = BinarySearchArchiveToc(toc.names, "staff_frame2");
            const int staff1_idx = BinarySearchArchiveToc(toc.names, "staff1");
            const int x_prohibited_idx =
                BinarySearchArchiveToc(toc.names, kPinnedGraphXProhibited);
            EXPECT_GE(line_c_idx, 0);
            EXPECT_GT(line2_a_idx, line_c_idx);
            EXPECT_GE(staff_frame2_idx, 0);
            EXPECT_GT(staff1_idx, staff_frame2_idx);
            EXPECT_GE(x_prohibited_idx, 0);
        }
    }

    RecordProperty("archives_verified", static_cast<int>(archives_verified));
    RecordProperty("entries_verified", static_cast<int>(total_entries_verified));
    EXPECT_TRUE(verified_graph_bs) << "VN_GAME_DIR missing graph_bs.bin";
    EXPECT_TRUE(verified_graph) << "VN_GAME_DIR missing graph.bin";
    EXPECT_GE(archives_verified, kMinExpectedArchives);
    EXPECT_GE(total_entries_verified, kMinExpectedTotalEntries);
    EXPECT_EQ(total_inversions, 0u);
    EXPECT_EQ(total_misses, 0u);
}

TEST(ProxyDllSystem, RealGameCorpusFitsDialogueAndBacklogBoxesWithZeroOverflows) {
    const std::optional<std::wstring> game_dir_env = ReadEnvVarWide(L"VN_GAME_DIR");
    if (!game_dir_env.has_value() || game_dir_env->empty()) {
        GTEST_SKIP()
            << "VN_GAME_DIR is not set; set VN_GAME_DIR to a deployed SakuraMoyu install "
               "directory containing translation_table.tsv to verify 100% of real rows "
               "against Dialogue (767x134) and Backlog (800x116) GDI pixel bounds.";
    }

    const fs::path game_dir(*game_dir_env);
    ASSERT_TRUE(fs::exists(game_dir) && fs::is_directory(game_dir))
        << "VN_GAME_DIR does not point to an existing directory";

    const fs::path tsv_path = game_dir / "translation_table.tsv";
    ASSERT_TRUE(fs::is_regular_file(tsv_path))
        << "VN_GAME_DIR is missing translation_table.tsv";

    const ScopedRuntimeTranslatorReset runtime_guard;

    TranslationLoadStats load_stats{};
    ASSERT_TRUE(LoadTranslationsFromPath(tsv_path.c_str(), &load_stats))
        << "LoadTranslationsFromPath failed on deployed translation_table.tsv";
    EXPECT_EQ(load_stats.dropped_rows, 0)
        << "Deployed translation_table.tsv had rows dropped during strict UTF-8->CP932 load";
    ASSERT_GE(load_stats.unique_cp932_keys, kMinExpectedCorpusRows);

    const std::string tsv_bytes = ReadAllBytes(tsv_path);
    ASSERT_FALSE(tsv_bytes.empty());
    const std::vector<CorpusEntry> corpus = LoadCorpusEntriesFromTsvBytes(tsv_bytes);
    ASSERT_EQ(corpus.size(), load_stats.unique_cp932_keys);

    struct TargetFaceConfig {
        const char* label;
        std::int16_t font_id;
        std::string_view global_face;
        std::string_view probe_face;
    };
    constexpr TargetFaceConfig kTargetFaces[] = {
        {"ms_pgothic_default", kFvpFontIdGlobalDefault, kCp932FaceMsGothic, kCp932FaceMsPGothic},
        {"ms_gothic_mono", kFvpFontIdMsGothic, kCp932FaceMsGothic, kCp932FaceMsGothic},
        {"meiryo", kFvpFontIdGlobalDefault, kCp932FaceMeiryo, kCp932FaceMeiryo},
    };

    GdiFvpGlyphMeasurer measurer;
    std::set<std::string> swept_resolved_faces;
    std::vector<TargetFaceConfig> active_faces;
    for (const auto& cfg : kTargetFaces) {
        const std::string resolved = measurer.ResolveActiveFontFaceA(
            cfg.probe_face, kPrimaryEnglishTierSize, kPrimaryTierOutlinePx, kPrimaryTierShadowPx);
        ASSERT_FALSE(resolved.empty()) << "GDI failed to resolve face for " << cfg.label;
        const bool is_new_face = swept_resolved_faces.insert(resolved).second;
        if (active_faces.empty() || is_new_face) {
            active_faces.push_back(cfg);
        }
    }
    ASSERT_FALSE(active_faces.empty());

    std::size_t miss_count = 0u;
    std::size_t horizontal_overflows = 0u;
    std::size_t vertical_overflows = 0u;
    std::size_t geometry_mismatches = 0u;
    std::size_t control_mode_leaks = 0u;
    std::size_t truncations = 0u;
    std::size_t total_stepdowns = 0u;
    std::size_t dialogue_stepdowns = 0u;
    std::size_t backlog_stepdowns = 0u;
    int overall_max_width_px = 0;
    int overall_max_height_px = 0;
    int overall_max_rows = 0;
    int dialogue_max_width_px = 0;
    int dialogue_max_height_px = 0;
    int backlog_max_width_px = 0;
    int backlog_max_height_px = 0;

    std::vector<int> primary_dialogue_widths;
    primary_dialogue_widths.reserve(corpus.size());
    std::vector<std::string> failure_samples;

    for (std::size_t face_idx = 0u; face_idx < active_faces.size(); ++face_idx) {
        const TargetFaceConfig& face = active_faces[face_idx];

        FvpTextBoxMetrics dialogue_box = MakeDialogueBoxMetrics(face.global_face);
        dialogue_box.style.font_id = face.font_id;
        FvpTextBoxMetrics backlog_box = MakeBacklogBoxMetrics(face.global_face);
        backlog_box.style.font_id = face.font_id;

        struct SurfaceSweep {
            const char* name;
            const FvpTextBoxMetrics* box;
            bool is_dialogue;
            int expected_usable_w;
            int expected_effective_h;
        };
        const SurfaceSweep kSurfaces[] = {
            {"dialogue",
             &dialogue_box,
             true,
             kFvpDialogueUsableWidthPx,
             kFvpDialogueSafeHeightPx},
            {"backlog",
             &backlog_box,
             false,
             kFvpBacklogBufWidthPx,
             kFvpBacklogSafeHeightPx},
        };

        for (const auto& surface : kSurfaces) {
            const int expected_width_limit =
                surface.expected_usable_w - kFvpHorizontalWrapGuardPx;
            for (std::size_t row_idx = 0u; row_idx < corpus.size(); ++row_idx) {
                const CorpusEntry& entry = corpus[row_idx];
                FvpLayoutResult res{};
                if (!FavoriteLayoutTextForBox(
                        entry.cp932_key.c_str(), *surface.box, res, &measurer)) {
                    ++miss_count;
                    if (failure_samples.size() < kMaxFailureSamplesToLog) {
                        failure_samples.push_back(std::string(face.label) + "/" + surface.name +
                                                  " row=" + std::to_string(row_idx) + ": miss");
                    }
                    continue;
                }

                if (res.usable_width_px != surface.expected_usable_w ||
                    res.effective_height_px != surface.expected_effective_h) {
                    ++geometry_mismatches;
                    if (failure_samples.size() < kMaxFailureSamplesToLog) {
                        failure_samples.push_back(
                            std::string(face.label) + "/" + surface.name +
                            " row=" + std::to_string(row_idx) +
                            " geometry_mismatch got=" + std::to_string(res.usable_width_px) +
                            "x" + std::to_string(res.effective_height_px) +
                            " expected=" + std::to_string(surface.expected_usable_w) +
                            "x" + std::to_string(surface.expected_effective_h));
                    }
                }

                if (res.chosen_style.ruby_mode != kFvpModeDisabled ||
                    res.chosen_style.gaiji_mode != kFvpModeDisabled ||
                    res.chosen_style.wait_mode != kFvpModeDisabled ||
                    res.chosen_style.char_space <
                        ComputeNaturalEnglishCharSpace(res.chosen_style.outline_size,
                                                       res.chosen_style.shadow_dist)) {
                    ++control_mode_leaks;
                    if (failure_samples.size() < kMaxFailureSamplesToLog) {
                        failure_samples.push_back(
                            std::string(face.label) + "/" + surface.name +
                            " row=" + std::to_string(row_idx) +
                            " style_or_mode_leak ruby=" +
                            std::to_string(res.chosen_style.ruby_mode) +
                            " gaiji=" + std::to_string(res.chosen_style.gaiji_mode) +
                            " wait=" + std::to_string(res.chosen_style.wait_mode) +
                            " cs=" + std::to_string(res.chosen_style.char_space));
                    }
                }

                if (res.max_line_width_px > expected_width_limit) {
                    ++horizontal_overflows;
                    if (failure_samples.size() < kMaxFailureSamplesToLog) {
                        failure_samples.push_back(
                            std::string(face.label) + "/" + surface.name +
                            " row=" + std::to_string(row_idx) +
                            " horiz_overflow w=" + std::to_string(res.max_line_width_px) +
                            "/" + std::to_string(expected_width_limit));
                    }
                }
                if (!res.fits_box || res.total_height_px > surface.expected_effective_h) {
                    ++vertical_overflows;
                    if (failure_samples.size() < kMaxFailureSamplesToLog) {
                        failure_samples.push_back(
                            std::string(face.label) + "/" + surface.name +
                            " row=" + std::to_string(row_idx) +
                            " vert_overflow h=" + std::to_string(res.total_height_px) +
                            "/" + std::to_string(surface.expected_effective_h) +
                            " rows=" + std::to_string(res.row_count));
                    }
                }

                const std::string actual_body =
                    StripWhitespaceAndWrapTildesCp932Aware(res.wrapped_cp932_text);
                const bool body_matched =
                    std::find(entry.expected_normalized_bodies.begin(),
                              entry.expected_normalized_bodies.end(),
                              actual_body) != entry.expected_normalized_bodies.end();
                const int expected_tildes = (res.row_count > 0) ? (res.row_count - 1) : 0;
                const int actual_tildes = CountWrapTildesCp932Aware(res.wrapped_cp932_text);
                if (!body_matched || actual_tildes != expected_tildes) {
                    ++truncations;
                    if (failure_samples.size() < kMaxFailureSamplesToLog) {
                        failure_samples.push_back(
                            std::string(face.label) + "/" + surface.name +
                            " row=" + std::to_string(row_idx) +
                            " truncation_or_tilde_mismatch");
                    }
                }

                const std::uint8_t surface_primary_size =
                    (std::min)(surface.box->style.font_size, kPrimaryEnglishTierSize);
                if (res.chosen_style.font_size < surface_primary_size) {
                    ++total_stepdowns;
                    if (surface.is_dialogue) {
                        ++dialogue_stepdowns;
                    } else {
                        ++backlog_stepdowns;
                    }
                }

                overall_max_width_px = std::max(overall_max_width_px, res.max_line_width_px);
                overall_max_height_px = std::max(overall_max_height_px, res.total_height_px);
                overall_max_rows = std::max(overall_max_rows, res.row_count);

                if (surface.is_dialogue) {
                    dialogue_max_width_px = std::max(dialogue_max_width_px, res.max_line_width_px);
                    dialogue_max_height_px = std::max(dialogue_max_height_px, res.total_height_px);
                    if (face_idx == 0u) {
                        primary_dialogue_widths.push_back(res.max_line_width_px);
                    }
                } else {
                    backlog_max_width_px = std::max(backlog_max_width_px, res.max_line_width_px);
                    backlog_max_height_px = std::max(backlog_max_height_px, res.total_height_px);
                }
            }
        }
    }

    std::sort(primary_dialogue_widths.begin(), primary_dialogue_widths.end());
    const int p95_width_px = ComputePercentile(primary_dialogue_widths, kPercentile95Numerator);
    const int p99_width_px = ComputePercentile(primary_dialogue_widths, kPercentile99Numerator);

    RecordProperty("rows", static_cast<int>(corpus.size()));
    RecordProperty("faces_swept", static_cast<int>(active_faces.size()));
    RecordProperty("p95_width_px", p95_width_px);
    RecordProperty("p99_width_px", p99_width_px);
    RecordProperty("max_width_px", overall_max_width_px);
    RecordProperty("max_height_px", overall_max_height_px);
    RecordProperty("max_rows", overall_max_rows);
    RecordProperty("stepdowns", static_cast<int>(total_stepdowns));
    RecordProperty("dialogue_max_width_px", dialogue_max_width_px);
    RecordProperty("dialogue_max_height_px", dialogue_max_height_px);
    RecordProperty("dialogue_stepdowns", static_cast<int>(dialogue_stepdowns));
    RecordProperty("backlog_max_width_px", backlog_max_width_px);
    RecordProperty("backlog_max_height_px", backlog_max_height_px);
    RecordProperty("backlog_stepdowns", static_cast<int>(backlog_stepdowns));

    std::string diag;
    for (const std::string& sample : failure_samples) {
        diag += "\n  - " + sample;
    }

    const TranslationCounters counters = GetTranslationCounters();
    EXPECT_EQ(miss_count, 0u) << diag;
    EXPECT_EQ(geometry_mismatches, 0u) << diag;
    EXPECT_EQ(control_mode_leaks, 0u) << diag;
    EXPECT_EQ(horizontal_overflows, 0u) << diag;
    EXPECT_EQ(vertical_overflows, 0u) << diag;
    EXPECT_EQ(truncations, 0u) << diag;
    EXPECT_EQ(counters.layout_overflows, 0) << diag;
}
