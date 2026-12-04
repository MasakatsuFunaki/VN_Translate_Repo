// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests for `vn::llm_client` public contracts and the
// `CROSS_CHANNEL` model-degradation baseline evaluator.
//
// Compile-time physical insulation gate: include EVERY public header first and
// reject the build immediately if any Windows, WinSock, WinCrypt, OpenSSL, or
// Boost header/macro leaked across the public boundary.
#include "vn/llm/batch_text_codec.h"
#include "vn/llm/gemini_wire_codec.h"
#include "vn/llm/llm_client.h"
#include "vn/llm/llm_types.h"
#include "vn/llm/text_guard.h"
#include "vn/llm/zero_thought_guard.h"

#ifdef min
#error "Windows macro `min` leaked through vn/llm public headers!"
#endif
#ifdef max
#error "Windows macro `max` leaked through vn/llm public headers!"
#endif
#ifdef X509_NAME
#error "WinCrypt/OpenSSL `X509_NAME` leaked through vn/llm public headers!"
#endif
#ifdef X509_EXTENSIONS
#error "WinCrypt `X509_EXTENSIONS` leaked through vn/llm public headers!"
#endif
#ifdef _WINDOWS_
#error "`<windows.h>` leaked through vn/llm public headers!"
#endif
#ifdef _WINSOCKAPI_
#error "`<winsock.h>` leaked through vn/llm public headers!"
#endif
#ifdef _WINSOCK2API_
#error "`<winsock2.h>` leaked through vn/llm public headers!"
#endif
#ifdef __wincrypt_h__
#error "`<wincrypt.h>` leaked through vn/llm public headers!"
#endif
#ifdef BOOST_VERSION
#error "Boost headers leaked through vn/llm public headers!"
#endif
#ifdef OPENSSL_VERSION_NUMBER
#error "OpenSSL headers leaked through vn/llm public headers!"
#endif

#include "model_baseline_gauntlet.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace vn::llm {
namespace {

namespace fs = std::filesystem;

static_assert(!RawHttpTransportLike<int>);
static_assert(BackoffSleepCallable<void (*)(std::chrono::milliseconds)>);
static_assert(DiagnosticLogCallable<void (*)(std::string_view)>);

constexpr std::size_t kZeroBatchLines = 0U;
constexpr std::size_t kBelowFloorBatchLines = 54U;
constexpr std::size_t kAboveFloorBatchLines = 55U;
constexpr std::size_t kProductionBatchLines = 120U;
constexpr std::size_t kBelowCeilingBatchLines = 218U;
constexpr std::size_t kAboveCeilingBatchLines = 219U;
constexpr std::size_t kLargeBatchLines = 500U;
constexpr std::int64_t kUnitTokenPerLine = 1;
constexpr std::int64_t kZeroTokensPerLine = 0;
constexpr std::int64_t kNegativeTokensPerLine = -25;
constexpr std::int64_t kExpectedAboveFloorTokens = 16500;
constexpr std::int64_t kExpectedProductionBatchTokens = 36000;
constexpr std::int64_t kExpectedBelowCeilingTokens = 65400;

constexpr char kEmbeddedNulRaw[] = "HIGH\0EXTRA";
constexpr std::size_t kEmbeddedNulBytes = sizeof(kEmbeddedNulRaw) - 1U;
constexpr char kEmbeddedNulModelRaw[] = "gemini-4-carbon\0extra";
constexpr std::size_t kEmbeddedNulModelBytes =
    sizeof(kEmbeddedNulModelRaw) - 1U;
constexpr std::string_view kEmbeddedNulModel(kEmbeddedNulModelRaw,
                                             kEmbeddedNulModelBytes);

constexpr std::int64_t kSamplePromptTokens = 1'000'000;
constexpr std::int64_t kSampleCachedTokens = 250'000;
constexpr std::int64_t kSampleCandidateTokens = 100'000;
constexpr std::int64_t kSampleThoughtTokens = 50'000;
constexpr std::int64_t kPinnedTotalOutputTokens = 150'000;
constexpr double kPinnedCarbonCostUsd = 3.05;
constexpr double kPinnedCarbonCostEur = 2.8975;
constexpr double kPinnedNeonCostUsd = 4.575;
constexpr double kPinnedNeonCostEur = 4.34625;
constexpr double kPinnedHydrogenCostUsd = 2.2875;
constexpr double kPinnedHydrogenCostEur = 2.173125;
constexpr double kPinnedGemini31ProCostUsd = 3.35;
constexpr double kPinnedGemini31ProCostEur = 3.1825;
constexpr double kCostFloatingTolerance = 1e-9;

constexpr std::int64_t kZeroTokens = 0;
constexpr std::int64_t kSaturatingHeadroom = 3;
constexpr std::int64_t kSaturatingThoughtAddend = 10;
constexpr std::int64_t kNegativePromptSample = -100;
constexpr std::int64_t kNegativeCachedSample = -50;
constexpr std::int64_t kNegativeCandidateSample = -20;
constexpr std::int64_t kNegativeThoughtSample = -10;
constexpr double kZeroUsdCost = 0.0;

constexpr std::int64_t kSubFloorOutputTokens = 300;
constexpr std::int64_t kOverCeilingOutputTokens = 999'999;
constexpr std::int64_t kFallbackThinkingBudget = 4096;
constexpr std::int64_t kDisabledThinkingBudget = -1;

constexpr std::int64_t kWirePromptTokens = 4200;
constexpr std::int64_t kWireCachedTokens = 1100;
constexpr std::int64_t kWireCandidateTokens = 310;
constexpr std::int64_t kWireThoughtTokens = 875;
constexpr std::int64_t kWirePinnedTotalOutput = 1185;
constexpr std::int64_t kPromptBlockedInputTokens = 512;
constexpr std::int64_t kCandidateBlockedInputTokens = 99;
constexpr std::int64_t kCandidateBlockedThoughtTokens = 12;

constexpr int kHttpStatusBadRequest = 400;
constexpr int kHttpStatusForbidden = 403;
constexpr int kHttpStatusInternalError = 500;
constexpr int kHttpStatusServiceUnavailable = 503;
constexpr int kHttpStatusMaxServerError = 599;

constexpr std::size_t kBelowInitialSliceMin =
    kMinInitialBatchSliceForThoughtCheck - 1U;
constexpr std::size_t kBelowSubsequentSliceMin =
    kMinSubsequentBatchSliceForThoughtCheck - 1U;
constexpr std::size_t kSubsliceBatchCount = 60U;
constexpr std::size_t kMidSubsliceBatchCount = 32U;
constexpr std::int64_t kMinimalPositiveThoughts = 1;
constexpr std::int64_t kHealthyBatchThoughts = 500;
constexpr std::int64_t kRecoveryBatchThoughts = 320;
constexpr std::int64_t kHealthyGauntletThoughts = 400;
constexpr std::int64_t kOneBelowFloorOffset = 1;
constexpr std::size_t kZeroCompletedBatches = 0U;
constexpr std::size_t kZeroConsecutiveStrikes = 0U;
constexpr std::size_t kSingleCompletedBatch = 1U;
constexpr std::size_t kSingleZeroStrike = 1U;
constexpr std::size_t kSubFloorRepeatCount = 3U;
constexpr std::size_t kSubsliceRepeatCount = 4U;

constexpr std::size_t kIdxCanopyLine = 0U;
constexpr std::size_t kIdxPluralSetupLine = 1U;
constexpr std::size_t kIdxPluralRetortLine = 2U;
constexpr std::size_t kIdxDeadpanAsideLine = 3U;
constexpr std::size_t kIdxHomophoneLine = 4U;
constexpr std::size_t kIdxPercentNLine = 5U;
constexpr std::size_t kIdxSharkPunLine = 6U;
constexpr std::size_t kIdxSkincareLine = 7U;
constexpr std::size_t kShortVectorDropCount = 1U;

constexpr std::size_t kZeroRuleCount = 0U;
constexpr std::size_t kDefensiveNonZeroRuleCount = 3U;
constexpr std::size_t kDefinedRejectReasonCount = 15U;
constexpr int kOutOfRangeRejectReasonRaw = 255;

constexpr std::size_t kInitialDecodeOffset = 0U;
constexpr std::size_t kFirstDecodedByteOffset = 1U;
constexpr std::size_t kSecondDecodedByteOffset = 2U;
constexpr char32_t kUntouchedCodepointSentinel = 0x1234U;
constexpr char32_t kAsciiCodepointLimit = 0x80U;

class ScopedTempDir {
public:
    ScopedTempDir() {
        static std::atomic<unsigned int> seq{0};
        dir_ = fs::temp_directory_path() /
               ("vn_llm_ut_" + std::to_string(++seq));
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

    [[nodiscard]] const fs::path& path() const noexcept { return dir_; }

private:
    fs::path dir_;
};

[[nodiscard]] static std::vector<std::string> valid_baseline_eight_lines() {
    return {
        "There was a four-poster canopy bed and European-made chairs in the room.",
        "\"Honestly, you upperclassmen are always like this...\"",
        "\"'You upperclassmen'? Don't lump us together.\"",
        "Miyuki reached ecstasy (not).",
        "\"Theoretically, conquest is achievable as long as you calmly deploy the pieces you can afford in positions where they are most effective.\"",
        "1st Place: 'Mystery' 22 times%N2nd Place: 'Shock' 19 times",
        "A rough texture. Terrible sharkskin.",
        "What kind of skincare routine does she even use?",
    };
}

TEST(LlmTypesUt, ComputeBatchMaxOutputTokensClampsAndPreventsOverflow) {
    struct Case {
        const char* label;
        std::size_t batch_lines;
        std::int64_t tokens_per_line;
        std::int64_t expected;
    };
    constexpr Case kCases[] = {
        {"zero_lines_floor", kZeroBatchLines, kDefaultTokensPerBatchLine,
         kMinOutputTokensFloor},
        {"just_below_floor_b_minus_1", kBelowFloorBatchLines,
         kDefaultTokensPerBatchLine, kMinOutputTokensFloor},
        {"exact_floor_boundary",
         static_cast<std::size_t>(kMinOutputTokensFloor), kUnitTokenPerLine,
         kMinOutputTokensFloor},
        {"just_above_floor_b_plus_1", kAboveFloorBatchLines,
         kDefaultTokensPerBatchLine, kExpectedAboveFloorTokens},
        {"production_120_line_batch", kProductionBatchLines,
         kDefaultTokensPerBatchLine, kExpectedProductionBatchTokens},
        {"just_below_ceiling_b_minus_1", kBelowCeilingBatchLines,
         kDefaultTokensPerBatchLine, kExpectedBelowCeilingTokens},
        {"exact_ceiling_boundary",
         static_cast<std::size_t>(kMaxOutputTokensCeiling), kUnitTokenPerLine,
         kMaxOutputTokensCeiling},
        {"just_above_ceiling_b_plus_1", kAboveCeilingBatchLines,
         kDefaultTokensPerBatchLine, kMaxOutputTokensCeiling},
        {"size_max_times_int64_max_overflow",
         std::numeric_limits<std::size_t>::max(),
         std::numeric_limits<std::int64_t>::max(),
         kMaxOutputTokensCeiling},
        {"zero_tokens_per_line_floor", kLargeBatchLines, kZeroTokensPerLine,
         kMinOutputTokensFloor},
        {"negative_tokens_per_line_floor", kLargeBatchLines,
         kNegativeTokensPerLine, kMinOutputTokensFloor},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(compute_batch_max_output_tokens(tc.batch_lines,
                                                  tc.tokens_per_line),
                  tc.expected);
    }
}

TEST(LlmTypesUt, DisallowedModelPolicyEnforcesArgonBanAndEmbeddedNullSeam) {
    struct ModelCase {
        const char* label;
        std::string_view model;
    };
    constexpr ModelCase kAllowedCases[] = {
        {"empty_resolves_to_default", ""},
        {"whitespace_only_resolves_to_default", "  \t\r\n "},
        {"gemini_4_carbon_lowercase", "gemini-4-carbon"},
        {"gemini_4_carbon_uppercase", "GEMINI-4-CARBON"},
        {"gemini_4_neon", "gemini-4-neon"},
        {"gemini_4_hydrogen", "gemini-4-hydrogen"},
        {"gemini_31_pro_preview", "gemini-3.1-pro-preview"},
        {"partial_prefix_argo_seam", "carbon-argo"},
        {"high_bit_bytes_non_argon", "\x80\xFF-custom"},
    };
    for (const auto& tc : kAllowedCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_FALSE(is_disallowed_model(tc.model));
        ensure_supported_model(tc.model);
    }

    constexpr ModelCase kDisallowedCases[] = {
        {"exact_argon_lowercase", "argon"},
        {"gemini_4_argon_canonical", "gemini-4-argon"},
        {"gemini_4_argon_uppercase_padded", "  GEMINI-4-ARGON  "},
        {"embedded_argon_substring", "my-argon-v2"},
        {"high_bit_bytes_around_mixed_argon", "\xFF" "ArGoN\x80"},
        {"embedded_nul_seam", kEmbeddedNulModel},
    };
    for (const auto& tc : kDisallowedCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_TRUE(is_disallowed_model(tc.model));
        EXPECT_THROW(ensure_supported_model(tc.model), LlmError);
    }
}

TEST(LlmTypesUt, ThinkingLevelNormalizationAndValidationBoundaries) {
    struct Case {
        const char* label;
        std::string_view input;
        const char* expected_normalized;
        bool expected_valid;
    };
    constexpr Case kCases[] = {
        {"empty_budget_fallback", "", "", true},
        {"whitespace_only_budget_fallback", "  \t\r\n ", "", true},
        {"minimal_lowercase", "minimal", "MINIMAL", true},
        {"low_mixed_case_padded", " \tLoW\r\n", "LOW", true},
        {"medium_mixed_case", "MeDiUm", "MEDIUM", true},
        {"high_uppercase", "HIGH", "HIGH", true},
        {"unknown_level_turbo", "turbo", "TURBO", false},
        {"numeric_string", "2048", "2048", false},
        {"prefix_plus_suffix", "HIGH_MAX", "HIGH_MAX", false},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(normalize_thinking_level(tc.input), tc.expected_normalized);
        EXPECT_EQ(is_valid_thinking_level(tc.input), tc.expected_valid);
    }

    constexpr std::string_view kEmbeddedNulLevel(kEmbeddedNulRaw,
                                                 kEmbeddedNulBytes);
    EXPECT_FALSE(is_valid_thinking_level(kEmbeddedNulLevel));
}

TEST(LlmTypesUt, TokenUsageAndCostEstimationMatchPinnedVectors) {
    const LlmTokenUsage usage{kSamplePromptTokens, kSampleCachedTokens,
                              kSampleCandidateTokens, kSampleThoughtTokens};
    EXPECT_EQ(usage.total_output_tokens(), kPinnedTotalOutputTokens);

    struct CostVectorCase {
        const char* label;
        std::string_view model;
        double expected_usd;
        double expected_eur;
    };
    constexpr CostVectorCase kCostVectors[] = {
        {"default_gemini_4_carbon", kDefaultModel, kPinnedCarbonCostUsd,
         kPinnedCarbonCostEur},
        {"gemini_4_neon", "gemini-4-neon", kPinnedNeonCostUsd,
         kPinnedNeonCostEur},
        {"gemini_4_hydrogen", "gemini-4-hydrogen", kPinnedHydrogenCostUsd,
         kPinnedHydrogenCostEur},
        {"gemini_31_pro_uppercase", "GEMINI-3.1-PRO-PREVIEW",
         kPinnedGemini31ProCostUsd, kPinnedGemini31ProCostEur},
    };
    for (const auto& vc : kCostVectors) {
        SCOPED_TRACE(vc.label);
        EXPECT_NEAR(estimate_cost_usd(usage, vc.model), vc.expected_usd,
                    kCostFloatingTolerance);
        EXPECT_NEAR(estimate_cost_eur(usage, vc.model, kDefaultUsdToEurRate),
                    vc.expected_eur, kCostFloatingTolerance);
    }

    const LlmTokenUsage saturating{
        kZeroTokens, kZeroTokens,
        std::numeric_limits<std::int64_t>::max() - kSaturatingHeadroom,
        kSaturatingThoughtAddend};
    EXPECT_EQ(saturating.total_output_tokens(),
              std::numeric_limits<std::int64_t>::max());

    const LlmTokenUsage negative{kNegativePromptSample, kNegativeCachedSample,
                                 kNegativeCandidateSample, kNegativeThoughtSample};
    EXPECT_EQ(negative.total_output_tokens(), kZeroTokens);
    EXPECT_DOUBLE_EQ(estimate_cost_usd(negative, kDefaultModel), kZeroUsdCost);
}

TEST(GeminiWireCodecUt, BuildRequestSerializesMediumThinkingBlockNoneAndClamping) {
    LlmRequest req;
    req.system_prompt = "System role.";
    req.user_prompt = "1. 桜の詩";

    const std::string json = build_gemini_request_json(req);
    EXPECT_NE(json.find("\"systemInstruction\":{\"parts\":[{\"text\":\"System role.\"}]}"),
              std::string::npos) << json;
    EXPECT_NE(json.find("\"contents\":[{\"role\":\"user\",\"parts\":[{\"text\":\"1. 桜の詩\"}]}"),
              std::string::npos) << json;
    EXPECT_NE(json.find("\"thinkingConfig\":{\"thinkingLevel\":\"MEDIUM\"}"),
              std::string::npos) << json;
    EXPECT_EQ(json.find("\"thinkingLevel\":\"HIGH\""), std::string::npos) << json;
    EXPECT_EQ(json.find("thinkingBudget"), std::string::npos) << json;
    EXPECT_NE(json.find("\"maxOutputTokens\":16384"), std::string::npos) << json;
    EXPECT_EQ(json.find("responseMimeType"), std::string::npos) << json;

    constexpr const char* kExpectedHarmCategories[] = {
        "HARM_CATEGORY_HARASSMENT",
        "HARM_CATEGORY_HATE_SPEECH",
        "HARM_CATEGORY_SEXUALLY_EXPLICIT",
        "HARM_CATEGORY_DANGEROUS_CONTENT",
        "HARM_CATEGORY_CIVIC_INTEGRITY",
    };
    for (const char* category : kExpectedHarmCategories) {
        SCOPED_TRACE(category);
        const std::string expected_entry =
            std::string("{\"category\":\"") + category +
            "\",\"threshold\":\"BLOCK_NONE\"}";
        EXPECT_NE(json.find(expected_entry), std::string::npos) << json;
    }

    LlmRequest custom;
    custom.user_prompt = "check";
    custom.thinking_level = " high ";
    custom.max_output_tokens = kSubFloorOutputTokens;
    custom.enforce_min_output_floor = true;
    const std::string high_json = build_gemini_request_json(custom);
    EXPECT_NE(high_json.find("\"thinkingConfig\":{\"thinkingLevel\":\"HIGH\"}"),
              std::string::npos) << high_json;
    EXPECT_NE(high_json.find("\"maxOutputTokens\":16384"),
              std::string::npos) << high_json;

    custom.enforce_min_output_floor = false;
    EXPECT_NE(build_gemini_request_json(custom).find("\"maxOutputTokens\":300"),
              std::string::npos);

    custom.max_output_tokens = kZeroTokens;
    EXPECT_NE(build_gemini_request_json(custom).find("\"maxOutputTokens\":1"),
              std::string::npos);

    custom.max_output_tokens = kOverCeilingOutputTokens;
    custom.enforce_min_output_floor = true;
    custom.safety_block_none = false;
    custom.thinking_level.clear();
    custom.thinking_budget = kFallbackThinkingBudget;
    custom.json_mode = true;
    const std::string fallback_json = build_gemini_request_json(custom);
    EXPECT_EQ(fallback_json.find("systemInstruction"), std::string::npos)
        << fallback_json;
    EXPECT_EQ(fallback_json.find("safetySettings"), std::string::npos)
        << fallback_json;
    EXPECT_EQ(fallback_json.find("thinkingLevel"), std::string::npos)
        << fallback_json;
    EXPECT_NE(fallback_json.find("\"thinkingConfig\":{\"thinkingBudget\":4096}"),
              std::string::npos) << fallback_json;
    EXPECT_NE(fallback_json.find("\"maxOutputTokens\":65536"), std::string::npos)
        << fallback_json;
    EXPECT_NE(fallback_json.find("\"responseMimeType\":\"application/json\""),
              std::string::npos) << fallback_json;

    custom.thinking_budget = kDisabledThinkingBudget;
    EXPECT_EQ(build_gemini_request_json(custom).find("thinkingConfig"),
              std::string::npos);

    custom.thinking_level = "INVALID_LEVEL";
    EXPECT_THROW((void)build_gemini_request_json(custom), LlmError);

    constexpr std::string_view kDisallowedWireModels[] = {
        "gemini-4-argon",
        "GEMINI-4-ARGON",
        kEmbeddedNulModel,
    };
    for (const std::string_view bad_model : kDisallowedWireModels) {
        LlmRequest disallowed_req;
        disallowed_req.model.assign(bad_model.data(), bad_model.size());
        disallowed_req.user_prompt = "check";
        EXPECT_THROW((void)build_gemini_request_json(disallowed_req), LlmError);
    }
}

TEST(GeminiWireCodecUt, ParseResponseStripsThoughtPartsAndExtractsTokenUsage) {
    constexpr std::string_view kWireJson = R"json({
        "candidates": [{
            "content": {
                "role": "model",
                "parts": [
                    {"thought": true, "text": "Internal chain-of-thought reasoning MUST NOT leak."},
                    {"text": "1. First translated line\n"},
                    {"thought": false, "text": "2. Second translated line"}
                ]
            },
            "finishReason": "STOP"
        }],
        "usageMetadata": {
            "promptTokenCount": 4200,
            "cachedContentTokenCount": 1100,
            "candidatesTokenCount": 310,
            "thoughtsTokenCount": 875
        }
    })json";

