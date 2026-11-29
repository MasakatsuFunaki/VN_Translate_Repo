// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// UT — in-place script patcher and slot-fitting helpers (translator_logic).
#include "translator_logic.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Bytes = std::vector<unsigned char>;
using translator_logic::FitToSlot;
using translator_logic::IsChoiceLikeJp;
using translator_logic::PatchTranslationsInPlace;
using translator_logic::TranslationMap;

Bytes MakeNullDelimitedBuffer(std::initializer_list<std::string_view> records) {
    Bytes v;
    for (std::string_view r : records) {
        v.insert(v.end(), r.begin(), r.end());
        v.push_back(0u);
    }
    return v;
}

}  // namespace

TEST(Patcher, PatchesStandaloneRecordsAtStartMiddleExactAndTrailingNullSlots) {
    // Standalone between NULs: shorter EN is right-padded with 0x20 and NUL kept.
    {
        Bytes buf = MakeNullDelimitedBuffer({"", "JP_KEY", ""});
        const TranslationMap m{{"JP_KEY", "EN"}};
        const auto stats = PatchTranslationsInPlace(buf.data(), buf.data() + buf.size(), m);
        EXPECT_EQ(stats.hits, 1);
        EXPECT_EQ(stats.too_long, 0);
        const Bytes expected = {0u, 'E', 'N', ' ', ' ', ' ', ' ', 0u, 0u};
        EXPECT_EQ(buf, expected);
    }

    // Record starting at buffer offset 0 (validStart without preceding NUL).
    {
        Bytes buf = MakeNullDelimitedBuffer({"JP_KEY"});
        const TranslationMap m{{"JP_KEY", "EN"}};
        const auto stats = PatchTranslationsInPlace(buf.data(), buf.data() + buf.size(), m);
        EXPECT_EQ(stats.hits, 1);
        EXPECT_EQ(stats.too_long, 0);
        const Bytes expected = {'E', 'N', ' ', ' ', ' ', ' ', 0u};
        EXPECT_EQ(buf, expected);
    }

    // Exact byte-width fit requires zero space padding.
    {
        Bytes buf = MakeNullDelimitedBuffer({"", "ABCDE"});
        const TranslationMap m{{"ABCDE", "12345"}};
        const auto stats = PatchTranslationsInPlace(buf.data(), buf.data() + buf.size(), m);
        EXPECT_EQ(stats.hits, 1);
        EXPECT_EQ(stats.too_long, 0);
        const Bytes expected = {0u, '1', '2', '3', '4', '5', 0u};
        EXPECT_EQ(buf, expected);
    }

    // Longer EN steals contiguous trailing NUL padding bytes without overwriting
    // extra trailing bytes or writing past the scanned NUL run.
    {
        Bytes buf = {0u, 'J', 'P', 0u, 0u, 0u, 0u, 0u};
        const TranslationMap m{{"JP", "WIDER"}};
        const auto stats = PatchTranslationsInPlace(buf.data(), buf.data() + buf.size(), m);
        EXPECT_EQ(stats.hits, 1);
        EXPECT_EQ(stats.too_long, 0);
        const Bytes expected = {0u, 'W', 'I', 'D', 'E', 'R', 0u, 0u};
        EXPECT_EQ(buf, expected);
    }

    // Exact-boundary NUL steal at end-of-buffer (zero spare bytes past terminator).
    {
        Bytes buf = {0u, 'J', 'P', 0u, 0u, 0u, 0u};
        const TranslationMap m{{"JP", "WIDER"}};
        const auto stats = PatchTranslationsInPlace(buf.data(), buf.data() + buf.size(), m);
        EXPECT_EQ(stats.hits, 1);
        EXPECT_EQ(stats.too_long, 0);
        const Bytes expected = {0u, 'W', 'I', 'D', 'E', 'R', 0u};
        EXPECT_EQ(buf, expected);
    }

    // Exact-boundary NUL steal preserves an immediately following non-NUL opcode.
    {
        Bytes buf = {0u, 'J', 'P', 0u, 0u, 0u, 0u, 0x4Au};
        const TranslationMap m{{"JP", "WIDER"}};
        const auto stats = PatchTranslationsInPlace(buf.data(), buf.data() + buf.size(), m);
        EXPECT_EQ(stats.hits, 1);
        EXPECT_EQ(stats.too_long, 0);
        const Bytes expected = {0u, 'W', 'I', 'D', 'E', 'R', 0u, 0x4Au};
        EXPECT_EQ(buf, expected);
    }

    // One NUL byte short of EN + terminator leaves the slot and following opcode untouched.
    {
        Bytes buf = {0u, 'J', 'P', 0u, 0u, 0u, 0x4Au};
        const Bytes original = buf;
        const TranslationMap m{{"JP", "WIDER"}};
        const auto stats = PatchTranslationsInPlace(buf.data(), buf.data() + buf.size(), m);
        EXPECT_EQ(stats.hits, 0);
        EXPECT_EQ(stats.too_long, 1);
        EXPECT_EQ(buf, original);
    }
}

