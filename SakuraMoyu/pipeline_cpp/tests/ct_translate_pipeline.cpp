// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Black-box component tests spanning bytecode extraction (`fav::extract`),
// cast-roster gating, batched LLM translation (`fav::translate::translate_all`),
// persistent resume cache & TSV generation (`fav::build_tsv`), and the proxy
// DLL's runtime CP932 lookup + 2D GDI text-layout consumer (`translator_logic`
// & `fvp_text_layout`).
#include "build_tsv/build_tsv.h"
#include "common/util.h"
#include "extract/extractor.h"
#include "fvp_text_layout.h"
#include "translate/gemini_client.h"
#include "translate/translate_core.h"
#include "translator_logic.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
namespace bj = boost::json;
namespace gm = fav::gemini;
namespace tr = fav::translate;

namespace {

constexpr int kSuccessExitCode = 0;
constexpr int kFatalRuntimeExitCode = 1;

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

constexpr std::int64_t kPromptTokens = 1200;
constexpr std::int64_t kCandidateTokens = 160;
constexpr std::int64_t kHealthyThoughts = 320;
constexpr std::int64_t kZeroTokens = 0;
constexpr unsigned char kAsciiCeiling = 0x80u;
constexpr unsigned char kNullByte = 0x00u;
constexpr std::size_t kExpectedTabsPerTsvRow = 1u;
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

void append_hcb_u32(fav::Bytes& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kOneByteShift) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kTwoBytesShift) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kThreeBytesShift) & kByteMask));
}

void append_hcb_push_string(fav::Bytes& out, const std::string& utf8) {
    const fav::Bytes cp932 = fav::utf8_to_cp932_replace(utf8);
    if (cp932.size() > kMaxShortPushPayloadBytes) {
        throw std::runtime_error("Synthetic FVP string exceeds 1-byte push length");
    }
    const auto roundtrip = fav::cp932_to_utf8_strict(cp932);
    if (!roundtrip.has_value() || *roundtrip != utf8) {
        throw std::runtime_error("Synthetic FVP string is not CP932-clean: " + utf8);
    }
    out.push_back(kPushStringOp);
    out.push_back(static_cast<std::uint8_t>(cp932.size() + kNulTerminatorBytes));
    out.insert(out.end(), cp932.begin(), cp932.end());
    out.push_back(kNulTerminatorByte);
}

std::uint32_t append_speaker_subroutine(fav::Bytes& body, const std::string& padded_jp_name) {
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

void append_spoken_line(fav::Bytes& body, std::uint32_t speaker_sub, const std::string& jp_line) {
    body.push_back(kCallSubOp);
    append_hcb_u32(body, speaker_sub);
    append_hcb_push_string(body, jp_line);
}

fav::Bytes finalize_hcb(const fav::Bytes& body) {
    fav::Bytes hcb;
    append_hcb_u32(hcb, static_cast<std::uint32_t>(kScriptHeaderBytes + body.size()));
    hcb.insert(hcb.end(), body.begin(), body.end());
    return hcb;
}

bj::object make_wire_response(std::string_view finish_reason,
                              std::int64_t prompt_tokens,
                              std::int64_t candidates_tokens,
                              std::int64_t thoughts_tokens,
                              std::string_view visible_text) {
    bj::object part;
    part["text"] = visible_text;
    bj::array parts;
    parts.emplace_back(std::move(part));

    bj::object content;
    content["role"] = "model";
    content["parts"] = std::move(parts);

    bj::object candidate;
    candidate["content"] = std::move(content);
    candidate["finishReason"] = finish_reason;

    bj::array candidates;
    candidates.emplace_back(std::move(candidate));

    bj::object usage;
    usage["promptTokenCount"] = prompt_tokens;
    usage["candidatesTokenCount"] = candidates_tokens;
    usage["thoughtsTokenCount"] = thoughts_tokens;
    usage["cachedContentTokenCount"] = kZeroTokens;

    bj::object response;
    response["candidates"] = std::move(candidates);
    response["usageMetadata"] = std::move(usage);
    return response;
}

std::string make_numbered_block(const char* prefix, int count) {
    std::string out;
    for (int i = 1; i <= count; ++i) {
        out += std::to_string(i) + ". " + prefix + " line " + std::to_string(i) + ".\n";
    }
    return out;
}

std::string extract_wire_user_prompt(const bj::object& wire_req) {
    return std::string(
        wire_req.at("contents").as_array().at(0u).as_object()
            .at("parts").as_array().at(0u).as_object()
            .at("text").as_string());
}

std::string extract_wire_system_prompt(const bj::object& wire_req) {
    return std::string(
        wire_req.at("systemInstruction").as_object()
            .at("parts").as_array().at(0u).as_object()
            .at("text").as_string());
}

std::int64_t extract_wire_max_output_tokens(const bj::object& wire_req) {
    const bj::value& v = wire_req.at("generationConfig").as_object().at("maxOutputTokens");
    return v.is_int64() ? v.get_int64() : static_cast<std::int64_t>(v.get_uint64());
}

std::string extract_lines_to_translate_section(std::string_view user_prompt) {
    constexpr std::string_view kOpen = "<lines_to_translate>\n";
    constexpr std::string_view kClose = "</lines_to_translate>";
    const std::size_t s = user_prompt.find(kOpen);
    const std::size_t e = user_prompt.find(kClose);
    if (s == std::string_view::npos || e == std::string_view::npos || e <= s + kOpen.size()) {
        return {};
    }
    return std::string(user_prompt.substr(s + kOpen.size(), e - (s + kOpen.size())));
}

// Content-matching transport spy: matches incoming `<lines_to_translate>` payloads
// against expected target substrings and fails loudly if an unexpected target slice arrives.
class QueuedEndpoint final : public gm::Endpoint {
public:
    void enqueue(std::string expected_target_substring, bj::value response) {
        rules_.push_back(Rule{std::move(expected_target_substring), std::move(response), false});
    }

    bj::value generate_content(std::string_view /*model*/,
                               const bj::object& wire_request,
                               int /*timeout_sec*/) override {
        recorded_requests_.push_back(wire_request);
        ++call_count_;
        const std::string targets =
            extract_lines_to_translate_section(extract_wire_user_prompt(wire_request));
        for (Rule& r : rules_) {
            if (!r.consumed && targets.find(r.expected_target_substring) != std::string::npos) {
                r.consumed = true;
                return r.response;
            }
        }
        throw gm::ApiError("Unexpected <lines_to_translate> payload: " + targets);
    }

    std::size_t call_count() const noexcept { return call_count_; }
    const std::vector<bj::object>& recorded_requests() const noexcept {
        return recorded_requests_;
    }

private:
    struct Rule {
        std::string expected_target_substring;
        bj::value response;
        bool consumed = false;
    };

    std::vector<Rule> rules_;
    std::vector<bj::object> recorded_requests_;
    std::size_t call_count_ = 0u;
};

bool has_any_tmp_files(const fs::path& root) {
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.path().extension() == ".tmp") {
            return true;
        }
    }
    return false;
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
        const auto lead = static_cast<unsigned char>(cp932_text[i]);
        const auto trail = static_cast<unsigned char>(cp932_text[i + 1u]);
        if (lead == translator_logic::kCp932WaveDashLead &&
            trail == translator_logic::kCp932WaveDashTrail) {
            ++count;
            ++i;
        }
    }
    return count;
}

std::size_t count_raw_fvp_newlines(std::string_view cp932_text) noexcept {
    std::size_t count = 0u;
    for (std::size_t i = 0u; i < cp932_text.size(); ++i) {
        const auto b = static_cast<unsigned char>(cp932_text[i]);
        if (i + 1u < cp932_text.size() &&
            b == translator_logic::kCp932WaveDashLead &&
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

std::string unwrap_fvp_newlines_to_spaces(std::string_view wrapped_cp932) {
    std::string out;
    out.reserve(wrapped_cp932.size());
    for (std::size_t i = 0u; i < wrapped_cp932.size(); ++i) {
        if (i + 1u < wrapped_cp932.size() &&
            static_cast<unsigned char>(wrapped_cp932[i]) ==
                translator_logic::kCp932WaveDashLead &&
            static_cast<unsigned char>(wrapped_cp932[i + 1u]) ==
                translator_logic::kCp932WaveDashTrail) {
            out.push_back(wrapped_cp932[i]);
            out.push_back(wrapped_cp932[i + 1u]);
            ++i;
            continue;
        }
        out.push_back(wrapped_cp932[i] == translator_logic::kFvpNewlineChar
                          ? ' '
                          : wrapped_cp932[i]);
    }
    return out;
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
    const std::size_t expected_newlines = static_cast<std::size_t>(row_count - 1);
    if (count_raw_fvp_newlines(wrapped_cp932) != expected_newlines) {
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

}  // namespace

TEST(TranslatePipelineCt,
     StrikeOneZeroThoughtRefusesCacheAndAbortsOnSecondStrikeWithCleanResume) {
    constexpr int kBatchSize = 16;
    constexpr int kTotalLines = 48;
    constexpr std::size_t kExpectedPass1Calls = 3u;
    constexpr std::size_t kExpectedPass2TotalCalls = 5u;

    const ScopedTempDir sandbox("fav_ct_retry_zero_thought_masking");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "translation_cache_gemini.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();
    const std::string log_dir = (dir / "last_gemini_translate").u8string();

    std::vector<std::string> jp_lines;
    jp_lines.reserve(static_cast<std::size_t>(kTotalLines));
    {
        fav::Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        const std::uint32_t haru_sub = append_speaker_subroutine(body, "　ハル　");
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        for (int i = 0; i < kTotalLines; ++i) {
            const std::string jp =
                "「夜の桜が静かに舞い落ちる長い台詞場面その" + std::to_string(i + 1) + "」";
            jp_lines.push_back(jp);
            append_spoken_line(body, (i % 2 == 0) ? kuro_sub : haru_sub, jp);
        }
        body.push_back(kReturnOp);
        fav::write_file(hcb_path, finalize_hcb(body));
    }

    const fav::Bytes original_hcb_bytes = fav::read_file(hcb_path);
    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);
    const fav::Bytes original_extracted_bytes = fav::read_file(extracted_path);

    QueuedEndpoint endpoint;
    // Call 1 (Batch 1, 16 lines): healthy reasoning -> cached.
    endpoint.enqueue(jp_lines[0u], make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        make_numbered_block("BatchOne", kBatchSize)));
    // Call 2 (Batch 2, 16 lines): thoughts == 0 (Strike 1/2) -> refused from cache!
    endpoint.enqueue(jp_lines[static_cast<std::size_t>(kBatchSize)], make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kZeroTokens,
        make_numbered_block("DegradedStrikeOne", kBatchSize)));
    // Call 3 (Batch 3, 16 lines): thoughts == 0 (Strike 2/2) -> aborts run!
    endpoint.enqueue(jp_lines[static_cast<std::size_t>(2 * kBatchSize)], make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kZeroTokens,
        make_numbered_block("DegradedStrikeTwo", kBatchSize)));

    tr::TranslateOptions opt;
    opt.batch_size = kBatchSize;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = log_dir;

    ASSERT_EQ(tr::translate_all(opt), kFatalRuntimeExitCode);
    ASSERT_EQ(endpoint.call_count(), kExpectedPass1Calls);

    for (std::size_t c = 0u; c < kExpectedPass1Calls; ++c) {
        const bj::object& req = endpoint.recorded_requests().at(c);
        EXPECT_EQ(extract_wire_max_output_tokens(req), gm::kMaxOutputTokens);
        EXPECT_NE(extract_wire_system_prompt(req).find("<character_dossier>"),
                  std::string::npos);
    }
    const std::string batch2_prompt =
        extract_wire_user_prompt(endpoint.recorded_requests().at(1u));
    EXPECT_NE(batch2_prompt.find("<previous_context>"), std::string::npos);
    EXPECT_NE(batch2_prompt.find("EN: BatchOne line 16."), std::string::npos);
    EXPECT_NE(batch2_prompt.find("<context_after>"), std::string::npos);

    // Read-only inputs must remain byte-for-byte untouched and zero .tmp files left.
    EXPECT_EQ(fav::read_file(hcb_path), original_hcb_bytes);
    EXPECT_EQ(fav::read_file(extracted_path), original_extracted_bytes);
    EXPECT_FALSE(has_any_tmp_files(dir));

    const fs::path telemetry_path = fs::u8path(log_dir) / "last_batch_telemetry.json";
    ASSERT_TRUE(fs::exists(telemetry_path));
    const bj::object telemetry = fav::json_parse_file(telemetry_path.u8string()).as_object();
    EXPECT_EQ(telemetry.at("thought_tokens").as_int64(), kZeroTokens);
    EXPECT_EQ(telemetry.at("cumulative_thought_tokens").as_int64(), kHealthyThoughts);

    const tr::Cache pass1_cache = tr::load_cache(cache_path);
    ASSERT_EQ(jp_lines.size(), static_cast<std::size_t>(kTotalLines));
    for (int i = 0; i < kBatchSize; ++i) {
        const std::string* cached = pass1_cache.get(jp_lines[static_cast<std::size_t>(i)]);
        ASSERT_NE(cached, nullptr) << "Batch 1 line " << i << " missing from flushed cache";
        EXPECT_EQ(*cached, "BatchOne line " + std::to_string(i + 1) + ".");
    }
    for (int i = kBatchSize; i < kTotalLines; ++i) {
        EXPECT_FALSE(pass1_cache.contains(jp_lines[static_cast<std::size_t>(i)]))
            << "Zero-thought line " << i << " leaked into cache despite winning_thoughts == 0";
    }

    // Pass 2 (Stateful Resume): healthy model translates exact remaining 32 lines.
    endpoint.enqueue(jp_lines[static_cast<std::size_t>(kBatchSize)], make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        make_numbered_block("RecoveredBatchTwo", kBatchSize)));
    endpoint.enqueue(jp_lines[static_cast<std::size_t>(2 * kBatchSize)], make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        make_numbered_block("RecoveredBatchThree", kBatchSize)));

    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_EQ(endpoint.call_count(), kExpectedPass2TotalCalls);

    const tr::Cache pass2_cache = tr::load_cache(cache_path);
    for (int i = 0; i < kBatchSize; ++i) {
        ASSERT_NE(pass2_cache.get(jp_lines[static_cast<std::size_t>(i)]), nullptr);
        EXPECT_EQ(*pass2_cache.get(jp_lines[static_cast<std::size_t>(i)]),
                  "BatchOne line " + std::to_string(i + 1) + ".");
    }
    for (int i = 0; i < kBatchSize; ++i) {
        const std::size_t b2 = static_cast<std::size_t>(kBatchSize + i);
        const std::size_t b3 = static_cast<std::size_t>(2 * kBatchSize + i);
        ASSERT_NE(pass2_cache.get(jp_lines[b2]), nullptr);
        EXPECT_EQ(*pass2_cache.get(jp_lines[b2]),
                  "RecoveredBatchTwo line " + std::to_string(i + 1) + ".");
        ASSERT_NE(pass2_cache.get(jp_lines[b3]), nullptr);
        EXPECT_EQ(*pass2_cache.get(jp_lines[b3]),
                  "RecoveredBatchThree line " + std::to_string(i + 1) + ".");
    }

    // Pass 3 (Idempotent Replay): 0 additional API calls and byte-identical outputs.
    const fav::Bytes pass2_cache_bytes = fav::read_file(cache_path);
    const fav::Bytes pass2_tsv_bytes = fav::read_file(tsv_path);
    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    EXPECT_EQ(endpoint.call_count(), kExpectedPass2TotalCalls);
    EXPECT_EQ(fav::read_file(cache_path), pass2_cache_bytes);
    EXPECT_EQ(fav::read_file(tsv_path), pass2_tsv_bytes);
}

