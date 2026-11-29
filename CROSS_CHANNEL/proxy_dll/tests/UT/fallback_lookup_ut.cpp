// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// UT — translator_logic::LookupWithStrippedPrefix contracts.
//
// Literal keys always win over stripped fallbacks; on a literal miss, leading
// non-kept ASCII and 2-byte CP932 decorator bytes (up to the 16-byte cap) are
// skipped before retrying.
#include "translator_logic.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>

namespace {

using translator_logic::LookupWithStrippedPrefix;
using translator_logic::TranslationMap;

// Canonical CP932 byte sequences (never computed by a mirrored helper).
constexpr char kAnnoMark[]       = "\x81\xA6";  // ※ (U+203B)
constexpr char kFullwidthSpace[] = "\x81\x40";  // \u3000 (ideographic space)
constexpr char kFullwidthA[]     = "\x82\x60";  // Ａ (U+FF21)
constexpr char kBracketL[]       = "\x81\x75";  // 「 (U+300C)
constexpr char kHiraganaA[]      = "\x82\xA0";  // あ (U+3042)
constexpr char kKanjiTei[]       = "\x92\xE8";  // 定 (U+5B9A)
constexpr char kKanjiSei[]       = "\x90\x81";  // 精 (U+7CBE, trail byte 0x81)

}  // namespace

TEST(FallbackLookup, ResolvesLiteralOverStrippedAndSkipsNonKeptPrefixesUpToCap) {
    const std::string base_key = std::string(kKanjiTei) + "FOO";
    const std::string literal_decorated = std::string(kAnnoMark) + kKanjiTei + "LIT";
    const std::string stripped_of_lit = std::string(kKanjiTei) + "LIT";

    const TranslationMap map{
        {"PLAIN_JP", "plain EN"},
        {base_key, "stripped-hit"},
        {literal_decorated, "literal-decorated-wins"},
        {stripped_of_lit, "stripped-should-lose"},
    };

    struct HitCase {
        const char* label;
        std::string query;
        const char* expected;
    };
    const HitCase kHits[] = {
        {"literal_plain", "PLAIN_JP", "plain EN"},
        {"literal_beats_stripped", literal_decorated, "literal-decorated-wins"},
        {"cp932_annotation_prefix", std::string(kAnnoMark) + base_key, "stripped-hit"},
        {"ascii_letter_prefix", std::string("A") + base_key, "stripped-hit"},
        {"cp932_fullwidth_letter_prefix", std::string(kFullwidthA) + base_key, "stripped-hit"},
        {"multi_char_non_kept_prefix",
         std::string("AB") + kAnnoMark + base_key,
         "stripped-hit"},
        {"exact_16_byte_skip_cap", std::string(16u, 'A') + base_key, "stripped-hit"},
    };
    for (const auto& tc : kHits) {
        SCOPED_TRACE(tc.label);
        const std::string* en = LookupWithStrippedPrefix(map, tc.query);
        ASSERT_NE(en, nullptr);
        EXPECT_EQ(*en, tc.expected);
    }

    // 17 non-kept bytes exceed the 16-byte skip cap and must miss.
    EXPECT_EQ(LookupWithStrippedPrefix(map, std::string(17u, 'A') + base_key), nullptr);
}

TEST(FallbackLookup, PreservesKeptOpenersAndRejectsMalformedOrMissingKeys) {
    const std::string base_key = std::string(kKanjiTei) + "X";
    const TranslationMap map{
        {"", "empty-must-not-leak-on-bare-decorator"},
        {"X", "x-en"},
        {base_key, "should-not-leak"},
    };

    struct MissCase {
        const char* label;
        std::string query;
    };
    const MissCase kMisses[] = {
        {"unknown_key", "OTHER_JP"},
        {"kept_leading_bracket", std::string(kBracketL) + base_key},
        {"kept_leading_hiragana", std::string(kHiraganaA) + base_key},
        {"non_lead_sign_bit_0x80", std::string("\x80", 1u) + base_key},
        {"bare_decorator_no_payload", std::string(kAnnoMark)},
        {"truncated_trailing_cp932_lead", std::string("\x81", 1u)},
        {"single_unmapped_ascii", "Z"},
    };
    for (const auto& tc : kMisses) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(LookupWithStrippedPrefix(map, tc.query), nullptr);
    }

    // Verify single-byte literal key still resolves when actually present.
    const std::string* single_hit = LookupWithStrippedPrefix(map, "X");
    ASSERT_NE(single_hit, nullptr);
    EXPECT_EQ(*single_hit, "x-en");
}

TEST(FallbackLookup, TrimsUnboundedCp932WhitespaceWithoutBreakingControlTokensOrTrailBytes) {
    const std::string base_key = std::string(kKanjiTei) + "A";
    const std::string pct_n_key = "%N" + base_key;
    const std::string trail_81_at = std::string(kKanjiSei) + "@";

    const TranslationMap map{
        {"", "empty-must-not-leak"},
        {base_key, "base-hit"},
        {pct_n_key, "%Npreserved-hit"},
        {std::string("\x90", 1u), "corrupted-trail-must-not-hit"},
    };

    constexpr int kExcessFullwidthSpaceCount = 20;
    std::string forty_byte_pad;
    for (int i = 0; i < kExcessFullwidthSpaceCount; ++i) {
        forty_byte_pad += kFullwidthSpace;
    }

    struct HitCase {
        const char* label;
        std::string query;
        const char* expected;
    };
    const HitCase kHits[] = {
        {"unbounded_40b_leading_fullwidth_spaces", forty_byte_pad + base_key, "base-hit"},
        {"trailing_fullwidth_and_ascii_spaces",
         base_key + kFullwidthSpace + " \t",
         "base-hit"},
        {"leading_fullwidth_space_before_pct_n_preserves_token",
         std::string(kFullwidthSpace) + pct_n_key,
         "%Npreserved-hit"},
        {"leading_fullwidth_space_plus_decorator_fallback",
         std::string(kFullwidthSpace) + kAnnoMark + base_key,
         "base-hit"},
    };
    for (const auto& tc : kHits) {
        SCOPED_TRACE(tc.label);
        const std::string* en = LookupWithStrippedPrefix(map, tc.query);
        ASSERT_NE(en, nullptr);
        EXPECT_EQ(*en, tc.expected);
    }

    // Pure whitespace must never resolve to "", and a 2-byte CP932 glyph ending
    // in trail byte 0x81 followed by '@' (0x40) must not be trimmed as \u3000.
    EXPECT_EQ(LookupWithStrippedPrefix(map, std::string(kFullwidthSpace) + kFullwidthSpace),
              nullptr);
    EXPECT_EQ(LookupWithStrippedPrefix(map, "   \t\r\n"), nullptr);
    EXPECT_EQ(LookupWithStrippedPrefix(map, trail_81_at), nullptr);
}