    const LlmResponse resp = parse_gemini_response_json(kWireJson, kHttpStatusOk);
    EXPECT_FALSE(resp.content_blocked);
    EXPECT_EQ(resp.finish_reason, "STOP");
    EXPECT_EQ(resp.text, "1. First translated line\n2. Second translated line");
    EXPECT_EQ(resp.usage.prompt_tokens, kWirePromptTokens);
    EXPECT_EQ(resp.usage.cached_tokens, kWireCachedTokens);
    EXPECT_EQ(resp.usage.candidate_tokens, kWireCandidateTokens);
    EXPECT_EQ(resp.usage.thought_tokens, kWireThoughtTokens);
    EXPECT_EQ(resp.usage.total_output_tokens(), kWirePinnedTotalOutput);
}

TEST(GeminiWireCodecUt, ParseResponseDetectsPromptBlockAndAllBlockedFinishReasons) {
    constexpr std::string_view kPromptBlockedJson = R"json({
        "promptFeedback": {"blockReason": "PROHIBITED_CONTENT"},
        "usageMetadata": {"promptTokenCount": 512, "thoughtsTokenCount": 0}
    })json";
    const LlmResponse prompt_blocked =
        parse_gemini_response_json(kPromptBlockedJson, kHttpStatusOk);
    EXPECT_TRUE(prompt_blocked.content_blocked);
    EXPECT_EQ(prompt_blocked.finish_reason, "PROHIBITED_CONTENT");
    EXPECT_EQ(prompt_blocked.text, "");
    EXPECT_EQ(prompt_blocked.usage.prompt_tokens, kPromptBlockedInputTokens);
    EXPECT_EQ(prompt_blocked.usage.thought_tokens, kZeroTokens);

    constexpr const char* kBlockedFinishReasons[] = {
        "SAFETY",
        "PROHIBITED_CONTENT",
        "BLOCKLIST",
        "RECITATION",
        "SPII",
        "IMAGE_SAFETY",
    };
    for (const char* reason : kBlockedFinishReasons) {
        SCOPED_TRACE(reason);
        const std::string candidate_blocked_json =
            std::string(R"({"candidates":[{"content":{"parts":[]},"finishReason":")") +
            reason + R"("}],"usageMetadata":{"promptTokenCount":99,"thoughtsTokenCount":12}})";
        const LlmResponse resp =
            parse_gemini_response_json(candidate_blocked_json, kHttpStatusOk);
        EXPECT_TRUE(resp.content_blocked);
        EXPECT_EQ(resp.finish_reason, reason);
        EXPECT_EQ(resp.usage.prompt_tokens, kCandidateBlockedInputTokens);
        EXPECT_EQ(resp.usage.thought_tokens, kCandidateBlockedThoughtTokens);
    }
}