TEST(TranslatePipelineCt, SubsequentBatchBelowSixteenLineSeamAllowsZeroThoughtCompletion) {
    constexpr int kBelowSeamBatchSize = 15;
    constexpr int kTotalSeamLines = 30;
    constexpr std::size_t kExpectedTwoCalls = 2u;

    const ScopedTempDir sandbox("fav_ct_fifteen_line_seam");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "translation_cache_gemini.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();

    std::vector<std::string> jp_lines;
    jp_lines.reserve(static_cast<std::size_t>(kTotalSeamLines));
    {
        fav::Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        const std::uint32_t haru_sub = append_speaker_subroutine(body, "　ハル　");
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        for (int i = 0; i < kTotalSeamLines; ++i) {
            const std::string jp =
                "「境界十五行の静かな台詞その" + std::to_string(i + 1) + "」";
            jp_lines.push_back(jp);
            append_spoken_line(body, (i % 2 == 0) ? kuro_sub : haru_sub, jp);
        }
        body.push_back(kReturnOp);
        fav::write_file(hcb_path, finalize_hcb(body));
    }

    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    QueuedEndpoint endpoint;
    endpoint.enqueue(jp_lines[0u], make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        make_numbered_block("SeamBatchOne", kBelowSeamBatchSize)));
    endpoint.enqueue(jp_lines[static_cast<std::size_t>(kBelowSeamBatchSize)], make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kZeroTokens,
        make_numbered_block("SeamBatchTwo", kBelowSeamBatchSize)));

    tr::TranslateOptions opt;
    opt.batch_size = kBelowSeamBatchSize;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = (dir / "last_gemini_translate").u8string();

    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_EQ(endpoint.call_count(), kExpectedTwoCalls);
    for (std::size_t c = 0u; c < kExpectedTwoCalls; ++c) {
        const bj::object& req = endpoint.recorded_requests().at(c);
        EXPECT_EQ(extract_wire_max_output_tokens(req), gm::kMaxOutputTokens);
        EXPECT_NE(extract_wire_system_prompt(req).find("<character_dossier>"),
                  std::string::npos);
    }
    const std::string seam_batch2_prompt =
        extract_wire_user_prompt(endpoint.recorded_requests().at(1u));
    EXPECT_NE(seam_batch2_prompt.find("EN: SeamBatchOne line 15."), std::string::npos);

    const tr::Cache saved = tr::load_cache(cache_path);
    ASSERT_EQ(jp_lines.size(), static_cast<std::size_t>(kTotalSeamLines));
    for (int i = 0; i < kBelowSeamBatchSize; ++i) {
        const std::size_t second_idx = static_cast<std::size_t>(kBelowSeamBatchSize + i);
        ASSERT_NE(saved.get(jp_lines[second_idx]), nullptr);
        EXPECT_EQ(*saved.get(jp_lines[second_idx]),
                  "SeamBatchTwo line " + std::to_string(i + 1) + ".");
    }
}

TEST(TranslatePipelineCt,
     RejectsNonAsciiAndNulTranslationsBeforeCachingAndFeedsCleanTsvIntoProxyConsumer) {
    constexpr std::size_t kExpectedPass1Calls = 2u;
    constexpr std::size_t kExpectedPass2TotalCalls = 4u;
    constexpr std::size_t kMinExpectedPass1TsvRows = 3u;
    constexpr std::size_t kFvpGridColumns = 58u;
    constexpr char kEmbeddedNulPayload[] = "Hello\0world";
    constexpr std::size_t kEmbeddedNulPayloadLen =
        sizeof(kEmbeddedNulPayload) - kNulTerminatorBytes;
    static_assert(kEmbeddedNulPayloadLen == 11u);

    const ScopedTempDir sandbox("fav_ct_ascii_gate_and_proxy_consumer");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "translation_cache_gemini.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();

    constexpr const char* kJpLine1KuroPromise =
        "「大丈夫。約束する、約束するよ。決してきみを独りにはしない」";
    constexpr const char* kJpLine2NarrationCafe =
        "　<桜|さくら>の花びらがカフェの窓辺を静かに舞い落ちた。";
    constexpr const char* kJpLine3ToyaGate =
        "「十夜はずっと校門の前で待っていたんだよ」";
    constexpr const char* kJpLine4TicketPrice =
        "「今夜の乗車券は百ユーロだって書いてあるね」";
    constexpr const char* kJpLine5NightPetals =
        "　夜風に乗って薄紅色の花びらがふわりと揺れた。";
    constexpr const char* kJpLine6QuietNight =
        "「静かな夜だね、大雅」";
    constexpr const char* kJpLine7EmbeddedNul =
        "「挨拶の声が途中で途切れた」";
    constexpr const char* kJpLine8RawHighByte =
        "「遠い電波が夜空に混じった」";

    {
        fav::Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        const std::uint32_t chiwa_sub = append_speaker_subroutine(body, "　千和　");
        const std::uint32_t taiga_sub = append_speaker_subroutine(body, "　大雅　");

        // Scene 1 (`0x01` #1): 3 foldable ASCII lines + 4 per-line poison classes
        // (`€`, emoji, leaked kana/kanji, and embedded `0x00` NUL).
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        append_spoken_line(body, kuro_sub, kJpLine1KuroPromise);
        append_hcb_push_string(body, kJpLine2NarrationCafe);
        append_spoken_line(body, chiwa_sub, kJpLine3ToyaGate);
        append_spoken_line(body, taiga_sub, kJpLine4TicketPrice);
        append_hcb_push_string(body, kJpLine5NightPetals);
        append_spoken_line(body, kuro_sub, kJpLine6QuietNight);
        append_spoken_line(body, taiga_sub, kJpLine7EmbeddedNul);
        body.push_back(kReturnOp);

        // Scene 2 (`0x01` #2): exercises raw ill-formed UTF-8 `0xFF` wire byte
        // without aborting Scene 1's per-line validation commit.
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        append_spoken_line(body, kuro_sub, kJpLine8RawHighByte);
        body.push_back(kReturnOp);
        fav::write_file(hcb_path, finalize_hcb(body));
    }

    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    // Pass 1 responses:
    //   - Scene 1 Lines 1-3 fold cleanly to 7-bit ASCII (macrons, NBSP, corner quotes,
    //     degree symbols); Lines 4-7 contain unmappable UTF-8 (`€`, emoji), leaked
    //     kana/kanji (`夜のさくら`), and an actual embedded `0x00` NUL byte
    //     (`std::string("Hello\0world", 11)`).
    //   - Scene 2 Line 8 contains a raw ill-formed UTF-8 high byte (`\xFF`).
    std::string pass1_scene1_visible =
        "1. [Kuro] It’s okay. I promise, I promise. I won’t ever let you be alone.\n"
        "2. <Cherry blossoms|さくら> drifted quietly past the café window.\n"
        "3. [十夜] 「Tōya\u00A0waited at 18°C in front of the school gate.」\n"
        "4. It says tonight's train ticket costs 100€.\n"
        "5. Pale pink petals swayed gently on the night breeze 🌸\n"
        "6. It is a quiet 夜のさくら, Taiga.\n"
        "7. ";
    pass1_scene1_visible.append(kEmbeddedNulPayload, kEmbeddedNulPayloadLen);
    pass1_scene1_visible.push_back('\n');

    constexpr char kRawHighByteResponse[] = "1. \"Static in the night sky \xFF\"\n";
    const std::string_view pass1_scene2_visible(
        kRawHighByteResponse, sizeof(kRawHighByteResponse) - kNulTerminatorBytes);

    QueuedEndpoint endpoint;
    endpoint.enqueue(kJpLine1KuroPromise, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts, pass1_scene1_visible));
    endpoint.enqueue(kJpLine8RawHighByte, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts, pass1_scene2_visible));

    tr::TranslateOptions opt;
    opt.batch_size = vn::llm::kDefaultBatchSize;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = (dir / "last_gemini_translate").u8string();

    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_EQ(endpoint.call_count(), kExpectedPass1Calls);
    EXPECT_FALSE(has_any_tmp_files(dir));

    const tr::Cache pass1_cache = tr::load_cache(cache_path);
    ASSERT_NE(pass1_cache.get(kJpLine1KuroPromise), nullptr);
    EXPECT_EQ(*pass1_cache.get(kJpLine1KuroPromise),
              "It's okay. I promise, I promise. I won't ever let you be alone.");
    ASSERT_NE(pass1_cache.get(kJpLine2NarrationCafe), nullptr);
    EXPECT_EQ(*pass1_cache.get(kJpLine2NarrationCafe),
              "Cherry blossoms drifted quietly past the cafe window.");
    ASSERT_NE(pass1_cache.get(kJpLine3ToyaGate), nullptr);
    EXPECT_EQ(*pass1_cache.get(kJpLine3ToyaGate),
              "\"Toya waited at 18 deg C in front of the school gate.\"");
    EXPECT_FALSE(pass1_cache.contains(kJpLine4TicketPrice));
    EXPECT_FALSE(pass1_cache.contains(kJpLine5NightPetals));
    EXPECT_FALSE(pass1_cache.contains(kJpLine6QuietNight));
    EXPECT_FALSE(pass1_cache.contains(kJpLine7EmbeddedNul));
    EXPECT_FALSE(pass1_cache.contains(kJpLine8RawHighByte));

    // Verify every English column emitted in Pass 1 TSV is strictly 7-bit ASCII.
    const fav::Bytes pass1_tsv_raw = fav::read_file(tsv_path);
    const std::string pass1_tsv(
        reinterpret_cast<const char*>(pass1_tsv_raw.data()), pass1_tsv_raw.size());
    EXPECT_NE(pass1_tsv.find(kJpLine3ToyaGate), std::string::npos);
    EXPECT_EQ(pass1_tsv.find(kJpLine4TicketPrice), std::string::npos);
    EXPECT_EQ(pass1_tsv.find(kJpLine5NightPetals), std::string::npos);
    EXPECT_EQ(pass1_tsv.find(kJpLine6QuietNight), std::string::npos);
    EXPECT_EQ(pass1_tsv.find(kJpLine7EmbeddedNul), std::string::npos);
    EXPECT_EQ(pass1_tsv.find(kJpLine8RawHighByte), std::string::npos);

    std::size_t pos = 0u;
    std::size_t pass1_tsv_rows = 0u;
    while (pos < pass1_tsv.size()) {
        const std::size_t nl = pass1_tsv.find('\n', pos);
        std::string row = pass1_tsv.substr(
            pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? pass1_tsv.size() : (nl + kNewlineCharBytes);
        if (!row.empty() && row.back() == '\r') {
            row.pop_back();
        }
        if (row.empty()) {
            continue;
        }
        ++pass1_tsv_rows;
        const std::size_t tab = row.find('\t');
        ASSERT_NE(tab, std::string::npos) << row;
        ASSERT_EQ(static_cast<std::size_t>(std::count(row.begin(), row.end(), '\t')),
                  kExpectedTabsPerTsvRow) << row;
        const std::string en_col = row.substr(tab + 1u);
        for (const char ch : en_col) {
            const auto b = static_cast<unsigned char>(ch);
            EXPECT_NE(b, kNullByte) << en_col;
            EXPECT_LT(b, kAsciiCeiling) << "Non-ASCII byte in TSV English column: " << en_col;
        }
    }
    ASSERT_GE(pass1_tsv_rows, kMinExpectedPass1TsvRows);

    // Pass 2 (Resume): only the 4 rejected Scene 1 lines + 1 rejected Scene 2 line
    // are re-requested, and clean ASCII replacements complete the runtime TSV.
    const std::string pass2_scene1_visible =
        "1. It says tonight's train ticket costs 100 EUR.\n"
        "2. Pale pink petals swayed gently on the night breeze.\n"
        "3. It is a quiet night, Taiga.\n"
        "4. \"Hello world.\"\n";
    const std::string pass2_scene2_visible =
        "1. \"Distant radio waves mingled in the night sky.\"\n";
    endpoint.enqueue(kJpLine4TicketPrice, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts, pass2_scene1_visible));
    endpoint.enqueue(kJpLine8RawHighByte, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts, pass2_scene2_visible));

    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_EQ(endpoint.call_count(), kExpectedPass2TotalCalls);

    for (std::size_t c = 0u; c < kExpectedPass2TotalCalls; ++c) {
        EXPECT_EQ(extract_wire_max_output_tokens(endpoint.recorded_requests().at(c)),
                  gm::kMaxOutputTokens) << "call=" << c;
    }
    const std::string pass2_scene1_prompt =
        extract_wire_user_prompt(endpoint.recorded_requests().at(kExpectedPass1Calls));
    EXPECT_NE(pass2_scene1_prompt.find("Output EXACTLY 4 numbered translations"),
              std::string::npos) << pass2_scene1_prompt;
    // Cached lines 1-3 appear in `<previous_context>` as `[Speaker] JP: ... | EN: ...`
    // and never re-enter `<lines_to_translate>`.
    const std::size_t lines_tag = pass2_scene1_prompt.find("<lines_to_translate>");
    ASSERT_NE(lines_tag, std::string::npos);
    EXPECT_NE(pass2_scene1_prompt.find(
                  "[Chiwa] JP: " + std::string(kJpLine3ToyaGate) +
                  " | EN: \"Toya waited at 18 deg C in front of the school gate.\""),
              std::string::npos)
        << pass2_scene1_prompt;
    EXPECT_NE(pass2_scene1_prompt.find(kJpLine4TicketPrice, lines_tag), std::string::npos);
    EXPECT_NE(pass2_scene1_prompt.find(kJpLine7EmbeddedNul, lines_tag), std::string::npos);
    EXPECT_EQ(pass2_scene1_prompt.find(kJpLine3ToyaGate, lines_tag), std::string::npos);
    EXPECT_EQ(pass2_scene1_prompt.find("1. [Kuro] 「大丈夫。"), std::string::npos);

    const std::string pass2_scene2_prompt =
        extract_wire_user_prompt(endpoint.recorded_requests().at(kExpectedPass1Calls + 1u));
    EXPECT_NE(pass2_scene2_prompt.find("Output EXACTLY 1 numbered translations"),
              std::string::npos) << pass2_scene2_prompt;
    EXPECT_NE(pass2_scene2_prompt.find(kJpLine8RawHighByte), std::string::npos)
        << pass2_scene2_prompt;

    // Producer -> Real Proxy Consumer (`translator_logic`) verification:
    // Load the generated TSV, re-key JP UTF-8 -> CP932 using `Utf8ToCp932Strict`
    // just like `LoadTranslationsFromPath()` in `translator_favorite.cpp`, and
    // verify exact/normalized lookup + 58-column space-padded wrapping on FVP
    // runtime strings.
    translator_logic::TranslationMap utf8_map;
    ASSERT_TRUE(translator_logic::LoadTsvFile(tsv_path, utf8_map));
    ASSERT_FALSE(utf8_map.empty());

    translator_logic::TranslationMap cp932_map;
    for (const auto& [jp_utf8, en_ascii] : utf8_map) {
        for (const char ch : en_ascii) {
            const auto b = static_cast<unsigned char>(ch);
            ASSERT_NE(b, kNullByte);
            ASSERT_LT(b, kAsciiCeiling) << en_ascii;
        }
        std::string jp_cp932;
        ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(jp_utf8, jp_cp932))
            << "TSV key failed strict CP932 re-keying: " << jp_utf8;
        cp932_map.emplace(std::move(jp_cp932), en_ascii);
    }

    // 1. Padded speaker nameplate `　クロ　` normalizes to `クロ` -> `"Kuro"`.
    std::string runtime_kuro_plate;
    ASSERT_TRUE(translator_logic::Utf8ToCp932Strict("　クロ　", runtime_kuro_plate));
    const std::string norm_kuro = translator_logic::NormalizeCp932LookupKey(
        runtime_kuro_plate.data(), runtime_kuro_plate.size());
    const std::string* kuro_en = translator_logic::FindTranslation(cp932_map, norm_kuro);
    ASSERT_NE(kuro_en, nullptr);
    EXPECT_EQ(*kuro_en, "Kuro");

    // 2. Spoken line hits exact CP932 key and wraps cleanly on FVP's 58-col grid
    //    (56 chars + 2 spaces to reach col 58, then "alone." at col 0 of Row 2).
    std::string runtime_spoken;
    ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(kJpLine1KuroPromise, runtime_spoken));
    const std::string* promise_en =
        translator_logic::FindTranslation(cp932_map, runtime_spoken);
    ASSERT_NE(promise_en, nullptr);
    EXPECT_EQ(translator_logic::WrapAsciiToColumnGrid(*promise_en, kFvpGridColumns),
              "It's okay. I promise, I promise. I won't ever let you be  alone.");

    // 3. Narration with leading `　` (`0x81 0x40`) normalizes to trimmed TSV key.
    std::string runtime_narration;
    ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(kJpLine2NarrationCafe, runtime_narration));
    const std::string norm_narration = translator_logic::NormalizeCp932LookupKey(
        runtime_narration.data(), runtime_narration.size());
    const std::string* narration_en =
        translator_logic::FindTranslation(cp932_map, norm_narration);
    ASSERT_NE(narration_en, nullptr);
    EXPECT_EQ(*narration_en, "Cherry blossoms drifted quietly past the cafe window.");

    // 4. Folded macron/degree Pass 1 line (`Toya`) and recovered Pass 2 line (`100 EUR`)
    //    are both present in the consumer table.
    std::string runtime_toya;
    ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(kJpLine3ToyaGate, runtime_toya));
    const std::string* toya_en = translator_logic::FindTranslation(cp932_map, runtime_toya);
    ASSERT_NE(toya_en, nullptr);
    EXPECT_EQ(*toya_en, "\"Toya waited at 18 deg C in front of the school gate.\"");

    std::string runtime_ticket;
    ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(kJpLine4TicketPrice, runtime_ticket));
    const std::string* ticket_en = translator_logic::FindTranslation(cp932_map, runtime_ticket);
    ASSERT_NE(ticket_en, nullptr);
    EXPECT_EQ(*ticket_en, "It says tonight's train ticket costs 100 EUR.");

    std::string runtime_nul_recovered;
    ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(kJpLine7EmbeddedNul, runtime_nul_recovered));
    const std::string* nul_recovered_en =
        translator_logic::FindTranslation(cp932_map, runtime_nul_recovered);
    ASSERT_NE(nul_recovered_en, nullptr);
    EXPECT_EQ(*nul_recovered_en, "\"Hello world.\"");

    std::string runtime_high_byte_recovered;
    ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(
        kJpLine8RawHighByte, runtime_high_byte_recovered));
    const std::string* high_byte_recovered_en =
        translator_logic::FindTranslation(cp932_map, runtime_high_byte_recovered);
    ASSERT_NE(high_byte_recovered_en, nullptr);
    EXPECT_EQ(*high_byte_recovered_en, "\"Distant radio waves mingled in the night sky.\"");
}

