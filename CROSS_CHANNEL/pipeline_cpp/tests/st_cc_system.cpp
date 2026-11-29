// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// System tests validating local extraction, narrative-CG outputs, and live
// end-to-end `gemini-4-carbon` API + `02_translate.exe` subprocess gates
// (enforcing active `thoughtsTokenCount > 0` and lookahead wordplay fidelity
// before any full-novel translation run can spend credits).
#include "cg/cg_pipeline.h"
#include "cg/image.h"
#include "common/util.h"
#include "extract/extractor.h"
#include "translate/gemini_client.h"
#include "translate/glossary.h"
#include "translate/translate_core.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <algorithm>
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
#include <unordered_set>
#include <vector>

namespace bj = boost::json;
namespace cg = crc::cg;
namespace ex = crc::extract;
namespace fs = std::filesystem;
namespace tr = crc::translate;
using namespace crc;

namespace {

constexpr const char* kOpenQuote = "「";
constexpr char32_t kControlCharLimit = 0x20;
constexpr std::size_t kMaxSpeakerCodepoints = 20;
constexpr std::size_t kExpectedTotalExtractedEntries = 53635u;
constexpr std::size_t kExpectedDialogueEntries = 28787u;
constexpr std::size_t kExpectedNarrationEntries = 24848u;
constexpr int kExtractedJsonIndent = 1;
constexpr int kBuildSuccessExitCode = 0;
constexpr int kRgbChannels = 3;
constexpr int kCanvasWidth = 1280;
constexpr int kCanvasHeight = 720;
constexpr std::uint8_t kSampleRed = 1;
constexpr std::uint8_t kSampleGreen = 2;
constexpr std::uint8_t kSampleBlue = 3;
constexpr std::size_t kBmpHeaderBytes = 54u;
constexpr int kCachedIndexIndent = 2;
constexpr std::size_t kExpectedIndexTupleSize = 3u;
constexpr std::size_t kIndexPathSlot = 2u;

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

cg::Image solid(int w, int h, cg::Rgb c) {
    cg::Image img;
    img.width = w;
    img.height = h;
    img.rgb.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * kRgbChannels);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            for (int k = 0; k < kRgbChannels; ++k) {
                img.px(x, y)[k] = c[static_cast<std::size_t>(k)];
            }
        }
    }
    return img;
}

}  // namespace

TEST(Extract, DeployedExtractedJsonInvariants) {
    const fs::path p =
        fs::u8path(std::string(CRC_PROJECT_DIR)) / "script_output" / "extracted_text.json";
    if (!fs::exists(p)) {
        GTEST_SKIP() << "extracted_text.json not present at " << p.u8string();
    }

    const bj::value root = json_parse_file(p.u8string());
    ASSERT_TRUE(root.is_object());
    ASSERT_TRUE(root.get_object().if_contains("sn.bin"));
    const auto& block = root.get_object().at("sn.bin").get_object();
    ASSERT_TRUE(block.if_contains("strings"));
    const auto& strings = block.at("strings").get_array();
    ASSERT_EQ(strings.size(), kExpectedTotalExtractedEntries);
    for (const char* k : {"offset", "type", "speaker", "text"}) {
        EXPECT_TRUE(strings[0].get_object().if_contains(k)) << k;
    }

    std::set<std::int64_t> offsets;
    std::size_t dialogue_count = 0;
    std::size_t narration_count = 0;
    std::size_t ctrl = 0;
    std::size_t dup = 0;
    std::size_t not_cp932 = 0;
    std::size_t bad_speaker = 0;
    for (const auto& sv : strings) {
        const auto& s = sv.get_object();
        const std::string type(s.at("type").get_string());
        const std::string text(s.at("text").get_string());
        const std::string speaker(s.at("speaker").get_string());

        if (type == "dialogue") {
            ++dialogue_count;
        } else if (type == "narration") {
            ++narration_count;
        }

        if (!offsets.insert(s.at("offset").get_int64()).second) {
            ++dup;
        }

        std::size_t i = 0;
        while (i < text.size()) {
            const char32_t cp = utf8_next(text, i);
            if (cp < kControlCharLimit && cp != '\r' && cp != '\n' && cp != '\t') {
                ++ctrl;
                break;
            }
        }
        if (!utf8_to_cp932_strict(text)) {
            ++not_cp932;
        }

        std::size_t sp_len = 0;
        std::size_t j = 0;
        while (j < speaker.size()) {
            utf8_next(speaker, j);
            ++sp_len;
        }
        if (!speaker.empty() &&
            (speaker.find(kOpenQuote) != std::string::npos || sp_len > kMaxSpeakerCodepoints)) {
            ++bad_speaker;
        }
    }
    EXPECT_EQ(dialogue_count, kExpectedDialogueEntries);
    EXPECT_EQ(narration_count, kExpectedNarrationEntries);
    EXPECT_EQ(ctrl, 0u) << "entries with control bytes in text";
    EXPECT_EQ(dup, 0u) << "duplicate offsets";
    EXPECT_EQ(not_cp932, 0u) << "keys that do not encode to CP932";
    EXPECT_EQ(bad_speaker, 0u) << "speaker fields holding dialogue, not a bare name";

    EXPECT_GE(strings[0].get_object().at("offset").get_int64(),
              static_cast<std::int64_t>(ex::GAME_START_OFFSET));
}