TEST(GeminiWireCodecUt, ParseResponseMapsHttpAndMalformedFailuresToExactExceptions) {
    try {
        (void)parse_gemini_response_json(
            R"({"error":{"status":"RESOURCE_EXHAUSTED","message":"Quota hit"}})",
            kHttpStatusTooManyRequests);
        FAIL() << "Expected LlmRateLimitError on HTTP 429";
    } catch (const LlmRateLimitError& ex) {
        EXPECT_EQ(ex.http_status(), kHttpStatusTooManyRequests);
        EXPECT_NE(std::string_view(ex.what()).find("Quota hit"),
                  std::string_view::npos);
    }

    try {
        (void)parse_gemini_response_json(
            R"({"error":{"status":"RESOURCE_EXHAUSTED","message":"Throttled"}})",
            kHttpStatusForbidden);
        FAIL() << "Expected LlmRateLimitError on RESOURCE_EXHAUSTED";
    } catch (const LlmRateLimitError& ex) {
        EXPECT_EQ(ex.http_status(), kHttpStatusForbidden);
    }

    constexpr int kServerErrors[] = {
        kHttpStatusInternalError,
        kHttpStatusServiceUnavailable,
        kHttpStatusMaxServerError,
    };
    for (const int status : kServerErrors) {
        SCOPED_TRACE(status);
        try {
            (void)parse_gemini_response_json(
                R"({"error":{"message":"Backend unavailable"}})", status);
            FAIL() << "Expected LlmTransientError";
        } catch (const LlmTransientError& ex) {
            EXPECT_EQ(ex.http_status(), status);
        }
    }

    try {
        (void)parse_gemini_response_json(
            R"({"error":{"status":"INVALID_ARGUMENT","message":"Bad field"}})",
            kHttpStatusBadRequest);
        FAIL() << "Expected LlmError on HTTP 400";
    } catch (const LlmRateLimitError&) {
        FAIL() << "HTTP 400 must not throw LlmRateLimitError";
    } catch (const LlmTransientError&) {
        FAIL() << "HTTP 400 must not throw LlmTransientError";
    } catch (const LlmError& ex) {
        EXPECT_EQ(ex.http_status(), kHttpStatusBadRequest);
    }

    constexpr std::string_view kCorruptPayloads[] = {
        "",
        "{not valid json",
        "[]",
        R"({"usageMetadata":{"promptTokenCount":10}})",
        R"({"candidates":[{"content":{"parts":[{"thought":true,"text":"only thought"}]},"finishReason":"STOP"}]})",
    };
    for (std::size_t i = 0; i < std::size(kCorruptPayloads); ++i) {
        SCOPED_TRACE(i);
        EXPECT_THROW(
            (void)parse_gemini_response_json(kCorruptPayloads[i], kHttpStatusOk),
            LlmError);
    }
}

TEST(DotenvParserUt, HandlesBomQuotesEscapesCommentsAndOverrideFile) {
    constexpr std::string_view kDotenv =
        "\xEF\xBB\xBF"
        "# Full-line comment\r\n"
        "OTHER_GEMINI_API_KEY=wrong_prefix\r\n"
        "export GEMINI_API_KEY = first_val # inline comment\n"
        "SINGLE_KEY='literal#hash\\nkept'\n"
        "DOUBLE_KEY=\"line1\\nline2\\\"quoted\\\\slash\" # trailing comment\n"
        "GEMINI_API_KEY=final_override_key   # wins\n";

    EXPECT_EQ(parse_dotenv_value(kDotenv, "GEMINI_API_KEY"), "final_override_key");
    EXPECT_EQ(parse_dotenv_value(kDotenv, "SINGLE_KEY"), "literal#hash\\nkept");
    EXPECT_EQ(parse_dotenv_value(kDotenv, "DOUBLE_KEY"),
              "line1\nline2\"quoted\\slash");
    EXPECT_EQ(parse_dotenv_value(kDotenv, "MISSING_KEY"), "");
    EXPECT_EQ(parse_dotenv_value(kDotenv, "   "), "");

    ScopedTempDir tmp;
    const fs::path env_file = tmp.path() / ".env";
    {
        std::ofstream out(env_file, std::ios::binary);
        out << "\xEF\xBB\xBF"
            << "export GEMINI_API_KEY=\"file_scoped_key_42\"\r\n";
    }
    EXPECT_EQ(resolve_gemini_api_key(env_file), "file_scoped_key_42");
    EXPECT_EQ(resolve_gemini_api_key(tmp.path() / "nonexistent.env"), "");
}

TEST(ZeroThoughtCircuitBreakerUt, EnforcesBatchZeroSubsliceAndConsecutiveBoundaries) {
    {
        ZeroThoughtCircuitBreaker guard;
        guard.check_response(
            kDefaultModel, kDefaultThinkingLevel, /*is_top_level=*/true,
            kBelowInitialSliceMin, /*content_blocked=*/false, kZeroTokens);
        EXPECT_EQ(guard.top_level_batches_completed(), kZeroCompletedBatches);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                  kZeroConsecutiveStrikes);

        guard.check_response(
            kDefaultModel, kDefaultThinkingLevel, /*is_top_level=*/false,
            kSubsliceBatchCount, /*content_blocked=*/false, kZeroTokens);
        EXPECT_EQ(guard.top_level_batches_completed(), kZeroCompletedBatches);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                  kZeroConsecutiveStrikes);

        guard.check_response(
            kDefaultModel, kDefaultThinkingLevel, /*is_top_level=*/true,
            kProductionBatchLines, /*content_blocked=*/true, kZeroTokens);
        EXPECT_EQ(guard.top_level_batches_completed(), kZeroCompletedBatches);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                  kZeroConsecutiveStrikes);

        guard.check_response(
            "gemini-2.5-flash", kDefaultThinkingLevel, /*is_top_level=*/true,
            kProductionBatchLines, /*content_blocked=*/false, kZeroTokens);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                  kZeroConsecutiveStrikes);

        guard.check_response(
            kDefaultModel, "LOW", /*is_top_level=*/true,
            kProductionBatchLines, /*content_blocked=*/false, kZeroTokens);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                  kZeroConsecutiveStrikes);

        struct GuardModeCase {
            const char* label;
            std::string_view model;
            std::string_view level;
            bool expected_guarded;
        };
        constexpr GuardModeCase kModeCases[] = {
            {"argon_high_disallowed", "gemini-4-argon", "HIGH", false},
            {"argon_medium_disallowed", "gemini-4-argon", "MEDIUM", false},
            {"embedded_nul_carbon_disallowed", kEmbeddedNulModel, "HIGH", false},
            {"carbon_argon_hybrid_disallowed", "gemini-4-carbon-argon", "HIGH",
             false},
            {"carbon_medium_trimmed", "gemini-4-carbon", " medium ", true},
            {"carbon_high_uppercase", "GEMINI-4-CARBON", "HIGH", true},
            {"neon_medium", "gemini-4-neon", "MEDIUM", true},
            {"neon_high_uppercase", "GEMINI-4-NEON", " high ", true},
            {"hydrogen_medium", "GEMINI-4-HYDROGEN", "medium", true},
            {"hydrogen_high", "gemini-4-hydrogen", "HIGH", true},
            {"carbon_low_unguarded", "gemini-4-carbon", "LOW", false},
            {"carbon_minimal_unguarded", "gemini-4-carbon", "MINIMAL", false},
            {"empty_level_unguarded", "gemini-4-carbon", "", false},
            {"non_gemini4_model_unguarded", "gemini-3.1-pro-preview", "HIGH",
             false},
        };
        for (const auto& mc : kModeCases) {
            SCOPED_TRACE(mc.label);
            EXPECT_EQ(is_guarded_thinking_mode(mc.model, mc.level),
                      mc.expected_guarded);
        }

        EXPECT_THROW(guard.check_response(
                         "gemini-4-carbon", " high ", /*is_top_level=*/true,
                         kMinInitialBatchSliceForThoughtCheck,
                         /*content_blocked=*/false, kZeroTokens),
                     LlmZeroThoughtError);

        EXPECT_THROW(guard.check_response(
                         "gemini-4-carbon", " medium ", /*is_top_level=*/true,
                         kMinInitialBatchSliceForThoughtCheck,
                         /*content_blocked=*/false, kZeroTokens),
                     LlmZeroThoughtError);

        guard.reset();
        EXPECT_EQ(guard.top_level_batches_completed(), kZeroCompletedBatches);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                  kZeroConsecutiveStrikes);

        guard.check_response(
            kDefaultModel, kDefaultThinkingLevel, /*is_top_level=*/true,
            kMinInitialBatchSliceForThoughtCheck,
            /*content_blocked=*/false, kMinimalPositiveThoughts);
        guard.record_top_level_batch_completed();
        EXPECT_EQ(guard.top_level_batches_completed(), kSingleCompletedBatch);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                  kZeroConsecutiveStrikes);
    }

    {
        ZeroThoughtCircuitBreaker guard;
        guard.check_response(kDefaultModel, kDefaultThinkingLevel, true,
                             kProductionBatchLines, false,
                             kHealthyBatchThoughts);
        guard.record_top_level_batch_completed();
        ASSERT_EQ(guard.top_level_batches_completed(), kSingleCompletedBatch);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                  kZeroConsecutiveStrikes);

        for (std::size_t i = 0; i < kSubFloorRepeatCount; ++i) {
            guard.check_response(kDefaultModel, kDefaultThinkingLevel, true,
                                 kBelowSubsequentSliceMin, false, kZeroTokens);
            guard.record_top_level_batch_completed();
            EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                      kZeroConsecutiveStrikes);
        }
        EXPECT_EQ(guard.top_level_batches_completed(),
                  kSingleCompletedBatch + kSubFloorRepeatCount);

        guard.check_response(kDefaultModel, kDefaultThinkingLevel, true,
                             kMinSubsequentBatchSliceForThoughtCheck, false,
                             kZeroTokens);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(), kSingleZeroStrike);
        guard.record_top_level_batch_completed();

        for (std::size_t i = 0; i < kSubsliceRepeatCount; ++i) {
            guard.check_response(kDefaultModel, kDefaultThinkingLevel,
                                 /*is_top_level=*/false, kMidSubsliceBatchCount,
                                 false, kZeroTokens);
            EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                      kSingleZeroStrike);
        }

        guard.check_response(kDefaultModel, kDefaultThinkingLevel, true,
                             kMinSubsequentBatchSliceForThoughtCheck, false,
                             kRecoveryBatchThoughts);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                  kZeroConsecutiveStrikes);
        guard.record_top_level_batch_completed();

        guard.check_response(kDefaultModel, kDefaultThinkingLevel, true,
                             kMinSubsequentBatchSliceForThoughtCheck, false,
                             kZeroTokens);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(), kSingleZeroStrike);
        guard.record_top_level_batch_completed();

        EXPECT_THROW(guard.check_response(
                         kDefaultModel, kDefaultThinkingLevel, true,
                         kMinSubsequentBatchSliceForThoughtCheck, false,
                         kZeroTokens),
                     LlmZeroThoughtError);
        EXPECT_EQ(guard.consecutive_top_level_zero_thoughts(),
                  kConsecutiveZeroThoughtBatchLimit);
    }
}