TEST(TranslatePipelineCt,
     RecoversMaxTokensTruncationCountShiftAndRateLimitRewindWithoutCorruptingCache) {
    constexpr int kFourLineBatch = 4;
    constexpr int kTotalTwelveLines = 12;

    const ScopedTempDir sandbox("fav_ct_max_tokens_shift_and_429_rewind");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "translation_cache_gemini.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();

    std::vector<std::string> jp_lines;
    jp_lines.reserve(static_cast<std::size_t>(kTotalTwelveLines));
    {
        fav::Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        const std::uint32_t haru_sub = append_speaker_subroutine(body, "　ハル　");
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        for (int i = 0; i < kTotalTwelveLines; ++i) {
            const std::string jp =
                "「桜の夜道を歩く台詞番号" + std::to_string(i + 1) + "」";
            jp_lines.push_back(jp);
            append_spoken_line(body, (i % 2 == 0) ? kuro_sub : haru_sub, jp);
        }
        body.push_back(kReturnOp);
        fav::write_file(hcb_path, finalize_hcb(body));
    }

    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    // Content-dispatching wire spy: dispatches solely on the requested `<lines_to_translate>`
    // target slice rather than any blind internal call-index counter.
    class ContentDispatchingTrackAEndpoint final : public gm::Endpoint {
    public:
        explicit ContentDispatchingTrackAEndpoint(const std::vector<std::string>& lines)
            : lines_(lines) {}

        bj::value generate_content(std::string_view /*model*/,
                                   const bj::object& wire_request,
                                   int /*timeout_sec*/) override {
            recorded_requests_.push_back(wire_request);
            const std::string user_prompt = extract_wire_user_prompt(wire_request);
            const std::string targets = extract_lines_to_translate_section(user_prompt);

            auto has_target = [&](std::size_t zero_idx) {
                return targets.find(lines_[zero_idx]) != std::string::npos;
            };

            // Batch 1 full 4-line slice [0..4): hits MAX_TOKENS mid-sentence on line 3.
            if (has_target(0u) && has_target(3u)) {
                return make_wire_response(
                    "MAX_TOKENS", kPromptTokens, kCandidateTokens, kHealthyThoughts,
                    "1. \"Walk line 1.\"\n"
                    "2. \"Walk line 2.\"\n"
                    "3. \"Cut off mid-sent");
            }
            // Batch 2 full 4-line slice [4..8): merges two lines and returns only 3/4.
            if (has_target(4u) && has_target(7u)) {
                return make_wire_response(
                    "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
                    "1. \"Shifted 1.\"\n2. \"Shifted 2.\"\n3. \"Shifted 3.\"\n");
            }
            // Batch 3 [8..12): first attempt hits HTTP 429; retry after rewind succeeds.
            if (has_target(8u) && !rate_limited_once_) {
                rate_limited_once_ = true;
                throw gm::RateLimitError("HTTP 429 rate limit reached");
            }

            // Any clean recovered sub-slice or post-429 batch translates its exact targets.
            std::string body_out;
            int out_num = 0;
            for (std::size_t idx = 0u; idx < lines_.size(); ++idx) {
                if (has_target(idx)) {
                    ++out_num;
                    body_out += std::to_string(out_num) + ". \"Walk line " +
                                std::to_string(idx + 1u) + ".\"\n";
                }
            }
            return make_wire_response(
                "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts, body_out);
        }

        const std::vector<bj::object>& recorded_requests() const noexcept {
            return recorded_requests_;
        }

    private:
        const std::vector<std::string>& lines_;
        std::vector<bj::object> recorded_requests_;
        bool rate_limited_once_ = false;
    };

    ContentDispatchingTrackAEndpoint endpoint(jp_lines);
    tr::TranslateOptions opt;
    opt.batch_size = kFourLineBatch;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = (dir / "last_gemini_translate").u8string();

    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_FALSE(endpoint.recorded_requests().empty());
    EXPECT_FALSE(has_any_tmp_files(dir));

    // Track A verification: EVERY request keeps `maxOutputTokens = 65536`,
    // `SYSTEM_PROMPT` (`<character_dossier>`), and sliding `<previous_context>` / `<context_after>`.
    bool saw_tail_3_4 = false;
    bool saw_right_half_7_8 = false;
    for (std::size_t c = 0u; c < endpoint.recorded_requests().size(); ++c) {
        const bj::object& req = endpoint.recorded_requests().at(c);
        EXPECT_EQ(extract_wire_max_output_tokens(req), gm::kMaxOutputTokens) << "call=" << c;
        EXPECT_NE(extract_wire_system_prompt(req).find("<character_dossier>"),
                  std::string::npos) << "call=" << c;
        const std::string usr = extract_wire_user_prompt(req);
        const std::string targets = extract_lines_to_translate_section(usr);
        if (targets.find(jp_lines[2u]) != std::string::npos &&
            targets.find(jp_lines[0u]) == std::string::npos) {
            saw_tail_3_4 = true;
            EXPECT_NE(usr.find("EN: \"Walk line 1.\""), std::string::npos) << usr;
            EXPECT_NE(usr.find("EN: \"Walk line 2.\""), std::string::npos) << usr;
            EXPECT_NE(usr.find("</context_after>"), std::string::npos) << usr;
        }
        if (targets.find(jp_lines[6u]) != std::string::npos &&
            targets.find(jp_lines[4u]) == std::string::npos) {
            saw_right_half_7_8 = true;
            EXPECT_NE(usr.find("EN: \"Walk line 5.\""), std::string::npos) << usr;
            EXPECT_NE(usr.find("EN: \"Walk line 6.\""), std::string::npos) << usr;
            EXPECT_NE(usr.find("</context_after>"), std::string::npos) << usr;
        }
    }
    EXPECT_TRUE(saw_tail_3_4);
    EXPECT_TRUE(saw_right_half_7_8);

    const tr::Cache cache = tr::load_cache(cache_path);
    ASSERT_EQ(jp_lines.size(), static_cast<std::size_t>(kTotalTwelveLines));
    for (int i = 0; i < kTotalTwelveLines; ++i) {
        const std::string* en = cache.get(jp_lines[static_cast<std::size_t>(i)]);
        ASSERT_NE(en, nullptr) << "Missing recovered line " << (i + 1);
        EXPECT_EQ(*en, "\"Walk line " + std::to_string(i + 1) + ".\"");
    }

    translator_logic::TranslationMap utf8_map;
    ASSERT_TRUE(translator_logic::LoadTsvFile(tsv_path, utf8_map));
    for (int i = 0; i < kTotalTwelveLines; ++i) {
        const std::string* tsv_en = translator_logic::FindTranslation(
            utf8_map, jp_lines[static_cast<std::size_t>(i)]);
        ASSERT_NE(tsv_en, nullptr) << "Missing TSV row for line " << (i + 1);
        EXPECT_EQ(*tsv_en, "\"Walk line " + std::to_string(i + 1) + ".\"");
    }
}

TEST(TranslatePipelineCt, RefusedSpeakerGateStopsBeforeSpendingOrMutatingExistingFiles) {
    constexpr int kRefusedGateExitCode = 2;

    const ScopedTempDir sandbox("fav_ct_refused_gate");
    const fs::path& dir = sandbox.path();
    const std::string cache = (dir / "cache.json").u8string();
    const std::string out = (dir / "translated.json").u8string();
    const std::string tsv = (dir / "translation_table.tsv").u8string();
    const std::string sentinel = "{\"朝が来た。\": \"Morning came.\"}";
    fav::write_file(cache, sentinel);
    fav::write_file(out, sentinel);

    QueuedEndpoint endpoint;
    tr::TranslateOptions opt;
    opt.hcb_file = (dir / "missing_Sakura.hcb").u8string();
    opt.input_file = (dir / "extracted.json").u8string();
    opt.cache_file = cache;
    opt.output_file = out;
    opt.tsv_file = tsv;
    opt.last_translate_dir = (dir / "last").u8string();
    opt.endpoint = &endpoint;
    opt.fresh_run = true;

    EXPECT_EQ(tr::translate_all(opt), kRefusedGateExitCode);
    EXPECT_EQ(endpoint.call_count(), 0u);
    const fav::Bytes cache_after = fav::read_file(cache);
    const fav::Bytes out_after = fav::read_file(out);
    EXPECT_EQ(std::string(cache_after.begin(), cache_after.end()), sentinel);
    EXPECT_EQ(std::string(out_after.begin(), out_after.end()), sentinel);
    EXPECT_FALSE(fs::exists(fs::u8path(tsv)));
}

TEST(TranslatePipelineCt, BatchOneZeroThoughtAbortsWithoutMutatingCacheOrCallingNextBatch) {
    constexpr int kBatchSize = 4;
    constexpr int kTotalTwoBatchLines = 8;

    const ScopedTempDir sandbox("fav_ct_batch1_zero_thought_abort");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "cache.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();

    {
        fav::Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        for (int i = 0; i < kTotalTwoBatchLines; ++i) {
            append_spoken_line(
                body, kuro_sub, "「夜の桜が揺れる場面番号" + std::to_string(i + 1) + "」");
        }
        body.push_back(kReturnOp);
        fav::write_file(hcb_path, finalize_hcb(body));
    }
    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    const std::string initial_cache = "{\"朝が来た。\": \"Morning came.\"}";
    fav::write_file(cache_path, initial_cache);

    QueuedEndpoint endpoint;
    endpoint.enqueue("「夜の桜が揺れる場面番号1」", make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kZeroTokens,
        make_numbered_block("ZeroThought", kBatchSize)));

    tr::TranslateOptions opt;
    opt.batch_size = kBatchSize;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = (dir / "last_gemini_translate").u8string();

    EXPECT_EQ(tr::translate_all(opt), kFatalRuntimeExitCode);
    ASSERT_EQ(endpoint.call_count(), 1u);
    EXPECT_EQ(extract_wire_max_output_tokens(endpoint.recorded_requests().at(0u)),
              gm::kMaxOutputTokens);
    EXPECT_NE(extract_wire_system_prompt(endpoint.recorded_requests().at(0u))
                  .find("<character_dossier>"),
              std::string::npos);
    EXPECT_FALSE(has_any_tmp_files(dir));

    const fav::Bytes disk_cache = fav::read_file(cache_path);
    EXPECT_EQ(std::string(disk_cache.begin(), disk_cache.end()), initial_cache);
    EXPECT_FALSE(fs::exists(fs::u8path(output_path)));
    EXPECT_FALSE(fs::exists(fs::u8path(tsv_path)));
}