TEST(Extract, ExtractedJsonSerialisesWithIndentOneAndCrlf) {
    const fs::path p =
        fs::u8path(std::string(CRC_PROJECT_DIR)) / "script_output" / "extracted_text.json";
    if (!fs::exists(p)) {
        GTEST_SKIP() << "extracted_text.json not present at " << p.u8string();
    }

    ScopedTempDir scratch;
    const bj::value root = json_parse_file(p.u8string());
    const fs::path tmp = scratch.path() / "extracted_roundtrip.json";
    write_file_text(tmp.u8string(), json_pretty(root, kExtractedJsonIndent));

    const Bytes a = read_file(p.u8string());
    const Bytes b = read_file(tmp.u8string());
    EXPECT_EQ(a.size(), b.size());
    EXPECT_TRUE(a == b) << "json_pretty(v,1) + write_file_text does not reproduce the reference";
}

TEST(Translate, TranslatedOffsetsAllExistInExtractedCorpus) {
    const fs::path tp =
        fs::u8path(std::string(CRC_PROJECT_DIR)) / "script_output" / "translated_text.json";
    const fs::path ep =
        fs::u8path(std::string(CRC_PROJECT_DIR)) / "script_output" / "extracted_text.json";
    if (!fs::exists(tp) || !fs::exists(ep)) {
        GTEST_SKIP() << "Full translated_text.json check skipped (missing "
                     << (!fs::exists(tp) ? tp.u8string() : ep.u8string()) << ")";
    }

    const bj::value extracted = json_parse_file(ep.u8string());
    const bj::value translated = json_parse_file(tp.u8string());

    const auto& extracted_strings =
        extracted.get_object().at("sn.bin").get_object().at("strings").get_array();
    const auto& translated_strings =
        translated.get_object().at("sn.bin").get_object().at("strings").get_array();
    ASSERT_EQ(translated_strings.size(), extracted_strings.size());

    std::size_t mismatch = 0;
    for (std::size_t i = 0; i < extracted_strings.size(); ++i) {
        if (translated_strings[i].get_object().at("offset").get_int64() !=
            extracted_strings[i].get_object().at("offset").get_int64()) {
            ++mismatch;
        }
    }
    EXPECT_EQ(mismatch, 0u) << "translated_text.json offset sequence diverged from extracted_text.json";
}

TEST(Cg, PatchedBmpMatchesCanonicalHeader) {
    const fs::path ref =
        fs::u8path(std::string(CRC_PROJECT_DIR)) / "script_output" / "narrative_patched" / "00004.bmp";
    if (!fs::exists(ref)) {
        GTEST_SKIP() << "reference patched BMP not present at " << ref.u8string();
    }

    const cg::Image img = solid(kCanvasWidth, kCanvasHeight,
                                {kSampleRed, kSampleGreen, kSampleBlue});
    const Bytes bmp = cg::encode_bmp(img);
    const Bytes r = read_file(ref.u8string());
    ASSERT_GE(r.size(), kBmpHeaderBytes);
    for (std::size_t i = 0; i < kBmpHeaderBytes; ++i) {
        EXPECT_EQ(bmp[i], r[i]) << "header byte " << i;
    }
}