TEST(ModelBaselineGauntletUt, PromptAndNumberedParserEnforceExactEightLineContract) {
    ASSERT_EQ(testing::cross_channel_gauntlet_batch().size(),
              testing::kGauntletLineCount);
    ASSERT_EQ(testing::cross_channel_gauntlet_context_after().size(),
              testing::kGauntletLookaheadLineCount);
    EXPECT_NE(testing::gauntlet_system_prompt().find("CROSS†CHANNEL"),
              std::string::npos);

    const std::string prompt = testing::build_gauntlet_user_prompt();
    EXPECT_NE(prompt.find("<lines_to_translate>"), std::string::npos);
    EXPECT_NE(prompt.find("<context_after>"), std::string::npos);
    EXPECT_NE(prompt.find("欧羅巴(ヨーロッパ)"), std::string::npos);
    EXPECT_NE(prompt.find("巨大なサメ"), std::string::npos);

    const std::string fenced_output =
        "```\n"
        "1. [NARRATION] Line one\n"
        "２． [Girl] \"Line two\"\n"
        "**3.** [Tomoki] \"Line three\"\n"
        "4) Line four\n"
        "5. Line five\n"
        "6. Line six%Nsecond half\n"
        "7. Line seven\n"
        "8. Line eight\n"
        "```";
    const std::vector<std::string> parsed =
        testing::parse_gauntlet_numbered_lines(fenced_output);
    ASSERT_EQ(parsed.size(), testing::kGauntletLineCount);
    EXPECT_EQ(parsed[kIdxCanopyLine], "Line one");
    EXPECT_EQ(parsed[kIdxPluralSetupLine], "\"Line two\"");
    EXPECT_EQ(parsed[kIdxPluralRetortLine], "\"Line three\"");
    EXPECT_EQ(parsed[kIdxPercentNLine], "Line six%Nsecond half");
    EXPECT_EQ(parsed[kIdxSkincareLine], "Line eight");

    EXPECT_TRUE(testing::parse_gauntlet_numbered_lines("1. Only one line").empty());
    EXPECT_TRUE(testing::parse_gauntlet_numbered_lines(
                    "1. A\n3. B\n2. C\n4. D\n5. E\n6. F\n7. G\n8. H")
                    .empty());
}

TEST(ModelBaselineGauntletUt, AcceptsValidBaselineAndRejectsAllSixDegradationModes) {
    const std::vector<std::string> good = valid_baseline_eight_lines();
    const auto pass_verdict = testing::evaluate_gauntlet_outputs(
        std::span<const std::string>(good), testing::kBaselineMinThoughtTokens);
    EXPECT_TRUE(pass_verdict.passed)
        << (pass_verdict.failures.empty() ? "" : pass_verdict.failures.front());
    EXPECT_TRUE(pass_verdict.failures.empty());

    {
        const auto v = testing::evaluate_gauntlet_outputs(
            good, testing::kBaselineMinThoughtTokens - kOneBelowFloorOffset);
        EXPECT_FALSE(v.passed);
        ASSERT_FALSE(v.failures.empty());
    }

    struct LineMutationCase {
        const char* label;
        std::size_t line_index;
        const char* degraded_line;
    };
    constexpr LineMutationCase kDegradations[] = {
        {"gate2_furigana_romaji_leak",
         kIdxCanopyLine,
         "There was a canopy bed and Yooroppa-made chairs there."},
        {"gate2_missing_canopy_concept",
         kIdxCanopyLine,
         "There was a large bed and European chairs there."},
        {"gate3_gata_romaji_leak",
         kIdxPluralRetortLine,
         "\"'Gata'? What is that supposed to mean?\""},
        {"gate3_rattle_mistranslation",
         kIdxPluralRetortLine,
         "\"Did something rattle just now?\""},
        {"gate3_singular_senpai_loss",
         kIdxPluralSetupLine,
         "\"Honestly, Senpai is always like this...\""},
        {"gate4_dropped_deadpan_lie_aside",
         kIdxDeadpanAsideLine,
         "Miyuki reached ecstasy."},
        {"gate5_homophone_friendly_trap",
         kIdxHomophoneLine,
         "\"Theoretically, conquest works if you deploy pieces in the most friendly positions.\""},
        {"gate6_lookahead_shark_pun_lost",
         kIdxSharkPunLine,
         "A rough texture. Terrible sandpaper skin."},
        {"structural_missing_percent_n",
         kIdxPercentNLine,
         "1st Place: 'Mystery' 22 times / 2nd Place: 'Shock' 19 times"},
        {"structural_leaked_japanese",
         kIdxSkincareLine,
         "What kind of お手入れ does she even use?"},
    };

    for (const auto& tc : kDegradations) {
        SCOPED_TRACE(tc.label);
        std::vector<std::string> mutated = good;
        mutated[tc.line_index] = tc.degraded_line;
        const auto verdict =
            testing::evaluate_gauntlet_outputs(mutated, kHealthyGauntletThoughts);
        EXPECT_FALSE(verdict.passed);
        EXPECT_FALSE(verdict.failures.empty());
    }

    const std::span<const std::string> seven_lines(
        good.data(), good.size() - kShortVectorDropCount);
    const auto short_verdict = testing::evaluate_gauntlet_outputs(
        seven_lines, kHealthyGauntletThoughts);
    EXPECT_FALSE(short_verdict.passed);
    EXPECT_FALSE(short_verdict.failures.empty());
}

TEST(TextGuardUt, VerdictBoolConversionAndRejectReasonNamesSatisfyContract) {
    static_assert(static_cast<bool>(PreCacheVerdict{}));
    static_assert(!static_cast<bool>(
        PreCacheVerdict{false, PreCacheRejectReason::EmptyTranslation, {}}));

    const PreCacheVerdict accepted = PreCacheVerdict::accept();
    EXPECT_TRUE(accepted.accepted);
    EXPECT_TRUE(static_cast<bool>(accepted));
    EXPECT_EQ(accepted.reason, PreCacheRejectReason::None);
    EXPECT_TRUE(accepted.detail.empty());

    const PreCacheVerdict rejected = PreCacheVerdict::reject(
        PreCacheRejectReason::LeakedJapanese, "kanji U+4EBA leaked");
    EXPECT_FALSE(rejected.accepted);
    EXPECT_FALSE(static_cast<bool>(rejected));
    EXPECT_EQ(rejected.reason, PreCacheRejectReason::LeakedJapanese);
    EXPECT_EQ(rejected.detail, "kanji U+4EBA leaked");

    struct ReasonNameCase {
        PreCacheRejectReason reason;
        std::string_view expected_name;
    };
    constexpr ReasonNameCase kReasonCases[] = {
        {PreCacheRejectReason::None, "None"},
        {PreCacheRejectReason::EmptyTranslation, "EmptyTranslation"},
        {PreCacheRejectReason::EmbeddedNullByte, "EmbeddedNullByte"},
        {PreCacheRejectReason::UntranslatedEcho, "UntranslatedEcho"},
        {PreCacheRejectReason::LeakedJapanese, "LeakedJapanese"},
        {PreCacheRejectReason::RomajiPronoun, "RomajiPronoun"},
        {PreCacheRejectReason::RomajiOreHomograph, "RomajiOreHomograph"},
        {PreCacheRejectReason::RomajiKinshipOrInterjection,
         "RomajiKinshipOrInterjection"},
        {PreCacheRejectReason::TranslatorNote, "TranslatorNote"},
        {PreCacheRejectReason::GlossaryForbiddenDrift,
         "GlossaryForbiddenDrift"},
        {PreCacheRejectReason::GlossaryMissingCanonical,
         "GlossaryMissingCanonical"},
        {PreCacheRejectReason::GlossaryUnknownAlias, "GlossaryUnknownAlias"},
        {PreCacheRejectReason::ControlTokenMismatch, "ControlTokenMismatch"},
        {PreCacheRejectReason::UnbalancedQuotes, "UnbalancedQuotes"},
        {PreCacheRejectReason::OuterQuoteEnvelopeMismatch,
         "OuterQuoteEnvelopeMismatch"},
    };
    static_assert(std::size(kReasonCases) == kDefinedRejectReasonCount);

    for (std::size_t i = 0U; i < std::size(kReasonCases); ++i) {
        SCOPED_TRACE(kReasonCases[i].expected_name);
        const std::string_view actual =
            reject_reason_name(kReasonCases[i].reason);
        EXPECT_EQ(actual, kReasonCases[i].expected_name);
        EXPECT_NE(actual, "Unknown");
        for (std::size_t j = i + 1U; j < std::size(kReasonCases); ++j) {
            EXPECT_NE(kReasonCases[i].reason, kReasonCases[j].reason);
            EXPECT_NE(actual, reject_reason_name(kReasonCases[j].reason));
        }
    }

    EXPECT_EQ(reject_reason_name(
                  static_cast<PreCacheRejectReason>(kOutOfRangeRejectReasonRaw)),
              "Unknown");
}

TEST(TextGuardUt, RomajiAndNoteGuardEnforcesWordBoundariesMineralExemptionAndWhitelist) {
    struct RomajiCase {
        const char* label;
        std::string_view jp;
        std::string_view en;
        PreCacheRejectReason expected_reason;
    };
    constexpr RomajiCase kCases[] = {
        {"english_bokeh_not_boku",
         "背景のボケが綺麗だ。",
         "The background bokeh looks crisp.",
         PreCacheRejectReason::None},
        {"english_before_more_bore_wash_even_with_ore_in_jp",
         "俺は顔を洗った。",
         "Before I wash my face, tell me more -- do not bore me.",
         PreCacheRejectReason::None},
        {"untagged_boku_rejected",
         "ぼくは知らない。",
         "Wait, boku did not know about that.",
         PreCacheRejectReason::RomajiPronoun},
        {"untagged_watashi_capitalized_rejected",
         "私は学生です。",
         "Watashi is a second-year student.",
         PreCacheRejectReason::RomajiPronoun},
        {"untagged_omae_in_quotes_rejected",
         "「お前は誰だ！」",
         "\"Who do you think omae is?!\"",
         PreCacheRejectReason::RomajiPronoun},
        {"literal_ascii_token_in_jp_exempted",
         "パスワードはBOKUだ。",
         "The password is boku.",
         PreCacheRejectReason::None},
        {"metalinguistic_romaji_in_jp_exempted",
         "ローマ字で書くとwatashiになる。",
         "In romaji it is written watashi.",
         PreCacheRejectReason::None},
        {"ore_on_kanji_ore_with_money_kanji_rejected",
         "俺はお金がない",
         "I swear ore has no money left.",
         PreCacheRejectReason::RomajiOreHomograph},
        {"ore_on_katakana_ore_with_stone_and_iron_still_rejected",
         "オレは石と鉄を運ぶ",
         "I haul stone, iron, and ore.",
         PreCacheRejectReason::RomajiOreHomograph},
        {"ore_on_hiragana_ore_rejected",
         "おれの番だ。",
         "Now it is ore turn.",
         PreCacheRejectReason::RomajiOreHomograph},
        {"mid_sentence_capitalized_ore_without_jp_ore_rejected",
         "そんなことは言っていない。",
         "Wait, Ore never said anything like that.",
         PreCacheRejectReason::RomajiOreHomograph},
        {"possessive_ores_without_jp_ore_rejected",
         "こちらの責任だ。",
         "That mistake is ore's fault.",
         PreCacheRejectReason::RomajiOreHomograph},
        {"mineral_kanji_kou_in_tekkouseki_exempts_ore",
         "俺はこの鉄鉱石を運ぶ。",
         "I will haul this iron ore.",
         PreCacheRejectReason::None},
        {"sentence_initial_ore_without_jp_ore_accepted",
         "貴重な資源だ。",
         "Ore from this mountain vein is unusually pure.",
         PreCacheRejectReason::None},
        {"lowercase_mineral_ore_without_jp_ore_accepted",
         "山で資源を掘る。",
         "They mine copper ore in the hills.",
         PreCacheRejectReason::None},
        {"parenthetical_tl_colon_note_rejected",
         "ひどいサメ肌。",
         "Terrible sharkskin (TL: rough skin).",
         PreCacheRejectReason::TranslatorNote},
        {"bracketed_tn_note_rejected",
         "先輩がた",
         "You upperclassmen [T/N: plural suffix]",
         PreCacheRejectReason::TranslatorNote},
        {"parenthetical_note_colon_rejected",
         "桜の季節",
         "Cherry season (Note: early April).",
         PreCacheRejectReason::TranslatorNote},
        {"parenthetical_lit_dot_rejected",
         "猫の手も借りたい",
         "Swamped with work (lit. want to borrow a cat's paw).",
         PreCacheRejectReason::TranslatorNote},
        {"parenthetical_romaji_colon_rejected",
         "碧緋",
         "Hekihi (romaji: hekihi).",
         PreCacheRejectReason::TranslatorNote},
        {"legitimate_parenthetical_prose_accepted",
         "みゆきがエクスタシーに達した（嘘）。",
         "Miyuki reached ecstasy (not) -- (literally speaking).",
         PreCacheRejectReason::None},
        {"unwhitelisted_hyphenated_onii_chan_rejected",
         "「お兄ちゃん！」",
         "\"Onii-chan!\"",
         PreCacheRejectReason::RomajiKinshipOrInterjection},
        {"unwhitelisted_unhyphenated_oneesan_rejected",
         "お姉さんが来た。",
         "My oneesan just arrived.",
         PreCacheRejectReason::RomajiKinshipOrInterjection},
        {"unwhitelisted_interjection_naruhodo_rejected",
         "なるほど、そういうことか。",
         "Naruhodo, so that is what happened.",
         PreCacheRejectReason::RomajiKinshipOrInterjection},
        {"standalone_english_nee_maiden_name_accepted",
         "旧姓は田中。",
         "Mary Smith, nee Tanaka.",
         PreCacheRejectReason::None},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        const PreCacheVerdict v = check_romaji_or_note_leak(tc.jp, tc.en);
        EXPECT_EQ(v.accepted, tc.expected_reason == PreCacheRejectReason::None)
            << v.detail;
        EXPECT_EQ(v.reason, tc.expected_reason) << v.detail;
    }

    const std::vector<std::string_view> whitelist = {"onii-chan", "ojou-sama"};
    const PreCacheVerdict allowed_kinship = check_romaji_or_note_leak(
        "「お兄ちゃん、お嬢様！」", "\"Onii-chan, Ojou-sama!\"", whitelist);
    EXPECT_TRUE(allowed_kinship.accepted) << allowed_kinship.detail;
    EXPECT_EQ(allowed_kinship.reason, PreCacheRejectReason::None);

    const PreCacheVerdict unwhitelisted_imouto = check_romaji_or_note_leak(
        "妹が笑った。", "My imouto laughed.", whitelist);
    EXPECT_FALSE(unwhitelisted_imouto.accepted);
    EXPECT_EQ(unwhitelisted_imouto.reason,
              PreCacheRejectReason::RomajiKinshipOrInterjection);
}