TEST(TranslatePipelineCt, RefusalBisectionRescuesSiblingLinesWithoutTrippingZeroThoughtBreaker) {
    constexpr int kBatchSize = 4;
    constexpr std::size_t kBatchLineCount = 4u;
    constexpr std::size_t kRescuedSiblingCount = 3u;
    constexpr std::size_t kExpectedBlockedLeafCount = 1u;

    const ScopedTempDir sandbox("fav_ct_refusal_bisection");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "cache.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();
    const std::string log_dir = (dir / "last_gemini_translate").u8string();

    constexpr const char* kPreCachedLead = "「今夜も月が明るいね」";
    constexpr const char* kLines[] = {
        "「窓の外で桜が揺れている」",
        "「静かな夜の風が頬を撫でた」",
        "「兎蛙あず咲の影が廊下に重なった」",
        "「禁則対象の台詞がここにある」",
    };
    {
        fav::Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        append_spoken_line(body, kuro_sub, kPreCachedLead);
        for (const char* jp : kLines) {
            append_spoken_line(body, kuro_sub, jp);
        }
        body.push_back(kReturnOp);
        fav::write_file(hcb_path, finalize_hcb(body));
    }
    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    tr::Cache seed_cache;
    seed_cache.set(kPreCachedLead, "\"The moon is bright tonight too.\"");
    tr::save_cache(seed_cache, cache_path);

    // Content-dispatching input-filter oracle: refuses whenever the forbidden line `kLines[3]`
    // is present in `<lines_to_translate>`, OR when `kLines[2]`'s `<context_after>` includes
    // adjacent `kLines[3]` on a single-line probe (testing Step 2.1 narrowed context recovery).
    class ContentDispatchingRefusalEndpoint final : public gm::Endpoint {
    public:
        explicit ContentDispatchingRefusalEndpoint(
            const char* const (&lines)[kBatchLineCount])
            : lines_(lines) {}

        bj::value generate_content(std::string_view /*model*/,
                                   const bj::object& wire_request,
                                   int /*timeout_sec*/) override {
            recorded_requests_.push_back(wire_request);
            const std::string usr = extract_wire_user_prompt(wire_request);
            const std::string targets = extract_lines_to_translate_section(usr);

            if (targets.find(lines_[kRescuedSiblingCount]) != std::string::npos) {
                return make_wire_response(
                    "PROHIBITED_CONTENT", kPromptTokens, kZeroTokens, kZeroTokens, "");
            }
            if (targets.find(lines_[kRescuedSiblingCount - 1u]) != std::string::npos &&
                usr.find(lines_[kRescuedSiblingCount]) != std::string::npos) {
                return make_wire_response(
                    "PROHIBITED_CONTENT", kPromptTokens, kZeroTokens, kZeroTokens, "");
            }

            static constexpr const char* kTranslations[kRescuedSiblingCount] = {
                "\"Cherry blossoms sway outside the window.\"",
                "\"A quiet night breeze brushed my cheek.\"",
                "\"Toa Azusaki's shadow overlapped in the hallway.\"",
            };
            std::string out;
            int n = 0;
            for (std::size_t i = 0u; i < kRescuedSiblingCount; ++i) {
                if (targets.find(lines_[i]) != std::string::npos) {
                    ++n;
                    out += std::to_string(n) + ". " + kTranslations[i] + "\n";
                }
            }
            return make_wire_response("STOP", kPromptTokens, kCandidateTokens, kZeroTokens, out);
        }

        const std::vector<bj::object>& recorded_requests() const noexcept {
            return recorded_requests_;
        }

    private:
        const char* const (&lines_)[kBatchLineCount];
        std::vector<bj::object> recorded_requests_;
    };

    ContentDispatchingRefusalEndpoint endpoint(kLines);
    tr::TranslateOptions opt;
    opt.batch_size = kBatchSize;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = log_dir;

    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_FALSE(endpoint.recorded_requests().empty());
    EXPECT_FALSE(has_any_tmp_files(dir));

    bool saw_multi_line_subslice_with_dossier = false;
    bool saw_narrowed_leaf_with_prev_only = false;
    bool saw_isolated_empty_context_leaf = false;
    for (const bj::object& req : endpoint.recorded_requests()) {
        EXPECT_EQ(extract_wire_max_output_tokens(req), gm::kMaxOutputTokens);
        const std::string sys = extract_wire_system_prompt(req);
        const std::string usr = extract_wire_user_prompt(req);
        const bool is_single_line =
            usr.find("Output EXACTLY 1 numbered translations") != std::string::npos;

        if (!is_single_line) {
            // Every multi-line slice MUST preserve full SYSTEM_PROMPT + <previous_context>.
            EXPECT_NE(sys.find("<character_dossier>"), std::string::npos);
            EXPECT_NE(usr.find("</previous_context>"), std::string::npos);
            if (usr.find("Output EXACTLY 2 numbered translations") != std::string::npos) {
                saw_multi_line_subslice_with_dossier = true;
            }
        } else if (sys.find("<character_dossier>") == std::string::npos) {
            // Every NEUTRAL_SYSTEM_PROMPT leaf call MUST retain SFW <name_reference>.
            EXPECT_NE(sys.find("<name_reference>"), std::string::npos);
            EXPECT_NE(sys.find("Toa Azusaki"), std::string::npos);
            if (usr.find("</previous_context>") != std::string::npos &&
                usr.find("</context_after>") == std::string::npos) {
                saw_narrowed_leaf_with_prev_only = true;
            }
            if (usr.find("</previous_context>") == std::string::npos &&
                usr.find("</context_after>") == std::string::npos) {
                saw_isolated_empty_context_leaf = true;
            }
        }
    }
    EXPECT_TRUE(saw_multi_line_subslice_with_dossier);
    EXPECT_TRUE(saw_narrowed_leaf_with_prev_only);
    EXPECT_TRUE(saw_isolated_empty_context_leaf);

    const tr::Cache saved = tr::load_cache(cache_path);
    ASSERT_NE(saved.get(kLines[0]), nullptr);
    EXPECT_EQ(*saved.get(kLines[0]), "\"Cherry blossoms sway outside the window.\"");
    ASSERT_NE(saved.get(kLines[1]), nullptr);
    EXPECT_EQ(*saved.get(kLines[1]), "\"A quiet night breeze brushed my cheek.\"");
    ASSERT_NE(saved.get(kLines[2]), nullptr);
    EXPECT_EQ(*saved.get(kLines[2]), "\"Toa Azusaki's shadow overlapped in the hallway.\"");
    EXPECT_FALSE(saved.contains(kLines[3]));

    const fs::path blocked_path = fs::u8path(log_dir) / "blocked_lines.json";
    ASSERT_TRUE(fs::exists(blocked_path));
    const bj::array blocked = fav::json_parse_file(blocked_path.u8string()).as_array();
    ASSERT_EQ(blocked.size(), kExpectedBlockedLeafCount);
    EXPECT_EQ(std::string(blocked[0].as_object().at("jp").as_string()),
              kLines[kRescuedSiblingCount]);
    EXPECT_EQ(std::string(blocked[0].as_object().at("reason").as_string()),
              "PROHIBITED_CONTENT");
}