TEST(Extract, LiveGameDirSnBinReproducesReferenceCorpus) {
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

    const fs::path sn_bin_path = fs::path(game_dir_w) / "data" / "sn.bin";
    ASSERT_TRUE(fs::exists(sn_bin_path))
        << "VN_GAME_DIR is set, so data\\sn.bin must exist at " << sn_bin_path.u8string();

    ScopedTempDir scratch;
    const fs::path scratch_extracted = scratch.path() / "extracted_text.json";
    ASSERT_EQ(ex::run_extract(sn_bin_path.u8string(), scratch_extracted.u8string()),
              kBuildSuccessExitCode);

    const bj::value extracted = json_parse_file(scratch_extracted.u8string());
    const auto& strings =
        extracted.get_object().at("sn.bin").get_object().at("strings").get_array();
    EXPECT_EQ(strings.size(), kExpectedTotalExtractedEntries);

    const fs::path ref_extracted =
        fs::u8path(std::string(CRC_PROJECT_DIR)) / "script_output" / "extracted_text.json";
    if (fs::exists(ref_extracted)) {
        EXPECT_EQ(read_file(scratch_extracted.u8string()),
                  read_file(ref_extracted.u8string()));
    }
}

TEST(Cg, ExtractArchiveUsesCachedIndexWhenPresent) {
    const fs::path src_out =
        fs::u8path(std::string(CRC_PROJECT_DIR)) / "script_output";
    const fs::path src_sys = src_out / "narrative_extracted" / "sys";
    const fs::path src_patched = src_out / "narrative_patched";
    const fs::path src_scanned = src_out / "narrative_scanned.json";
    const fs::path src_candidates = src_out / "narrative_candidates.json";
    if (!fs::is_directory(src_sys) || !fs::is_directory(src_patched) ||
        !fs::exists(src_scanned) || !fs::exists(src_candidates)) {
        GTEST_SKIP() << "narrative CG corpus artefacts not present under " << src_out.u8string();
    }

    ScopedTempDir scratch;
    const fs::path dst_out = scratch.path() / "script_output";
    const fs::path dst_sys = dst_out / "narrative_extracted" / "sys";
    const fs::path dst_patched = dst_out / "narrative_patched";
    fs::create_directories(dst_sys);
    fs::create_directories(dst_patched);
    fs::copy_file(src_scanned, dst_out / "narrative_scanned.json");
    fs::copy_file(src_candidates, dst_out / "narrative_candidates.json");
    for (const auto& entry : fs::directory_iterator(src_patched)) {
        if (entry.is_regular_file()) {
            fs::copy_file(entry.path(), dst_patched / entry.path().filename());
        }
    }

    std::vector<fs::path> bmps;
    for (const auto& entry : fs::directory_iterator(src_sys)) {
        if (entry.is_regular_file() && entry.path().extension() == ".bmp") {
            bmps.push_back(entry.path());
        }
    }
    std::sort(bmps.begin(), bmps.end());
    ASSERT_FALSE(bmps.empty());

    bj::object index;
    for (const auto& bmp : bmps) {
        const auto decoded = cg::decode_image(read_file(bmp.u8string()));
        ASSERT_TRUE(decoded.has_value());
        index[bmp.stem().u8string()] =
            bj::array{decoded->width, decoded->height, bmp.u8string()};
    }

    const fs::path idx = dst_sys / "_index.json";
    write_file_text(idx.u8string(), json_pretty(bj::value(index), kCachedIndexIndent));

    const bj::value v = json_parse_file(idx.u8string());
    ASSERT_TRUE(v.is_object());
    ASSERT_EQ(v.get_object().size(), bmps.size());
    for (const auto& kv : v.get_object()) {
        ASSERT_TRUE(kv.value().is_array());
        ASSERT_EQ(kv.value().get_array().size(), kExpectedIndexTupleSize);
        EXPECT_TRUE(kv.value().get_array()[kIndexPathSlot].is_string());
    }

    cg::CgOptions opt;
    opt.game_dir = (scratch.path() / "uninstalled_game").u8string();
    opt.project_dir = scratch.path().u8string();
    opt.assume_yes = true;
    EXPECT_EQ(cg::run_find_narrative_cg(opt), kBuildSuccessExitCode);
}