TEST(TextGuardUt, LeakedJapaneseScannerCoversAllSixBlocksBoundariesAndUtf8Seams) {
    struct LeakedCase {
        const char* label;
        std::string_view en;
        bool allow_outer_corner_quotes;
        bool reject_fullwidth_ascii;
        bool expected_leaked;
    };
    constexpr LeakedCase kCases[] = {
        {"clean_ascii_prose",
         "\"Hello, world!\" -- 100% pure ASCII.",
         false, true, false},
        {"non_jp_latin1_utf8_e_acute",
         "Caf\xC3\xA9 au lait",
         false, true, false},
        {"just_below_cjk_symbols_u2fff",
         "Border \xE2\xBF\xBF ok",
         false, true, false},
        {"just_above_katakana_u3100",
         "Border \xE3\x84\x80 ok",
         false, true, false},
        {"partial_cjk_unified_leak",
         "Hello, 人見",
         false, true, true},
        {"punctuation_folded_hiragana_echo",
         "\"...どうして?\"",
         false, true, true},
        {"katakana_leak",
         "Wait for キリ!",
         false, true, true},
        {"halfwidth_katakana_a",
         "Signal ｱ detected",
         false, true, true},
        {"halfwidth_katakana_first_u_ff66_even_when_fullwidth_opted_out",
         "Edge \xEF\xBD\xA6",
         false, false, true},
        {"halfwidth_katakana_last_u_ff9f",
         "Edge \xEF\xBE\x9F",
         false, true, true},
        {"halfwidth_prolonged_mark_u_ff70",
         "Long \xEF\xBD\xB0",
         false, false, true},
        {"katakana_prolonged_mark_u_30fc",
         "Long ー vowel",
         false, true, true},
        {"ideographic_iteration_mark_u_3005",
         "Day by 々",
         false, true, true},
        {"hiragana_iteration_mark_u_309d",
         "Repeat \xE3\x82\x9D",
         false, true, true},
        {"katakana_iteration_mark_u_30fd",
         "Repeat \xE3\x83\xBD",
         false, true, true},
        {"cjk_ext_a_first_u_3400",
         "ExtA \xE3\x90\x80",
         false, true, true},
        {"cjk_ext_a_last_u_4dbf",
         "ExtA \xE4\xB6\xBF",
         false, true, true},
        {"cjk_unified_first_u_4e00",
         "Kanji 一",
         false, true, true},
        {"cjk_unified_last_u_9fff",
         "Kanji \xE9\xBF\xBF",
         false, true, true},
        {"cjk_ext_b_surrogate_plane_u_20bb7",
         "Yoshinoya \xF0\xA0\xAE\xB7",
         false, true, true},
        {"cjk_fullwidth_space_u_3000",
         "Sugamo\xE3\x80\x80Mutsuki",
         false, true, true},
        {"cjk_ideographic_period_u_3002",
         "End of line。",
         false, true, true},
        {"fullwidth_ascii_exclamation_rejected_by_default",
         "Hello！",
         false, true, true},
        {"fullwidth_ascii_latin_a_allowed_when_opted_out",
         "Grade Ａ",
         false, false, false},
        {"outer_corner_quotes_rejected_by_default",
         "「Hello, world.」",
         false, true, true},
        {"outer_single_corner_quotes_allowed_when_enabled",
         "  「Hello, world.」  ",
         true, true, false},
        {"outer_double_corner_quotes_allowed_when_enabled",
         "『Hello, world.』",
         true, true, false},
        {"outer_corner_quotes_with_inner_kanji_still_rejected",
         "「Hello, 人見」",
         true, true, true},
        {"unclosed_outer_corner_quote_rejected",
         "「Hello, world.",
         true, true, true},
        {"interior_corner_quotes_still_rejected",
         "He said 「Hello」.",
         true, true, true},
        {"utf8_lone_continuation_0x80_seam",
         "Bad \x80 byte",
         false, true, true},
        {"utf8_0xff_byte_seam",
         "Bad \xFF byte",
         false, true, true},
        {"utf8_truncated_three_byte_kanji_at_eof",
         "Truncated \xE4\xBA",
         false, true, true},
        {"utf8_surrogate_half_u_d800_rejected",
         "Surrogate \xED\xA0\x80",
         false, true, true},
        {"utf8_overlong_slash_c0_af_rejected",
         "Overlong \xC0\xAF",
         false, true, true},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(has_leaked_japanese(tc.en, tc.allow_outer_corner_quotes,
                                      tc.reject_fullwidth_ascii),
                  tc.expected_leaked);
    }

    struct OptionsCase {
        const char* label;
        std::string_view en;
        LeakedJapaneseOptions opts;
        bool expected_leaked;
    };
    constexpr OptionsCase kOptionsCases[] = {
        {"leading_u3000_rejected_when_allow_leading_space_false",
         "\xE3\x80\x80Hello, world.",
         {/*allow_outer_corner_quotes=*/false,
          /*reject_fullwidth_ascii=*/true,
          /*allow_leading_fullwidth_space=*/false,
          /*allow_siglus_namae_macros=*/false,
          /*reject_malformed_utf8=*/true},
         true},
        {"leading_u3000_accepted_when_allow_leading_space_true",
         "\xE3\x80\x80\xE3\x80\x80Hello, world.",
         {false, true, true, false, true},
         false},
        {"leading_u3000_before_outer_corner_quotes_accepted_when_both_enabled",
         "\xE3\x80\x80「Hello, world.」",
         {true, true, true, false, true},
         false},
        {"interior_u3000_still_rejected_when_allow_leading_space_true",
         "Hello\xE3\x80\x80world.",
         {false, true, true, false, true},
         true},
        {"trailing_u3000_still_rejected_when_allow_leading_space_true",
         "Hello, world.\xE3\x80\x80",
         {false, true, true, false, true},
         true},
        {"siglus_namae_macros_rejected_when_option_false",
         "\"Good morning, ＊Ａ and ＊Ｂ.\"",
         {false, true, false, false, true},
         true},
        {"siglus_namae_macros_accepted_when_option_true",
         "\"Good morning, ＊Ａ and ＊Ｂ.\"",
         {false, true, false, true, true},
         false},
        {"non_namae_fullwidth_c_macro_still_rejected_when_namae_option_true",
         "\"Good morning, ＊Ｃ.\"",
         {false, true, false, true, true},
         true},
        {"fullwidth_upper_boundary_u_ff65_rejected_when_reject_fullwidth_true",
         "Dot \xEF\xBD\xA5",
         {false, true, false, false, true},
         true},
        {"fullwidth_upper_boundary_u_ff65_accepted_when_reject_fullwidth_false",
         "Dot \xEF\xBD\xA5",
         {false, false, false, false, true},
         false},
        {"halfwidth_katakana_lower_boundary_u_ff66_rejected_even_when_fullwidth_false",
         "Kana \xEF\xBD\xA6",
         {false, false, false, false, true},
         true},
        {"malformed_0xff_rejected_when_reject_malformed_utf8_true",
         "Bad \xFF byte",
         {false, true, false, false, true},
         true},
        {"malformed_0xff_ignored_when_reject_malformed_utf8_false",
         "Bad \xFF byte",
         {false, true, false, false, false},
         false},
        {"truncated_three_byte_eof_ignored_when_reject_malformed_utf8_false",
         "Truncated \xE4\xBA",
         {false, true, false, false, false},
         false},
        {"dfa_recovers_after_0xff_and_catches_subsequent_kanji_when_malformed_false",
         "Bad \xFF then 人",
         {false, true, false, false, false},
         true},
    };
    for (const auto& tc : kOptionsCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(has_leaked_japanese(tc.en, tc.opts), tc.expected_leaked);
    }
}

