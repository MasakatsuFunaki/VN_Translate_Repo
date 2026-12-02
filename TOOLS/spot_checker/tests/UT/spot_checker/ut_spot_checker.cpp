// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "checker/spot_checker.h"

#include "common/status.h"
#include "common/utf8_text.h"
#include "domain/spot_check_types.h"
#include "ports/clock_and_logger.h"
#include "ports/crypt_sync.h"
#include "ports/file_store.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace spot_checker {
namespace {

constexpr std::int64_t kExpectedHighMaxOutputTokens = 65536;
constexpr std::int64_t kExpectedDefaultMaxOutputTokens = 16384;

constexpr std::int64_t kOneMillionTokens = 1'000'000;
constexpr std::int64_t kHalfMillionTokens = 500'000;
constexpr std::int64_t kFiftyThousandTokens = 50'000;
constexpr std::int64_t kOneHundredThousandTokens = 100'000;

constexpr double kZeroBudgetEur = 0.0;
constexpr double kTinyPositiveBudgetEur = 0.0001;
constexpr double kNegativeSmallBudgetEur = -0.01;
constexpr double kNegativeOneBudgetEur = -1.0;
constexpr double kValidPositiveBudgetEur = 0.50;
constexpr double kThoughtCapBelowEur = 0.90;
constexpr double kThoughtOnlyExpectedEur = 0.95;
constexpr double kModelSplitCapEur = 2.50;
constexpr double kCombinedCostBelowCapEur = 2.84;
constexpr double kCombinedCostExactCapEur = 2.85;
constexpr double kCombinedCostAboveCapEur = 2.86;
constexpr double kCostToleranceEur = 1e-9;

constexpr std::string_view kMinimalValidCorpusJson =
    "{\"scene_01\":{\"strings\":["
    "{\"speaker\":\"蒼井 遥\","
    "\"text\":\"「おはよう、今日もいい天気だね」\","
    "\"translated\":\"\\\"Good morning, the weather looks clear today.\\\"\"}"
    "]}}\n";

class InMemoryFileStore final : public IFileStore {
public:
    void add_file(const std::filesystem::path& path, std::string content) {
        files_[normalize_key(path)] = std::move(content);
    }

    std::size_t read_calls() const noexcept { return read_calls_; }
    std::size_t write_calls() const noexcept { return write_calls_; }

    bool exists(const std::filesystem::path& path) const override {
        return files_.find(normalize_key(path)) != files_.end();
    }

    bool is_directory(const std::filesystem::path& path) const override {
        const std::string prefix = normalize_key(path) + "/";
        for (const auto& [key, value] : files_) {
            (void)value;
            if (key.size() >= prefix.size() &&
                key.compare(0U, prefix.size(), prefix) == 0) {
                return true;
            }
        }
        return false;
    }

    std::vector<std::filesystem::path> list_regular_files(
        const std::filesystem::path& /*dir*/) const override {
        return {};
    }

    Result<std::string> read_text(
        const std::filesystem::path& path) const override {
        ++read_calls_;
        const auto it = files_.find(normalize_key(path));
        if (it == files_.end()) {
            return Result<std::string>::failure(
                ErrorCode::IoError, "in-memory file not found");
        }
        return Result<std::string>::success(it->second);
    }

    Status write_text_atomic(const std::filesystem::path& path,
                             std::string_view content) override {
        ++write_calls_;
        files_[normalize_key(path)] = std::string(content);
        return Status::ok();
    }

    Status remove_file(const std::filesystem::path& path) override {
        files_.erase(normalize_key(path));
        return Status::ok();
    }

private:
    static std::string normalize_key(const std::filesystem::path& path) {
        return wide_to_utf8(path.lexically_normal().generic_wstring());
    }

    std::map<std::string, std::string> files_;
    mutable std::size_t read_calls_ = 0;
    std::size_t write_calls_ = 0;
};

class CountingCryptSync final : public ICryptSync {
public:
    std::size_t decrypt_calls() const noexcept { return decrypt_calls_; }
    std::size_t encrypt_calls() const noexcept { return encrypt_calls_; }

    Status decrypt_if_needed(const std::filesystem::path& /*game_root*/) override {
        ++decrypt_calls_;
        return Status::ok();
    }

