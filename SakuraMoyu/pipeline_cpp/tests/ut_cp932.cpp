// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests for CP932 <-> UTF-8 transcoding in common/util.h.
#include "common/util.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

using namespace fav;

namespace {

struct StrictDecodeCase {
    const char* name;
    std::vector<std::uint8_t> bytes;
    std::string expected;
};

struct InvalidDecodeCase {
    const char* name;
    std::vector<std::uint8_t> bytes;
};

struct EncodeCase {
    const char* name;
    std::string_view utf8;
    std::vector<std::uint8_t> expected;
};

}  // namespace

TEST(Cp932, StrictDecodeMatchesPinnedByteVectorsAcrossSpecialAndDbcsSeams) {
    const std::vector<StrictDecodeCase> cases = {
        {"empty", {}, ""},
        {"ascii_bounds_0x01_and_0x7f", {0x01u, 0x41u, 0x7Fu}, "\x01" "A\x7F"},
        {"embedded_nul_preserved", {0x41u, 0x00u, 0x42u}, std::string("A\0B", 3u)},
        {"special_single_0x80", {0x80u}, "\xC2\x80"},
        {"special_single_0xa0", {0xA0u}, "\uF8F0"},
        {"special_single_0xfd", {0xFDu}, "\uF8F1"},
        {"special_single_0xfe", {0xFEu}, "\uF8F2"},
        {"special_single_0xff", {0xFFu}, "\uF8F3"},
        {"0xa0_does_not_swallow_following_byte", {0xA0u, 0x41u}, "\uF8F0" "A"},
        {"halfwidth_katakana_bounds", {0xA1u, 0xDFu}, "｡ﾟ"},
        {"hiragana_a_0x82_0xa0", {0x82u, 0xA0u}, "あ"},
        {"corner_bracket_0x81_0x75", {0x81u, 0x75u}, "「"},
        {"kanji_0x40_trail_byte_nuguu", {0x90u, 0x40u}, "拭"},
        {"kanji_0x5c_trail_byte_so", {0x83u, 0x5Cu}, "ソ"},
        {"kanji_0x5c_trail_byte_uwasa", {0x89u, 0x5Cu}, "噂"},
        {"retail_sprite_name_cp932",
         {0x43u, 0x48u, 0x52u, 0x5Fu, 0x83u, 0x4Eu, 0x83u, 0x8Du, 0x5Fu,
          0x8Au, 0xEEu, 0x5Fu, 0x8Eu, 0x84u, 0x95u, 0x9Eu, 0x83u, 0x6Cu,
          0x83u, 0x52u, 0x55u},
         "CHR_クロ_基_私服ネコU"},
        {"special_bytes_inside_mixed_run",
         {0x82u, 0xA0u, 0xFFu, 0xFDu, 0x41u},
         "あ\uF8F3\uF8F1" "A"},
    };

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        const auto decoded = cp932_to_utf8_strict(tc.bytes);
        ASSERT_TRUE(decoded.has_value());
        EXPECT_EQ(*decoded, tc.expected);
    }
}

TEST(Cp932, StrictDecodeRejectsInvalidLeadAndTrailBoundaries) {
    const std::vector<InvalidDecodeCase> cases = {
        {"trail_below_0x40_seam", {0x81u, 0x3Fu}},
        {"trail_0x7f_gap_seam", {0x81u, 0x7Fu}},
        {"trail_above_0xfc_seam", {0x81u, 0xFDu}},
        {"unmapped_pair_0x86_0x3a", {0x86u, 0x3Au}},
        {"truncated_low_lead_0x81", {0x81u}},
        {"truncated_low_lead_0x9f", {0x9Fu}},
        {"truncated_high_lead_0xe0", {0xE0u}},
        {"truncated_high_lead_0xfc", {0xFCu}},
        {"valid_prefix_followed_by_truncated_lead", {0x82u, 0xA0u, 0x82u}},
    };

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        EXPECT_FALSE(cp932_to_utf8_strict(tc.bytes).has_value());
    }

    // Valid -> Failing -> Valid check confirms zero sticky decoder state.
    const auto recovered = cp932_to_utf8_strict(Bytes{0x82u, 0xA0u});
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(*recovered, "あ");
}

TEST(Cp932, ReplaceDecodeSubstitutesOnlyInvalidSequencesWithUfffd) {
    struct ReplaceCase {
        const char* name;
        std::vector<std::uint8_t> bytes;
        std::string expected;
    };

    const std::vector<ReplaceCase> cases = {
        {"empty", {}, ""},
        {"special_0xff_kept_before_invalid_pair",
         {0xFFu, 0x86u, 0x3Au, 0x41u},
         "\uF8F3\uFFFD:A"},
        {"valid_kanji_then_truncated_lead_at_eof",
         {0x82u, 0xA0u, 0xE0u},
         "あ\uFFFD"},
        {"0x81_0x7f_gap_replaced_cleanly",
         {0x41u, 0x81u, 0x7Fu, 0x42u},
         "A\uFFFD\x7F" "B"},
    };

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        EXPECT_EQ(cp932_to_utf8_replace(tc.bytes.data(), tc.bytes.size()),
                  tc.expected);
    }
}

TEST(Cp932, Utf8ToCp932MatchesPinnedBytesAndSubstitutesUnmappableWithQuestionMark) {
    const std::vector<EncodeCase> cases = {
        {"empty", "", {}},
        {"ascii_text", "Sakura01", {'S', 'a', 'k', 'u', 'r', 'a', '0', '1'}},
        {"hiragana_a", "あ", {0x82u, 0xA0u}},
        {"kanji_0x40_trail_nuguu", "拭", {0x90u, 0x40u}},
        {"kanji_0x5c_trail_uwasa", "噂", {0x89u, 0x5Cu}},
        {"kanji_0x5c_trail_so", "ソ", {0x83u, 0x5Cu}},
        {"retail_sprite_name_cp932",
         "CHR_クロ_基_私服ネコU",
         {0x43u, 0x48u, 0x52u, 0x5Fu, 0x83u, 0x4Eu, 0x83u, 0x8Du, 0x5Fu,
          0x8Au, 0xEEu, 0x5Fu, 0x8Eu, 0x84u, 0x95u, 0x9Eu, 0x83u, 0x6Cu,
          0x83u, 0x52u, 0x55u}},
        {"unmappable_bmp_euro_becomes_single_question_mark",
         "100€",
         {'1', '0', '0', '?'}},
        {"unmappable_surrogate_pair_emoji_becomes_two_question_marks",
         "A🌸B",
         {'A', '?', '?', 'B'}},
    };

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        EXPECT_EQ(utf8_to_cp932_replace(std::string(tc.utf8)), tc.expected);
    }
}