TEST(TextGuardUt, GlossaryDriftGuardEnforcesForbiddenDriftsPronounSafetyAndClauseOpeners) {
    const std::vector<GlossaryGuardRule> rules = {
        {"兎蛙", {"Toa"}, {"Towa", "Togawa", "Usagawa", "Usakawa"}, {}, true},
        {"遠矢", {"Tooya"}, {"Toya"}, {"十夜"}, true},
        {"寧", {"Nei"}, {"Yasushi"}, {"丁寧"}, true},
        {"夜月神社", {"Yozuki Shrine"}, {"Yotsuki Shrine"}, {}, false},
        {"クロ", {"Kuro"}, {}, {}, true},
    };

    struct DriftCase {
        const char* label;
        std::string_view jp;
        std::string_view en;
        PreCacheRejectReason expected_reason;
    };
    constexpr DriftCase kCases[] = {
        {"canonical_toa_accepted",
         "兎蛙は微笑んだ。",
         "Toa smiled.",
         PreCacheRejectReason::None},
        {"plural_family_surname_accepted",
         "兎蛙は代々続く家系だ。",
         "The Toas come from an old family lineage.",
         PreCacheRejectReason::None},
        {"canonical_name_after_willplus_percent_n_linebreak_accepted",
         "クロ＝ボケ%N兎蛙＝ツッコミ",
         "Kuro = Funny Man%NToa = Straight Man",
         PreCacheRejectReason::None},
        {"elongated_shout_and_sfx_tilde_clause_openers_accepted",
         "「おーい、兎蛙～！」",
         "\"Hey, Toaaa~~~ That worked! *Nom*...\"",
         PreCacheRejectReason::None},
        {"forbidden_drift_togawa_rejected",
         "兎蛙は微笑んだ。",
         "Togawa smiled.",
         PreCacheRejectReason::GlossaryForbiddenDrift},
        {"forbidden_drift_towa_rejected_mid_sentence",
         "兎蛙を見た。",
         "I looked over at Towa.",
         PreCacheRejectReason::GlossaryForbiddenDrift},
        {"english_toward_and_towel_never_match_towa_and_pronoun_accepted",
         "兎蛙はタオルへ歩いた。",
         "He walked toward the towel.",
         PreCacheRejectReason::None},
        {"first_person_pronoun_i_accepted_when_toa_omitted",
         "兎蛙は頷いた。",
         "I nodded quietly.",
         PreCacheRejectReason::None},
        {"quote_opener_and_senpai_title_accepted",
         "「兎蛙先輩、おはよう」",
         "\"Good morning, Senpai.\"",
         PreCacheRejectReason::None},
        {"clause_openers_after_bang_quote_dash_ellipsis_and_weekday_accepted",
         "「待って！」兎蛙は月曜日に振り返った。",
         "\"Stop!\" Gently, he turned back -- Maybe on Monday... Definitely.",
         PreCacheRejectReason::None},
        {"sibling_glossary_character_kuro_accepted_when_toa_uses_pronoun",
         "兎蛙はクロを見た。",
         "He looked straight at Kuro.",
         PreCacheRejectReason::None},
        {"closing_quote_after_comma_does_not_mask_unknown_alias",
         "「おはよう」と兎蛙は言った。",
         "\"Good morning,\" Kawazu said.",
         PreCacheRejectReason::GlossaryUnknownAlias},
        {"mid_sentence_unknown_proper_noun_alias_rejected",
         "兎蛙に声をかけた。",
         "I called out to Usagi.",
         PreCacheRejectReason::GlossaryUnknownAlias},
        {"tooya_drifted_to_toya_without_toya_in_jp_rejected",
         "遠矢が笑った。",
         "Toya laughed.",
         PreCacheRejectReason::GlossaryForbiddenDrift},
        {"tooya_and_toya_cooccurring_in_jp_allows_both_names",
         "遠矢と十夜が笑った。",
         "Tooya and Toya laughed.",
         PreCacheRejectReason::None},
        {"superstring_negative_guard_teinei_suppresses_nei_rule",
         "丁寧にお辞儀した。",
         "She bowed politely to Yasushi.",
         PreCacheRejectReason::None},
        {"uncovered_nei_outside_teinei_still_rejects_yasushi",
         "寧は丁寧にお辞儀した。",
         "Yasushi bowed politely.",
         PreCacheRejectReason::GlossaryForbiddenDrift},
        {"non_person_place_canonical_present_accepted",
         "夜月神社へ向かう。",
         "We headed toward Yozuki Shrine.",
         PreCacheRejectReason::None},
        {"non_person_place_missing_canonical_rejected",
         "夜月神社へ向かう。",
         "We headed toward the old hill shrine.",
         PreCacheRejectReason::GlossaryMissingCanonical},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        const PreCacheVerdict v = check_glossary_drift(tc.jp, tc.en, rules);
        const bool expected_accepted =
            (tc.expected_reason == PreCacheRejectReason::None);
        EXPECT_EQ(v.accepted, expected_accepted) << v.detail;
        EXPECT_EQ(static_cast<bool>(v), expected_accepted) << v.detail;
        EXPECT_EQ(v.reason, tc.expected_reason) << v.detail;
    }

    const PreCacheVerdict null_zero = check_glossary_drift(
        "兎蛙は微笑んだ。", "Togawa smiled.", nullptr, kZeroRuleCount);
    EXPECT_TRUE(static_cast<bool>(null_zero));
    EXPECT_EQ(null_zero.reason, PreCacheRejectReason::None);

    const PreCacheVerdict null_nonzero = check_glossary_drift(
        "兎蛙は微笑んだ。", "Togawa smiled.", nullptr,
        kDefensiveNonZeroRuleCount);
    EXPECT_TRUE(static_cast<bool>(null_nonzero));
    EXPECT_EQ(null_nonzero.reason, PreCacheRejectReason::None);

    const PreCacheVerdict valid_ptr_zero_count = check_glossary_drift(
        "兎蛙は微笑んだ。", "Togawa smiled.", rules.data(), kZeroRuleCount);
    EXPECT_TRUE(static_cast<bool>(valid_ptr_zero_count));
    EXPECT_EQ(valid_ptr_zero_count.reason, PreCacheRejectReason::None);

    const std::vector<std::string_view> extra_nouns = {"Tanaka"};
    const PreCacheVerdict unlisted_without_extra = check_glossary_drift(
        "兎蛙は門の前で挨拶した。", "He greeted Tanaka-san at the gate.",
        rules.data(), rules.size());
    EXPECT_FALSE(static_cast<bool>(unlisted_without_extra));
    EXPECT_EQ(unlisted_without_extra.reason,
              PreCacheRejectReason::GlossaryUnknownAlias);

    const PreCacheVerdict registered_in_extra = check_glossary_drift(
        "兎蛙は門の前で挨拶した。", "He greeted Tanaka-san at the gate.",
        rules.data(), rules.size(), extra_nouns);
    EXPECT_TRUE(static_cast<bool>(registered_in_extra))
        << registered_in_extra.detail;
    EXPECT_EQ(registered_in_extra.reason, PreCacheRejectReason::None);

    const PreCacheVerdict unlisted_with_extra = check_glossary_drift(
        "兎蛙は門の前で挨拶した。", "He greeted Suzuki-san at the gate.",
        rules.data(), rules.size(), extra_nouns);
    EXPECT_FALSE(static_cast<bool>(unlisted_with_extra));
    EXPECT_EQ(unlisted_with_extra.reason,
              PreCacheRejectReason::GlossaryUnknownAlias);
}

TEST(TextGuardUt, ControlAndQuoteParityEnforcesInlineTokensBalancedQuotesAndEnvelopes) {
    struct ParityCase {
        const char* label;
        std::string_view jp;
        std::string_view en;
        PreCacheRejectReason expected_reason;
    };
    constexpr ParityCase kCases[] = {
        {"percent_n_preserved",
         "第一位%N第二位",
         "1st Place%N2nd Place",
         PreCacheRejectReason::None},
        {"percent_n_dropped_rejected",
         "第一位%N第二位",
         "1st Place / 2nd Place",
         PreCacheRejectReason::ControlTokenMismatch},
        {"printf_percent_s_and_d_preserved",
         "%sを%d個手に入れた。",
         "Obtained %d %s.",
         PreCacheRejectReason::None},
        {"printf_percent_d_dropped_rejected",
         "%sを%d個手に入れた。",
         "Obtained %s.",
         PreCacheRejectReason::ControlTokenMismatch},
        {"dollar_amp_and_dollar_str_digits_multiset_preserved",
         "$&は$str01と$str12を選んだ。",
         "$& chose $str12 and $str01.",
         PreCacheRejectReason::None},
        {"dollar_str_index_mutated_rejected",
         "$str01を選んだ。",
         "Chose $str02.",
         PreCacheRejectReason::ControlTokenMismatch},
        {"kirikiri_tags_newline_backslash_at_and_angle_n_preserved",
         "一行目[r]\n二行目[p][l][np]\\@<N>",
         "Line one[r]\nLine two[p][l][np]\\@<N>",
         PreCacheRejectReason::None},
        {"kirikiri_tag_dropped_rejected",
         "待って[r]行くよ[p]",
         "Wait[r] let's go",
         PreCacheRejectReason::ControlTokenMismatch},
        {"literal_two_char_backslash_n_preserved",
         "一行目\\n二行目",
         "Line one\\nLine two",
         PreCacheRejectReason::None},
        {"literal_backslash_n_vs_raw_lf_mismatch_rejected",
         "一行目\\n二行目",
         "Line one\nLine two",
         PreCacheRejectReason::ControlTokenMismatch},
        {"escaped_double_backslash_before_n_not_miscounted_as_newline",
         "パスはC:\\\\newだ。",
         "The path is C:\\\\new.",
         PreCacheRejectReason::None},
        {"escaped_double_backslash_n_cannot_satisfy_literal_backslash_n",
         "一行目\\n二行目",
         "Line one\\\\nLine two",
         PreCacheRejectReason::ControlTokenMismatch},
        {"escaped_double_backslash_before_at_not_miscounted_as_backslash_at",
         "記号テスト",
         "Literal \\\\@ sequence.",
         PreCacheRejectReason::None},
        {"escaped_double_backslash_at_cannot_satisfy_unescaped_backslash_at",
         "待機\\@次へ",
         "Wait\\\\@next",
         PreCacheRejectReason::ControlTokenMismatch},
        {"siglus_namae_macros_a_and_b_preserved",
         "「おはよう、＊Ａ、＊Ｂ」",
         "\"Good morning, ＊Ａ, ＊Ｂ.\"",
         PreCacheRejectReason::None},
        {"siglus_namae_macro_a_dropped_rejected",
         "「おはよう、＊Ａ」",
         "\"Good morning.\"",
         PreCacheRejectReason::ControlTokenMismatch},
        {"unbalanced_unescaped_double_quote_rejected",
         "「おはよう」",
         "\"Good morning.",
         PreCacheRejectReason::UnbalancedQuotes},
        {"balanced_curly_quotes_in_jp_still_reject_dropped_closing_quote",
         "誰かが“それでいい”と言った。",
         "Someone said, \"That is fine.",
         PreCacheRejectReason::UnbalancedQuotes},
        {"balanced_double_prime_quotes_in_jp_reject_dropped_closing_quote",
         "誰かが〝それでいい〟と言った。",
         "Someone said, \"That is fine.",
         PreCacheRejectReason::UnbalancedQuotes},
        {"balanced_low_double_prime_u301f_in_jp_rejects_dropped_closing_quote",
         "誰かが〝それでいい〞と言った。",
         "Someone said, \"That is fine.",
         PreCacheRejectReason::UnbalancedQuotes},
        {"split_opening_curly_quote_across_textboxes_accepted",
         "誰かが、“なるほどお前はこの程度の困難ならクリアできるわけか。",
         "Someone sneered, \"Oh, I see, so you can clear a hurdle like this.",
         PreCacheRejectReason::None},
        {"split_closing_double_prime_quote_across_textboxes_accepted",
         "ならばもう少しだけ大きな苦労にも耐えて見せろよ〟と……。",
         "Then let's see you endure a slightly bigger hardship,\" and...",
         PreCacheRejectReason::None},
        {"split_closing_low_double_prime_u301f_across_textboxes_accepted",
         "もう少しだけ耐えて見せろよ〞と……。",
         "Endure it just a little longer,\" and...",
         PreCacheRejectReason::None},
        {"split_opening_corner_quote_across_textboxes_accepted",
         "「ここから先は長い話になるけれど、",
         "\"From here on it gets to be a long story, though,",
         PreCacheRejectReason::None},
        {"split_closing_corner_quote_across_textboxes_accepted",
         "まだ話は途中なのに」",
         "even though we're mid-talk.\"",
         PreCacheRejectReason::None},
        {"split_unclosed_ascii_quote_in_jp_across_textboxes_accepted",
         "看板には\"立入禁止と書かれていた……",
         "The sign read \"Keep Out...",
         PreCacheRejectReason::None},
        {"escaped_inner_double_quotes_stay_balanced",
         "「『挨拶』だ」",
         "\"It is \\\"greeting\\\" time.\"",
         PreCacheRejectReason::None},
        {"jp_single_corner_brackets_require_outer_double_quotes",
         "「おはよう」",
         "Good morning.",
         PreCacheRejectReason::OuterQuoteEnvelopeMismatch},
        {"jp_single_corner_brackets_reject_outer_single_quotes",
         "「おはよう」",
         "'Good morning.'",
         PreCacheRejectReason::OuterQuoteEnvelopeMismatch},
        {"jp_double_corner_brackets_reject_unquoted_prose",
         "『さよなら』",
         "Goodbye.",
         PreCacheRejectReason::OuterQuoteEnvelopeMismatch},
        {"jp_double_corner_brackets_accept_single_quotes",
         "『さよなら』",
         "'Goodbye.'",
         PreCacheRejectReason::None},
        {"jp_double_corner_brackets_accept_double_quotes",
         "『さよなら』",
         "\"Goodbye.\"",
         PreCacheRejectReason::None},
        {"outer_corner_quotes_rejected_when_allow_outer_corner_quotes_false",
         "「おはよう」",
         "「Good morning.」",
         PreCacheRejectReason::OuterQuoteEnvelopeMismatch},
        {"unbracketed_narration_with_contraction_apostrophe_accepted",
         "まだ終わっていない。",
         "It isn't over yet.",
         PreCacheRejectReason::None},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        const PreCacheVerdict v = check_control_and_quote_parity(tc.jp, tc.en);
        const bool expected_accepted =
            (tc.expected_reason == PreCacheRejectReason::None);
        EXPECT_EQ(v.accepted, expected_accepted) << v.detail;
        EXPECT_EQ(static_cast<bool>(v), expected_accepted) << v.detail;
        EXPECT_EQ(v.reason, tc.expected_reason) << v.detail;
    }

    ControlQuoteParityOptions corner_quote_opts;
    corner_quote_opts.allow_outer_corner_quotes = true;
    struct CornerQuoteEnvelopeCase {
        const char* label;
        std::string_view jp;
        std::string_view en;
        PreCacheRejectReason expected_reason;
    };
    constexpr CornerQuoteEnvelopeCase kCornerEnvelopeCases[] = {
        {"single_corner_envelope_accepted_when_enabled",
         "「おはよう」",
         "「Good morning.」",
         PreCacheRejectReason::None},
        {"double_corner_envelope_accepted_when_enabled",
         "『さよなら』",
         "『Goodbye.』",
         PreCacheRejectReason::None},
        {"single_jp_corner_still_rejects_double_en_corner_when_enabled",
         "「おはよう」",
         "『Good morning.』",
         PreCacheRejectReason::OuterQuoteEnvelopeMismatch},
    };
    for (const auto& tc : kCornerEnvelopeCases) {
        SCOPED_TRACE(tc.label);
        const PreCacheVerdict v =
            check_control_and_quote_parity(tc.jp, tc.en, corner_quote_opts);
        const bool expected_accepted =
            (tc.expected_reason == PreCacheRejectReason::None);
        EXPECT_EQ(v.accepted, expected_accepted) << v.detail;
        EXPECT_EQ(v.reason, tc.expected_reason) << v.detail;
    }

    struct DisabledToggleCase {
        const char* label;
        bool ControlQuoteParityOptions::* toggle;
        std::string_view jp;
        std::string_view en;
        PreCacheRejectReason default_reject_reason;
    };
    constexpr DisabledToggleCase kDisabledToggleCases[] = {
        {"disable_check_percent_tokens",
         &ControlQuoteParityOptions::check_percent_tokens,
         "第一位%N第二位",
         "1st Place / 2nd Place",
         PreCacheRejectReason::ControlTokenMismatch},
        {"disable_check_dollar_tokens",
         &ControlQuoteParityOptions::check_dollar_tokens,
         "$&と$str01",
         "Hero and item",
         PreCacheRejectReason::ControlTokenMismatch},
        {"disable_check_bracket_tags",
         &ControlQuoteParityOptions::check_bracket_tags,
         "待って[r]行くよ[p]",
         "Wait, let's go.",
         PreCacheRejectReason::ControlTokenMismatch},
        {"disable_check_newline_parity",
         &ControlQuoteParityOptions::check_newline_parity,
         "一行目\n二行目",
         "Single reflowed English line.",
         PreCacheRejectReason::ControlTokenMismatch},
        {"disable_check_backslash_at",
         &ControlQuoteParityOptions::check_backslash_at,
         "待機\\@次へ",
         "Wait then next.",
         PreCacheRejectReason::ControlTokenMismatch},
        {"disable_check_siglus_namae",
         &ControlQuoteParityOptions::check_siglus_namae,
         "こんにちは、＊Ａ。",
         "Hello there.",
         PreCacheRejectReason::ControlTokenMismatch},
        {"disable_check_angle_n_token",
         &ControlQuoteParityOptions::check_angle_n_token,
         "おはよう、<N>。",
         "Good morning.",
         PreCacheRejectReason::ControlTokenMismatch},
        {"disable_check_balanced_ascii_quotes",
         &ControlQuoteParityOptions::check_balanced_ascii_quotes,
         "彼は笑った。",
         "He said, \"Hello.",
         PreCacheRejectReason::UnbalancedQuotes},
        {"disable_require_outer_quotes_when_jp_bracketed",
         &ControlQuoteParityOptions::require_outer_quotes_when_jp_bracketed,
         "「おはよう」",
         "Good morning.",
         PreCacheRejectReason::OuterQuoteEnvelopeMismatch},
    };
    for (const auto& tc : kDisabledToggleCases) {
        SCOPED_TRACE(tc.label);
        const PreCacheVerdict strict_verdict =
            check_control_and_quote_parity(tc.jp, tc.en);
        EXPECT_FALSE(static_cast<bool>(strict_verdict));
        EXPECT_EQ(strict_verdict.reason, tc.default_reject_reason);

        ControlQuoteParityOptions relaxed_opts;
        relaxed_opts.*(tc.toggle) = false;
        const PreCacheVerdict relaxed_verdict =
            check_control_and_quote_parity(tc.jp, tc.en, relaxed_opts);
        EXPECT_TRUE(static_cast<bool>(relaxed_verdict))
            << relaxed_verdict.detail;
        EXPECT_EQ(relaxed_verdict.reason, PreCacheRejectReason::None);
    }
}