    Status encrypt_if_tracked(const std::filesystem::path& /*game_root*/) override {
        ++encrypt_calls_;
        return Status::ok();
    }

private:
    std::size_t decrypt_calls_ = 0;
    std::size_t encrypt_calls_ = 0;
};

TEST(SpotCheckerUnit, SelectsMaxOutputTokensByNormalizedThinkingLevel) {
    constexpr char kFourByteEmbeddedNul[] = "HIG\0";
    constexpr std::size_t kFourByteEmbeddedNulLen =
        sizeof(kFourByteEmbeddedNul) - 1U;
    constexpr char kSixByteEmbeddedNul[] = "MEDIU\0";
    constexpr std::size_t kSixByteEmbeddedNulLen =
        sizeof(kSixByteEmbeddedNul) - 1U;

    struct MaxTokensCase {
        const char* label;
        std::string_view thinking_level;
        std::int64_t expected_max_output_tokens;
    };

    const MaxTokensCase kCases[] = {
        {"uppercase_high", "HIGH", kExpectedHighMaxOutputTokens},
        {"padded_lowercase_high", " high ", kExpectedHighMaxOutputTokens},
        {"tab_crlf_mixed_case_high", "\tHiGh\r\n", kExpectedHighMaxOutputTokens},
        {"uppercase_medium", "MEDIUM", kExpectedHighMaxOutputTokens},
        {"padded_lowercase_medium", " medium ", kExpectedHighMaxOutputTokens},
        {"tab_crlf_mixed_case_medium",
         "\tMeDiUm\r\n",
         kExpectedHighMaxOutputTokens},
        {"low_level", "LOW", kExpectedDefaultMaxOutputTokens},
        {"minimal_level", "MINIMAL", kExpectedDefaultMaxOutputTokens},
        {"empty_budget_fallback", "", kExpectedDefaultMaxOutputTokens},
        {"prefix_not_exact_high", "HIGH_EXTRA", kExpectedDefaultMaxOutputTokens},
        {"prefix_not_exact_medium",
         "MEDIUM_EXTRA",
         kExpectedDefaultMaxOutputTokens},
        {"four_byte_final_char_mismatch",
         "HIGX",
         kExpectedDefaultMaxOutputTokens},
        {"six_byte_final_char_mismatch",
         "MEDIUX",
         kExpectedDefaultMaxOutputTokens},
        {"four_byte_embedded_nul_seam",
         std::string_view(kFourByteEmbeddedNul, kFourByteEmbeddedNulLen),
         kExpectedDefaultMaxOutputTokens},
        {"six_byte_embedded_nul_seam",
         std::string_view(kSixByteEmbeddedNul, kSixByteEmbeddedNulLen),
         kExpectedDefaultMaxOutputTokens},
        {"four_byte_lead_sign_bit_seam",
         "\x80IGH",
         kExpectedDefaultMaxOutputTokens},
        {"four_byte_tail_sign_bit_seam",
         "HIG\xFF",
         kExpectedDefaultMaxOutputTokens},
        {"six_byte_lead_sign_bit_seam",
         "\x80" "EDIUM",
         kExpectedDefaultMaxOutputTokens},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(select_spot_check_max_output_tokens(tc.thinking_level),
                  tc.expected_max_output_tokens);
    }
}

TEST(SpotCheckerUnit, EvaluatesBudgetCapAgainstHandCalculatedEurVectors) {
    // Hand-calculated vectors from published `vn::llm` pricing (USD->EUR 0.95):
    // - gemini-4-carbon: $2.00/1M input, $10.00/1M output+thought
    //   * 1,000,000 prompt + 50,000 output + 50,000 thought
    //     = ($2.00 + $1.00) * 0.95 = 2.85 EUR exact
    //   * 0 prompt + 0 output + 100,000 thought = $1.00 * 0.95 = 0.95 EUR exact
    //   * 1,000,000 prompt = $2.00 * 0.95 = 1.90 EUR exact
    // - gemini-4-neon: $3.00/1M input, $15.00/1M output+thought
    //   * 1,000,000 prompt = $3.00 * 0.95 = 2.85 EUR exact
    TokenUsageSummary combined_usage;
    combined_usage.prompt_tokens = kOneMillionTokens;
    combined_usage.output_tokens = kFiftyThousandTokens;
    combined_usage.thought_tokens = kFiftyThousandTokens;

    EXPECT_NEAR(estimate_spot_check_cost_eur(combined_usage, "gemini-4-carbon"),
                kCombinedCostExactCapEur,
                kCostToleranceEur);

    TokenUsageSummary thought_only_usage;
    thought_only_usage.thought_tokens = kOneHundredThousandTokens;

    TokenUsageSummary mixed_negative_usage;
    mixed_negative_usage.prompt_tokens = -kOneMillionTokens;
    mixed_negative_usage.output_tokens = -kFiftyThousandTokens;
    mixed_negative_usage.thought_tokens = kOneHundredThousandTokens;
    EXPECT_NEAR(
        estimate_spot_check_cost_eur(mixed_negative_usage, "gemini-4-carbon"),
        kThoughtOnlyExpectedEur,
        kCostToleranceEur);

    TokenUsageSummary all_negative_usage;
    all_negative_usage.prompt_tokens = -kHalfMillionTokens;
    all_negative_usage.output_tokens = -kOneHundredThousandTokens;
    all_negative_usage.thought_tokens = -kOneHundredThousandTokens;
    EXPECT_DOUBLE_EQ(
        estimate_spot_check_cost_eur(all_negative_usage, "gemini-4-carbon"),
        kZeroBudgetEur);

    TokenUsageSummary prompt_only_usage;
    prompt_only_usage.prompt_tokens = kOneMillionTokens;

    const double qnan = std::numeric_limits<double>::quiet_NaN();
    const double pos_inf = std::numeric_limits<double>::infinity();

    struct BudgetCapCase {
        const char* label;
        TokenUsageSummary usage;
        std::string_view model;
        double max_budget_eur;
        bool expected_reached;
    };

    const BudgetCapCase kCases[] = {
        {"zero_cap_is_unlimited",
         combined_usage,
         "gemini-4-carbon",
         kZeroBudgetEur,
         false},
        {"negative_cap_is_inactive",
         combined_usage,
         "gemini-4-carbon",
         kNegativeOneBudgetEur,
         false},
        {"nan_cap_is_inactive",
         combined_usage,
         "gemini-4-carbon",
         qnan,
         false},
        {"inf_cap_is_inactive",
         combined_usage,
         "gemini-4-carbon",
         pos_inf,
         false},
        {"zero_usage_below_tiny_cap",
         TokenUsageSummary{},
         "gemini-4-carbon",
         kTinyPositiveBudgetEur,
         false},
        {"spend_below_cap_seam",
         combined_usage,
         "gemini-4-carbon",
         kCombinedCostAboveCapEur,
         false},
        {"spend_equal_cap_seam",
         combined_usage,
         "gemini-4-carbon",
         kCombinedCostExactCapEur,
         true},
        {"spend_above_cap_seam",
         combined_usage,
         "gemini-4-carbon",
         kCombinedCostBelowCapEur,
         true},
        {"thought_tokens_count_toward_budget",
         thought_only_usage,
         "gemini-4-carbon",
         kThoughtCapBelowEur,
         true},
        {"negative_prompt_and_output_do_not_offset_positive_thought_cost",
         mixed_negative_usage,
         "gemini-4-carbon",
         kThoughtCapBelowEur,
         true},
        {"all_negative_usage_clamps_to_zero_below_tiny_cap",
         all_negative_usage,
         "gemini-4-carbon",
         kTinyPositiveBudgetEur,
         false},
        {"carbon_rate_under_split_cap",
         prompt_only_usage,
         "gemini-4-carbon",
         kModelSplitCapEur,
         false},
        {"neon_rate_exceeds_same_split_cap",
         prompt_only_usage,
         "gemini-4-neon",
         kModelSplitCapEur,
         true},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        SpotCheckConfig cfg;
        cfg.model = std::string(tc.model);
        cfg.max_budget_eur = tc.max_budget_eur;
        EXPECT_EQ(budget_cap_reached(tc.usage, cfg), tc.expected_reached);
    }
}

TEST(SpotCheckerUnit,
     SpotCheckerCreateRejectsInvalidMaxBudgetEurBeforeIoAndAcceptsValidBounds) {
    InMemoryFileStore store;
    CountingCryptSync crypt;
    NullLogSink log_sink;

    const std::filesystem::path game_root("mem_game");
    store.add_file(game_root / "script_output" / "translated_text.json",
                   std::string(kMinimalValidCorpusJson));

    SpotCheckerDependencies deps;
    deps.file_store = &store;
    deps.crypt_sync = &crypt;
    deps.log_sink = &log_sink;

    struct InvalidBudgetCase {
        const char* label;
        double bad_budget;
    };

    const InvalidBudgetCase kInvalidCases[] = {
        {"negative_fractional", kNegativeSmallBudgetEur},
        {"negative_integer", kNegativeOneBudgetEur},
        {"quiet_nan", std::numeric_limits<double>::quiet_NaN()},
        {"positive_infinity", std::numeric_limits<double>::infinity()},
        {"negative_infinity", -std::numeric_limits<double>::infinity()},
    };

    for (const auto& tc : kInvalidCases) {
        SCOPED_TRACE(tc.label);
        SpotCheckConfig cfg;
        cfg.game_dir = "mem_game";
        cfg.max_budget_eur = tc.bad_budget;

        const Result<SpotChecker> res = SpotChecker::create(cfg, deps);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::InvalidArgument);
        EXPECT_NE(res.error_message().find("max_budget_eur"), std::string::npos)
            << res.error_message();
    }
    EXPECT_EQ(crypt.decrypt_calls(), 0U);
    EXPECT_EQ(store.read_calls(), 0U);
    EXPECT_EQ(store.write_calls(), 0U);

    // Valid -> boundary 0.0 (unlimited) and positive cap succeed cleanly.
    const double kValidBudgets[] = {kZeroBudgetEur, kValidPositiveBudgetEur};
    for (double valid_budget : kValidBudgets) {
        SCOPED_TRACE(valid_budget);
        SpotCheckConfig cfg;
        cfg.game_dir = "mem_game";
        cfg.max_budget_eur = valid_budget;

        const Result<SpotChecker> res = SpotChecker::create(cfg, deps);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        EXPECT_DOUBLE_EQ(res.value().config().max_budget_eur, valid_budget);
    }
}

}  // namespace
}  // namespace spot_checker