TEST(Patcher, SkipsSubstringSuffixPrefixAndInteriorMatchesWithoutCorruption) {
    struct NonStandaloneCase {
        const char* label;
        std::string buffer_record;
        std::string map_key;
        std::string map_val;
    };
    const std::string choice_len_10(10u, 'X');
    const NonStandaloneCase kCases[] = {
        {"choice_like_suffix_of_longer_line",
         "PREFIX_BYTES" + choice_len_10,
         choice_len_10,
         "Oops."},
        {"choice_like_interior_substring",
         "AAA" + choice_len_10 + "BBB",
         choice_len_10,
         "ShortEN"},
        {"short_suffix_of_longer_line",
         "あなた",
         "た",
         "T"},
        {"prefix_followed_by_non_nul",
         "あなた",
         "あな",
         "A"},
    };
    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        Bytes buf = MakeNullDelimitedBuffer({"", tc.buffer_record});
        const Bytes original = buf;
        const TranslationMap m{{tc.map_key, tc.map_val}};

        const auto stats = PatchTranslationsInPlace(buf.data(), buf.data() + buf.size(), m);
        EXPECT_EQ(stats.hits, 0);
        EXPECT_EQ(stats.too_long, 0);
        EXPECT_EQ(buf, original);
    }
}

TEST(Patcher, SkipsOverBudgetDialogueAndChoiceEntriesAndHandlesEmptyBounds) {
    // Non-choice-length over-budget entry is skipped and counted.
    {
        const std::string jp = "JP_KEY";
        Bytes buf = MakeNullDelimitedBuffer({"", jp});
        const Bytes original = buf;
        const TranslationMap m{{jp, "this EN is way longer than the slot"}};
        const auto stats = PatchTranslationsInPlace(buf.data(), buf.data() + buf.size(), m);
        EXPECT_EQ(stats.hits, 0);
        EXPECT_EQ(stats.too_long, 1);
        EXPECT_EQ(buf, original);
    }

    // Choice-length (12B) over-budget entry is also left untouched for the
    // render/choice-time hooks rather than truncated in place.
    {
        const std::string jp(12u, 'D');
        ASSERT_TRUE(IsChoiceLikeJp(jp));
        Bytes buf = MakeNullDelimitedBuffer({"", jp});
        const Bytes original = buf;
        const TranslationMap m{{jp, "Go up to the roof"}};
        const auto stats = PatchTranslationsInPlace(buf.data(), buf.data() + buf.size(), m);
        EXPECT_EQ(stats.hits, 0);
        EXPECT_EQ(stats.too_long, 1);
        EXPECT_EQ(buf, original);
    }

    // Null / empty range guards.
    {
        const TranslationMap m{{"JP", "EN"}};
        Bytes empty;
        const auto s_null = PatchTranslationsInPlace(nullptr, nullptr, m);
        EXPECT_EQ(s_null.hits, 0);
        EXPECT_EQ(s_null.too_long, 0);
        const auto s_empty = PatchTranslationsInPlace(empty.data(), empty.data(), m);
        EXPECT_EQ(s_empty.hits, 0);
        EXPECT_EQ(s_empty.too_long, 0);
    }
}

TEST(PatcherHelpers, IsChoiceLikeJpEnforcesTenToFourteenByteBoundaries) {
    struct Case {
        std::size_t len;
        bool expected;
    };
    constexpr Case kCases[] = {
        {0u, false},
        {9u, false},
        {10u, true},
        {14u, true},
        {15u, false},
    };
    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.len);
        EXPECT_EQ(IsChoiceLikeJp(std::string(tc.len, 'x')), tc.expected);
    }
}

TEST(PatcherHelpers, FitToSlotCoversWordBoundaryHardClipAndZeroSlotSeams) {
    struct Case {
        const char* label;
        const char* input;
        std::size_t slot;
        const char* expected;
    };
    constexpr Case kCases[] = {
        {"zero_slot", "anything", 0u, ""},
        {"shorter_than_slot", "hi", 10u, "hi"},
        {"exact_fit_seam", "exact", 5u, "exact"},
        {"cut_at_last_space", "Go up to the roof", 10u, "Go up to"},
        {"space_at_slot_end", "ab cd", 3u, "ab"},
        {"leading_space_only", " abcdef", 4u, ""},
        {"spaceless_hard_clip", "LongRunOfChars", 5u, "LongR"},
    };
    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(FitToSlot(tc.input, tc.slot), tc.expected);
    }
}