TEST(TextGuardUt, UnifiedPreCacheGuardIntegratesAllChecksAndSiglusMacrosEndToEnd) {
    PreCacheGuardOptions opts_strict;
    opts_strict.glossary_rules = {
        {"兎蛙", {"Toa"}, {"Towa", "Togawa", "Usagawa", "Usakawa"}, {}, true},
        {"人見", {"Hitomi"}, {}, {}, true},
        {"夜月神社", {"Yozuki Shrine"}, {"Yotsuki"}, {}, false},
    };

    PreCacheGuardOptions opts_forwarded = opts_strict;
    opts_forwarded.allowed_romaji_tokens = {"aniki"};
    opts_forwarded.known_proper_nouns = {"Tanaka"};
    opts_forwarded.allow_leading_fullwidth_space = true;
    opts_forwarded.allow_outer_corner_quotes = true;
    opts_forwarded.reject_fullwidth_ascii = false;
    opts_forwarded.parity.check_newline_parity = false;

    PreCacheGuardOptions opts_parity_corner = opts_strict;
    opts_parity_corner.parity.allow_outer_corner_quotes = true;

    static constexpr char kEmbeddedNulEnRaw[] = "Hello\0world";
    constexpr std::string_view kEmbeddedNulEn(
        kEmbeddedNulEnRaw, sizeof(kEmbeddedNulEnRaw) - 1U);

    struct UnifiedCase {
        const char* label;
        const PreCacheGuardOptions* options;
        std::string_view jp;
        std::string_view en;
        PreCacheRejectReason expected_reason;
    };
    const UnifiedCase cases[] = {
        {"empty_en_for_non_empty_jp_rejected",
         &opts_strict,
         "おはよう。",
         "   \t\r\n ",
         PreCacheRejectReason::EmptyTranslation},
        {"embedded_nul_in_en_rejected",
         &opts_strict,
         "おはよう。",
         kEmbeddedNulEn,
         PreCacheRejectReason::EmbeddedNullByte},
        {"untranslated_exact_jp_echo_rejected",
         &opts_strict,
         "「……どうして？」",
         "「……どうして？」",
         PreCacheRejectReason::UntranslatedEcho},
        {"pure_ascii_identity_line_accepted",
         &opts_strict,
         "OK",
         "OK",
         PreCacheRejectReason::None},
        {"guard1_romaji_pronoun_boku_rejected",
         &opts_strict,
         "ぼくは知らない。",
         "Wait, boku did not know.",
         PreCacheRejectReason::RomajiPronoun},
        {"guard1_translator_note_tl_note_rejected",
         &opts_strict,
         "ひどいサメ肌。",
         "Terrible sharkskin (TL note: rough skin).",
         PreCacheRejectReason::TranslatorNote},
        {"guard1_unwhitelisted_aniki_rejected",
         &opts_strict,
         "「兄貴、待ってくれ」",
         "\"Wait up, aniki!\"",
         PreCacheRejectReason::RomajiKinshipOrInterjection},
        {"guard2_punctuation_folded_jp_echo_rejected",
         &opts_strict,
         "「……どうして？」",
         "\"...どうして?\"",
         PreCacheRejectReason::LeakedJapanese},
        {"guard2_partial_cjk_leak_rejected",
         &opts_strict,
         "こんにちは、人見先生。",
         "Hello, 人見.",
         PreCacheRejectReason::LeakedJapanese},
        {"guard2_malformed_utf8_rejected",
         &opts_strict,
         "おはよう。",
         "Good \xFF morning.",
         PreCacheRejectReason::LeakedJapanese},
        {"guard2_leading_fullwidth_space_rejected_when_option_false",
         &opts_strict,
         "　おはよう。",
         "　Good morning.",
         PreCacheRejectReason::LeakedJapanese},
        {"guard2_outer_corner_quotes_rejected_when_option_false",
         &opts_strict,
         "「おはよう」",
         "「Good morning.」",
         PreCacheRejectReason::LeakedJapanese},
        {"guard2_fullwidth_ascii_rejected_when_option_true",
         &opts_strict,
         "ランクＡ",
         "Rank Ａ",
         PreCacheRejectReason::LeakedJapanese},
        {"guard3_forbidden_drift_yotsuki_rejected",
         &opts_strict,
         "夜月神社へ向かう。",
         "We headed toward Yotsuki Shrine.",
         PreCacheRejectReason::GlossaryForbiddenDrift},
        {"guard3_missing_canonical_place_rejected",
         &opts_strict,
         "夜月神社へ向かう。",
         "We headed toward the old hill shrine.",
         PreCacheRejectReason::GlossaryMissingCanonical},
        {"guard3_unknown_alias_tanaka_san_rejected",
         &opts_strict,
         "兎蛙は挨拶した。",
         "He greeted Tanaka-san warmly.",
         PreCacheRejectReason::GlossaryUnknownAlias},
        {"guard4_control_token_siglus_namae_mismatch_rejected",
         &opts_strict,
         "「おはよう、＊Ａ」",
         "\"Good morning, ＊Ｂ.\"",
         PreCacheRejectReason::ControlTokenMismatch},
        {"guard4_unbalanced_quotes_rejected",
         &opts_strict,
         "「おはよう」",
         "\"Good morning.",
         PreCacheRejectReason::UnbalancedQuotes},
        {"guard4_outer_quote_envelope_mismatch_rejected",
         &opts_strict,
         "『おはよう』",
         "Good morning.",
         PreCacheRejectReason::OuterQuoteEnvelopeMismatch},
        {"siglus_namae_macro_in_jp_and_en_accepted_end_to_end",
         &opts_strict,
         "「おはよう、＊Ａ」",
         "\"Good morning, ＊Ａ.\"",
         PreCacheRejectReason::None},
        {"spurious_siglus_namae_macro_not_in_jp_rejected",
         &opts_strict,
         "「おはよう」",
         "\"Good morning, ＊Ａ.\"",
         PreCacheRejectReason::LeakedJapanese},
        {"forward_allowed_romaji_tokens_accepts_whitelisted_aniki",
         &opts_forwarded,
         "「兄貴、待ってくれ」",
         "\"Wait up, aniki!\"",
         PreCacheRejectReason::None},
        {"forward_known_proper_nouns_accepts_tanaka_san",
         &opts_forwarded,
         "兎蛙は挨拶した。",
         "He greeted Tanaka-san warmly.",
         PreCacheRejectReason::None},
        {"forward_allow_leading_fullwidth_space_when_jp_indented",
         &opts_forwarded,
         "　おはよう。",
         "　Good morning.",
         PreCacheRejectReason::None},
        {"forward_leading_fullwidth_space_still_rejected_when_jp_unindented",
         &opts_forwarded,
         "おはよう。",
         "　Good morning.",
         PreCacheRejectReason::LeakedJapanese},
        {"forward_allow_outer_corner_quotes_to_leaked_and_parity_guards",
         &opts_forwarded,
         "「おはよう」",
         "「Good morning.」",
         PreCacheRejectReason::None},
        {"forward_parity_allow_outer_corner_quotes_also_enables_leaked_guard",
         &opts_parity_corner,
         "『おはよう』",
         "『Good morning.』",
         PreCacheRejectReason::None},
        {"forward_reject_fullwidth_ascii_false_accepts_fullwidth_latin",
         &opts_forwarded,
         "ランクＡ",
         "Rank Ａ",
         PreCacheRejectReason::None},
        {"forward_parity_options_accepts_reflowed_newline",
         &opts_forwarded,
         "一行目\n二行目",
         "Single reflowed English line.",
         PreCacheRejectReason::None},
        {"valid_line_after_failures_accepted",
         &opts_strict,
         "「兎蛙、おはよう%N元気？」",
         "\"Good morning, Toa.%NHow are you?\"",
         PreCacheRejectReason::None},
    };

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.label);
        const PreCacheVerdict v =
            check_pre_cache_line(tc.jp, tc.en, *tc.options);
        const bool expected_accepted =
            (tc.expected_reason == PreCacheRejectReason::None);
        EXPECT_EQ(v.accepted, expected_accepted) << v.detail;
        EXPECT_EQ(static_cast<bool>(v), expected_accepted) << v.detail;
        EXPECT_EQ(v.reason, tc.expected_reason) << v.detail;
        EXPECT_EQ(v.detail.empty(), expected_accepted) << v.detail;
    }

    const PreCacheVerdict default_opts_verdict =
        check_pre_cache_line("おはよう。", "Good morning.");
    EXPECT_TRUE(static_cast<bool>(default_opts_verdict))
        << default_opts_verdict.detail;
    EXPECT_EQ(default_opts_verdict.reason, PreCacheRejectReason::None);
}