namespace {

constexpr DWORD kLiveProcessTimeoutMs = 660000;
constexpr double kMaxAllowedBatchLatencySeconds = 600.0;
constexpr std::int64_t kMinCalibratedThoughtTokens = 64;
constexpr std::int64_t kDecimalRadix = 10;
constexpr std::int64_t kOffsetStride = 64;
constexpr std::size_t kExpectedGlossaryEntries = 75u;
constexpr std::size_t kExeCanarySliceUniqueLines = 5u;
constexpr std::size_t kFullBatchLineCount =
    static_cast<std::size_t>(tr::kDefaultBatchSize);
constexpr std::size_t kMinAcceptedFullBatchLines = 39u;
constexpr std::size_t kFullBatchLookaheadLines =
    static_cast<std::size_t>(tr::kDefaultContextAfterWindow);
constexpr std::size_t kCostTelemetryBufSize = 256u;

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

fs::path locate_built_translate_exe() {
    const fs::path staged = fs::u8path(std::string(CRC_PROJECT_DIR)) / "build" /
                            "install" / "bin" / "02_translate.exe";
    fs::path sibling;
    wchar_t module_buf[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, module_buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        const fs::path candidate =
            fs::path(module_buf).parent_path() / "02_translate.exe";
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
           "Release" / "02_translate.exe";
}

DWORD run_process_and_wait(const fs::path& exe_path,
                           const std::wstring& args,
                           const fs::path& working_dir) {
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
        ADD_FAILURE() << "CreateProcessW failed with Win32 error " << ::GetLastError();
        return static_cast<DWORD>(-1);
    }
    UniqueWinHandle proc_guard(pi.hProcess);
    UniqueWinHandle thread_guard(pi.hThread);

    const DWORD wait_rc = ::WaitForSingleObject(proc_guard.handle, kLiveProcessTimeoutMs);
    if (wait_rc != WAIT_OBJECT_0) {
        ::TerminateProcess(proc_guard.handle, 1);
        ADD_FAILURE() << "02_translate.exe timed out after " << kLiveProcessTimeoutMs << " ms";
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

// Spawns the built `02_translate.exe` binary in an isolated temp directory
// against live `gemini-4-carbon` (`--max-batches 1`, default `thinkingLevel = MEDIUM`),
// verifying `thought_tokens > 0` in `gemini_raw_answers.log`, `%N` engine
// line-break preservation, `<context_after>` `サメ肌` sharkskin pun resolution,
// and strict CP932 TSV output.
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

    const fs::path exe_path = locate_built_translate_exe();
    ASSERT_TRUE(fs::exists(exe_path))
        << "Built 02_translate.exe not found at " << exe_path.u8string();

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
    EXPECT_EQ(cache.size(), kExpectedGlossaryEntries + kExeCanarySliceUniqueLines);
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
}

// Exercises a real production-sized 40-line contiguous slice from
// `CROSS_CHANNEL/script_output/extracted_text.json` (+ 15 real upcoming lines
// for `<context_after>`) through `02_translate.exe --batch 40 --max-batches 1`
// against live `gemini-4-carbon` (`thinkingLevel = MEDIUM`), asserting active
// thinking, >=39/40 (40/40 after auto-recovery) cached lines, 100% strict
// CP932 encodability, valid TSV output, and 0-call resume idempotency on Run 2.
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

    const fs::path exe_path = locate_built_translate_exe();
    ASSERT_TRUE(fs::exists(exe_path))
        << "Built 02_translate.exe not found at " << exe_path.u8string();

    const fs::path ref_extracted_path =
        fs::u8path(std::string(CRC_PROJECT_DIR)) / "script_output" / "extracted_text.json";
    ASSERT_TRUE(fs::exists(ref_extracted_path))
        << "Reference extracted_text.json missing at " << ref_extracted_path.u8string();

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

    // Append 75 speaker-coverage rows sharing `shared_dialogue_jp` (already one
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
    EXPECT_GE(cached_target_count, kMinAcceptedFullBatchLines);
    EXPECT_EQ(cached_target_count, kFullBatchLineCount);

    ASSERT_GE(cache_after_run1.size(),
              kExpectedGlossaryEntries + kMinAcceptedFullBatchLines);
    for (const auto& [jp, en] : cache_after_run1.items()) {
        EXPECT_TRUE(utf8_to_cp932_strict(en).has_value())
            << "Non-CP932 cached English value for JP=" << jp << " EN=" << en;
        EXPECT_FALSE(tr::is_failed_entry(jp, en))
            << "Failed/echoed entry in cache: " << jp << " -> " << en;
    }

    ASSERT_TRUE(fs::exists(script_out / "translated_text.json"));
    ASSERT_TRUE(fs::exists(out_tsv));
    EXPECT_GT(read_file(out_tsv.u8string()).size(), 0u);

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