TEST(TranslatePipelineCt,
     EmptyCandidateApiErrorSplitsImmediatelyRescuesSiblingsAndRecordsNoTextLeaf) {
    constexpr int kBatchSize = 4;
    constexpr std::size_t kBatchLineCount = 4u;
    constexpr std::size_t kRescuedSiblingCount = 3u;
    constexpr std::size_t kExpectedBlockedLeafCount = 1u;

    const ScopedTempDir sandbox("fav_ct_empty_candidate_bisection");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "cache.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();
    const std::string log_dir = (dir / "last_gemini_translate").u8string();

    constexpr const char* kLines[] = {
        "「桜の花びらが窓辺を舞った」",
        "「静かな夜に時計の音が響いた」",
        "「二人の約束は今も胸に残っている」",
        "「思考暴走を引き起こす難解な一行」",
    };
    {
        fav::Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        for (const char* jp : kLines) {
            append_spoken_line(body, kuro_sub, jp);
        }
        body.push_back(kReturnOp);
        fav::write_file(hcb_path, finalize_hcb(body));
    }
    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    // Content-dispatching thought-spiral oracle: triggers thought-only MAX_TOKENS
    // whenever `kLines[3]` is an active translation target inside `<lines_to_translate>`.
    class ContentDispatchingThoughtSpiralEndpoint final : public gm::Endpoint {
    public:
        explicit ContentDispatchingThoughtSpiralEndpoint(
            const char* const (&lines)[kBatchLineCount])
            : lines_(lines) {}

        bj::value generate_content(std::string_view /*model*/,
                                   const bj::object& wire_request,
                                   int /*timeout_sec*/) override {
            recorded_requests_.push_back(wire_request);
            const std::string usr = extract_wire_user_prompt(wire_request);
            const std::string targets = extract_lines_to_translate_section(usr);

            if (targets.find(lines_[kRescuedSiblingCount]) != std::string::npos) {
                bj::object thought_part;
                thought_part["thought"] = true;
                thought_part["text"] = "internal reasoning exhausted token ceiling...";
                bj::array parts;
                parts.emplace_back(std::move(thought_part));
                bj::object content;
                content["role"] = "model";
                content["parts"] = std::move(parts);
                bj::object candidate;
                candidate["content"] = std::move(content);
                candidate["finishReason"] = "MAX_TOKENS";
                bj::array candidates;
                candidates.emplace_back(std::move(candidate));
                bj::object usage;
                usage["promptTokenCount"] = kPromptTokens;
                usage["candidatesTokenCount"] = kZeroTokens;
                usage["thoughtsTokenCount"] = gm::kMinOutputTokens;
                usage["cachedContentTokenCount"] = kZeroTokens;
                bj::object response;
                response["candidates"] = std::move(candidates);
                response["usageMetadata"] = std::move(usage);
                return response;
            }

            static constexpr const char* kTranslations[kRescuedSiblingCount] = {
                "\"Cherry blossom petals danced by the window.\"",
                "\"The clock ticked through the quiet night.\"",
                "\"Our promise still lingers in my heart.\"",
            };
            std::string out;
            int n = 0;
            for (std::size_t i = 0u; i < kRescuedSiblingCount; ++i) {
                if (targets.find(lines_[i]) != std::string::npos) {
                    ++n;
                    out += std::to_string(n) + ". " + kTranslations[i] + "\n";
                }
            }
            return make_wire_response(
                "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts, out);
        }

        const std::vector<bj::object>& recorded_requests() const noexcept {
            return recorded_requests_;
        }

    private:
        const char* const (&lines_)[kBatchLineCount];
        std::vector<bj::object> recorded_requests_;
    };

    ContentDispatchingThoughtSpiralEndpoint endpoint(kLines);
    tr::TranslateOptions opt;
    opt.batch_size = kBatchSize;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = log_dir;

    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_FALSE(endpoint.recorded_requests().empty());
    EXPECT_FALSE(has_any_tmp_files(dir));

    bool saw_left_half = false;
    bool saw_line3_leaf = false;
    for (std::size_t c = 0u; c < endpoint.recorded_requests().size(); ++c) {
        const bj::object& req = endpoint.recorded_requests().at(c);
        EXPECT_EQ(extract_wire_max_output_tokens(req), gm::kMaxOutputTokens) << "call=" << c;
        EXPECT_NE(extract_wire_system_prompt(req).find("<character_dossier>"),
                  std::string::npos) << "call=" << c;
        const std::string usr = extract_wire_user_prompt(req);
        const std::string targets = extract_lines_to_translate_section(usr);
        if (targets.find(kLines[0]) != std::string::npos &&
            targets.find(kLines[2]) == std::string::npos) {
            saw_left_half = true;
            EXPECT_NE(usr.find("</context_after>"), std::string::npos) << usr;
        }
        if (targets.find(kLines[2]) != std::string::npos &&
            targets.find(kLines[3]) == std::string::npos) {
            saw_line3_leaf = true;
            EXPECT_NE(usr.find("</previous_context>"), std::string::npos) << usr;
            EXPECT_NE(usr.find("EN: \"Cherry blossom petals danced by the window.\""),
                      std::string::npos) << usr;
            EXPECT_NE(usr.find("</context_after>"), std::string::npos) << usr;
        }
    }
    EXPECT_TRUE(saw_left_half);
    EXPECT_TRUE(saw_line3_leaf);

    const tr::Cache saved = tr::load_cache(cache_path);
    ASSERT_NE(saved.get(kLines[0]), nullptr);
    EXPECT_EQ(*saved.get(kLines[0]), "\"Cherry blossom petals danced by the window.\"");
    ASSERT_NE(saved.get(kLines[1]), nullptr);
    EXPECT_EQ(*saved.get(kLines[1]), "\"The clock ticked through the quiet night.\"");
    ASSERT_NE(saved.get(kLines[2]), nullptr);
    EXPECT_EQ(*saved.get(kLines[2]), "\"Our promise still lingers in my heart.\"");
    EXPECT_FALSE(saved.contains(kLines[3]));

    const fs::path blocked_path = fs::u8path(log_dir) / "blocked_lines.json";
    ASSERT_TRUE(fs::exists(blocked_path));
    const bj::array blocked = fav::json_parse_file(blocked_path.u8string()).as_array();
    ASSERT_EQ(blocked.size(), kExpectedBlockedLeafCount);
    EXPECT_EQ(std::string(blocked[0].as_object().at("jp").as_string()),
              kLines[kRescuedSiblingCount]);
    EXPECT_EQ(std::string(blocked[0].as_object().at("reason").as_string()), "NO_TEXT_OUTPUT");
}

TEST(TranslatePipelineCt, ConsecutiveApiErrorsAbortWithCacheFlushAndResetOnProgress) {
    constexpr int kBatchSize = 2;
    constexpr int kTotalBatches = 12;
    constexpr int kTotalLines = kBatchSize * kTotalBatches;
    constexpr std::size_t kExpectedCallsBeforeAbort = 11u;
    constexpr std::size_t kBatchSixFirstLineIdx = 10u;
    constexpr std::size_t kBatchSixSecondLineIdx = 11u;
    constexpr std::size_t kUnreachedBatchTwelveIdx = 22u;

    const ScopedTempDir sandbox("fav_ct_consecutive_api_error_breaker");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "cache.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();

    std::vector<std::string> jp_lines;
    jp_lines.reserve(static_cast<std::size_t>(kTotalLines));
    {
        fav::Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        for (int i = 0; i < kTotalLines; ++i) {
            const std::string jp = "「連続障害検証の台詞番号" + std::to_string(i + 1) + "」";
            jp_lines.push_back(jp);
            append_spoken_line(body, kuro_sub, jp);
        }
        body.push_back(kReturnOp);
        fav::write_file(hcb_path, finalize_hcb(body));
    }
    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    class FaultingEndpoint final : public gm::Endpoint {
    public:
        explicit FaultingEndpoint(const std::vector<std::string>& lines)
            : lines_(lines) {}

        bj::value generate_content(std::string_view /*model*/,
                                   const bj::object& wire_request,
                                   int /*timeout_sec*/) override {
            recorded_requests_.push_back(wire_request);
            const std::string targets =
                extract_lines_to_translate_section(extract_wire_user_prompt(wire_request));
            // Batch 1 (lines 0..1): OK -> progress
            // Batches 2..5 (lines 2..9): 4 consecutive ApiErrors (below limit 5) -> continue
            // Batch 6 (lines 10..11): OK -> progress resets consecutive_api_errors to 0
            // Batches 7..11 (lines 12..21): 5 consecutive ApiErrors -> must flush cache and abort!
            if (targets.find(lines_[0u]) != std::string::npos) {
                return make_wire_response(
                    "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
                    "1. \"Batch one line one.\"\n2. \"Batch one line two.\"\n");
            }
            if (targets.find(lines_[kBatchSixFirstLineIdx]) != std::string::npos) {
                return make_wire_response(
                    "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
                    "1. \"Batch six line one.\"\n2. \"Batch six line two.\"\n");
            }
            throw gm::ApiError("HTTP 503 upstream overloaded");
        }

        const std::vector<bj::object>& recorded_requests() const noexcept {
            return recorded_requests_;
        }

    private:
        const std::vector<std::string>& lines_;
        std::vector<bj::object> recorded_requests_;
    };

    FaultingEndpoint endpoint(jp_lines);
    tr::TranslateOptions opt;
    opt.batch_size = kBatchSize;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = (dir / "last_gemini_translate").u8string();

    ASSERT_EQ(tr::translate_all(opt), kFatalRuntimeExitCode);
    ASSERT_EQ(endpoint.recorded_requests().size(), kExpectedCallsBeforeAbort);
    for (const bj::object& req : endpoint.recorded_requests()) {
        EXPECT_EQ(extract_wire_max_output_tokens(req), gm::kMaxOutputTokens);
        // Verify Batch 12 (`jp_lines[22]`) was never dispatched after Batch 11 tripped the breaker.
        const std::string targets =
            extract_lines_to_translate_section(extract_wire_user_prompt(req));
        EXPECT_EQ(targets.find(jp_lines[kUnreachedBatchTwelveIdx]), std::string::npos);
    }
    EXPECT_FALSE(has_any_tmp_files(dir));

    // Cache must be atomically flushed with Batch 1 and Batch 6 preserved,
    // and Batch 12 never reached.
    const tr::Cache saved = tr::load_cache(cache_path);
    ASSERT_NE(saved.get(jp_lines[0]), nullptr);
    EXPECT_EQ(*saved.get(jp_lines[0]), "\"Batch one line one.\"");
    ASSERT_NE(saved.get(jp_lines[1]), nullptr);
    EXPECT_EQ(*saved.get(jp_lines[1]), "\"Batch one line two.\"");
    ASSERT_NE(saved.get(jp_lines[kBatchSixFirstLineIdx]), nullptr);
    EXPECT_EQ(*saved.get(jp_lines[kBatchSixFirstLineIdx]), "\"Batch six line one.\"");
    ASSERT_NE(saved.get(jp_lines[kBatchSixSecondLineIdx]), nullptr);
    EXPECT_EQ(*saved.get(jp_lines[kBatchSixSecondLineIdx]), "\"Batch six line two.\"");
    EXPECT_FALSE(saved.contains(jp_lines[2]));
    EXPECT_FALSE(saved.contains(jp_lines[kUnreachedBatchTwelveIdx]));
}

TEST(TranslatePipelineCt, MaxBudgetEurCapStopsCleanlyAfterFirstBatchAndFlushesCache) {
    constexpr int kBatchSize = 4;
    constexpr int kTotalBudgetTestLines = 8;
    constexpr std::int64_t kHighPromptTokens = 5000;
    constexpr std::int64_t kHighCandidateTokens = 1000;
    constexpr std::int64_t kHighThoughtTokens = 1000;
    constexpr double kTightBudgetEur = 0.01;

    const ScopedTempDir sandbox("fav_ct_budget_cap");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "cache.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();

    std::vector<std::string> lines;
    {
        fav::Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        for (int i = 0; i < kTotalBudgetTestLines; ++i) {
            const std::string jp = "「予算上限テストの台詞" + std::to_string(i + 1) + "」";
            lines.push_back(jp);
            append_spoken_line(body, kuro_sub, jp);
        }
        body.push_back(kReturnOp);
        fav::write_file(hcb_path, finalize_hcb(body));
    }
    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    QueuedEndpoint endpoint;
    endpoint.enqueue(lines[0u], make_wire_response(
        "STOP", kHighPromptTokens, kHighCandidateTokens, kHighThoughtTokens,
        make_numbered_block("Budget", kBatchSize)));

    tr::TranslateOptions opt;
    opt.batch_size = kBatchSize;
    opt.max_budget_eur = kTightBudgetEur;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = (dir / "last_gemini_translate").u8string();

    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_EQ(endpoint.call_count(), 1u);
    const bj::object& budget_req = endpoint.recorded_requests().at(0u);
    EXPECT_EQ(extract_wire_max_output_tokens(budget_req), gm::kMaxOutputTokens);
    EXPECT_NE(extract_wire_system_prompt(budget_req).find("<character_dossier>"),
              std::string::npos);
    const std::string budget_usr = extract_wire_user_prompt(budget_req);
    EXPECT_EQ(extract_lines_to_translate_section(budget_usr).find(lines[4u]),
              std::string::npos);
    EXPECT_NE(budget_usr.find(lines[4u]), std::string::npos);
    EXPECT_FALSE(has_any_tmp_files(dir));

    const tr::Cache saved = tr::load_cache(cache_path);
    ASSERT_NE(saved.get(lines[0]), nullptr);
    EXPECT_EQ(*saved.get(lines[0]), "Budget line 1.");
    EXPECT_FALSE(saved.contains(lines[4]));
}

TEST(TranslatePipelineCt, NonDialogueAssetPathsAndSpriteTagsBypassLlmCacheAndTsv) {
    const ScopedTempDir sandbox("fav_ct_asset_immunity");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "cache.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();

    constexpr const char* kAssetStrings[] = {
        "graph_bs/CHR_クロ_基_私服ネコU",
        "graph_bg/BG01_夜",
        "_制服_吹出L",
        "_私服めがね_吹出R",
    };
    constexpr const char* kDialogue1 = "「今夜も桜が綺麗だね」";
    constexpr const char* kDialogue2 = "「ずっと隣にいてくれる？」";

    {
        fav::Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        for (const char* asset : kAssetStrings) {
            append_hcb_push_string(body, asset);
        }
        append_spoken_line(body, kuro_sub, kDialogue1);
        append_spoken_line(body, kuro_sub, kDialogue2);
        body.push_back(kReturnOp);
        fav::write_file(hcb_path, finalize_hcb(body));
    }

    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    QueuedEndpoint endpoint;
    endpoint.enqueue(kDialogue1, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        "1. \"The cherry blossoms are lovely tonight.\"\n"
        "2. \"Will you stay right beside me?\"\n"));

    constexpr int kAssetImmunityBatchSize = 10;
    tr::TranslateOptions opt;
    opt.batch_size = kAssetImmunityBatchSize;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = (dir / "last_gemini_translate").u8string();

    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_EQ(endpoint.call_count(), 1u);

    // Verify ZERO asset/sprite strings entered the LLM request prompt.
    const std::string sent_prompt(
        endpoint.recorded_requests().at(0u)
            .at("contents").as_array().at(0u).as_object()
            .at("parts").as_array().at(0u).as_object()
            .at("text").as_string());
    EXPECT_NE(sent_prompt.find("Output EXACTLY 2 numbered translations"), std::string::npos)
        << sent_prompt;
    for (const char* asset : kAssetStrings) {
        EXPECT_EQ(sent_prompt.find(asset), std::string::npos) << asset;
    }

    // Verify ZERO asset/sprite strings entered cache.json or translation_table.tsv.
    const tr::Cache cache = tr::load_cache(cache_path);
    translator_logic::TranslationMap utf8_map;
    ASSERT_TRUE(translator_logic::LoadTsvFile(tsv_path, utf8_map));
    for (const char* asset : kAssetStrings) {
        EXPECT_FALSE(cache.contains(asset)) << asset;
        EXPECT_EQ(translator_logic::FindTranslation(utf8_map, asset), nullptr) << asset;
    }

    ASSERT_NE(translator_logic::FindTranslation(utf8_map, kDialogue1), nullptr);
    EXPECT_EQ(*translator_logic::FindTranslation(utf8_map, kDialogue1),
              "\"The cherry blossoms are lovely tonight.\"");
    ASSERT_NE(translator_logic::FindTranslation(utf8_map, kDialogue2), nullptr);
    EXPECT_EQ(*translator_logic::FindTranslation(utf8_map, kDialogue2),
              "\"Will you stay right beside me?\"");
}