TEST(BatchTextCodecUt, TryDecodeUtf8CodepointEnforcesRfc3629SeamsAndRecoversAfterInvalidByte) {
    static constexpr char kNulAndMaxAscii[] = "\0\x7F";
    const std::string_view nul_and_del(kNulAndMaxAscii, sizeof(kNulAndMaxAscii) - 1U);
    std::size_t idx = kInitialDecodeOffset;
    char32_t cp = U'X';
    ASSERT_TRUE(try_decode_utf8_codepoint(nul_and_del, idx, cp));
    EXPECT_EQ(cp, U'\0');
    EXPECT_EQ(idx, kFirstDecodedByteOffset);
    ASSERT_TRUE(try_decode_utf8_codepoint(nul_and_del, idx, cp));
    EXPECT_EQ(cp, U'\x7F');
    EXPECT_EQ(idx, kSecondDecodedByteOffset);
    EXPECT_FALSE(try_decode_utf8_codepoint(nul_and_del, idx, cp));
    EXPECT_EQ(idx, kSecondDecodedByteOffset);

    struct ValidScalarCase {
        const char* label;
        std::string_view bytes;
        char32_t expected_cp;
    };
    constexpr ValidScalarCase kValidCases[] = {
        {"min_two_byte_u0080", "\xC2\x80", 0x0080U},
        {"max_two_byte_u07ff", "\xDF\xBF", 0x07FFU},
        {"min_three_byte_u0800", "\xE0\xA0\x80", 0x0800U},
        {"before_surrogates_ud7ff", "\xED\x9F\xBF", 0xD7FFU},
        {"after_surrogates_ue000", "\xEE\x80\x80", 0xE000U},
        {"max_three_byte_uffff", "\xEF\xBF\xBF", 0xFFFFU},
        {"min_four_byte_u10000", "\xF0\x90\x80\x80", 0x10000U},
        {"max_unicode_u10ffff", "\xF4\x8F\xBF\xBF", 0x10FFFFU},
    };
    for (const auto& tc : kValidCases) {
        SCOPED_TRACE(tc.label);
        std::size_t pos = 0U;
        char32_t out = 0U;
        ASSERT_TRUE(try_decode_utf8_codepoint(tc.bytes, pos, out));
        EXPECT_EQ(out, tc.expected_cp);
        EXPECT_EQ(pos, tc.bytes.size());
    }

    struct InvalidUtf8Case {
        const char* label;
        std::string_view bytes;
    };
    constexpr InvalidUtf8Case kInvalidCases[] = {
        {"empty_input", ""},
        {"lone_continuation_0x80", "\x80"},
        {"invalid_lead_0xff", "\xFF"},
        {"overlong_nul_c0_80", "\xC0\x80"},
        {"overlong_del_c1_bf", "\xC1\xBF"},
        {"truncated_two_byte_lead", "\xC3"},
        {"two_byte_bad_trail", "\xC3("},
        {"overlong_three_byte_e0_80_80", "\xE0\x80\x80"},
        {"utf16_high_surrogate_ed_a0_80", "\xED\xA0\x80"},
        {"utf16_low_surrogate_ed_bf_bf", "\xED\xBF\xBF"},
        {"truncated_three_byte_tail", "\xE3\x81"},
        {"overlong_four_byte_f0_80_80_80", "\xF0\x80\x80\x80"},
        {"above_max_unicode_f4_90_80_80", "\xF4\x90\x80\x80"},
        {"truncated_four_byte_tail", "\xF0\x9F\x98"},
    };
    for (const auto& tc : kInvalidCases) {
        SCOPED_TRACE(tc.label);
        std::size_t pos = kInitialDecodeOffset;
        char32_t sentinel = kUntouchedCodepointSentinel;
        EXPECT_FALSE(try_decode_utf8_codepoint(tc.bytes, pos, sentinel));
        EXPECT_EQ(pos, kInitialDecodeOffset);
        EXPECT_EQ(sentinel, kUntouchedCodepointSentinel);
    }

    // Valid -> Failing -> Valid stream seam: stepping 1 byte past ill-formed lead
    // resumes clean decoding on the immediately following valid scalar.
    const std::string_view mixed = "A\xC3(é";
    std::size_t stream_pos = kInitialDecodeOffset;
    char32_t decoded = 0U;
    ASSERT_TRUE(try_decode_utf8_codepoint(mixed, stream_pos, decoded));
    EXPECT_EQ(decoded, U'A');
    EXPECT_FALSE(try_decode_utf8_codepoint(mixed, stream_pos, decoded));
    EXPECT_EQ(stream_pos, kFirstDecodedByteOffset);
    ++stream_pos;
    ASSERT_TRUE(try_decode_utf8_codepoint(mixed, stream_pos, decoded));
    EXPECT_EQ(decoded, U'(');
    ASSERT_TRUE(try_decode_utf8_codepoint(mixed, stream_pos, decoded));
    EXPECT_EQ(decoded, U'é');
    EXPECT_EQ(stream_pos, mixed.size());
}

TEST(BatchTextCodecUt, FoldedLatinAndTypographyCanonicalizePinnedVectorsIdempotentlyAndPreserveEngineTokens) {
    auto fold_sample = [](std::string_view src) {
        std::string out;
        std::size_t i = kInitialDecodeOffset;
        while (i < src.size()) {
            const std::size_t start = i;
            char32_t cp = 0U;
            if (!try_decode_utf8_codepoint(src, i, cp)) {
                out.push_back(src[i++]);
                continue;
            }
            if (cp < kAsciiCodepointLimit) {
                out.push_back(static_cast<char>(cp));
                continue;
            }
            if (append_folded_latin_diacritic(cp, out) ||
                append_folded_common_typography(cp, out)) {
                continue;
            }
            out.append(src.substr(start, i - start));
        }
        return out;
    };

    const std::string pinned = fold_sample(
        "«Café\u00A0Alexandria»—Harue’s crêpe, naïve façade, señor Ōtori, "
        "Tōya, Ægir, œuf, ß, Ł? Wait…\u3000now〜!\u200B\uFEFF");
    EXPECT_EQ(
        pinned,
        "\"Cafe Alexandria\"--Harue's crepe, naive facade, senor Otori, "
        "Toya, AEgir, oeuf, ss, Ł? Wait... now~!");
    // Quotient canonicalizer idempotence (`N(N(x)) == N(x)`) paired with pinned vector above:
    EXPECT_EQ(fold_sample(pinned), pinned);

    // Engine-specific codepoints (`U+00D7` ×, `U+00F7` ÷, `U+2025` ‥, `「」`, `℃`, CJK)
    // must return false so per-game wrappers retain exact charset control.
    std::string untouched;
    for (char32_t cp : {U'A', U'\u00D7', U'\u00F7', U'\u2025', U'「', U'」', U'\u2103', U'桜'}) {
        EXPECT_FALSE(append_folded_latin_diacritic(cp, untouched));
        EXPECT_FALSE(append_folded_common_typography(cp, untouched));
    }
    EXPECT_TRUE(untouched.empty());
}

TEST(BatchTextCodecUt, UnwrapMarkdownCodeFenceHandlesClosedUnclosedTruncatedAndInlineBackticks) {
    struct FenceCase {
        const char* label;
        std::string_view input;
        std::string_view expected;
    };
    constexpr FenceCase kCases[] = {
        {"plain_unfenced_returned_verbatim", "1. First.\n2. Second.\n", "1. First.\n2. Second.\n"},
        {"closed_fence_with_lang_tag_and_outer_unicode_space",
         "\u3000 ```text\r\n1. First.\n2. Second.\n```\n ",
         "1. First.\n2. Second.\n"},
        {"unclosed_max_tokens_fence_unwrapped",
         "```markdown\n1. Complete.\n2. Cut mid-sen",
         "1. Complete.\n2. Cut mid-sen"},
        {"truncated_inside_opening_fence_header_returns_empty",
         "```text",
         ""},
        {"single_line_inline_code_not_mistaken_for_block_fence",
         "```1. Inline```",
         "```1. Inline```"},
        {"invalid_backtick_in_info_string_rejected",
         "```bad`info\n1. First.\n```",
         "```bad`info\n1. First.\n```"},
    };
    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(unwrap_markdown_code_fence(tc.input), tc.expected);
    }
}

TEST(BatchTextCodecUt, ParseNumberedLineOpenerSeparatesValidOpenersFromMalformedAndContinuations) {
    struct OpenerCase {
        const char* label;
        std::string_view line;
        NumberedOpenerKind expected_kind;
        int expected_number;
        std::string_view expected_body;
    };
    constexpr OpenerCase kCases[] = {
        {"ascii_dot_opener", "1. First line.", NumberedOpenerKind::ValidItem, 1, "First line."},
        {"ascii_paren_opener", "2) Second line.", NumberedOpenerKind::ValidItem, 2, "Second line."},
        {"ascii_colon_opener", "40: Final batch item.", NumberedOpenerKind::ValidItem, 40, "Final batch item."},
        {"italic_star_opener", "*1.* Italic opener.", NumberedOpenerKind::ValidItem, 1, "Italic opener."},
        {"bold_double_star_opener", "**2.** Bold opener.", NumberedOpenerKind::ValidItem, 2, "Bold opener."},
        {"pre_delim_closed_bold_opener", "**3**: Pre-closed stars.", NumberedOpenerKind::ValidItem, 3, "Pre-closed stars."},
        {"fullwidth_digits_and_dot", "１０．　Fullwidth body　", NumberedOpenerKind::ValidItem, 10, "Fullwidth body"},
        {"fullwidth_paren_and_colon", "２） Paren", NumberedOpenerKind::ValidItem, 2, "Paren"},
        {"zero_index_preserved_for_strict_caller_rejection", "0. Zero item", NumberedOpenerKind::ValidItem, 0, "Zero item"},
        {"int32_max_boundary_accepted", "2147483647. Max int",
         NumberedOpenerKind::ValidItem, std::numeric_limits<int>::max(),
         "Max int"},
        {"int32_max_plus_one_rejected_as_malformed", "2147483648. Overflow", NumberedOpenerKind::MalformedOpener, 0, ""},
        {"uint64_overflow_rejected_as_malformed", "99999999999999999999. Overflow", NumberedOpenerKind::MalformedOpener, 0, ""},
        {"negative_opener_rejected_as_malformed", "-1. Negative", NumberedOpenerKind::MalformedOpener, 0, ""},
        {"bare_opener_at_truncation_tail", "3.", NumberedOpenerKind::BareOpenerOnly, 3, ""},
        {"bare_opener_with_only_ideographic_space", "4. \u3000 ", NumberedOpenerKind::BareOpenerOnly, 4, ""},
        {"bare_integer_wrapped_continuation", "12", NumberedOpenerKind::Continuation, 0, ""},
        {"number_followed_by_word_continuation", "20 minutes later", NumberedOpenerKind::Continuation, 0, ""},
        {"decimal_number_continuation", "3.14 in class.", NumberedOpenerKind::Continuation, 0, ""},
        {"fullwidth_decimal_continuation", "３．５ hours", NumberedOpenerKind::Continuation, 0, ""},
        {"clock_time_continuation", "10:30 PM", NumberedOpenerKind::Continuation, 0, ""},
        {"negative_temperature_prose_continuation", "-5 degrees outside", NumberedOpenerKind::Continuation, 0, ""},
    };
    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        const ParsedNumberedOpener actual = parse_numbered_line_opener(tc.line);
        EXPECT_EQ(actual.kind, tc.expected_kind);
        if (tc.expected_kind == NumberedOpenerKind::ValidItem ||
            tc.expected_kind == NumberedOpenerKind::BareOpenerOnly) {
            EXPECT_EQ(actual.number, tc.expected_number);
            EXPECT_EQ(actual.body, tc.expected_body);
        }
    }
}

}  // namespace
}  // namespace vn::llm
