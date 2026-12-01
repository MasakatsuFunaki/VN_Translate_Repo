// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room System / End-to-End tests for the SakuraMoyu packaged pipeline
// binaries (`01_extract.exe`, `02_translate.exe`, `03_patch_ui.exe`), full
// retail archive ja-JP TOC collation & NVSG integrity, corpus-wide 2D GDI
// rendered-fit + forward-tail projection (when `VN_GAME_DIR` is provided),
// and the mandatory live-API Tier-2 `gemini-4-carbon` gate.
#include "build_tsv/build_tsv.h"
#include "common/util.h"
#include "fvp/fvp_graph.h"
#include "fvp/fvp_hcb.h"
#include "fvp_text_layout.h"
#include "translate/gemini_client.h"
#include "translate/glossary.h"
#include "translate/speaker_gate.h"
#include "translate/translate_core.h"
#include "translator_logic.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <boost/json.hpp>
#include <gtest/gtest.h>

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
#include <iomanip>
#include <initializer_list>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
namespace bj = boost::json;
namespace tr = fav::translate;
using namespace fav;

namespace {

constexpr LCID kJaJpLocaleId = 0x0411u;
constexpr int kCompareStringEqual = CSTR_EQUAL;  // 2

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

constexpr std::size_t kMinExpectedSakuraHcbLines = 60000u;
constexpr std::size_t kMinExpectedMappedSpeakers = 20000u;
constexpr std::uint32_t kKuroEllipsisOffset = 0x0A1E99u;
constexpr std::uint32_t kChiwaOnigiriOffset = 0x0AA64Eu;
constexpr std::uint32_t kTaigaSpokenOffset = 0x0A3A56u;
constexpr std::uint32_t kExpectedGraphFileCount = 1146u;
constexpr std::uint32_t kExpectedGraphBsFileCount = 594u;
constexpr std::size_t kMinExpectedTsvRows = 1000u;
constexpr std::size_t kMinExpectedCorpusTsvRows = 18000u;
constexpr std::size_t kMinExpectedExtractedJpLines = 40000u;
constexpr std::size_t kMinVisibleJpForRatio = 20u;
constexpr std::size_t kMinRatioSampleCount = 1000u;
constexpr std::size_t kMinExpectedMaxVisibleJp = 50u;
constexpr std::size_t kMinProjectedEnChars = 200u;
constexpr std::size_t kP95Percent = 95u;
constexpr std::size_t kP99Percent = 99u;
constexpr std::size_t kPercentileBase = 100u;
constexpr std::size_t kMaxDiagnosticSamples = 5u;
constexpr int kRatioDecimalPrecision = 3;
constexpr std::ptrdiff_t kExpectedTabsPerRow = 1;
constexpr unsigned char kAsciiCeiling = 0x80u;
constexpr unsigned char kNullByte = 0x00u;
constexpr std::size_t kMagicFourBytes = 4u;

constexpr std::int64_t kExpectedBatchLines = vn::llm::kDefaultBatchSize;
constexpr std::int64_t kZeroThoughtTokens = 0;
constexpr std::int64_t kMinExpectedBatchThoughtTokens = 64;
constexpr double kMaxBatchLatencySeconds =
    static_cast<double>(vn::llm::kDefaultReadTimeoutSeconds);
constexpr std::size_t kNarrationRubySceneIdx = 0u;
constexpr std::size_t kKuroToTaigaSceneIdx = 1u;
constexpr std::size_t kTaigaEmphasisSceneIdx = 2u;
constexpr std::size_t kHaruOniichanSceneIdx = 3u;
constexpr std::size_t kChiwaCastSceneIdx = 4u;
constexpr std::size_t kSolNachtSceneIdx = 6u;
constexpr std::size_t kSakuraHaruSceneIdx = 7u;
constexpr std::size_t kHimeoriSenpaiSceneIdx = 8u;
constexpr std::size_t kToyaToMashiroSceneIdx = 28u;
constexpr std::size_t kSpeakerPlateCount = 7u;
constexpr std::size_t kDisplayLineOffset = 1u;
constexpr std::size_t kNewlineCharBytes = 1u;

class ScopedTempDir {
public:
    explicit ScopedTempDir(const char* name)
        : path_(fs::temp_directory_path() / fs::u8path(name)) {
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

// Mirrors the fixed locale-independent ja-JP (0x0411) case-insensitive
// collation contract required by FVP's FUN_00441F60 TOC binary search.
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

// Exact FUN_00441F60 binary search algorithm over raw CP932 TOC names.
int fvp_toc_binary_search(const std::vector<std::string>& raw_cp932_names,
                          std::string_view target_cp932) {
    int lo = 0;
    int hi = static_cast<int>(raw_cp932_names.size()) - 1;
    while (lo <= hi) {
        const int mid = lo + (hi - lo) / 2;
        const int cmp = compare_cp932_jajp_icase(raw_cp932_names[static_cast<std::size_t>(mid)],
                                                 target_cp932);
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

std::vector<std::string> extract_raw_cp932_toc_names(const fvp::ArchiveHeader& hdr) {
    std::vector<std::string> out;
    out.reserve(hdr.entries.size());
    for (const auto& entry : hdr.entries) {
        if (entry.name_offset >= hdr.raw_name_pool.size()) {
            throw std::runtime_error("TOC name_offset out of bounds");
        }
        const char* start =
            reinterpret_cast<const char*>(hdr.raw_name_pool.data() + entry.name_offset);
        const std::size_t max_len = hdr.raw_name_pool.size() - entry.name_offset;
        const std::size_t len = strnlen(start, max_len);
        out.emplace_back(start, len);
    }
    return out;
}

// Explicit external environment contract: returns empty ONLY when VN_GAME_DIR
// is unset (caller skips with explicit message); throws if VN_GAME_DIR is set
// to an invalid/missing path so misconfigurations FAIL loudly.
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
    const Bytes cp932 = utf8_to_cp932_replace(utf8);
    if (cp932.size() > kMaxShortPushPayloadBytes) {
        throw std::runtime_error("Synthetic FVP string exceeds 1-byte push length");
    }
    const auto roundtrip = cp932_to_utf8_strict(cp932);
    if (!roundtrip.has_value() || *roundtrip != utf8) {
        throw std::runtime_error("Synthetic FVP string is not strictly CP932-clean: " + utf8);
    }
    out.push_back(kPushStringOp);
    out.push_back(static_cast<std::uint8_t>(cp932.size() + kNulTerminatorBytes));
    out.insert(out.end(), cp932.begin(), cp932.end());
    out.push_back(kNulTerminatorByte);
}

std::uint32_t append_speaker_subroutine(Bytes& body, const std::string& padded_jp_name) {
    const std::uint32_t sub_offset =
        static_cast<std::uint32_t>(kScriptHeaderBytes + body.size());
    body.push_back(kFuncHeaderOp);
    body.push_back(kFaceGraphicSlot);
    body.push_back(kFaceGraphicSlot);
    body.push_back(kFaceGraphicOp);
    body.push_back(kFaceGraphicSlot);
    append_hcb_push_string(body, padded_jp_name);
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

bool contains_any_substr(
    std::string_view lower_hay,
    std::initializer_list<std::string_view> needles) noexcept {
    for (const std::string_view needle : needles) {
        if (lower_hay.find(needle) != std::string_view::npos) {
            return true;
        }
    }
    return false;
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
    char magic[2]{};
    return static_cast<bool>(in.read(magic, sizeof(magic))) &&
           magic[0] == 'M' && magic[1] == 'Z';
}

bool is_asset_or_sprite_key(std::string_view key) noexcept {
    return key.empty() || key.front() == '_' || key.find('/') != std::string_view::npos;
}

std::string escape_tildes_to_cp932_wave_dash(std::string_view en_text) {
    std::string out;
    out.reserve(en_text.size());
    for (const char ch : en_text) {
        if (ch == translator_logic::kFvpNewlineChar) {
            out.push_back(static_cast<char>(translator_logic::kCp932WaveDashLead));
            out.push_back(static_cast<char>(translator_logic::kCp932WaveDashTrail));
            continue;
        }
        out.push_back(ch);
    }
    return out;
}

std::size_t count_cp932_wave_dashes(std::string_view cp932_text) noexcept {
    std::size_t count = 0u;
    for (std::size_t i = 0u; i + 1u < cp932_text.size(); ++i) {
        if (static_cast<unsigned char>(cp932_text[i]) ==
                translator_logic::kCp932WaveDashLead &&
            static_cast<unsigned char>(cp932_text[i + 1u]) ==
                translator_logic::kCp932WaveDashTrail) {
            ++count;
            ++i;
        }
    }
    return count;
}

std::size_t count_raw_fvp_newlines(std::string_view cp932_text) noexcept {
    std::size_t count = 0u;
    for (std::size_t i = 0u; i < cp932_text.size(); ++i) {
        if (i + 1u < cp932_text.size() &&
            static_cast<unsigned char>(cp932_text[i]) ==
                translator_logic::kCp932WaveDashLead &&
            static_cast<unsigned char>(cp932_text[i + 1u]) ==
                translator_logic::kCp932WaveDashTrail) {
            ++i;
            continue;
        }
        if (cp932_text[i] == translator_logic::kFvpNewlineChar) {
            ++count;
        }
    }
    return count;
}

bool wrapped_preserves_all_source_chars(std::string_view en_text,
                                        std::string_view wrapped_cp932,
                                        int row_count) {
    if (en_text.empty()) {
        return wrapped_cp932.empty();
    }
    if (row_count < 1) {
        return false;
    }
    if (count_raw_fvp_newlines(wrapped_cp932) != static_cast<std::size_t>(row_count - 1)) {
        return false;
    }
    const std::size_t src_tildes = static_cast<std::size_t>(
        std::count(en_text.begin(), en_text.end(), translator_logic::kFvpNewlineChar));
    if (count_cp932_wave_dashes(wrapped_cp932) != src_tildes) {
        return false;
    }

    const std::string src_escaped = escape_tildes_to_cp932_wave_dash(en_text);
    std::size_t s = 0u;
    std::size_t w = 0u;
    while (w < wrapped_cp932.size()) {
        if (wrapped_cp932[w] == translator_logic::kFvpNewlineChar) {
            ++w;
            while (s < src_escaped.size() && src_escaped[s] == ' ') {
                ++s;
            }
            continue;
        }
        if (wrapped_cp932[w] == ' ') {
            if (s >= src_escaped.size() || src_escaped[s] != ' ') {
                return false;
            }
            ++w;
            ++s;
            if (w >= wrapped_cp932.size() ||
                (wrapped_cp932[w] != ' ' &&
                 wrapped_cp932[w] != translator_logic::kFvpNewlineChar)) {
                while (s < src_escaped.size() && src_escaped[s] == ' ') {
                    ++s;
                }
            }
            continue;
        }
        if (s >= src_escaped.size() || wrapped_cp932[w] != src_escaped[s]) {
            return false;
        }
        ++w;
        ++s;
    }
    return s == src_escaped.size();
}

// Strip FVP ruby tags `[reading|base]` -> `base` and `<base|reading>` -> `base`
// so visible Japanese character counts reflect rendered cells.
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
    const std::string stripped = strip_fvp_ruby_tags(utf8);
    std::size_t count = 0u;
    std::size_t i = 0u;
    while (i < stripped.size()) {
        const char32_t cp = utf8_next(stripped, i);
        if (cp == U'\r' || cp == U'\n') {
            continue;
        }
        ++count;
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

// Synthesize natural single-spaced English prose of exact byte length
// `target_len` (for any target_len >= 20) using realistic mixed-width words.
std::string synthesize_realistic_english_prose(std::size_t target_len) {
    static constexpr std::string_view kProseWords[] = {
        "Just", "like", "someone", "speaking", "quietly", "beneath", "the",
        "drifting", "cherry", "blossom", "petals,", "she", "pauses", "for",
        "a", "long", "moment", "along", "the", "moonlit", "station",
        "platform,", "stumbling", "softly", "over", "her", "words", "as",
        "the", "warm", "spring", "breeze", "carries", "distant", "memories",
        "across", "the", "quiet", "night", "sky", "until", "her", "voice",
        "finally", "steadies", "before", "dawn", "returns", "beyond", "that",
        "familiar", "wooden", "crossing,", "holding", "onto", "a", "gentle",
        "promise", "neither", "of", "them", "ever", "forgot", "through",
        "every", "passing", "winter", "season",
    };
    static constexpr std::string_view kEndingWords[] = {
        "",              // 0 (unused)
        "",              // 1 (unused)
        "on",            // 2
        "now",           // 3
        "here",          // 4
        "again",         // 5
        "softly",        // 6
        "tonight",       // 7
        "together",      // 8
        "moonlight",     // 9
        "everything",    // 10
        "reminiscing",   // 11
        "nevertheless",  // 12
    };
    constexpr std::size_t kMinTailGap = 4u;
    constexpr std::size_t kMaxTailGap = 14u;
    constexpr std::size_t kSpaceAndPeriodBytes = 2u;

    std::string out(kProseWords[0]);
    std::size_t word_idx = 1u;
    while (target_len > out.size() && (target_len - out.size()) > kMaxTailGap) {
        out.push_back(' ');
        out.append(kProseWords[word_idx % std::size(kProseWords)]);
        ++word_idx;
    }

    const std::size_t rem = (target_len > out.size()) ? (target_len - out.size()) : 0u;
    if (rem >= kMinTailGap && rem <= kMaxTailGap) {
        const std::size_t end_len = rem - kSpaceAndPeriodBytes;
        out.push_back(' ');
        out.append(kEndingWords[end_len]);
        out.push_back('.');
    } else if (out.size() > target_len) {
        out.resize(target_len);
        if (!out.empty()) {
            out.back() = '.';
        }
    } else {
        while (out.size() + 1u < target_len) {
            out.push_back('a');
        }
        if (out.size() < target_len) {
            out.push_back('.');
        }
    }
    return out;
}

struct SurfaceSweepTelemetry {
    std::size_t rows = 0u;
    std::size_t not_fitting = 0u;
    std::size_t geometry_mismatches = 0u;
    std::size_t horiz_overflows = 0u;
    std::size_t vert_overflows = 0u;
    std::size_t truncation_mismatches = 0u;
    std::size_t control_mode_leaks = 0u;
    std::size_t stepdowns = 0u;
    int max_width_px = 0;
    int max_height_px = 0;
    int max_rows = 0;
    std::vector<int> line_widths;
    std::vector<std::string> failure_samples;
};

SurfaceSweepTelemetry sweep_corpus_surface(
    const translator_logic::TranslationMap& utf8_map,
    const translator_logic::FvpTextBoxMetrics& box,
    translator_logic::IFvpGlyphMeasurer& measurer,
    int expected_usable_w,
    int expected_effective_h,
    std::string_view face_label,
    std::string_view surface_label) {
    SurfaceSweepTelemetry stats;
    stats.line_widths.reserve(utf8_map.size());
    const std::uint8_t primary_font_size =
        (std::min)(box.style.font_size, translator_logic::kEnglishStyleTiers[0].font_size);

    for (const auto& [jp_key, en_val] : utf8_map) {
        ++stats.rows;
        const translator_logic::FvpLayoutResult res =
            translator_logic::LayoutEnglishForFvpBox(en_val, box, measurer);

        stats.line_widths.push_back(res.max_line_width_px);
        stats.max_width_px = std::max(stats.max_width_px, res.max_line_width_px);
        stats.max_height_px = std::max(stats.max_height_px, res.total_height_px);
        stats.max_rows = std::max(stats.max_rows, res.row_count);
        if (res.chosen_style.font_size < primary_font_size) {
            ++stats.stepdowns;
        }

        const bool geom_ok =
            res.usable_width_px == expected_usable_w &&
            res.effective_height_px == expected_effective_h;
        const bool horiz_ok =
            res.max_line_width_px <=
            res.usable_width_px - translator_logic::kFvpHorizontalWrapGuardPx;
        const bool vert_ok = res.total_height_px <= res.effective_height_px;
        const bool content_ok =
            wrapped_preserves_all_source_chars(en_val, res.wrapped_cp932_text, res.row_count);
        const bool modes_ok =
            res.chosen_style.ruby_mode == translator_logic::kFvpModeDisabled &&
            res.chosen_style.gaiji_mode == translator_logic::kFvpModeDisabled &&
            res.chosen_style.wait_mode == translator_logic::kFvpModeDisabled &&
            res.chosen_style.char_space >=
                translator_logic::ComputeNaturalEnglishCharSpace(
                    res.chosen_style.outline_size, res.chosen_style.shadow_dist);

        if (!res.fits_box) {
            ++stats.not_fitting;
        }
        if (!geom_ok) {
            ++stats.geometry_mismatches;
        }
        if (!horiz_ok) {
            ++stats.horiz_overflows;
        }
        if (!vert_ok) {
            ++stats.vert_overflows;
        }
        if (!content_ok) {
            ++stats.truncation_mismatches;
        }
        if (!modes_ok) {
            ++stats.control_mode_leaks;
        }

        if ((!res.fits_box || !geom_ok || !horiz_ok || !vert_ok || !content_ok || !modes_ok) &&
            stats.failure_samples.size() < kMaxDiagnosticSamples) {
            std::ostringstream oss;
            oss << "[" << face_label << "/" << surface_label << "] "
                << "fits=" << res.fits_box
                << " w=" << res.max_line_width_px << "/" << res.usable_width_px
                << " h=" << res.total_height_px << "/" << res.effective_height_px
                << " rows=" << res.row_count
                << " font=" << static_cast<int>(res.chosen_style.font_size)
                << " content_ok=" << content_ok
                << " modes_ok=" << modes_ok
                << " en=\"" << en_val << "\"";
            stats.failure_samples.push_back(oss.str());
        }
    }
    return stats;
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

    // 1. Spawn real 01_extract.exe reading retail Sakura.hcb strictly read-only.
    const std::string game_dir_u8 = wide_to_utf8_strict(ext.path.native());
    const CapturedProcessResult ex_res = run_process_captured(
        extract_exe, {"--dir", project_dir.u8string(), "--game-dir", game_dir_u8});
    ASSERT_EQ(ex_res.exit_code, kSuccessExitCode) << ex_res.output;
    EXPECT_EQ(ex_res.output.find("[ERROR]"), std::string::npos) << ex_res.output;

    const fs::path extracted_json = script_out / "extracted_text.json";
    ASSERT_TRUE(fs::exists(extracted_json));

    const bj::value root = json_parse_file(extracted_json.u8string());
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
        if (is_jp(std::string(row.at("content").as_string()))) {
            ++jp_count;
        }
    }
    EXPECT_GT(jp_count, 40000u);

    // 2. Verify speaker gate and pinned real dialogue speaker offsets on retail Sakura.hcb.
    const Bytes hcb_bytes = read_file(wide_to_utf8_strict(hcb_src.native()));
    const tr::SpeakerCheckReport gate = tr::run_speaker_checks(hcb_bytes);
    EXPECT_TRUE(gate.passed) << "check " << gate.failed_check << ": " << gate.reason;
    EXPECT_EQ(gate.failed_check, kSuccessExitCode);
    EXPECT_GT(gate.glossary_entries, 0u);

    const auto speakers = tr::map_line_speakers(hcb_bytes);
    EXPECT_GT(speakers.size(), kMinExpectedMappedSpeakers);
    ASSERT_NE(speakers.find(kKuroEllipsisOffset), speakers.end());
    EXPECT_EQ(speakers.at(kKuroEllipsisOffset), "Kuro");
    ASSERT_NE(speakers.find(kChiwaOnigiriOffset), speakers.end());
    EXPECT_EQ(speakers.at(kChiwaOnigiriOffset), "Chiwa");
    ASSERT_NE(speakers.find(kTaigaSpokenOffset), speakers.end());
    EXPECT_EQ(speakers.at(kTaigaSpokenOffset), "Taiga");

    // 3. When repo script_output/translated_text.json is present, spawn real
    //    `02_translate.exe --rebuild-table` into the RAII sandbox and verify full
    //    TSV invariants + 2nd-run byte-for-byte idempotence.
    const fs::path repo_script_out = fs::u8path(FAV_PROJECT_DIR) / "script_output";
    const fs::path repo_translated = repo_script_out / "translated_text.json";
    if (fs::exists(repo_translated)) {
        const fs::path staged_tsv = sandbox.path() / "rebuilt_table.tsv";
        const CapturedProcessResult tsv_pass1 = run_process_captured(
            translate_exe,
            {
                "--rebuild-table",
                "--dir", fs::u8path(FAV_PROJECT_DIR).u8string(),
                "--game-dir", game_dir_u8,
                "--out", staged_tsv.u8string(),
            });
        ASSERT_EQ(tsv_pass1.exit_code, kSuccessExitCode) << tsv_pass1.output;
        EXPECT_EQ(tsv_pass1.output.find("[ERROR]"), std::string::npos) << tsv_pass1.output;
        ASSERT_TRUE(fs::exists(staged_tsv));

        const Bytes tsv_bytes1 = read_file(staged_tsv.u8string());
        const std::string tsv_text(
            reinterpret_cast<const char*>(tsv_bytes1.data()), tsv_bytes1.size());
        std::size_t row_count = 0u;
        std::size_t bad_tab_rows = 0u;
        std::size_t non_ascii_en_rows = 0u;
        std::size_t leaked_asset_keys = 0u;
        std::size_t pos = 0u;
        while (pos < tsv_text.size()) {
            const std::size_t nl = tsv_text.find('\n', pos);
            std::string row = tsv_text.substr(
                pos, nl == std::string::npos ? std::string::npos : nl - pos);
            pos = (nl == std::string::npos) ? tsv_text.size() : (nl + kNewlineCharBytes);
            if (!row.empty() && row.back() == '\r') {
                row.pop_back();
            }
            if (row.empty()) {
                continue;
            }
            ++row_count;
            if (std::count(row.begin(), row.end(), '\t') != kExpectedTabsPerRow) {
                ++bad_tab_rows;
                continue;
            }
            const std::size_t tab = row.find('\t');
            const std::string_view key(row.data(), tab);
            const std::string_view val(row.data() + tab + 1u, row.size() - tab - 1u);
            if (key.empty() || val.empty()) {
                ++bad_tab_rows;
            }
            if (!key.empty() && (key.front() == '_' || key.find('/') != std::string_view::npos)) {
                ++leaked_asset_keys;
            }
            for (const char ch : val) {
                const auto b = static_cast<unsigned char>(ch);
                if (b == kNullByte || b >= kAsciiCeiling) {
                    ++non_ascii_en_rows;
                    break;
                }
            }
        }
        EXPECT_GE(row_count, kMinExpectedTsvRows);
        EXPECT_EQ(bad_tab_rows, 0u);
        EXPECT_EQ(non_ascii_en_rows, 0u);
        EXPECT_EQ(leaked_asset_keys, 0u);

        // Idempotent 2nd --rebuild-table run produces byte-identical TSV.
        const CapturedProcessResult tsv_pass2 = run_process_captured(
            translate_exe,
            {
                "--rebuild-table",
                "--dir", fs::u8path(FAV_PROJECT_DIR).u8string(),
                "--game-dir", game_dir_u8,
                "--out", staged_tsv.u8string(),
            });
        ASSERT_EQ(tsv_pass2.exit_code, kSuccessExitCode) << tsv_pass2.output;
        EXPECT_EQ(read_file(staged_tsv.u8string()), tsv_bytes1);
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

    // Discover and scan 100% of FVP *.bin archives (zero first-match break sampling).
    std::vector<fs::path> bin_files;
    for (const auto& entry : fs::directory_iterator(ext.path)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        if (to_ascii_lower(entry.path().extension().u8string()) != ".bin") {
            continue;
        }
        // Skip non-FVP PE image dumps (e.g., sakura_runtime.bin) identified by "MZ" header magic.
        if (has_pe_mz_magic(entry.path())) {
            continue;
        }
        bin_files.push_back(entry.path());
    }
    ASSERT_GE(bin_files.size(), 2u);

    std::size_t total_entries_checked = 0u;
    for (const fs::path& bin_path : bin_files) {
        const std::string bin_u8 = wide_to_utf8_strict(bin_path.native());
        SCOPED_TRACE(bin_u8);
        const fvp::ArchiveHeader hdr = fvp::read_archive_toc(bin_u8);
        ASSERT_GT(hdr.file_count, 0u);
        ASSERT_EQ(hdr.entries.size(), hdr.file_count);

        const std::vector<std::string> raw_names = extract_raw_cp932_toc_names(hdr);
        ASSERT_EQ(raw_names.size(), hdr.entries.size());

        // 1. Verify 0 adjacent inversions under ja-JP (0x0411) case-insensitive collation.
        std::size_t inversions = 0u;
        for (std::size_t i = 1u; i < raw_names.size(); ++i) {
            if (compare_cp932_jajp_icase(raw_names[i - 1u], raw_names[i]) > 0) {
                ++inversions;
            }
        }
        EXPECT_EQ(inversions, 0u) << "TOC collation inversion in " << bin_u8;

        // 2. Verify 100% of TOC entries are found via exact FUN_00441F60 binary search.
        std::size_t misses = 0u;
        for (std::size_t i = 0u; i < raw_names.size(); ++i) {
            if (fvp_toc_binary_search(raw_names, raw_names[i]) != static_cast<int>(i)) {
                ++misses;
            }
        }
        EXPECT_EQ(misses, 0u) << "Binary search misses in " << bin_u8;
        total_entries_checked += raw_names.size();
    }
    EXPECT_GT(total_entries_checked, 1700u);

    // 3. Pin the exact regression vectors from graph_bs.bin and graph.bin:
    //    - Crash sprite: CHR_クロ_基_私服ネコU (exact & lowercase)
    //    - ASCII word-sort traps: line_c < line2_a, staff_frame2 < staff1, and x禁止
    {
        const fvp::GraphArchive bs(wide_to_utf8_strict(graph_bs_bin.native()));
        ASSERT_EQ(bs.header().file_count, kExpectedGraphBsFileCount);
        const auto bs_raw = extract_raw_cp932_toc_names(bs.header());

        const Bytes kuro_u_bytes = utf8_to_cp932_replace("CHR_クロ_基_私服ネコU");
        const std::string kuro_u_cp932(
            reinterpret_cast<const char*>(kuro_u_bytes.data()), kuro_u_bytes.size());
        const int idx_exact = fvp_toc_binary_search(bs_raw, kuro_u_cp932);
        ASSERT_GE(idx_exact, 0) << "Failed to find CHR_クロ_基_私服ネコU in graph_bs.bin";

        const Bytes kuro_lower_bytes = utf8_to_cp932_replace("chr_クロ_基_私服ネコu");
        const std::string kuro_lower_cp932(
            reinterpret_cast<const char*>(kuro_lower_bytes.data()), kuro_lower_bytes.size());
        EXPECT_EQ(fvp_toc_binary_search(bs_raw, kuro_lower_cp932), idx_exact);

        // Full zlib + NVSG decompression of the crash-reported sprite.
        const fvp::NvsgImage kuro_img = bs.load_image("CHR_クロ_基_私服ネコU");
        EXPECT_GT(kuro_img.width, 0u);
        EXPECT_GT(kuro_img.height, 0u);
        EXPECT_EQ(kuro_img.pixels.size(), kuro_img.expected_byte_size());

        // Scan 100% of graph_bs.bin entries for valid hzc1 + NVSG container headers.
        std::size_t invalid_headers = 0u;
        for (const auto& entry : bs.header().entries) {
            const std::vector<std::uint8_t> raw = bs.extract_raw(entry.name);
            if (raw.size() < fvp::kCompressedStreamHeaderByteCount ||
                std::memcmp(raw.data(), "hzc1", kMagicFourBytes) != 0 ||
                std::memcmp(raw.data() + fvp::kHzc1EnvelopeHeaderByteCount,
                            "NVSG", kMagicFourBytes) != 0) {
                ++invalid_headers;
            }
        }
        EXPECT_EQ(invalid_headers, 0u);
    }

    {
        const fvp::GraphArchive gr(wide_to_utf8_strict(graph_bin.native()));
        ASSERT_EQ(gr.header().file_count, kExpectedGraphFileCount);
        const auto gr_raw = extract_raw_cp932_toc_names(gr.header());

        const int idx_line_c = fvp_toc_binary_search(gr_raw, "line_c");
        const int idx_line2_a = fvp_toc_binary_search(gr_raw, "line2_a");
        ASSERT_GE(idx_line_c, 0);
        ASSERT_GE(idx_line2_a, 0);
        EXPECT_LT(idx_line_c, idx_line2_a);
        EXPECT_LT(compare_cp932_jajp_icase("line_c", "line2_a"), 0);

        const int idx_staff_frame2 = fvp_toc_binary_search(gr_raw, "staff_frame2");
        const int idx_staff1 = fvp_toc_binary_search(gr_raw, "staff1");
        ASSERT_GE(idx_staff_frame2, 0);
        ASSERT_GE(idx_staff1, 0);
        EXPECT_LT(idx_staff_frame2, idx_staff1);
        EXPECT_LT(compare_cp932_jajp_icase("staff_frame2", "staff1"), 0);

        const Bytes xkinshi = utf8_to_cp932_replace("x禁止");
        const std::string xkinshi_cp932(
            reinterpret_cast<const char*>(xkinshi.data()), xkinshi.size());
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

    // Copy original archive into isolated RAII sandbox (never mutate VN_GAME_DIR).
    const ScopedTempDir sandbox("fav_st_packaged_patch_ui");
    const fs::path sandbox_graph = sandbox.path() / "graph.bin";
    const fs::path sandbox_backup = sandbox.path() / "graph.bin.backup";
    fs::copy_file(orig_src, sandbox_graph, fs::copy_options::overwrite_existing);

    const fvp::GraphArchive orig_archive(sandbox_graph.u8string());
    ASSERT_EQ(orig_archive.header().file_count, kExpectedGraphFileCount);

    // Pass 1: spawn real packaged 03_patch_ui.exe out-of-process.
    const CapturedProcessResult pass1 = run_process_captured(
        patch_ui_exe, {"--game-dir", sandbox.path().u8string()});
    ASSERT_EQ(pass1.exit_code, kSuccessExitCode) << pass1.output;
    EXPECT_EQ(pass1.output.find("[ERROR]"), std::string::npos) << pass1.output;
    ASSERT_TRUE(fs::exists(sandbox_backup));

    const fvp::GraphArchive patched1(sandbox_graph.u8string());
    ASSERT_EQ(patched1.header().file_count, kExpectedGraphFileCount);
    EXPECT_EQ(patched1.header().raw_name_pool, orig_archive.header().raw_name_pool);

    // 100% of TOC names stay in identical ja-JP sorted order with 0 misses, and 100%
    // of non-UI entries remain byte-for-byte identical to the original archive.
    const auto patched_raw_names = extract_raw_cp932_toc_names(patched1.header());
    const fvp::GraphArchive backup_archive(sandbox_backup.u8string());
    std::size_t untouched_diffs = 0u;
    std::size_t ui_entries_modified = 0u;
    for (std::size_t i = 0u; i < patched1.header().entries.size(); ++i) {
        const auto& e_new = patched1.header().entries[i];
        const auto& e_old = backup_archive.header().entries[i];
        ASSERT_EQ(e_new.name, e_old.name) << "TOC order drifted at index " << i;
        ASSERT_EQ(fvp_toc_binary_search(patched_raw_names, patched_raw_names[i]),
                  static_cast<int>(i)) << "Binary search miss after patch: " << e_new.name;

        const auto bytes_new = patched1.extract_raw(e_new.name);
        const auto bytes_old = backup_archive.extract_raw(e_old.name);
        if (!is_ui_entry_name(e_new.name)) {
            if (bytes_new != bytes_old) {
                ++untouched_diffs;
            }
        } else if (bytes_new != bytes_old) {
            ++ui_entries_modified;
        }
    }
    EXPECT_EQ(untouched_diffs, 0u);
    EXPECT_GT(ui_entries_modified, 0u);

    // Verify key patched UI entries decode cleanly with unchanged dimensions & pixel format.
    constexpr const char* kRequiredUiEntries[] = {
        "opt_sheet1", "opt_sheet2", "opt_sheet3", "opt_parts", "menu_bg",
        "menu_exit_mes", "menu_yes_1", "menu_no_1", "opt_s_pts1", "opt_m_pts2",
        "opt_001", "opt_117", "opt_201", "fc_back_help", "sys_config_M",
    };
    for (const char* req : kRequiredUiEntries) {
        ASSERT_TRUE(patched1.contains(req)) << "Missing UI entry: " << req;
        const auto img_new = patched1.load_image(req);
        const auto img_old = backup_archive.load_image(req);
        EXPECT_EQ(img_new.format, img_old.format) << req;
        EXPECT_EQ(img_new.width, img_old.width) << req;
        EXPECT_EQ(img_new.height, img_old.height) << req;
        EXPECT_EQ(img_new.offset_x, img_old.offset_x) << req;
        EXPECT_EQ(img_new.offset_y, img_old.offset_y) << req;
        EXPECT_EQ(img_new.pixels.size(), img_new.expected_byte_size()) << req;
    }

    // Pass 2 (Idempotence): re-running 03_patch_ui.exe preserves backup and produces
    // identical patched archive bytes (no double-patching degradation).
    const Bytes backup_bytes_after_pass1 = read_file(sandbox_backup.u8string());
    const Bytes graph_bytes_after_pass1 = read_file(sandbox_graph.u8string());
    const CapturedProcessResult pass2 = run_process_captured(
        patch_ui_exe, {"--game-dir", sandbox.path().u8string()});
    ASSERT_EQ(pass2.exit_code, kSuccessExitCode) << pass2.output;
    EXPECT_EQ(pass2.output.find("[ERROR]"), std::string::npos) << pass2.output;
    EXPECT_EQ(read_file(sandbox_backup.u8string()), backup_bytes_after_pass1);
    EXPECT_EQ(read_file(sandbox_graph.u8string()), graph_bytes_after_pass1);
}

TEST(FvpSystem, RealCorpusRebuiltTableAndProjectedTailFitDialogueAndBacklog) {
    const ExternalGameDir ext = resolve_external_game_dir();
    if (!ext.env_set) {
        GTEST_SKIP()
            << "VN_GAME_DIR env var is not set; skipping real-corpus 2D GDI layout and "
               "forward-tail projection ST";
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

    const fs::path repo_translated =
        fs::u8path(FAV_PROJECT_DIR) / "script_output" / "translated_text.json";
    ASSERT_TRUE(fs::exists(repo_translated))
        << "Missing script_output/translated_text.json (decrypt translations first): "
        << repo_translated.u8string();

    const ScopedTempDir sandbox("fav_st_real_corpus_2d_gdi_layout");
    const fs::path project_dir = sandbox.path() / "project";
    const fs::path script_out = project_dir / "script_output";
    const fs::path staged_tsv = sandbox.path() / "rebuilt_table.tsv";
    fs::create_directories(script_out);

    const std::string game_dir_u8 = wide_to_utf8_strict(ext.path.native());

    // 1. Extract all retail Sakura.hcb strings and rebuild the runtime TSV out-of-process.
    const CapturedProcessResult extract_res = run_process_captured(
        extract_exe, {"--dir", project_dir.u8string(), "--game-dir", game_dir_u8});
    ASSERT_EQ(extract_res.exit_code, kSuccessExitCode) << extract_res.output;
    EXPECT_EQ(extract_res.output.find("[ERROR]"), std::string::npos) << extract_res.output;

    const fs::path extracted_json = script_out / "extracted_text.json";
    ASSERT_TRUE(fs::exists(extracted_json));

    const CapturedProcessResult rebuild_res = run_process_captured(
        translate_exe,
        {
            "--rebuild-table",
            "--dir", fs::u8path(FAV_PROJECT_DIR).u8string(),
            "--game-dir", game_dir_u8,
            "--out", staged_tsv.u8string(),
        });
    ASSERT_EQ(rebuild_res.exit_code, kSuccessExitCode) << rebuild_res.output;
    EXPECT_EQ(rebuild_res.output.find("[ERROR]"), std::string::npos) << rebuild_res.output;
    ASSERT_TRUE(fs::exists(staged_tsv));

    // Count every non-empty raw TSV row so LoadTsvFile cannot silently drop entries.
    const Bytes raw_tsv_bytes = read_file(staged_tsv.u8string());
    const std::string raw_tsv_text(
        reinterpret_cast<const char*>(raw_tsv_bytes.data()), raw_tsv_bytes.size());
    std::size_t raw_row_count = 0u;
    std::size_t pos = 0u;
    while (pos < raw_tsv_text.size()) {
        const std::size_t nl = raw_tsv_text.find('\n', pos);
        std::string_view row(
            raw_tsv_text.data() + pos,
            nl == std::string::npos ? (raw_tsv_text.size() - pos) : (nl - pos));
        pos = (nl == std::string::npos) ? raw_tsv_text.size() : (nl + kNewlineCharBytes);
        if (!row.empty() && row.back() == '\r') {
            row.remove_suffix(1u);
        }
        if (!row.empty()) {
            ++raw_row_count;
        }
    }

    translator_logic::TranslationMap utf8_map;
    ASSERT_TRUE(translator_logic::LoadTsvFile(staged_tsv.u8string(), utf8_map));
    ASSERT_EQ(utf8_map.size(), raw_row_count)
        << "LoadTsvFile row count diverged from raw rebuilt TSV rows";
    ASSERT_GE(utf8_map.size(), kMinExpectedCorpusTsvRows);

    std::size_t cp932_key_failures = 0u;
    for (const auto& [jp_utf8, en_val] : utf8_map) {
        std::string jp_cp932;
        if (!translator_logic::Utf8ToCp932Strict(jp_utf8, jp_cp932)) {
            ++cp932_key_failures;
        }
        (void)en_val;
    }
    EXPECT_EQ(cp932_key_failures, 0u)
        << "Rebuilt TSV contains keys rejected by proxy_dll Utf8ToCp932Strict";

    // 2. Sweep 100% of rebuilt TSV rows across installed Japanese faces (or resolved CI
    //    fallback) on BOTH Dialogue (767x134) and Backlog (800x116).
    std::string meiryo_cp932;
    ASSERT_TRUE(translator_logic::Utf8ToCp932Strict("メイリオ", meiryo_cp932));

    struct FaceSweepConfig {
        const char* label;
        std::string_view probe_face;
        std::string_view global_face;
        std::int16_t font_id;
        bool is_primary;
    };

    const FaceSweepConfig face_configs[] = {
        {
            "ms_pgothic",
            translator_logic::kCp932FaceMsPGothic,
            translator_logic::kCp932FaceMsGothic,
            translator_logic::kFvpFontIdGlobalDefault,
            true,
        },
        {
            "ms_gothic",
            translator_logic::kCp932FaceMsGothic,
            translator_logic::kCp932FaceMsGothic,
            translator_logic::kFvpFontIdMsGothic,
            false,
        },
        {
            "meiryo",
            meiryo_cp932,
            meiryo_cp932,
            translator_logic::kFvpFontIdGlobalDefault,
            false,
        },
    };

    translator_logic::GdiFvpGlyphMeasurer measurer;
    const auto& primary_tier = translator_logic::kEnglishStyleTiers[0];

    struct ActiveFace {
        FaceSweepConfig config;
        std::string resolved_face_utf8;
    };
    std::vector<ActiveFace> active_faces;
    std::unordered_set<std::string> seen_resolved_faces;
    for (const auto& cfg : face_configs) {
        const std::string resolved = measurer.ResolveActiveFontFaceA(
            cfg.probe_face, primary_tier.font_size,
            primary_tier.outline_size, primary_tier.shadow_dist);
        ASSERT_FALSE(resolved.empty()) << "GDI failed to resolve font for " << cfg.label;
        if (cfg.is_primary || seen_resolved_faces.find(resolved) == seen_resolved_faces.end()) {
            seen_resolved_faces.insert(resolved);
            const std::string resolved_utf8 = cp932_to_utf8_replace(
                reinterpret_cast<const std::uint8_t*>(resolved.data()),
                resolved.size());
            active_faces.push_back({cfg, resolved_utf8});
        }
    }
    ASSERT_FALSE(active_faces.empty());

    bool recorded_primary = false;
    for (const auto& active : active_faces) {
        translator_logic::FvpTextBoxMetrics dialogue_box =
            translator_logic::MakeDialogueBoxMetrics(active.config.global_face);
        dialogue_box.style.font_id = active.config.font_id;

        translator_logic::FvpTextBoxMetrics backlog_box =
            translator_logic::MakeBacklogBoxMetrics(active.config.global_face);
        backlog_box.style.font_id = active.config.font_id;

        const std::string face_tag =
            std::string(active.config.label) + "(" + active.resolved_face_utf8 + ")";

        SurfaceSweepTelemetry dlg = sweep_corpus_surface(
            utf8_map, dialogue_box, measurer,
            translator_logic::kFvpDialogueUsableWidthPx,
            translator_logic::kFvpDialogueSafeHeightPx,
            face_tag, "dialogue");
        SurfaceSweepTelemetry log = sweep_corpus_surface(
            utf8_map, backlog_box, measurer,
            translator_logic::kFvpBacklogBufWidthPx,
            translator_logic::kFvpBacklogSafeHeightPx,
            face_tag, "backlog");

        ASSERT_EQ(dlg.rows, utf8_map.size());
        ASSERT_EQ(log.rows, utf8_map.size());

        EXPECT_EQ(dlg.not_fitting, 0u) << join_samples(dlg.failure_samples);
        EXPECT_EQ(dlg.geometry_mismatches, 0u) << join_samples(dlg.failure_samples);
        EXPECT_EQ(dlg.horiz_overflows, 0u) << join_samples(dlg.failure_samples);
        EXPECT_EQ(dlg.vert_overflows, 0u) << join_samples(dlg.failure_samples);
        EXPECT_EQ(dlg.truncation_mismatches, 0u) << join_samples(dlg.failure_samples);
        EXPECT_EQ(dlg.control_mode_leaks, 0u) << join_samples(dlg.failure_samples);

        EXPECT_EQ(log.not_fitting, 0u) << join_samples(log.failure_samples);
        EXPECT_EQ(log.geometry_mismatches, 0u) << join_samples(log.failure_samples);
        EXPECT_EQ(log.horiz_overflows, 0u) << join_samples(log.failure_samples);
        EXPECT_EQ(log.vert_overflows, 0u) << join_samples(log.failure_samples);
        EXPECT_EQ(log.truncation_mismatches, 0u) << join_samples(log.failure_samples);
        EXPECT_EQ(log.control_mode_leaks, 0u) << join_samples(log.failure_samples);

        std::sort(dlg.line_widths.begin(), dlg.line_widths.end());
        const int dlg_p95_w = nearest_rank_percentile(dlg.line_widths, kP95Percent);
        const int dlg_p99_w = nearest_rank_percentile(dlg.line_widths, kP99Percent);

        log_info("[CORPUS 2D LAYOUT ST] face=" + face_tag +
                 " rows=" + std::to_string(dlg.rows) +
                 " dlg_p95_w=" + std::to_string(dlg_p95_w) +
                 " dlg_p99_w=" + std::to_string(dlg_p99_w) +
                 " dlg_max=" + std::to_string(dlg.max_width_px) + "x" +
                 std::to_string(dlg.max_height_px) +
                 " dlg_max_rows=" + std::to_string(dlg.max_rows) +
                 " dlg_stepdowns=" + std::to_string(dlg.stepdowns) +
                 " log_max_h=" + std::to_string(log.max_height_px) +
                 " log_stepdowns=" + std::to_string(log.stepdowns));

        if (active.config.is_primary) {
            recorded_primary = true;
            RecordProperty("rows", static_cast<int>(dlg.rows));
            RecordProperty("dialogue_p95_width_px", dlg_p95_w);
            RecordProperty("dialogue_p99_width_px", dlg_p99_w);
            RecordProperty("dialogue_max_width_px", dlg.max_width_px);
            RecordProperty("dialogue_max_height_px", dlg.max_height_px);
            RecordProperty("dialogue_max_rows", dlg.max_rows);
            RecordProperty("dialogue_stepdowns", static_cast<int>(dlg.stepdowns));
            RecordProperty("backlog_max_height_px", log.max_height_px);
            RecordProperty("backlog_stepdowns", static_cast<int>(log.stepdowns));
        }
    }
    ASSERT_TRUE(recorded_primary);

    // 3. Partial-Translation Forward Tail Projection: measure visible JP length across
    //    all ~55k extracted JP lines (ruby tags stripped), compute p99 EN/visible-JP
    //    expansion ratio on translated lines (vis_JP >= 20), synthesize a realistic
    //    English prose line of length ceil(max_visible_jp * p99_ratio), and verify 0
    //    overflows on BOTH Dialogue and Backlog across all active faces.
    const bj::value extracted_root = json_parse_file(extracted_json.u8string());
    const bj::array& extracted_lines =
        extracted_root.as_object().at("Sakura.hcb").as_object().at("lines").as_array();
    ASSERT_GE(extracted_lines.size(), kMinExpectedSakuraHcbLines);

    std::size_t extracted_jp_lines = 0u;
    std::size_t max_visible_jp = 0u;
    std::unordered_set<std::string> seen_ratio_keys;
    std::vector<double> expansion_ratios;
    expansion_ratios.reserve(utf8_map.size());

    for (const bj::value& item : extracted_lines) {
        const std::string raw_jp(item.as_object().at("content").as_string());
        if (is_asset_or_sprite_key(raw_jp) || !is_jp(raw_jp)) {
            continue;
        }
        ++extracted_jp_lines;
        const std::size_t vis_jp = count_visible_jp_codepoints(raw_jp);
        max_visible_jp = std::max(max_visible_jp, vis_jp);
        if (vis_jp < kMinVisibleJpForRatio) {
            continue;
        }

        const std::string flat_jp = build_tsv::flatten(raw_jp);
        if (!seen_ratio_keys.insert(flat_jp).second) {
            continue;
        }
        const std::string* en_ptr = translator_logic::FindTranslation(utf8_map, flat_jp);
        if (en_ptr == nullptr) {
            en_ptr = translator_logic::FindTranslation(utf8_map, raw_jp);
        }
        if (en_ptr != nullptr && !en_ptr->empty()) {
            expansion_ratios.push_back(
                static_cast<double>(en_ptr->size()) / static_cast<double>(vis_jp));
        }
    }

    ASSERT_GE(extracted_jp_lines, kMinExpectedExtractedJpLines);
    ASSERT_GE(max_visible_jp, kMinExpectedMaxVisibleJp);
    ASSERT_GE(expansion_ratios.size(), kMinRatioSampleCount);

    std::sort(expansion_ratios.begin(), expansion_ratios.end());
    const double p99_ratio = nearest_rank_percentile(expansion_ratios, kP99Percent);
    const std::size_t projected_max_en_chars = static_cast<std::size_t>(
        std::ceil(static_cast<double>(max_visible_jp) * p99_ratio));
    ASSERT_GE(projected_max_en_chars, kMinProjectedEnChars);

    const std::string projected_en =
        synthesize_realistic_english_prose(projected_max_en_chars);
    ASSERT_EQ(projected_en.size(), projected_max_en_chars);

    RecordProperty("max_visible_jp", static_cast<int>(max_visible_jp));
    RecordProperty("p99_expansion_ratio",
                   format_fixed_decimal(p99_ratio, kRatioDecimalPrecision));
    RecordProperty("projected_max_en_chars", static_cast<int>(projected_max_en_chars));

    log_info("[CORPUS TAIL PROJECTION ST] extracted_jp=" +
             std::to_string(extracted_jp_lines) +
             " max_visible_jp=" + std::to_string(max_visible_jp) +
             " ratio_samples=" + std::to_string(expansion_ratios.size()) +
             " p99_ratio=" + format_fixed_decimal(p99_ratio, kRatioDecimalPrecision) +
             " projected_max_en_chars=" + std::to_string(projected_max_en_chars));

    for (const auto& active : active_faces) {
        translator_logic::FvpTextBoxMetrics dialogue_box =
            translator_logic::MakeDialogueBoxMetrics(active.config.global_face);
        dialogue_box.style.font_id = active.config.font_id;

        translator_logic::FvpTextBoxMetrics backlog_box =
            translator_logic::MakeBacklogBoxMetrics(active.config.global_face);
        backlog_box.style.font_id = active.config.font_id;

        struct SurfaceTarget {
            const char* name;
            const translator_logic::FvpTextBoxMetrics* box;
            int expected_usable_w;
            int expected_effective_h;
        };
        const SurfaceTarget surfaces[] = {
            {
                "dialogue",
                &dialogue_box,
                translator_logic::kFvpDialogueUsableWidthPx,
                translator_logic::kFvpDialogueSafeHeightPx,
            },
            {
                "backlog",
                &backlog_box,
                translator_logic::kFvpBacklogBufWidthPx,
                translator_logic::kFvpBacklogSafeHeightPx,
            },
        };

        for (const auto& surface : surfaces) {
            SCOPED_TRACE(std::string(active.config.label) + "/" +
                         active.resolved_face_utf8 + "/" + surface.name +
                         "/projected_tail");
            const translator_logic::FvpLayoutResult res =
                translator_logic::LayoutEnglishForFvpBox(projected_en, *surface.box, measurer);

            EXPECT_TRUE(res.fits_box);
            EXPECT_GE(res.row_count, 1);
            EXPECT_EQ(res.usable_width_px, surface.expected_usable_w);
            EXPECT_EQ(res.effective_height_px, surface.expected_effective_h);
            EXPECT_LE(res.max_line_width_px,
                      res.usable_width_px - translator_logic::kFvpHorizontalWrapGuardPx);
            EXPECT_LE(res.total_height_px, res.effective_height_px);
            EXPECT_EQ(res.chosen_style.ruby_mode, translator_logic::kFvpModeDisabled);
            EXPECT_EQ(res.chosen_style.gaiji_mode, translator_logic::kFvpModeDisabled);
            EXPECT_EQ(res.chosen_style.wait_mode, translator_logic::kFvpModeDisabled);
            EXPECT_GE(res.chosen_style.char_space,
                      translator_logic::ComputeNaturalEnglishCharSpace(
                          res.chosen_style.outline_size, res.chosen_style.shadow_dist));
            EXPECT_TRUE(wrapped_preserves_all_source_chars(
                projected_en, res.wrapped_cp932_text, res.row_count));
        }
    }
}

TEST(FvpSystem, live_carbon_sakuramoyu_pipeline_and_resume_idempotency) {
    if (gemini::load_api_key().empty()) {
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

    enum class SpeakerKind { Narration, Kuro, Taiga, Haru, Chiwa, Himeori, Mashiro, Toya };
    struct SceneEntry {
        SpeakerKind speaker;
        const char* jp;
    };

    static constexpr const char* kNonDialogueAssets[] = {
        "graph_bs/CHR_クロ_基_私服ネコU",
        "_私服めがね_吹出R",
    };

    static constexpr SceneEntry kSceneEntries[] = {
        {SpeakerKind::Narration,
         "　夜風が頬を撫で、<桜|さくら>の花びらが静かに舞い落ちた。"},
        {SpeakerKind::Kuro,
         "「おかえり、大雅。長い夜の始まりだよ」"},
        {SpeakerKind::Taiga,
         "「ああ……[・|ぼ][・|く]はずっと、クロの声を待っていたんだ」"},
        {SpeakerKind::Haru,
         "「お兄ちゃん、早く早く！　一緒に<満開|まんかい>のさくらを見に行こうよ！」"},
        {SpeakerKind::Chiwa,
         "「千和も姫織も十夜も、みんな大雅のことを心配してたんだからね！」"},
        {SpeakerKind::Narration,
         "　<輪廻|りんね>する季節の中で、[よる|夜]の向こうから夜のイキモノが目を覚ました。"},
        {SpeakerKind::Kuro,
         "「ソルとナハトが巡るみたいに、ぼくたちの願いもきっと繋がっているよ」"},
        {SpeakerKind::Narration,
         "　ひらひらと舞うさくらの下で、ぼくはハルの小さな手を握り返した。"},
        {SpeakerKind::Himeori,
         "「大雅先輩、今夜の<星空|ほしぞら>はとても澄んでいますね」"},
        {SpeakerKind::Mashiro,
         "「わたし、ましろもみんなと一緒にこの桜並木を歩きたかったんです」"},
        {SpeakerKind::Toya,
         "「……静かな夜だね。十夜はもう少しだけ、ここで風にあたっていくよ」"},
        {SpeakerKind::Taiga,
         "「無理はするなよ、十夜。冷えてきたらいつでも声をかけてくれ」"},
        {SpeakerKind::Chiwa,
         "「ほらほら、温かいお茶を淹れてきたから、みんなで一休みしようよ！」"},
        {SpeakerKind::Haru,
         "「わあ、ありがとう千和ちゃん！　いい匂いがするね、お兄ちゃん！」"},
        {SpeakerKind::Narration,
         "　湯気の立つカップを受け取ると、指先からじんわりと<温|ぬく>もりが広がった。"},
        {SpeakerKind::Kuro,
         "「ふふ、こうして肩を並べていると、遠い昔の[やくそく|約束]を思い出すね」"},
        {SpeakerKind::Himeori,
         "「先輩は覚えていますか？　あの日、駅のホームで見上げた白い月のことを」"},
        {SpeakerKind::Taiga,
         "「もちろん覚えているさ。あんなに綺麗な<月明かり|つきあかり>は忘れられないよ」"},
        {SpeakerKind::Mashiro,
         "「わたしのスケッチブックにも、あの夜の景色が大切に描いてあります」"},
        {SpeakerKind::Narration,
         "　街灯の光に照らされて、薄紅色の花びらが雪のように路面を染めていく。"},
        {SpeakerKind::Toya,
         "「夜が深まるほど、桜の色がいっそう鮮やかに浮かび上がって見えるね」"},
        {SpeakerKind::Chiwa,
         "「明日も明後日も、こうして変わらずにみんなで笑っていられたらいいな」"},
        {SpeakerKind::Kuro,
         "「大丈夫だよ、千和。どんなに長い夜でも、必ず優しい朝へと続いていくから」"},
        {SpeakerKind::Haru,
         "「うん！　ハルもお兄ちゃんとクロちゃんの言葉を信じてるよ！」"},
        {SpeakerKind::Narration,
         "　遠くの踏切で警報機が鳴り、<最終電車|さいしゅうでんしゃ>の灯りが夜霧を横切った。"},
        {SpeakerKind::Taiga,
         "「そろそろ夜露が降りてきたな。風邪を引く前に屋根のある場所へ戻ろう」"},
        {SpeakerKind::Himeori,
         "「ええ、先輩のおっしゃる通りです。お茶菓子もまだ残っていますしね」"},
        {SpeakerKind::Mashiro,
         "「あ、わたしがバスケットを持ちますね。落とさないように気をつけます」"},
        {SpeakerKind::Toya,
         "「半分持つよ、ましろ。二人で運んだほうがずっと楽だから」"},
        {SpeakerKind::Chiwa,
         "「じゃあ千和が先頭を歩くね！　足元の段差に気をつけてついてきて！」"},
        {SpeakerKind::Narration,
         "　石畳の坂道に、いくつもの足音が重なって穏やかなリズムを刻んでいく。"},
        {SpeakerKind::Kuro,
         "「ねえ大雅……きみが隣にいてくれるだけで、夜の闇はこんなにも温かいんだね」"},
        {SpeakerKind::Taiga,
         "「それはぼくの台詞だよ、クロ。きみが呼んでくれたから、ここまで来られたんだ」"},
        {SpeakerKind::Haru,
         "「お兄ちゃん、お星さまがきらきら光ってるよ！　あの一番明るい星はなあに？」"},
        {SpeakerKind::Himeori,
         "「あれは春の<宵|よい>を告げる一等星ですよ、ハルちゃん」"},
        {SpeakerKind::Mashiro,
         "「まるで夜空のキャンバスに、銀色の絵の具を一滴落としたみたいですね」"},
        {SpeakerKind::Toya,
         "「見上げていると、時間がゆっくりと溶けていくような気がするよ」"},
        {SpeakerKind::Chiwa,
         "「さあ、もうすぐ到着だよ！　明かりのついた窓が見えてきたでしょう？」"},
        {SpeakerKind::Kuro,
         "「おやすみの前に、もうひとつだけ小さな<物語|ものがたり>を聞かせてあげようか」"},
        {SpeakerKind::Narration,
         "　扉を開けると、春の夜風と一緒にひとひらのさくらが部屋の中へ舞い込んだ。"},
    };
    static_assert(std::size(kSceneEntries) ==
                      static_cast<std::size_t>(vn::llm::kDefaultBatchSize),
                  "Tier-2 live SYSTEM test must exercise a full 40-line default batch");

    {
        Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        const std::uint32_t haru_sub = append_speaker_subroutine(body, "　ハル　");
        const std::uint32_t chiwa_sub = append_speaker_subroutine(body, "　千和　");
        const std::uint32_t taiga_sub = append_speaker_subroutine(body, "　大雅　");
        const std::uint32_t himeori_sub = append_speaker_subroutine(body, "　姫織　");
        const std::uint32_t mashiro_sub = append_speaker_subroutine(body, "　ましろ　");
        const std::uint32_t toya_sub = append_speaker_subroutine(body, "　十夜　");

        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        // Interleave non-dialogue asset strings to verify 0 leak to Gemini or TSV.
        for (const char* asset : kNonDialogueAssets) {
            append_hcb_push_string(body, asset);
        }
        for (const auto& entry : kSceneEntries) {
            switch (entry.speaker) {
            case SpeakerKind::Narration:
                append_hcb_push_string(body, entry.jp);
                break;
            case SpeakerKind::Kuro:
                append_spoken_line(body, kuro_sub, entry.jp);
                break;
            case SpeakerKind::Taiga:
                append_spoken_line(body, taiga_sub, entry.jp);
                break;
            case SpeakerKind::Haru:
                append_spoken_line(body, haru_sub, entry.jp);
                break;
            case SpeakerKind::Chiwa:
                append_spoken_line(body, chiwa_sub, entry.jp);
                break;
            case SpeakerKind::Himeori:
                append_spoken_line(body, himeori_sub, entry.jp);
                break;
            case SpeakerKind::Mashiro:
                append_spoken_line(body, mashiro_sub, entry.jp);
                break;
            case SpeakerKind::Toya:
                append_spoken_line(body, toya_sub, entry.jp);
                break;
            }
        }
        body.push_back(kReturnOp);

        Bytes hcb;
        append_hcb_u32(
            hcb, static_cast<std::uint32_t>(kScriptHeaderBytes + body.size()));
        hcb.insert(hcb.end(), body.begin(), body.end());
        write_file((game_dir / "Sakura.hcb").u8string(), hcb);
    }

    const std::string default_batch_arg = std::to_string(vn::llm::kDefaultBatchSize);

    const CapturedProcessResult extract_proc = run_process_captured(
        extract_exe,
        {"--dir", project_dir.u8string(), "--game-dir", game_dir.u8string()});
    ASSERT_EQ(extract_proc.exit_code, kSuccessExitCode)
        << "01_extract.exe failed:\n" << extract_proc.output;
    ASSERT_TRUE(fs::exists(script_out_dir / "extracted_text.json"));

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
    EXPECT_EQ(pass1.output.find("[ERROR]"), std::string::npos)
        << "Unexpected [ERROR] in Pass 1 output:\n" << pass1.output;
    EXPECT_LT(pass1.elapsed_seconds, kMaxBatchLatencySeconds)
        << "Batch latency approached/exceeded read timeout";

    const fs::path telemetry_file =
        script_out_dir / "last_gemini_translate" / tr::MODEL /
        "last_batch_telemetry.json";
    ASSERT_TRUE(fs::exists(telemetry_file))
        << "Missing batch telemetry file: " << telemetry_file.u8string();

    const bj::object telemetry = json_parse_file(telemetry_file.u8string()).as_object();
    const std::int64_t thought_tokens = telemetry.at("thought_tokens").as_int64();
    EXPECT_EQ(std::string(telemetry.at("model").as_string()), tr::MODEL);
    EXPECT_EQ(std::string(telemetry.at("thinking_level").as_string()),
              std::string(gemini::kDefaultThinkingLevel));
    EXPECT_EQ(telemetry.at("batch_lines").as_int64(), kExpectedBatchLines);
    EXPECT_GT(thought_tokens, kZeroThoughtTokens)
        << "gemini-4-carbon with thinkingLevel=MEDIUM must produce thought_tokens > 0";
    EXPECT_GE(thought_tokens, kMinExpectedBatchThoughtTokens)
        << "gemini-4-carbon reasoning depth fell below baseline floor on 40-line batch";
    EXPECT_NE(pass1.output.find("thoughts=" + std::to_string(thought_tokens)),
              std::string::npos)
        << "Expected thoughts=<N> telemetry in Pass 1 log:\n" << pass1.output;

    const fs::path cache_path = script_out_dir / "translation_cache_gemini.json";
    const fs::path tsv_path = game_dir / "translation_table.tsv";
    ASSERT_TRUE(fs::exists(cache_path));
    ASSERT_TRUE(fs::exists(tsv_path));

    const tr::Cache cache = tr::load_cache(cache_path.u8string());
    for (const char* asset : kNonDialogueAssets) {
        EXPECT_FALSE(cache.contains(asset)) << "Asset leaked into cache: " << asset;
    }

    log_info("[LIVE SAKURAMOYU ST] thought_tokens=" + std::to_string(thought_tokens) +
             " elapsed=" + std::to_string(pass1.elapsed_seconds) + "s");

    std::vector<std::string> scene_en;
    scene_en.reserve(std::size(kSceneEntries));
    for (std::size_t i = 0; i < std::size(kSceneEntries); ++i) {
        const std::string* ptr = cache.get(kSceneEntries[i].jp);
        ASSERT_NE(ptr, nullptr)
            << "Missing cached translation for line " << (i + kDisplayLineOffset);
        const std::string& en = *ptr;
        ASSERT_FALSE(en.empty())
            << "Empty translation for line " << (i + kDisplayLineOffset);

        EXPECT_EQ(jp_char_count(en), 0) << "Leaked Japanese characters in: " << en;
        EXPECT_EQ(en.find('['), std::string::npos) << "Leaked '[' markup in: " << en;
        EXPECT_EQ(en.find(']'), std::string::npos) << "Leaked ']' markup in: " << en;
        EXPECT_EQ(en.find('<'), std::string::npos) << "Leaked '<' ruby tag in: " << en;
        EXPECT_EQ(en.find('>'), std::string::npos) << "Leaked '>' ruby tag in: " << en;
        EXPECT_EQ(en.find('|'), std::string::npos) << "Leaked '|' ruby pipe in: " << en;
        for (const unsigned char ch : en) {
            EXPECT_LT(ch, kAsciiCeiling) << "Non-ASCII byte in English line: " << en;
        }
        scene_en.push_back(en);
    }
    ASSERT_EQ(scene_en.size(), std::size(kSceneEntries));

    EXPECT_NE(to_ascii_lower(scene_en[kKuroToTaigaSceneIdx]).find("taiga"),
              std::string::npos) << scene_en[kKuroToTaigaSceneIdx];
    EXPECT_NE(to_ascii_lower(scene_en[kTaigaEmphasisSceneIdx]).find("kuro"),
              std::string::npos) << scene_en[kTaigaEmphasisSceneIdx];
    EXPECT_TRUE(contains_any_substr(
        to_ascii_lower(scene_en[kHaruOniichanSceneIdx]),
        {"cherry", "sakura", "blossom"})) << scene_en[kHaruOniichanSceneIdx];
    const std::string low5 = to_ascii_lower(scene_en[kChiwaCastSceneIdx]);
    EXPECT_NE(low5.find("himeori"), std::string::npos) << scene_en[kChiwaCastSceneIdx];
    EXPECT_NE(low5.find("toya"), std::string::npos) << scene_en[kChiwaCastSceneIdx];
    EXPECT_NE(low5.find("taiga"), std::string::npos) << scene_en[kChiwaCastSceneIdx];
    const std::string low7 = to_ascii_lower(scene_en[kSolNachtSceneIdx]);
    EXPECT_NE(low7.find("sol"), std::string::npos) << scene_en[kSolNachtSceneIdx];
    EXPECT_NE(low7.find("nacht"), std::string::npos) << scene_en[kSolNachtSceneIdx];
    EXPECT_NE(to_ascii_lower(scene_en[kSakuraHaruSceneIdx]).find("haru"),
              std::string::npos) << scene_en[kSakuraHaruSceneIdx];
    EXPECT_NE(to_ascii_lower(scene_en[kHimeoriSenpaiSceneIdx]).find("taiga"),
              std::string::npos) << scene_en[kHimeoriSenpaiSceneIdx];
    EXPECT_NE(to_ascii_lower(scene_en[kToyaToMashiroSceneIdx]).find("mashiro"),
              std::string::npos) << scene_en[kToyaToMashiroSceneIdx];

    const Bytes pass1_cache_bytes = read_file(cache_path.u8string());
    const Bytes pass1_tsv_bytes = read_file(tsv_path.u8string());
    ASSERT_FALSE(pass1_tsv_bytes.empty());
    const std::string tsv_text(
        reinterpret_cast<const char*>(pass1_tsv_bytes.data()), pass1_tsv_bytes.size());

    for (const char* asset : kNonDialogueAssets) {
        EXPECT_EQ(tsv_text.find(asset), std::string::npos)
            << "Asset leaked into translation_table.tsv: " << asset;
    }

    std::size_t non_empty_rows = 0;
    std::size_t pos = 0;
    while (pos < tsv_text.size()) {
        const std::size_t nl = tsv_text.find('\n', pos);
        std::string row = tsv_text.substr(
            pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? tsv_text.size() : nl + kNewlineCharBytes;
        if (!row.empty() && row.back() == '\r') {
            row.pop_back();
        }
        if (row.empty()) {
            continue;
        }
        ++non_empty_rows;
        ASSERT_EQ(std::count(row.begin(), row.end(), '\t'), kExpectedTabsPerRow) << row;
        const Bytes row_cp932 = utf8_to_cp932_replace(row);
        const auto row_roundtrip = cp932_to_utf8_strict(row_cp932);
        ASSERT_TRUE(row_roundtrip.has_value()) << "Row failed CP932 decode: " << row;
        EXPECT_EQ(*row_roundtrip, row) << "Row lost characters in CP932 round-trip: " << row;
    }
    EXPECT_GE(non_empty_rows, std::size(kSceneEntries) + kSpeakerPlateCount);
    EXPECT_NE(tsv_text.find("クロ\tKuro\n"), std::string::npos);
    EXPECT_NE(tsv_text.find("ハル\tHaru\n"), std::string::npos);
    EXPECT_NE(tsv_text.find("千和\tChiwa\n"), std::string::npos);
    EXPECT_NE(tsv_text.find("大雅\tTaiga\n"), std::string::npos);
    EXPECT_NE(tsv_text.find("姫織\tHimeori\n"), std::string::npos);
    EXPECT_NE(tsv_text.find("ましろ\tMashiro\n"), std::string::npos);
    EXPECT_NE(tsv_text.find("十夜\tToya\n"), std::string::npos);
    EXPECT_NE(
        tsv_text.find(build_tsv::flatten(kSceneEntries[kNarrationRubySceneIdx].jp) +
                      "\t" + scene_en[kNarrationRubySceneIdx]),
        std::string::npos);

    const CapturedProcessResult pass2 = run_process_captured(
        translate_exe,
        {
            "--dir", project_dir.u8string(),
            "--game-dir", game_dir.u8string(),
            "--batch", default_batch_arg,
            "--max-batches", "1",
        });

    ASSERT_EQ(pass2.exit_code, kSuccessExitCode)
        << "02_translate.exe Pass 2 resume failed:\n" << pass2.output;
    EXPECT_EQ(pass2.output.find("[ERROR]"), std::string::npos)
        << "Unexpected [ERROR] in Pass 2 output:\n" << pass2.output;
    EXPECT_NE(pass2.output.find("uncached: 0"), std::string::npos) << pass2.output;
    EXPECT_NE(pass2.output.find("Everything is cached -- skipping API calls."),
              std::string::npos) << pass2.output;
    EXPECT_EQ(pass2.output.find("Tokens: in="), std::string::npos)
        << "Pass 2 resume unexpectedly invoked Gemini API:\n" << pass2.output;
    EXPECT_FALSE(fs::exists(telemetry_file))
        << "Pass 2 resume must make 0 API calls (no batch telemetry file written)";
    EXPECT_EQ(read_file(cache_path.u8string()), pass1_cache_bytes);
    EXPECT_EQ(read_file(tsv_path.u8string()), pass1_tsv_bytes);
}