TEST(TranslatePipelineCt, RebuildTableShrinkingSetAndCachePurgeRemovesStaleCorruptEntries) {
    const ScopedTempDir sandbox("fav_ct_rebuild_shrinking_set");
    const fs::path& dir = sandbox.path();
    const std::string translated_path = (dir / "translated_text.json").u8string();
    const std::string cache_path = (dir / "translation_cache_gemini.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();

    auto make_doc = [](bj::array lines) {
        bj::object script;
        script["lines"] = std::move(lines);
        bj::object root;
        root["Sakura.hcb"] = std::move(script);
        return bj::serialize(bj::value(std::move(root)));
    };
    auto row = [](const char* jp, const char* en) {
        bj::object o;
        o["content"] = jp;
        o["translated"] = en;
        return o;
    };

    // Pass 1: dirty cache & translated_text.json containing valid dialogue, sprite tag,
    // asset path, and non-ASCII/leaked-JP rows.
    fav::write_file(translated_path, make_doc(bj::array{
        row("「おはよう」", "\"Good morning.\""),
        row("「また明日」", "\"See you tomorrow.\""),
        row("「十夜」", "「十夜」"),
        row("_制服_吹出L", "_Uniform_Bubble L"),
        row("graph_bs/CHR_クロ_基_私服ネコU", "CHR Kuro U"),
    }));
    tr::Cache dirty_cache;
    dirty_cache.set("「おはよう」", "\"Good morning.\"");
    dirty_cache.set("「また明日」", "\"See you tomorrow.\"");
    dirty_cache.set("_制服_吹出L", "_Uniform_Bubble L");
    dirty_cache.set("graph_bs/CHR_クロ_基_私服ネコU", "CHR Kuro U");
    dirty_cache.set("「十夜」", "Tōya");
    tr::save_cache(dirty_cache, cache_path);

    constexpr std::size_t kExpectedPass1ValidRows = 2u;
    constexpr std::size_t kExpectedPurgedDirtyEntries = 3u;
    constexpr std::size_t kExpectedShrunkRows = 1u;

    ASSERT_EQ(fav::build_tsv::run_build(translated_path, cache_path, tsv_path),
              kSuccessExitCode);
    {
        translator_logic::TranslationMap pass1_map;
        ASSERT_TRUE(translator_logic::LoadTsvFile(tsv_path, pass1_map));
        ASSERT_EQ(pass1_map.size(), kExpectedPass1ValidRows);
        EXPECT_EQ(translator_logic::FindTranslation(pass1_map, "「十夜」"), nullptr);
    }

    // Purge dirty cache and shrink translated_text.json to only line 1 -> Pass 2 rebuild
    // must drop the removed line and keep zero stale/corrupt/asset rows.
    tr::Cache cleaned = tr::load_cache(cache_path);
    EXPECT_EQ(tr::purge_failed_entries(cleaned), kExpectedPurgedDirtyEntries);
    tr::save_cache(cleaned, cache_path);

    fav::write_file(translated_path, make_doc(bj::array{
        row("「おはよう」", "\"Good morning.\""),
    }));
    ASSERT_EQ(fav::build_tsv::run_build(translated_path, cache_path, tsv_path),
              kSuccessExitCode);
    EXPECT_FALSE(has_any_tmp_files(dir));

    translator_logic::TranslationMap utf8_map;
    ASSERT_TRUE(translator_logic::LoadTsvFile(tsv_path, utf8_map));
    ASSERT_EQ(utf8_map.size(), kExpectedShrunkRows);
    ASSERT_NE(translator_logic::FindTranslation(utf8_map, "「おはよう」"), nullptr);
    EXPECT_EQ(*translator_logic::FindTranslation(utf8_map, "「おはよう」"),
              "\"Good morning.\"");
    EXPECT_EQ(translator_logic::FindTranslation(utf8_map, "「また明日」"), nullptr);
    EXPECT_EQ(translator_logic::FindTranslation(utf8_map, "_制服_吹出L"), nullptr);
    EXPECT_EQ(translator_logic::FindTranslation(utf8_map, "graph_bs/CHR_クロ_基_私服ネコU"),
              nullptr);
}

TEST(TranslatePipelineCt, UpperTailTranslatedLinesFitFvpDialogueAndBacklogBoxes) {
    constexpr std::size_t kExpectedScreenshotLen = 198u;
    constexpr std::size_t kExpectedCorpusMaxLen = 292u;
    constexpr std::size_t kExpectedProjectedWorstLen = 346u;
    constexpr std::size_t kExpectedTildeCount = 3u;

    static constexpr std::string_view kEnScreenshot198 =
        "Just like someone speaking to another person for the first time after shutting "
        "themselves away for a long, long while, she sometimes stumbles over her words "
        "here and there until her tongue warms up.";
    static constexpr std::string_view kEnCorpusMax292 =
        "Even though the final evening train had already vanished beyond the distant "
        "crossing, she kept watching the pale pink cherry blossom petals drift silently "
        "across the moonlit platform as if waiting for a promise that neither of them "
        "had ever dared to speak aloud before the quiet winter ended.";
    static constexpr std::string_view kEnProjectedWorst346 =
        "\"Whenever the warm night wind carries the faint scent of cherry blossoms through "
        "the open classroom window, I remember how we used to walk down the cobblestone "
        "slope together after dusk, trading silly stories about the shining stars and "
        "swearing that no matter how many seasons passed us by, we would always find our "
        "way back to this quiet hill.\"";
    static constexpr std::string_view kEnTildePunctuation =
        "\"Ehh~? You call that perfect, Taiga~? Even after staying up all night listening "
        "to the spring breeze under the cherry trees~?\"";
    static constexpr std::string_view kEnControlDelimiters =
        "\"The signpost listed <North Gate>, [East Stairs], and {Midnight Bell} together, "
        "warning travelers not to miss the last lantern before dawn.\"";

    static_assert(kEnScreenshot198.size() == kExpectedScreenshotLen);
    static_assert(kEnCorpusMax292.size() == kExpectedCorpusMaxLen);
    static_assert(kEnProjectedWorst346.size() == kExpectedProjectedWorstLen);

    struct UpperTailSample {
        const char* label;
        const char* jp_runtime;
        std::string_view expected_en;
        std::size_t expected_tildes;
    };

    static constexpr UpperTailSample kSamples[] = {
        {
            "screenshot_198",
            "　まるで長いながい間引きこもっていて、久しぶりに人と会話をするのだというふうに、舌先が暖まるまでは言葉を所々詰まらせたりもする。",
            kEnScreenshot198,
            0u,
        },
        {
            "corpus_max_292",
            "　最終電車が遠くの踏切を越えて消えたあとも、彼女はまるで長い冬が終わる前に口にできなかった約束を待つかのように、月明かりのホームを舞う桜を見つめ続けていた。",
            kEnCorpusMax292,
            0u,
        },
        {
            "projected_worst_346",
            "「開け放した教室の窓から夜の風が桜の香りを運んでくるたび、夕暮れの石畳の坂道を二人で歩きながら、いくつ季節が巡ってもまたこの静かな丘へ戻ってこようと誓った夜を思い出すんだ」",
            kEnProjectedWorst346,
            0u,
        },
        {
            "tilde_escape",
            "「えへへ～、大雅ったら、そんな顔してどうしたの～？　まさか完璧だなんて言うつもり～？」",
            kEnTildePunctuation,
            kExpectedTildeCount,
        },
        {
            "fvp_delimiters",
            "「案内板には北門と東階段と真夜中の鐘の合図が全部まとめて書かれていて、夜明け前に最後の灯りを見落とさないよう警告していたんだ」",
            kEnControlDelimiters,
            0u,
        },
    };

    const ScopedTempDir sandbox("fav_ct_upper_tail_2d_gdi_layout");
    const fs::path& dir = sandbox.path();
    const std::string translated_path = (dir / "translated_text.json").u8string();
    const std::string cache_path = (dir / "translation_cache_gemini.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();

    bj::array lines;
    tr::Cache cache;
    for (const auto& sample : kSamples) {
        bj::object entry;
        entry["content"] = sample.jp_runtime;
        entry["translated"] = std::string(sample.expected_en);
        lines.emplace_back(std::move(entry));
        cache.set(sample.jp_runtime, std::string(sample.expected_en));
    }
    bj::object script;
    script["lines"] = std::move(lines);
    bj::object root;
    root["Sakura.hcb"] = std::move(script);
    fav::write_file(translated_path, bj::serialize(bj::value(std::move(root))));
    tr::save_cache(cache, cache_path);

    const fav::Bytes orig_translated = fav::read_file(translated_path);
    const fav::Bytes orig_cache = fav::read_file(cache_path);

    ASSERT_EQ(fav::build_tsv::run_build(translated_path, cache_path, tsv_path),
              kSuccessExitCode);
    EXPECT_FALSE(has_any_tmp_files(dir));
    EXPECT_EQ(fav::read_file(translated_path), orig_translated);
    EXPECT_EQ(fav::read_file(cache_path), orig_cache);

    translator_logic::TranslationMap utf8_map;
    ASSERT_TRUE(translator_logic::LoadTsvFile(tsv_path, utf8_map));
    ASSERT_EQ(utf8_map.size(), std::size(kSamples));

    translator_logic::TranslationMap cp932_map;
    for (const auto& [jp_utf8, en_ascii] : utf8_map) {
        std::string jp_cp932;
        ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(jp_utf8, jp_cp932))
            << "TSV key failed strict CP932 conversion: " << jp_utf8;
        cp932_map.emplace(std::move(jp_cp932), en_ascii);
    }
    ASSERT_EQ(cp932_map.size(), std::size(kSamples));

    std::string meiryo_cp932;
    ASSERT_TRUE(translator_logic::Utf8ToCp932Strict("メイリオ", meiryo_cp932));

    struct FaceProfile {
        const char* name;
        std::string_view probe_face;
        std::string_view global_face;
        std::int16_t font_id;
        bool expect_ms_pgothic_upgrade;
    };

    const FaceProfile profiles[] = {
        {
            "default_ms_pgothic",
            translator_logic::kCp932FaceMsPGothic,
            translator_logic::kCp932FaceMsGothic,
            translator_logic::kFvpFontIdGlobalDefault,
            true,
        },
        {
            "explicit_ms_gothic",
            translator_logic::kCp932FaceMsGothic,
            translator_logic::kCp932FaceMsGothic,
            translator_logic::kFvpFontIdMsGothic,
            false,
        },
        {
            "explicit_meiryo",
            meiryo_cp932,
            meiryo_cp932,
            translator_logic::kFvpFontIdGlobalDefault,
            false,
        },
    };

    translator_logic::GdiFvpGlyphMeasurer measurer;
    const auto& primary_tier = translator_logic::kEnglishStyleTiers[0];

    for (const auto& profile : profiles) {
        const std::string resolved_face = measurer.ResolveActiveFontFaceA(
            profile.probe_face, primary_tier.font_size,
            primary_tier.outline_size, primary_tier.shadow_dist);
        ASSERT_FALSE(resolved_face.empty()) << profile.name;
        const std::string resolved_face_utf8 = fav::cp932_to_utf8_replace(
            reinterpret_cast<const std::uint8_t*>(resolved_face.data()),
            resolved_face.size());

        translator_logic::FvpTextBoxMetrics dialogue_box =
            translator_logic::MakeDialogueBoxMetrics(profile.global_face);
        dialogue_box.style.font_id = profile.font_id;

        translator_logic::FvpTextBoxMetrics backlog_box =
            translator_logic::MakeBacklogBoxMetrics(profile.global_face);
        backlog_box.style.font_id = profile.font_id;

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

        for (const auto& sample : kSamples) {
            std::string runtime_cp932;
            ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(sample.jp_runtime, runtime_cp932))
                << sample.label;
            const std::string* en_ptr =
                translator_logic::FindTranslation(cp932_map, runtime_cp932);
            if (en_ptr == nullptr) {
                const std::string norm_key = translator_logic::NormalizeCp932LookupKey(
                    runtime_cp932.data(), runtime_cp932.size());
                en_ptr = translator_logic::FindTranslation(cp932_map, norm_key);
            }
            ASSERT_NE(en_ptr, nullptr) << "Lookup missed for " << sample.label;
            EXPECT_EQ(*en_ptr, sample.expected_en) << sample.label;

            for (const auto& surface : surfaces) {
                SCOPED_TRACE(std::string(profile.name) + "/" + resolved_face_utf8 + "/" +
                             surface.name + "/" + sample.label);

                const translator_logic::FvpLayoutResult res =
                    translator_logic::LayoutEnglishForFvpBox(*en_ptr, *surface.box, measurer);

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
                EXPECT_EQ(res.chosen_style.char_space,
                          translator_logic::ComputeNaturalEnglishCharSpace(
                              res.chosen_style.outline_size, res.chosen_style.shadow_dist));

                if (profile.expect_ms_pgothic_upgrade) {
                    EXPECT_EQ(res.chosen_style.font_id,
                              translator_logic::kFvpFontIdMsPGothic);
                }

                EXPECT_TRUE(wrapped_preserves_all_source_chars(
                    *en_ptr, res.wrapped_cp932_text, res.row_count))
                    << "wrapped=" << res.wrapped_cp932_text;
                EXPECT_EQ(count_cp932_wave_dashes(res.wrapped_cp932_text),
                          sample.expected_tildes);
                EXPECT_EQ(count_raw_fvp_newlines(res.wrapped_cp932_text),
                          static_cast<std::size_t>(res.row_count - 1));

                if (std::string_view(sample.label) == "fvp_delimiters") {
                    const std::string unwrapped =
                        unwrap_fvp_newlines_to_spaces(res.wrapped_cp932_text);
                    EXPECT_NE(unwrapped.find("<North Gate>"), std::string::npos);
                    EXPECT_NE(unwrapped.find("[East Stairs]"), std::string::npos);
                    EXPECT_NE(unwrapped.find("{Midnight Bell}"), std::string::npos);
                }
            }
        }
    }
}

