// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "domain/spot_check_types.h"

#include "common/utf8_text.h"

#include <array>
#include <cmath>
#include <cstddef>

namespace spot_checker {

namespace {

constexpr std::string_view kHighThinkingLevel = "HIGH";
constexpr std::string_view kMediumThinkingLevel = "MEDIUM";
constexpr std::int64_t kZeroCachedTokens = 0;
constexpr double kBudgetRelativeTolerance = 1e-12;
constexpr double kBudgetScaleUnity = 1.0;

bool ascii_iequals_upper(std::string_view text,
                         std::string_view expected_upper) noexcept {
    if (text.size() != expected_upper.size()) {
        return false;
    }
    for (std::size_t i = 0U; i < expected_upper.size(); ++i) {
        const char ch = text[i];
        const char upper =
            (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ch;
        if (upper != expected_upper[i]) {
            return false;
        }
    }
    return true;
}

constexpr std::array<std::string_view, 6> kAllowedDefectCategories = {
    "mistranslation",
    "broken_callback",
    "artifact_or_note",
    "character_voice",
    "censored_or_westernized",
    "stiff_translationese",
};

constexpr std::array<std::string_view, 3> kAllowedSeverities = {
    "critical",
    "major",
    "minor",
};

}  // namespace

std::string_view to_string(ValidationRejection code) noexcept {
    switch (code) {
    case ValidationRejection::None:
        return "none";
    case ValidationRejection::EmptyTranslation:
        return "empty_translation";
    case ValidationRejection::UntranslatedPassthrough:
        return "untranslated_passthrough";
    case ValidationRejection::InvalidDefectCategory:
        return "invalid_defect_category";
    case ValidationRejection::InvalidConfidence:
        return "invalid_confidence";
    case ValidationRejection::PunctuationOnlyDisabled:
        return "punctuation_only_disabled";
    case ValidationRejection::ErrorSpanNotChanged:
        return "error_span_not_changed";
    case ValidationRejection::LeakedJapaneseCharacters:
        return "leaked_japanese_characters";
    case ValidationRejection::LeakedFullwidthOrCjkPunctuation:
        return "leaked_fullwidth_or_cjk_punctuation";
    case ValidationRejection::IntroducedTranslatorNote:
        return "introduced_translator_note";
    case ValidationRejection::QuoteEnvelopeMismatch:
        return "quote_envelope_mismatch";
    case ValidationRejection::ControlTokenMismatch:
        return "control_token_mismatch";
    case ValidationRejection::GlossaryTermDropped:
        return "glossary_term_dropped";
    case ValidationRejection::WeaknessScoreRegression:
        return "weakness_score_regression";
    case ValidationRejection::ExtremeLengthDistortion:
        return "extreme_length_distortion";
    }
    return "unknown";
}

bool is_valid_defect_category(std::string_view category) noexcept {
    for (const std::string_view allowed : kAllowedDefectCategories) {
        if (category == allowed) {
            return true;
        }
    }
    return false;
}

bool is_valid_severity(std::string_view severity) noexcept {
    for (const std::string_view allowed : kAllowedSeverities) {
        if (severity == allowed) {
            return true;
        }
    }
    return false;
}

std::string normalize_thinking_level(std::string_view level) {
    return vn::llm::normalize_thinking_level(level);
}

bool is_valid_thinking_level(std::string_view level) noexcept {
    return vn::llm::is_valid_thinking_level(level);
}

std::int64_t select_spot_check_max_output_tokens(
    std::string_view thinking_level) noexcept {
    const std::string_view trimmed = trim_ascii_view(thinking_level);
    if (ascii_iequals_upper(trimmed, kHighThinkingLevel) ||
        ascii_iequals_upper(trimmed, kMediumThinkingLevel)) {
        return vn::llm::kMaxOutputTokensCeiling;
    }
    return vn::llm::kMinOutputTokensFloor;
}

double estimate_spot_check_cost_eur(const TokenUsageSummary& usage,
                                    std::string_view model) noexcept {
    vn::llm::LlmTokenUsage llm_usage;
    llm_usage.prompt_tokens = usage.prompt_tokens;
    llm_usage.cached_tokens = kZeroCachedTokens;
    llm_usage.candidate_tokens = usage.output_tokens;
    llm_usage.thought_tokens = usage.thought_tokens;
    return vn::llm::estimate_cost_eur(llm_usage, model);
}

bool budget_cap_reached(const TokenUsageSummary& run_usage,
                        const SpotCheckConfig& config) noexcept {
    if (!std::isfinite(config.max_budget_eur) ||
        config.max_budget_eur <= kDefaultMaxBudgetEur) {
        return false;
    }
    const double cost_eur =
        estimate_spot_check_cost_eur(run_usage, config.model);
    return cost_eur >=
           config.max_budget_eur * (kBudgetScaleUnity - kBudgetRelativeTolerance);
}

}  // namespace spot_checker
