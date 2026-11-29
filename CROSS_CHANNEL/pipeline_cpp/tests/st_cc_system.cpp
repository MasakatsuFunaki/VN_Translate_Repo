// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// System tests executing the built CROSS_CHANNEL pipeline executables
// (`01_extract.exe`, `02_build_tsv.exe`, `02_translate.exe`) out-of-process in
// hermetic RAII sandboxes, validating full-corpus producer -> proxy_dll
// consumer parity and live `gemini-4-carbon` API pre-flight gates
// (`thinkingLevel = MEDIUM`, calibrated thought-token floor, lookahead pun
// fidelity, 40-line production-batch latency/CP932 cleanliness, and 0-call
// resume idempotency).
#include "common/util.h"
#include "extract/extractor.h"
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

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bj = boost::json;
namespace ex = crc::extract;
namespace fs = std::filesystem;
namespace tl = translator_logic;
namespace tr = crc::translate;
using namespace crc;

namespace {

constexpr char32_t kControlCharLimit = 0x20;
constexpr std::uint8_t kCarriageReturnByte = 0x0D;
constexpr int kExtractedJsonIndent = 1;
constexpr DWORD kLocalProcessTimeoutMs = 120000;
constexpr DWORD kLiveProcessTimeoutMs = 660000;
constexpr double kMaxAllowedBatchLatencySeconds = 600.0;
constexpr std::int64_t kMinCalibratedThoughtTokens = 64;
constexpr std::int64_t kDecimalRadix = 10;
constexpr std::int64_t kOffsetStride = 64;
constexpr std::size_t kExeCanarySliceUniqueLines = 5u;
constexpr std::size_t kFullBatchLineCount =
    static_cast<std::size_t>(tr::kDefaultBatchSize);
constexpr std::size_t kFullBatchLookaheadLines =
    static_cast<std::size_t>(tr::kDefaultContextAfterWindow);
constexpr std::size_t kCostTelemetryBufSize = 256u;

class ScopedTempDir {
public:
    ScopedTempDir() {
        static std::atomic<unsigned int> seq{0};
        const std::string name =
            "crc_st_system_" + std::to_string(++seq);
        dir_ = fs::temp_directory_path() / fs::u8path(name);
        std::error_code ec;
        fs::remove_all(dir_, ec);
        fs::create_directories(dir_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const fs::path& path() const { return dir_; }

private:
    fs::path dir_;
};

struct UniqueWinHandle {
    explicit UniqueWinHandle(HANDLE h = nullptr) noexcept : handle(h) {}
    ~UniqueWinHandle() {
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle);
        }
    }
    UniqueWinHandle(const UniqueWinHandle&) = delete;
    UniqueWinHandle& operator=(const UniqueWinHandle&) = delete;
    HANDLE handle = nullptr;
};

std::string ascii_lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool contains_smart_punctuation(const std::string& text) {
    std::size_t i = 0;
    while (i < text.size()) {
        const char32_t cp = utf8_next(text, i);
        if (cp == U'—' || cp == U'–' || cp == U'…' || cp == U'‘' ||
            cp == U'’' || cp == U'“' || cp == U'”' || cp == U'　') {
            return true;
        }
    }
    return false;
}

std::size_t count_percent_n(std::string_view s) {
    std::size_t count = 0;
    std::size_t pos = 0;
    while ((pos = s.find("%N", pos)) != std::string_view::npos) {
        ++count;
        pos += 2u;
    }
    return count;
}

std::wstring utf8_to_wide_test(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
        static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                          static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

fs::path locate_built_exe(std::string_view exe_name) {
    const fs::path exe_file = fs::u8path(std::string(exe_name));
    const fs::path staged = fs::u8path(std::string(CRC_PROJECT_DIR)) / "build" /
                            "install" / "bin" / exe_file;
    fs::path sibling;
    wchar_t module_buf[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, module_buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        const fs::path candidate =
            fs::path(module_buf).parent_path() / exe_file;
        if (fs::exists(candidate)) {
            sibling = candidate;
        }
    }
    if (fs::exists(staged)) {
        if (sibling.empty()) {
            return staged;
        }
        std::error_code ec1;
        std::error_code ec2;
        const auto staged_mtime = fs::last_write_time(staged, ec1);
        const auto sibling_mtime = fs::last_write_time(sibling, ec2);
        if (ec1 || ec2 || staged_mtime >= sibling_mtime) {
            return staged;
        }
    }
    if (!sibling.empty()) {
        return sibling;
    }
    return fs::u8path(std::string(CRC_PROJECT_DIR)) / "build" / "pipeline" /
           "Release" / exe_file;
}

DWORD run_process_and_wait(const fs::path& exe_path,
                           const std::wstring& args,
                           const fs::path& working_dir,
                           DWORD timeout_ms = kLiveProcessTimeoutMs) {
    std::wstring cmd_line = L"\"" + exe_path.wstring() + L"\" " + args;
    std::vector<wchar_t> mutable_cmd(cmd_line.begin(), cmd_line.end());
    mutable_cmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const std::wstring cwd_w = working_dir.wstring();

    const BOOL ok = ::CreateProcessW(
        exe_path.c_str(), mutable_cmd.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW, nullptr, cwd_w.c_str(), &si, &pi);
    if (!ok) {
        ADD_FAILURE() << "CreateProcessW failed for " << exe_path.u8string()
                      << " with Win32 error " << ::GetLastError();
        return static_cast<DWORD>(-1);
    }
    UniqueWinHandle proc_guard(pi.hProcess);
    UniqueWinHandle thread_guard(pi.hThread);

    const DWORD wait_rc = ::WaitForSingleObject(proc_guard.handle, timeout_ms);
    if (wait_rc != WAIT_OBJECT_0) {
        ::TerminateProcess(proc_guard.handle, 1);
        ADD_FAILURE() << exe_path.filename().u8string()
                      << " timed out after " << timeout_ms << " ms";
        return static_cast<DWORD>(-1);
    }

    DWORD exit_code = static_cast<DWORD>(-1);
    if (!::GetExitCodeProcess(proc_guard.handle, &exit_code)) {
        ADD_FAILURE() << "GetExitCodeProcess failed with Win32 error " << ::GetLastError();
        return static_cast<DWORD>(-1);
    }
    return exit_code;
}

std::optional<std::int64_t> parse_raw_log_thought_tokens(std::string_view log_bytes) {
    constexpr std::string_view kKey = "thought=";
    const std::size_t pos = log_bytes.find(kKey);
    if (pos == std::string_view::npos) {
        return std::nullopt;
    }
    std::size_t i = pos + kKey.size();
    std::int64_t val = 0;
    bool any_digit = false;
    while (i < log_bytes.size() &&
           std::isdigit(static_cast<unsigned char>(log_bytes[i]))) {
        any_digit = true;
        val = val * kDecimalRadix + (log_bytes[i] - '0');
        ++i;
    }
    return any_digit ? std::optional<std::int64_t>(val) : std::nullopt;
}

std::int64_t parse_kv_int64_in_header(std::string_view header, std::string_view key) {
    const std::size_t pos = header.find(key);
    if (pos == std::string_view::npos) {
        return 0;
    }
    std::size_t i = pos + key.size();
    std::int64_t val = 0;
    while (i < header.size() &&
           std::isdigit(static_cast<unsigned char>(header[i]))) {
        val = val * kDecimalRadix + (header[i] - '0');
        ++i;
    }
    return val;
}

tr::TokenUsage parse_raw_log_total_usage(std::string_view log_bytes) {
    constexpr std::string_view kMarker = "=== batch=";
    constexpr std::string_view kEndMarker = " ===";
    tr::TokenUsage usage;
    std::size_t pos = 0;
    while ((pos = log_bytes.find(kMarker, pos)) != std::string_view::npos) {
        const std::size_t line_end = log_bytes.find(kEndMarker, pos);
        if (line_end == std::string_view::npos) {
            break;
        }
        const std::string_view header =
            log_bytes.substr(pos, line_end - pos);
        ++usage.api_calls;
        usage.prompt_tokens += parse_kv_int64_in_header(header, " in=");
        usage.cached_tokens += parse_kv_int64_in_header(header, " cached=");
        usage.output_tokens += parse_kv_int64_in_header(header, " out=");
        usage.thought_tokens += parse_kv_int64_in_header(header, " thought=");
        pos = line_end + kEndMarker.size();
    }
    return usage;
}

}  // namespace

// Spawns the built `02_build_tsv.exe` binary in an isolated sandbox over a
// read-only copy of the workspace corpus, verifying Speaker Gate pass,
// offset-aligned `translated_text.json`, LF-only staged & deployed
// `translations.tsv`, full-corpus real `proxy_dll` (`translator_logic`)
// consumer lookup parity, and `--rebuild-table` idempotence.
TEST(BuildTsvExe, PackagedOfflineBuildMatchesRealProxyConsumerOnFullCorpus) {
    const fs::path exe_path = locate_built_exe("02_build_tsv.exe");
    ASSERT_TRUE(fs::exists(exe_path))
        << "Built 02_build_tsv.exe not found at " << exe_path.u8string();

    const fs::path project_root = fs::u8path(std::string(CRC_PROJECT_DIR));
    const fs::path src_extracted = project_root / "script_output" / "extracted_text.json";
    const fs::path src_cache = project_root / "script_output" / "translation_cache_gemini.json";
    if (!fs::exists(src_extracted) || !fs::exists(src_cache)) {
        GTEST_SKIP() << "Optional local corpus absent on clean runner (missing "
                     << (!fs::exists(src_extracted) ? src_extracted.u8string()
                                                    : src_cache.u8string())
                     << ")";
    }

    ScopedTempDir sandbox;
    const fs::path sandbox_out = sandbox.path() / "script_output";
    const fs::path sandbox_game = sandbox.path() / "game_install";
    fs::create_directories(sandbox_out);
    fs::create_directories(sandbox_game);
    fs::copy_file(src_extracted, sandbox_out / "extracted_text.json");
    fs::copy_file(src_cache, sandbox_out / "translation_cache_gemini.json");

    const fs::path out_tsv = sandbox.path() / "staged" / "translations.tsv";
    const std::wstring build_args =
        L"--dir \"" + utf8_to_wide_test(sandbox.path().u8string()) +
        L"\" --game-dir \"" + utf8_to_wide_test(sandbox_game.u8string()) +
        L"\" --out \"" + utf8_to_wide_test(out_tsv.u8string()) + L"\"";
    ASSERT_EQ(run_process_and_wait(exe_path, build_args, sandbox.path(), kLocalProcessTimeoutMs),
              0u);

    const fs::path translated_path = sandbox_out / "translated_text.json";
    const fs::path deployed_tsv = sandbox_game / "translations.tsv";
    ASSERT_TRUE(fs::exists(translated_path));
    ASSERT_TRUE(fs::exists(out_tsv));
    ASSERT_TRUE(fs::exists(deployed_tsv));

    const Bytes raw_tsv = read_file(out_tsv.u8string());
    ASSERT_FALSE(raw_tsv.empty());
    EXPECT_EQ(read_file(deployed_tsv.u8string()), raw_tsv);
    for (const std::uint8_t b : raw_tsv) {
        EXPECT_NE(b, kCarriageReturnByte);
    }

    // Verify full-corpus structural parity between extracted_text.json and
    // translated_text.json without hardcoding brittle row counts.
    const bj::value extracted_doc = json_parse_file(src_extracted.u8string());
    const bj::value translated_doc = json_parse_file(translated_path.u8string());
    const bj::array& extracted_strings =
        extracted_doc.as_object().at("sn.bin").as_object().at("strings").as_array();
    const bj::array& translated_strings =
        translated_doc.as_object().at("sn.bin").as_object().at("strings").as_array();
    ASSERT_FALSE(extracted_strings.empty());
    ASSERT_EQ(translated_strings.size(), extracted_strings.size());

    std::set<std::int64_t> offsets;
    std::size_t dup_offsets = 0;
    std::size_t offset_mismatches = 0;
    std::size_t ctrl_bytes = 0;
    std::size_t non_cp932_keys = 0;
    std::size_t non_cp932_values = 0;
    std::size_t smart_punct = 0;
    std::size_t jp_leaks = 0;
    std::size_t broken_percent_n = 0;

    std::unordered_set<std::string> seen_utf8_keys;
    std::unordered_set<std::string> passthrough_symbol_cp932_keys;
    std::unordered_map<std::string, std::string> expected_cp932_map;
    for (std::size_t i = 0; i < translated_strings.size(); ++i) {
        const bj::object& ex_row = extracted_strings[i].as_object();
        const bj::object& tr_row = translated_strings[i].as_object();
        const std::int64_t offset = tr_row.at("offset").as_int64();
        if (offset != ex_row.at("offset").as_int64()) {
            ++offset_mismatches;
        }
        if (!offsets.insert(offset).second) {
            ++dup_offsets;
        }

        const std::string jp(tr_row.at("text").as_string());
        const std::string en(tr_row.at("translated").as_string());

        std::size_t k = 0;
        while (k < jp.size()) {
            const char32_t cp = utf8_next(jp, k);
            if (cp < kControlCharLimit && cp != '\r' && cp != '\n' && cp != '\t') {
                ++ctrl_bytes;
                break;
            }
        }
        if (!utf8_to_cp932_strict(jp).has_value()) {
            ++non_cp932_keys;
        }

        if (jp.empty() || en.empty() || en == jp) {
            if (!jp.empty() && !tr::has_real_japanese(jp)) {
                passthrough_symbol_cp932_keys.insert(tl::Utf8ToCp932(jp));
            }
            continue;
        }
        if (!utf8_to_cp932_strict(en).has_value()) {
            ++non_cp932_values;
        }
        if (contains_smart_punctuation(en)) {
            ++smart_punct;
        }
        if (tr::has_real_japanese(en)) {
            ++jp_leaks;
        }
        if (jp.find("%N") != std::string::npos &&
            count_percent_n(en) != count_percent_n(jp)) {
            ++broken_percent_n;
        }

        seen_utf8_keys.insert(jp);
        expected_cp932_map[tl::Utf8ToCp932(jp)] = en;
    }

    for (const auto& [jp_name, en_name] : tr::name_translations_ordered()) {
        if (!jp_name.empty() && !en_name.empty() && jp_name != en_name &&
            seen_utf8_keys.count(jp_name) == 0) {
            expected_cp932_map[tl::Utf8ToCp932(jp_name)] = en_name;
        }
    }

    EXPECT_EQ(offset_mismatches, 0u);
    EXPECT_EQ(dup_offsets, 0u);
    EXPECT_EQ(ctrl_bytes, 0u);
    EXPECT_EQ(non_cp932_keys, 0u);
    EXPECT_EQ(non_cp932_values, 0u);
    EXPECT_EQ(smart_punct, 0u);
    EXPECT_EQ(jp_leaks, 0u);
    EXPECT_EQ(broken_percent_n, 0u);
    EXPECT_GE(translated_strings[0].as_object().at("offset").as_int64(),
              static_cast<std::int64_t>(ex::GAME_START_OFFSET));

    // Sweep EVERY translated row, glossary entry, and deterministic symbol-only
    // ASCII normalization through the real proxy_dll consumer.
    tl::TranslationMap consumer_map;
    ASSERT_TRUE(tl::LoadTsvFile(out_tsv.u8string(), consumer_map));
    ASSERT_GE(consumer_map.size(), expected_cp932_map.size());
    std::size_t consumer_mismatches = 0;
    for (const auto& [cp932_key, expected_en] : expected_cp932_map) {
        const std::string* got = tl::LookupWithStrippedPrefix(consumer_map, cp932_key);
        if (got == nullptr || *got != expected_en) {
            ++consumer_mismatches;
        }
    }
    EXPECT_EQ(consumer_mismatches, 0u);

    auto is_printable_7bit_ascii = [](std::string_view s) {
        bool has_visible = false;
        for (const char ch : s) {
            const auto b = static_cast<unsigned char>(ch);
            if ((b < 0x20 && ch != '\r' && ch != '\n') || b > 0x7E) {
                return false;
            }
            if (b >= 0x21) {
                has_visible = true;
            }
        }
        return has_visible;
    };

    std::size_t extra_symbol_rows = 0;
    std::size_t invalid_extra_rows = 0;
    for (const auto& [cp932_key, en_val] : consumer_map) {
        if (expected_cp932_map.count(cp932_key) != 0) {
            continue;
        }
        ++extra_symbol_rows;
        if (passthrough_symbol_cp932_keys.count(cp932_key) == 0 ||
            en_val == cp932_key || !is_printable_7bit_ascii(en_val)) {
            ++invalid_extra_rows;
        }
    }
    EXPECT_GT(extra_symbol_rows, 0u);
    EXPECT_EQ(invalid_extra_rows, 0u);

    // Pin a real-corpus symbol-only passthrough normalization sample.
    const std::string* ellipsis_hit =
        tl::LookupWithStrippedPrefix(consumer_map, tl::Utf8ToCp932("「…………」"));
    ASSERT_NE(ellipsis_hit, nullptr);
    EXPECT_EQ(*ellipsis_hit, "\"......\"");

    // `--rebuild-table` from the generated translated_text.json is byte-identical.
    const fs::path rebuilt_tsv = sandbox.path() / "staged" / "rebuilt.tsv";
    const std::wstring rebuild_args =
        L"--rebuild-table --dir \"" + utf8_to_wide_test(sandbox.path().u8string()) +
        L"\" --game-dir \"" + utf8_to_wide_test(sandbox_game.u8string()) +
        L"\" --out \"" + utf8_to_wide_test(rebuilt_tsv.u8string()) + L"\"";
    ASSERT_EQ(run_process_and_wait(exe_path, rebuild_args, sandbox.path(), kLocalProcessTimeoutMs),
              0u);
    EXPECT_EQ(read_file(rebuilt_tsv.u8string()), raw_tsv);
}

// Spawns the built `01_extract.exe` against an optional local retail game
// install (`VN_GAME_DIR\data\sn.bin`) in an isolated sandbox, verifying
// Speaker Gate compliance and byte-exact reproduction of `extracted_text.json`.
TEST(ExtractExe, LiveGameDirSnBinReproducesReferenceCorpus) {
    wchar_t* raw_env = nullptr;
    std::size_t env_len = 0;
    if (::_wdupenv_s(&raw_env, &env_len, L"VN_GAME_DIR") != 0 || raw_env == nullptr) {
        GTEST_SKIP() << "Optional external game directory not set (VN_GAME_DIR)";
    }
    const std::wstring game_dir_w(raw_env);
    std::free(raw_env);
    if (game_dir_w.empty()) {
        GTEST_SKIP() << "Optional external game directory is empty (VN_GAME_DIR)";
    }

    const fs::path exe_path = locate_built_exe("01_extract.exe");
    ASSERT_TRUE(fs::exists(exe_path))
        << "Built 01_extract.exe not found at " << exe_path.u8string();

    const fs::path sn_bin_path = fs::path(game_dir_w) / "data" / "sn.bin";
    ASSERT_TRUE(fs::exists(sn_bin_path))
        << "VN_GAME_DIR is set, so data\\sn.bin must exist at " << sn_bin_path.u8string();

    ScopedTempDir sandbox;
    const std::wstring args =
        L"--dir \"" + utf8_to_wide_test(sandbox.path().u8string()) +
        L"\" --game-dir \"" + game_dir_w + L"\"";
    ASSERT_EQ(run_process_and_wait(exe_path, args, sandbox.path(), kLocalProcessTimeoutMs), 0u);

    const fs::path scratch_extracted = sandbox.path() / "script_output" / "extracted_text.json";
    ASSERT_TRUE(fs::exists(scratch_extracted));
    const bj::value extracted = json_parse_file(scratch_extracted.u8string());
    ASSERT_TRUE(extracted.is_object());
    const bj::array& strings =
        extracted.as_object().at("sn.bin").as_object().at("strings").as_array();
    EXPECT_FALSE(strings.empty());

    const tr::SpeakerCheckReport gate = tr::run_speaker_checks(extracted.as_object());
    EXPECT_TRUE(gate.passed) << gate.reason;

    const fs::path ref_extracted =
        fs::u8path(std::string(CRC_PROJECT_DIR)) / "script_output" / "extracted_text.json";
    if (fs::exists(ref_extracted)) {
        EXPECT_EQ(read_file(scratch_extracted.u8string()),
                  read_file(ref_extracted.u8string()));
    }
}

// Spawns the built `02_translate.exe` binary in an isolated temp directory
// against live `gemini-4-carbon` (`--max-batches 1`, default `thinkingLevel = MEDIUM`),
// verifying calibrated `thought_tokens >= 64` in `gemini_raw_answers.log`, `%N`
// engine line-break preservation, `<context_after>` `サメ肌` sharkskin pun
// resolution, strict CP932 TSV output, and real `proxy_dll` consumer loading.
TEST(LiveGeminiApi, BuiltTranslateExeEndToEndProducesVerifiedTsvWithActiveThinking) {
    const std::string api_key = tr::GeminiClient::resolve_gemini_api_key();
    if (api_key.empty()) {
        const char* ci_env = std::getenv("GITHUB_ACTIONS");
        if (ci_env != nullptr && std::string_view(ci_env) == "true") {
            GTEST_SKIP() << "GEMINI_API_KEY absent on GitHub Actions release runner";
        }
        FAIL() << "GEMINI_API_KEY is missing locally; real-API SYSTEM tests must "
                  "fail loudly rather than silently skipping.";
    }

    const fs::path exe_path = locate_built_exe("02_translate.exe");
    ASSERT_TRUE(fs::exists(exe_path))
        << "Built 02_translate.exe not found at " << exe_path.u8string();

    const std::size_t glossary_size = tr::name_translations_ordered().size();

    ScopedTempDir sandbox;
    const fs::path script_out = sandbox.path() / "script_output";
    fs::create_directories(script_out);

    bj::array strings;
    std::int64_t offset = static_cast<std::int64_t>(ex::GAME_START_OFFSET);
    constexpr const char* kCoverageJp = "「今、何時だ？」";
    for (const auto& [jp_speaker, en_speaker] : tr::name_translations_ordered()) {
        (void)en_speaker;
        strings.push_back(bj::object{
            {"offset", offset},
            {"type", "dialogue"},
            {"speaker", jp_speaker},
            {"text", kCoverageJp},
        });
        offset += kOffsetStride;
    }
    constexpr const char* kRankPercentNJp = "第一位『謎』22回%N第二位『衝撃』19回";
    constexpr const char* kPunJp = "ザラッとした感触。ひどいサメ肌。";
    constexpr const char* kFollowJp = "どういうお手入れしてるんだ？";
    constexpr const char* kSharkJp = "巨大なサメが、そこに口を開いていた。";
    strings.push_back(bj::object{
        {"offset", offset}, {"type", "narration"}, {"speaker", ""}, {"text", kRankPercentNJp}});
    offset += kOffsetStride;
    strings.push_back(bj::object{
        {"offset", offset}, {"type", "narration"}, {"speaker", ""}, {"text", kPunJp}});
    offset += kOffsetStride;
    strings.push_back(bj::object{
        {"offset", offset}, {"type", "narration"}, {"speaker", ""}, {"text", kFollowJp}});
    offset += kOffsetStride;
    strings.push_back(bj::object{
        {"offset", offset}, {"type", "narration"}, {"speaker", ""}, {"text", kSharkJp}});

    bj::object root;
    root["sn.bin"] = bj::object{{"strings", std::move(strings)}};
    const fs::path extracted_path = script_out / "extracted_text.json";
    write_file_text(extracted_path.u8string(), json_pretty(bj::value(root), kExtractedJsonIndent));

    const fs::path out_tsv = sandbox.path() / "build" / "install" / "game" / "translations.tsv";
    const std::wstring args =
        L"--dir \"" + utf8_to_wide_test(sandbox.path().u8string()) +
        L"\" --max-batches 1 --batch 10 --build-partial-tsv --out \"" +
        utf8_to_wide_test(out_tsv.u8string()) + L"\"";

    const auto exe_t0 = std::chrono::steady_clock::now();
    ASSERT_EQ(run_process_and_wait(exe_path, args, sandbox.path()), 0u);
    const auto exe_t1 = std::chrono::steady_clock::now();
    const double exe_latency_s =
        std::chrono::duration<double>(exe_t1 - exe_t0).count();
    EXPECT_LT(exe_latency_s, kMaxAllowedBatchLatencySeconds)
        << "02_translate.exe exceeded read-timeout ceiling: " << exe_latency_s << "s";

    const fs::path raw_log = script_out / "gemini_raw_answers.log";
    ASSERT_TRUE(fs::exists(raw_log));
    const Bytes raw_log_bytes = read_file(raw_log.u8string());
    const std::string raw_log_str(
        reinterpret_cast<const char*>(raw_log_bytes.data()), raw_log_bytes.size());
    const auto logged_thoughts = parse_raw_log_thought_tokens(raw_log_str);
    ASSERT_TRUE(logged_thoughts.has_value()) << "Missing thought= in raw log:\n" << raw_log_str;
    EXPECT_GE(*logged_thoughts, kMinCalibratedThoughtTokens)
        << "02_translate.exe ran below calibrated MEDIUM thought-token floor! Raw log:\n"
        << raw_log_str;

    const fs::path cache_path = script_out / "translation_cache_gemini.json";
    ASSERT_TRUE(fs::exists(cache_path));
    const tr::Cache cache = tr::load_cache(cache_path.u8string());
    EXPECT_EQ(cache.size(), glossary_size + kExeCanarySliceUniqueLines);
    const std::string* rank_en = cache.get(kRankPercentNJp);
    ASSERT_NE(rank_en, nullptr);
    EXPECT_NE(rank_en->find("%N"), std::string::npos)
        << "Expected %N engine line break preserved by 02_translate.exe, got: " << *rank_en;

    const std::string* pun_en = cache.get(kPunJp);
    ASSERT_NE(pun_en, nullptr);
    log_info("[LiveGeminiApi.Exe] thought_tokens=" +
             std::to_string(*logged_thoughts) +
             " | pct_n=" + *rank_en +
             " | samehada=" + *pun_en);
    EXPECT_NE(ascii_lower(*pun_en).find("shark"), std::string::npos)
        << "Expected 02_translate.exe default MEDIUM thinking to preserve 'sharkskin' pun, got: "
        << *pun_en;

    ASSERT_TRUE(fs::exists(script_out / "translated_text.json"));
    ASSERT_TRUE(fs::exists(out_tsv));
    const Bytes tsv_bytes = read_file(out_tsv.u8string());
    EXPECT_GT(tsv_bytes.size(), 0u);
    EXPECT_TRUE(utf8_to_cp932_strict(
                    std::string(reinterpret_cast<const char*>(tsv_bytes.data()), tsv_bytes.size()))
                    .has_value());

    tl::TranslationMap consumer_map;
    ASSERT_TRUE(tl::LoadTsvFile(out_tsv.u8string(), consumer_map));
    const std::string* consumer_rank =
        tl::LookupWithStrippedPrefix(consumer_map, tl::Utf8ToCp932(kRankPercentNJp));
    ASSERT_NE(consumer_rank, nullptr);
    EXPECT_EQ(*consumer_rank, *rank_en);
    const std::string* consumer_pun =
        tl::LookupWithStrippedPrefix(consumer_map, tl::Utf8ToCp932(kPunJp));
    ASSERT_NE(consumer_pun, nullptr);
    EXPECT_EQ(*consumer_pun, *pun_en);
}

// Exercises a real production-sized 40-line contiguous slice from
// `CROSS_CHANNEL/script_output/extracted_text.json` (+ 15 real upcoming lines
// for `<context_after>`) through `02_translate.exe --batch 40 --max-batches 1`
// against live `gemini-4-carbon` (`thinkingLevel = MEDIUM`), asserting active
// thinking, 40/40 cached lines, 100% strict CP932 encodability, real
// `proxy_dll` consumer TSV loading, and 0-call resume idempotency on Run 2.
TEST(LiveGeminiApi, FullBatchSize40RealCorpusSliceAndResumeIdempotency) {
    const std::string api_key = tr::GeminiClient::resolve_gemini_api_key();
    if (api_key.empty()) {
        const char* ci_env = std::getenv("GITHUB_ACTIONS");
        if (ci_env != nullptr && std::string_view(ci_env) == "true") {
            GTEST_SKIP() << "GEMINI_API_KEY absent on GitHub Actions release runner";
        }
        FAIL() << "GEMINI_API_KEY is missing locally; real-API SYSTEM tests must "
                  "fail loudly rather than silently skipping.";
    }

    const fs::path exe_path = locate_built_exe("02_translate.exe");
    ASSERT_TRUE(fs::exists(exe_path))
        << "Built 02_translate.exe not found at " << exe_path.u8string();

    const fs::path ref_extracted_path =
        fs::u8path(std::string(CRC_PROJECT_DIR)) / "script_output" / "extracted_text.json";
    ASSERT_TRUE(fs::exists(ref_extracted_path))
        << "Reference extracted_text.json missing at " << ref_extracted_path.u8string();

    const std::size_t glossary_size = tr::name_translations_ordered().size();

    const bj::value ref_doc = json_parse_file(ref_extracted_path.u8string());
    const bj::array& ref_strings =
        ref_doc.as_object().at("sn.bin").as_object().at("strings").as_array();
    ASSERT_GT(ref_strings.size(), kFullBatchLineCount + kFullBatchLookaheadLines);

    bj::array sliced_strings;
    std::unordered_set<std::string> target_batch_jps;
    std::vector<std::string> lookahead_only_jps;
    std::unordered_set<std::string> lookahead_seen;
    std::string shared_dialogue_jp;
    std::int64_t last_offset = static_cast<std::int64_t>(ex::GAME_START_OFFSET);
    std::size_t lookahead_collected = 0;

    for (const bj::value& item : ref_strings) {
        const bj::object& row = item.as_object();
        const std::string jp(row.at("text").as_string());
        const std::string type(row.at("type").as_string());
        last_offset = row.at("offset").as_int64();

        if (target_batch_jps.size() < kFullBatchLineCount) {
            sliced_strings.push_back(row);
            if (tr::needs_translation(jp)) {
                target_batch_jps.insert(jp);
                if (shared_dialogue_jp.empty() && type == "dialogue") {
                    shared_dialogue_jp = jp;
                }
            }
            continue;
        }

        if (lookahead_collected < kFullBatchLookaheadLines) {
            sliced_strings.push_back(row);
            if (tr::needs_translation(jp)) {
                ++lookahead_collected;
                if (target_batch_jps.count(jp) == 0 &&
                    lookahead_seen.insert(jp).second) {
                    lookahead_only_jps.push_back(jp);
                }
            }
            continue;
        }
        break;
    }

    ASSERT_EQ(target_batch_jps.size(), kFullBatchLineCount);
    ASSERT_EQ(lookahead_collected, kFullBatchLookaheadLines);
    ASSERT_FALSE(shared_dialogue_jp.empty());

    // Append speaker-coverage rows sharing `shared_dialogue_jp` (already one
    // of the 40 target JP keys) so the 5-check Speaker Gate passes with 0 extra
    // unique JP lines and without polluting the `<context_after>` window.
    std::int64_t tail_offset = last_offset + kOffsetStride;
    for (const auto& [jp_speaker, en_speaker] : tr::name_translations_ordered()) {
        (void)en_speaker;
        sliced_strings.push_back(bj::object{
            {"offset", tail_offset},
            {"type", "dialogue"},
            {"speaker", jp_speaker},
            {"text", shared_dialogue_jp},
        });
        tail_offset += kOffsetStride;
    }

    ScopedTempDir sandbox;
    const fs::path script_out = sandbox.path() / "script_output";
    fs::create_directories(script_out);

    bj::object sandbox_root;
    sandbox_root["sn.bin"] = bj::object{{"strings", std::move(sliced_strings)}};
    const fs::path extracted_path = script_out / "extracted_text.json";
    write_file_text(extracted_path.u8string(),
                    json_pretty(bj::value(sandbox_root), kExtractedJsonIndent));

    // Pre-seed glossary + lookahead-only lines so `<sandbox>` has exact 40
    // uncached unique lines on Run 1 and 0 uncached lines on Run 2.
    const fs::path cache_path = script_out / "translation_cache_gemini.json";
    tr::Cache initial_cache;
    for (const auto& [jp_name, en_name] : tr::name_translations_ordered()) {
        initial_cache.set_default(jp_name, en_name);
    }
    for (std::size_t i = 0; i < lookahead_only_jps.size(); ++i) {
        initial_cache.set(lookahead_only_jps[i],
                          "Lookahead context line " + std::to_string(i + 1u) + ".");
    }
    tr::save_cache(initial_cache, cache_path.u8string());

    const fs::path out_tsv =
        sandbox.path() / "build" / "install" / "game" / "translations.tsv";
    const std::wstring batch_arg = std::to_wstring(tr::kDefaultBatchSize);
    const std::wstring run1_args =
        L"--dir \"" + utf8_to_wide_test(sandbox.path().u8string()) +
        L"\" --batch " + batch_arg +
        L" --max-batches 1 --build-partial-tsv --out \"" +
        utf8_to_wide_test(out_tsv.u8string()) + L"\"";

    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_EQ(run_process_and_wait(exe_path, run1_args, sandbox.path()), 0u);
    const auto t1 = std::chrono::steady_clock::now();
    const double latency_s =
        std::chrono::duration<double>(t1 - t0).count();
    EXPECT_LT(latency_s, kMaxAllowedBatchLatencySeconds)
        << "40-line Pass 1 exceeded read-timeout ceiling: " << latency_s << "s";

    const fs::path raw_log_path = script_out / "gemini_raw_answers.log";
    ASSERT_TRUE(fs::exists(raw_log_path));
    const Bytes raw_log_after_run1 = read_file(raw_log_path.u8string());
    const std::string raw_log_str(
        reinterpret_cast<const char*>(raw_log_after_run1.data()),
        raw_log_after_run1.size());
    const tr::TokenUsage usage = parse_raw_log_total_usage(raw_log_str);
    EXPECT_GE(usage.api_calls, 1);
    EXPECT_GE(usage.thought_tokens, kMinCalibratedThoughtTokens)
        << "40-line batch ran below calibrated MEDIUM thought-token floor! Raw log:\n"
        << raw_log_str;

    ASSERT_TRUE(fs::exists(cache_path));
    const Bytes cache_bytes_after_run1 = read_file(cache_path.u8string());
    const tr::Cache cache_after_run1 = tr::load_cache(cache_path.u8string());

    std::size_t cached_target_count = 0;
    for (const std::string& jp : target_batch_jps) {
        if (cache_after_run1.contains(jp)) {
            ++cached_target_count;
        }
    }
    EXPECT_EQ(cached_target_count, kFullBatchLineCount);

    ASSERT_GE(cache_after_run1.size(), glossary_size + kFullBatchLineCount);
    for (const auto& [jp, en] : cache_after_run1.items()) {
        EXPECT_TRUE(utf8_to_cp932_strict(en).has_value())
            << "Non-CP932 cached English value for JP=" << jp << " EN=" << en;
        EXPECT_FALSE(tr::is_failed_entry(jp, en))
            << "Failed/echoed entry in cache: " << jp << " -> " << en;
    }

    ASSERT_TRUE(fs::exists(script_out / "translated_text.json"));
    ASSERT_TRUE(fs::exists(out_tsv));
    tl::TranslationMap consumer_map;
    ASSERT_TRUE(tl::LoadTsvFile(out_tsv.u8string(), consumer_map));
    for (const std::string& jp : target_batch_jps) {
        const std::string* cached_en = cache_after_run1.get(jp);
        ASSERT_NE(cached_en, nullptr);
        const std::string* consumer_en =
            tl::LookupWithStrippedPrefix(consumer_map, tl::Utf8ToCp932(jp));
        ASSERT_NE(consumer_en, nullptr) << "Missing target line in TSV: " << jp;
        EXPECT_EQ(*consumer_en, *cached_en);
    }

    const double cost_usd =
        tr::estimate_cost_usd(usage, std::string(tr::kDefaultModel));
    const double cost_eur =
        tr::estimate_cost_eur(usage, std::string(tr::kDefaultModel));
    char summary_buf[kCostTelemetryBufSize];
    std::snprintf(
        summary_buf, sizeof(summary_buf),
        "[LiveGeminiApi.Batch40] calls=%lld prompt=%lld cached=%lld out=%lld "
        "thought=%lld | cached_lines=%zu/%zu | latency=%.2fs | "
        "cost=$%.4f (EUR %.4f)",
        static_cast<long long>(usage.api_calls),
        static_cast<long long>(usage.prompt_tokens),
        static_cast<long long>(usage.cached_tokens),
        static_cast<long long>(usage.output_tokens),
        static_cast<long long>(usage.thought_tokens),
        cached_target_count,
        kFullBatchLineCount,
        latency_s,
        cost_usd,
        cost_eur);
    log_info(summary_buf);

    // Run 2 on the exact same sandbox: all 40 unique lines are already cached,
    // so resume idempotency must make 0 API calls and leave cache & raw log intact.
    const std::wstring run2_args =
        L"--dir \"" + utf8_to_wide_test(sandbox.path().u8string()) +
        L"\" --batch " + batch_arg + L" --max-batches 1";
    ASSERT_EQ(run_process_and_wait(exe_path, run2_args, sandbox.path()), 0u);

    EXPECT_EQ(read_file(raw_log_path.u8string()), raw_log_after_run1);
    EXPECT_EQ(read_file(cache_path.u8string()), cache_bytes_after_run1);
}