TEST(TranslatePipelineCt,
     ContiguousSceneWindowsInlineReadOnlyContextSceneBoundaryResetAndPreCacheGuards) {
    constexpr int kRefusedGateExitCode = 2;

    const ScopedTempDir sandbox("fav_ct_contiguous_windows_and_guards");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "translation_cache_gemini.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();

    constexpr const char* kScene1Uncached0 = "「大丈夫かい、クロ？」";
    constexpr const char* kScene1Cached1 = "「うん、平気だよ」";
    constexpr const char* kScene1Uncached2 = "「夜月神社の石段を登ろう」";
    constexpr const char* kScene1Poison3 = "「兎蛙あず咲はぼくを見つめた」";

    constexpr const char* kScene2Open4 = "「朝日が教室を照らしている」";
    constexpr const char* kScene2DupUtterance = "「うん」";

    {
        fav::Bytes body;
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        const std::uint32_t taiga_sub = append_speaker_subroutine(body, "　大雅　");
        const std::uint32_t boku_sub = append_speaker_subroutine(body, "　　ぼく　　");
        const std::uint32_t chiwa_sub = append_speaker_subroutine(body, "　千和　");
        (void)boku_sub;

        // Scene 1 (`0x01` function header #1)
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        append_spoken_line(body, taiga_sub, kScene1Uncached0);
        append_spoken_line(body, kuro_sub, kScene1Cached1);
        append_spoken_line(body, taiga_sub, kScene1Uncached2);
        append_spoken_line(body, kuro_sub, kScene1Poison3);
        body.push_back(kReturnOp);

        // Scene 2 (`0x01` function header #2 -- must split batch & reset context!)
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        append_spoken_line(body, chiwa_sub, kScene2Open4);
        append_spoken_line(body, kuro_sub, kScene2DupUtterance);
        append_spoken_line(body, chiwa_sub, kScene2DupUtterance);
        body.push_back(kReturnOp);

        fav::write_file(hcb_path, finalize_hcb(body));
    }
    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    // Seed mid-window cached line + legacy poisoned `"ぼく": "boku"` seed that must be purged!
    tr::Cache initial_cache;
    initial_cache.set("ぼく", "boku");
    initial_cache.set(kScene1Cached1, "\"Yeah, I am fine.\"");
    tr::save_cache(initial_cache, cache_path);

    QueuedEndpoint endpoint;
    // Verify `batch_size <= 0` refuses before spending or mutating files.
    {
        tr::TranslateOptions bad_opt;
        bad_opt.batch_size = 0;
        bad_opt.endpoint = &endpoint;
        bad_opt.hcb_file = hcb_path;
        bad_opt.input_file = extracted_path;
        bad_opt.cache_file = cache_path;
        bad_opt.output_file = output_path;
        bad_opt.tsv_file = tsv_path;
        bad_opt.last_translate_dir = (dir / "last_bad").u8string();
        EXPECT_EQ(tr::translate_all(bad_opt), kRefusedGateExitCode);
        EXPECT_EQ(endpoint.call_count(), 0u);
    }

    // Call 0 (Scene 1): 3 uncached targets + 1 inline `[READ-ONLY CONTEXT]` mid-window turn.
    // Line 3 returns forbidden drift `"Togawa"` + romaji `"boku"` -> rejected by Guards 1 & 3!
    endpoint.enqueue(kScene1Uncached0, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        "1. \"Are you all right, Kuro?\"\n"
        "2. \"Let's climb the stone steps of Yozuki Shrine.\"\n"
        "3. \"Togawa Azusaki stared at boku.\"\n"));
    // Call 1 (Scene 2): 3 uncached targets (both `"「うん」"` occurrences numbered 2 & 3,
    // zero `unique_idx` intra-batch dedup!).
    endpoint.enqueue(kScene2Open4, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        "1. \"Morning sunlight is shining into the classroom.\"\n"
        "2. \"Mm-hmm.\"\n"
        "3. \"Yeah, totally!\"\n"));

    tr::TranslateOptions opt;
    opt.batch_size = vn::llm::kDefaultBatchSize;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = (dir / "last_gemini_translate").u8string();

    constexpr std::size_t kExpectedTwoSceneCalls = 2u;
    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_EQ(endpoint.call_count(), kExpectedTwoSceneCalls);

    // Assert Scene 1 prompt: inline [READ-ONLY CONTEXT], no Scene 2 bleed in <context_after>,
    // and zero speaker plates in <lines_to_translate>.
    const std::string scene1_prompt =
        extract_wire_user_prompt(endpoint.recorded_requests().at(0u));
    EXPECT_EQ(extract_wire_max_output_tokens(endpoint.recorded_requests().at(0u)),
              gm::kMaxOutputTokens);
    EXPECT_NE(scene1_prompt.find(
                  "1. [Taiga] 「大丈夫かい、クロ？」\n"
                  "[READ-ONLY CONTEXT] [Kuro] JP: 「うん、平気だよ」 | EN: \"Yeah, I am fine.\"\n"
                  "2. [Taiga] 「夜月神社の石段を登ろう」\n"
                  "3. [Kuro] 「兎蛙あず咲はぼくを見つめた」\n"),
              std::string::npos) << scene1_prompt;
    EXPECT_NE(scene1_prompt.find("Output EXACTLY 3 numbered translations"),
              std::string::npos) << scene1_prompt;
    EXPECT_EQ(scene1_prompt.find(kScene2Open4), std::string::npos) << scene1_prompt;
    EXPECT_EQ(scene1_prompt.find("　　ぼく　　"), std::string::npos);

    // Assert Scene 2 prompt: `<previous_context>` reset at `0x01` boundary, and duplicate
    // `"「うん」"` lines preserved as distinct numbered items 2 and 3.
    const std::string scene2_prompt =
        extract_wire_user_prompt(endpoint.recorded_requests().at(1u));
    EXPECT_EQ(scene2_prompt.find("</previous_context>"), std::string::npos) << scene2_prompt;
    EXPECT_NE(scene2_prompt.find(
                  "1. [Chiwa] 「朝日が教室を照らしている」\n"
                  "2. [Kuro] 「うん」\n"
                  "3. [Chiwa] 「うん」\n"),
              std::string::npos) << scene2_prompt;

    const tr::Cache saved = tr::load_cache(cache_path);
    EXPECT_FALSE(saved.contains("ぼく")) << "Poisoned 'boku' seed or speaker plate leaked into cache";
    EXPECT_FALSE(saved.contains("クロ")) << "Speaker plate leaked into dialogue cache";
    EXPECT_FALSE(saved.contains(kScene1Poison3)) << "Togawa/boku poison leaked into cache";

    translator_logic::TranslationMap utf8_map;
    ASSERT_TRUE(translator_logic::LoadTsvFile(tsv_path, utf8_map));
    ASSERT_NE(translator_logic::FindTranslation(utf8_map, "ぼく"), nullptr);
    EXPECT_EQ(*translator_logic::FindTranslation(utf8_map, "ぼく"), "Me");
}

TEST(TranslatePipelineCt,
     EndToEndHomographDisambiguationPreservesContextVariantsFromTranslateToProxyRuntime) {
    const ScopedTempDir sandbox("fav_ct_e2e_homograph_pipeline");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "translation_cache_gemini.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();

    constexpr const char* kHomograph = "「……え？」";
    constexpr const char* kScene1Pred = "「大丈夫？　怪我はないかい」";
    constexpr const char* kScene2Pred = "「もう春だよ、顔を上げて」";
    constexpr const char* kScene3PredA = "「今夜は少し風が強いね」";
    constexpr const char* kScene3PredB = "「時計の針が止まっている」";

    {
        fav::Bytes body;
        const std::uint32_t taiga_sub = append_speaker_subroutine(body, "　大雅　");
        const std::uint32_t kuro_sub = append_speaker_subroutine(body, "　クロ　");
        const std::uint32_t haru_sub = append_speaker_subroutine(body, "　ハル　");

        // Scene 1
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        append_spoken_line(body, taiga_sub, kScene1Pred);
        append_spoken_line(body, kuro_sub, kHomograph);
        body.push_back(kReturnOp);

        // Scene 2
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        append_spoken_line(body, haru_sub, kScene2Pred);
        append_spoken_line(body, kuro_sub, kHomograph);
        body.push_back(kReturnOp);

        // Scene 3 (two default `"...Huh?"` occurrences so `"...Huh?"` is majority default)
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        append_spoken_line(body, taiga_sub, kScene3PredA);
        append_spoken_line(body, kuro_sub, kHomograph);
        append_spoken_line(body, taiga_sub, kScene3PredB);
        append_spoken_line(body, kuro_sub, kHomograph);
        body.push_back(kReturnOp);

        fav::write_file(hcb_path, finalize_hcb(body));
    }
    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    QueuedEndpoint endpoint;
    endpoint.enqueue(kScene1Pred, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        "1. \"Are you okay? You aren't hurt, are you?\"\n"
        "2. \"...Are you sure?\"\n"));
    endpoint.enqueue(kScene2Pred, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        "1. \"It is spring already, so lift your head.\"\n"
        "2. \"...Wait, spring already?\"\n"));
    endpoint.enqueue(kScene3PredA, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        "1. \"The wind is a little strong tonight.\"\n"
        "2. \"...Huh?\"\n"
        "3. \"The hands of the clock have stopped.\"\n"
        "4. \"...Huh?\"\n"));

    constexpr std::size_t kExpectedSinglePass1Call = 1u;
    constexpr std::size_t kExpectedThreeSceneCalls = 3u;
    constexpr int kPerFrameRedrawCount = 3;

    tr::TranslateOptions opt;
    opt.batch_size = vn::llm::kDefaultBatchSize;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = (dir / "last_gemini_translate").u8string();

    // Pass 1 (Mid-run stop after Scene 1 via `--test 1`): translates Scene 1's `"「……え？」"`
    // while Scenes 2 & 3 remain untranslated on disk.
    opt.test_mode = true;
    opt.num_batches = tr::kDefaultTranslateNumBatches;
    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_EQ(endpoint.call_count(), kExpectedSinglePass1Call);

    // Pass 2 (Mid-run Resume): MUST NOT collapse Scenes 2 & 3's untranslated `< 25`-cp
    // `"「……え？」"` offsets to Scene 1's cached value -- translates Scenes 2 & 3 in-context!
    opt.test_mode = false;
    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_EQ(endpoint.call_count(), kExpectedThreeSceneCalls);

    for (std::size_t c = 0u; c < kExpectedThreeSceneCalls; ++c) {
        const bj::object& req = endpoint.recorded_requests().at(c);
        EXPECT_EQ(extract_wire_max_output_tokens(req), gm::kMaxOutputTokens) << "call=" << c;
        EXPECT_NE(extract_wire_system_prompt(req).find("<character_dossier>"),
                  std::string::npos) << "call=" << c;
        const std::string usr = extract_wire_user_prompt(req);
        EXPECT_EQ(usr.find("</previous_context>"), std::string::npos) << "call=" << c;
    }
    const std::string scene2_targets = extract_lines_to_translate_section(
        extract_wire_user_prompt(endpoint.recorded_requests().at(1u)));
    EXPECT_NE(scene2_targets.find("2. [Kuro] 「……え？」\n"), std::string::npos)
        << scene2_targets;
    const std::string scene3_targets = extract_lines_to_translate_section(
        extract_wire_user_prompt(endpoint.recorded_requests().at(2u)));
    EXPECT_NE(scene3_targets.find("2. [Kuro] 「……え？」\n"), std::string::npos)
        << scene3_targets;
    EXPECT_NE(scene3_targets.find("4. [Kuro] 「……え？」\n"), std::string::npos)
        << scene3_targets;

    // Pass 3 (Idempotent Replay): all per-offset homographs are now present in
    // `translated_text.json`, so Pass 3 makes 0 API calls and preserves `tsv_path` byte-for-byte.
    const fav::Bytes pass2_tsv_bytes = fav::read_file(tsv_path);
    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    EXPECT_EQ(endpoint.call_count(), kExpectedThreeSceneCalls);
    EXPECT_EQ(fav::read_file(tsv_path), pass2_tsv_bytes);

    // Every TSV line must have strictly 1 tab, and re-key cleanly to CP932 for `proxy_dll`.
    translator_logic::TranslationMap utf8_map;
    ASSERT_TRUE(translator_logic::LoadTsvFile(tsv_path, utf8_map));
    translator_logic::TranslationMap cp932_map;
    for (const auto& [k_utf8, v_en] : utf8_map) {
        std::string k_cp932;
        ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(k_utf8, k_cp932)) << k_utf8;
        cp932_map.emplace(std::move(k_cp932), v_en);
    }

    auto to_cp932 = [](std::string_view u8) {
        std::string out;
        if (!translator_logic::Utf8ToCp932Strict(u8, out)) {
            throw std::runtime_error("CP932 conversion failed");
        }
        return out;
    };

    const std::string pred1_raw = to_cp932(kScene1Pred);
    const std::string pred2_raw = to_cp932(kScene2Pred);
    const std::string pred3_raw = to_cp932(kScene3PredA);
    const std::string homograph_raw = to_cp932(kHomograph);
    const std::string homograph_norm =
        translator_logic::NormalizeCp932LookupKey(homograph_raw.data(), homograph_raw.size());

    translator_logic::DialogueContextRing ring;

    // Scene 1 turn + idempotent redraws
    ring.ObserveMainDialogueTurn(
        translator_logic::NormalizeCp932LookupKey(pred1_raw.data(), pred1_raw.size()));
    for (int redraw = 0; redraw < kPerFrameRedrawCount; ++redraw) {
        ring.ObserveMainDialogueTurn(homograph_norm);
        bool used_ctx = false;
        const std::string* resolved = translator_logic::FindTranslationContextual(
            cp932_map, ring.prev_before_cur, homograph_raw, homograph_norm, &used_ctx);
        ASSERT_NE(resolved, nullptr);
        EXPECT_TRUE(used_ctx);
        EXPECT_EQ(*resolved, "\"...Are you sure?\"");
    }

    // Scene 2 turn
    ring.ObserveMainDialogueTurn(
        translator_logic::NormalizeCp932LookupKey(pred2_raw.data(), pred2_raw.size()));
    ring.ObserveMainDialogueTurn(homograph_norm);
    {
        bool used_ctx = false;
        const std::string* resolved = translator_logic::FindTranslationContextual(
            cp932_map, ring.prev_before_cur, homograph_raw, homograph_norm, &used_ctx);
        ASSERT_NE(resolved, nullptr);
        EXPECT_TRUE(used_ctx);
        EXPECT_EQ(*resolved, "\"...Wait, spring already?\"");
    }

    // Scene 3 turn (default fallback)
    ring.ObserveMainDialogueTurn(
        translator_logic::NormalizeCp932LookupKey(pred3_raw.data(), pred3_raw.size()));
    ring.ObserveMainDialogueTurn(homograph_norm);
    {
        bool used_ctx = false;
        const std::string* resolved = translator_logic::FindTranslationContextual(
            cp932_map, ring.prev_before_cur, homograph_raw, homograph_norm, &used_ctx);
        ASSERT_NE(resolved, nullptr);
        EXPECT_FALSE(used_ctx);
        EXPECT_EQ(*resolved, "\"...Huh?\"");
    }
}

TEST(TranslatePipelineCt,
     SparseMultiSceneResumeEstimatesExactSceneBatchesOmitsSpendAndPreservesSplitQuotes) {
    // One past `CONTEXT_AFTER` (20) inline read-only bridge limit forces a window split
    // inside Scene 1, while Scene 2's `0x01` boundary forces a third batch (`3` total,
    // never naive `ceil(6 / 40) == 1`).
    constexpr std::size_t kCachedBridgeRunCount =
        static_cast<std::size_t>(tr::CONTEXT_AFTER) + 1u;
    constexpr std::size_t kExpectedSceneBatches = 3u;
    constexpr std::int64_t kExpectedScene2TargetLines = 3;
    constexpr std::int64_t kExpectedCumulativeThoughts = 960;

    const ScopedTempDir sandbox("fav_ct_sparse_scene_batches_and_split_quotes");
    const fs::path& dir = sandbox.path();
    const std::string hcb_path = (dir / "Sakura.hcb").u8string();
    const std::string extracted_path = (dir / "extracted_text.json").u8string();
    const std::string cache_path = (dir / "translation_cache_gemini.json").u8string();
    const std::string output_path = (dir / "translated_text.json").u8string();
    const std::string tsv_path = (dir / "translation_table.tsv").u8string();
    const std::string log_dir = (dir / "last_gemini_translate").u8string();

    constexpr const char* kSplitQuoteBox1 =
        "　誰かが、“なるほどお前はこの程度の困難ならクリアできるわけか。";
    constexpr const char* kSplitQuoteBox2 =
        "　ならばもう少しだけ大きな苦労にも耐えて見せろよ”と……。";
    constexpr const char* kScene1TailMiss =
        "「夜月神社の桜並木を歩こう」";
    constexpr const char* kScene2LeadingCached =
        "「おはよう、大雅先輩」";
    constexpr const char* kScene2WaitTimeMiss =
        "「ここで二十分、夜の十時半まで待っていてくれ」";
    constexpr const char* kScene2MaskedKuroMiss =
        "「わかったよ」";
    constexpr const char* kScene2TailMiss =
        "「どうして今はお兄ちゃんじゃなくて、先輩になっちゃったんだろうなあ。少しさみしい」";

    std::vector<std::pair<std::string, std::string>> cached_bridge_pairs;
    cached_bridge_pairs.reserve(kCachedBridgeRunCount);
    for (std::size_t k = 0u; k < kCachedBridgeRunCount; ++k) {
        cached_bridge_pairs.emplace_back(
            "　静かな春の夜風が桜の枝を揺らして通り過ぎていった場面その" +
                std::to_string(k + 1u) + "。",
            "A quiet spring night breeze rustled the cherry branches as it passed scene " +
                std::to_string(k + 1u) + ".");
    }

    {
        fav::Bytes body;
        const std::uint32_t himeori_sub = append_speaker_subroutine(body, "　？姫織　　");
        const std::uint32_t kuro_masked_sub = append_speaker_subroutine(body, "　？クロ　　");
        const std::uint32_t taiga_sub = append_speaker_subroutine(body, "　大雅　");

        // Scene 1 (`0x01` #1): 2 split-quote misses + 21 cached bridge lines (CONTEXT_AFTER + 1)
        // + 1 shrine miss.
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        append_hcb_push_string(body, kSplitQuoteBox1);
        append_hcb_push_string(body, kSplitQuoteBox2);
        for (const auto& [jp, _] : cached_bridge_pairs) {
            append_hcb_push_string(body, jp);
        }
        append_spoken_line(body, himeori_sub, kScene1TailMiss);
        body.push_back(kReturnOp);

        // Scene 2 (`0x01` #2): 1 cached opener + 3 uncached dialogue lines exercising
        // digit-/time-leading wrapped continuations and echoed `[?Kuro]` / `[READ-ONLY CONTEXT]`.
        body.push_back(kFuncHeaderOp);
        body.push_back(kZeroOperand);
        body.push_back(kZeroOperand);
        append_spoken_line(body, himeori_sub, kScene2LeadingCached);
        append_spoken_line(body, taiga_sub, kScene2WaitTimeMiss);
        append_spoken_line(body, kuro_masked_sub, kScene2MaskedKuroMiss);
        append_spoken_line(body, taiga_sub, kScene2TailMiss);
        body.push_back(kReturnOp);

        fav::write_file(hcb_path, finalize_hcb(body));
    }
    ASSERT_EQ(fav::extract::run_extract(hcb_path, extracted_path), kSuccessExitCode);

    tr::Cache seeded;
    for (const auto& [jp, en] : cached_bridge_pairs) {
        seeded.set(jp, en);
    }
    seeded.set(kScene2LeadingCached, "\"Good morning, Taiga-senpai.\"");
    tr::save_cache(seeded, cache_path);

    constexpr const char* kSplitEn1 =
        "Someone sneered, \"Oh, I see, so you can clear a hurdle like this.";
    constexpr const char* kSplitEn2 =
        "Then let's see you endure a slightly bigger hardship,\" and...";
    constexpr const char* kShrineEn =
        "\"Let's walk down the cherry-tree path to Yozuki Shrine.\"";
    constexpr const char* kWaitTimeEn =
        "\"Wait here for 20 minutes until 10:30 PM.\"";
    constexpr const char* kMaskedKuroEn =
        "\"Understood.\"";
    constexpr const char* kTaigaEn =
        "\"I wonder how it went from Big Brother to Senpai now. Makes me a little lonely.\"";

    QueuedEndpoint endpoint;
    endpoint.enqueue(kSplitQuoteBox1, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        std::string("1. ") + kSplitEn1 + "\n2. " + kSplitEn2 + "\n"));
    endpoint.enqueue(kScene1TailMiss, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        std::string("1. ") + kShrineEn + "\n"));
    endpoint.enqueue(kScene2WaitTimeMiss, make_wire_response(
        "STOP", kPromptTokens, kCandidateTokens, kHealthyThoughts,
        std::string("1. \"Wait here for\n20 minutes until\n10:30 PM.\"\n"
                    "2. [?Kuro] \"Understood.\"\n"
                    "3. [READ-ONLY CONTEXT] [Taiga] ") +
            kTaigaEn + "\n"));

    tr::TranslateOptions opt;
    opt.batch_size = vn::llm::kDefaultBatchSize;
    opt.model = "gemini-4-carbon";
    opt.thinking_level = "MEDIUM";
    opt.endpoint = &endpoint;
    opt.hcb_file = hcb_path;
    opt.input_file = extracted_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;
    opt.last_translate_dir = log_dir;

    ASSERT_EQ(tr::translate_all(opt), kSuccessExitCode);
    ASSERT_EQ(endpoint.call_count(), kExpectedSceneBatches);
    EXPECT_FALSE(has_any_tmp_files(dir));

    // Outbound request spy assertions across all 3 batches (`clean-room-ct` Rule 2).
    for (std::size_t c = 0u; c < kExpectedSceneBatches; ++c) {
        const bj::object& req = endpoint.recorded_requests().at(c);
        EXPECT_EQ(extract_wire_max_output_tokens(req), gm::kMaxOutputTokens) << "call=" << c;
        const bj::object& thinking_cfg =
            req.at("generationConfig").as_object().at("thinkingConfig").as_object();
        EXPECT_EQ(std::string(thinking_cfg.at("thinkingLevel").as_string()), "MEDIUM");
        EXPECT_FALSE(thinking_cfg.contains("thinkingBudget"));
        EXPECT_NE(extract_wire_system_prompt(req).find("<character_dossier>"),
                  std::string::npos);
    }

    // Batch 1 prompt: split quotes only, `<context_after>` stays inside Scene 1.
    const std::string req0_user = extract_wire_user_prompt(endpoint.recorded_requests().at(0u));
    EXPECT_EQ(req0_user.find("</previous_context>"), std::string::npos);
    EXPECT_NE(req0_user.find("Output EXACTLY 2 numbered translations"), std::string::npos);
    EXPECT_NE(req0_user.find(cached_bridge_pairs.front().first), std::string::npos);
    EXPECT_EQ(req0_user.find(kScene2LeadingCached), std::string::npos);

    // Batch 2 prompt: 21 cached bridge lines (CONTEXT_AFTER + 1) rolled into
    // `<previous_context>`, `[Himeori]` resolved from leading `？姫織` speaker subroutine!
    const std::string req1_user = extract_wire_user_prompt(endpoint.recorded_requests().at(1u));
    EXPECT_NE(req1_user.find(cached_bridge_pairs.back().second), std::string::npos);
    EXPECT_NE(req1_user.find("1. [Himeori] 「夜月神社の桜並木を歩こう」\n"),
              std::string::npos) << req1_user;
    EXPECT_EQ(req1_user.find(kScene2LeadingCached), std::string::npos);

    // Batch 3 prompt: `<previous_context>` reset at Scene 2 `0x01` boundary (contains Scene 2's
    // cached line, zero Scene 1 bleed).
    const std::string req2_user = extract_wire_user_prompt(endpoint.recorded_requests().at(2u));
    EXPECT_NE(req2_user.find("[Himeori] JP: 「おはよう、大雅先輩」 | EN: \"Good morning, Taiga-senpai.\""),
              std::string::npos) << req2_user;
    EXPECT_EQ(req2_user.find(kShrineEn), std::string::npos) << req2_user;
    EXPECT_NE(req2_user.find("1. [Taiga] 「ここで二十分、夜の十時半まで待っていてくれ」\n"
                             "2. [Kuro] 「わかったよ」\n"
                             "3. [Taiga] "),
              std::string::npos) << req2_user;
    EXPECT_NE(req2_user.find("Output EXACTLY 3 numbered translations"),
              std::string::npos) << req2_user;

    // Telemetry postconditions: exact scene-bounded `estimated_total_batches == 3`,
    // and inaccurate USD/EUR cost fields omitted (`clean-room-ct` Rule 4).
    const fs::path telemetry_path = fs::u8path(log_dir) / "last_batch_telemetry.json";
    ASSERT_TRUE(fs::exists(telemetry_path));
    const bj::object telemetry = fav::json_parse_file(telemetry_path.u8string()).as_object();
    EXPECT_EQ(telemetry.at("batch_index").as_int64(),
              static_cast<std::int64_t>(kExpectedSceneBatches));
    EXPECT_EQ(telemetry.at("estimated_total_batches").as_int64(),
              static_cast<std::int64_t>(kExpectedSceneBatches));
    EXPECT_EQ(telemetry.at("batch_lines").as_int64(), kExpectedScene2TargetLines);
    EXPECT_EQ(telemetry.at("thought_tokens").as_int64(), kHealthyThoughts);
    EXPECT_EQ(telemetry.at("cumulative_thought_tokens").as_int64(),
              kExpectedCumulativeThoughts);
    EXPECT_FALSE(telemetry.contains("cumulative_cost_usd"));
    EXPECT_FALSE(telemetry.contains("cumulative_cost_eur"));

    // Consumer parity: rebuilt TSV loads cleanly into `translator_logic` and resolves
    // split quotes, `?Himeori` / `?Kuro` mystery nameplates, digit/time wrapped continuations,
    // and speaker-stripped lines within 2D box bounds.
    translator_logic::TranslationMap utf8_map;
    ASSERT_TRUE(translator_logic::LoadTsvFile(tsv_path, utf8_map));
    translator_logic::TranslationMap cp932_map;
    for (const auto& [k_utf8, v_en] : utf8_map) {
        std::string k_cp932;
        ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(k_utf8, k_cp932)) << k_utf8;
        cp932_map.emplace(std::move(k_cp932), v_en);
    }

    auto expect_cp932_hit = [&](std::string_view raw_utf8, std::string_view expected_en) {
        std::string raw_cp932;
        ASSERT_TRUE(translator_logic::Utf8ToCp932Strict(raw_utf8, raw_cp932)) << raw_utf8;
        const std::string norm_cp932 =
            translator_logic::NormalizeCp932LookupKey(raw_cp932.data(), raw_cp932.size());
        const std::string* hit =
            translator_logic::FindTranslationContextual(cp932_map, {}, raw_cp932, norm_cp932);
        ASSERT_NE(hit, nullptr) << "Missing in runtime TSV: " << raw_utf8;
        EXPECT_EQ(*hit, expected_en);
    };

    expect_cp932_hit("　？姫織　　", "?Himeori");
    expect_cp932_hit("　？クロ　　", "?Kuro");
    expect_cp932_hit(kSplitQuoteBox1, kSplitEn1);
    expect_cp932_hit(kSplitQuoteBox2, kSplitEn2);
    expect_cp932_hit(kScene1TailMiss, kShrineEn);
    expect_cp932_hit(kScene2WaitTimeMiss, kWaitTimeEn);
    expect_cp932_hit(kScene2MaskedKuroMiss, kMaskedKuroEn);
    expect_cp932_hit(kScene2TailMiss, kTaigaEn);

    translator_logic::GdiFvpGlyphMeasurer measurer;
    const translator_logic::FvpTextBoxMetrics dlg_box =
        translator_logic::MakeDialogueBoxMetrics(translator_logic::kCp932FaceMsGothic);
    for (const char* en_line :
         {kSplitEn1, kSplitEn2, kShrineEn, kWaitTimeEn, kMaskedKuroEn, kTaigaEn}) {
        const translator_logic::FvpLayoutResult res =
            translator_logic::LayoutEnglishForFvpBox(en_line, dlg_box, measurer);
        EXPECT_TRUE(res.fits_box) << en_line;
    }
}
