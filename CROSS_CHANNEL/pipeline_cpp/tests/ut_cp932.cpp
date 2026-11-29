// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// CP932 codec unit tests using pinned canonical CP932 hex byte vectors:
// ASCII seams, CP932 single-byte extensions (0x80, 0xA0, 0xFD-0xFF),
// halfwidth katakana bounds (0xA1..0xDF), two-byte Shift-JIS (including 0x5C
// trail bytes), invalid/truncated rejection, and lossy replace/strict encode.
#include "common/util.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

using namespace crc;

namespace {

struct DecodeCase {
    std::string_view label;
    Bytes input;
    std::string expected;
};

struct RejectCase {
    std::string_view label;
    Bytes input;
};

}  // namespace

TEST(Cp932, StrictDecodeHandlesAsciiSpecialSinglesHalfwidthKanaAndTwoByteChars) {
    const DecodeCase kCases[] = {
        {"empty", {}, ""},
        {"ascii_seams_0x01_0x7f", {0x01, 0x41, 0x7F}, "\x01" "A\x7F"},
        {"embedded_nul_0x00", {0x41, 0x00, 0x42}, std::string("A\0B", 3)},
        {"special_0x80", {0x80}, "\xC2\x80"},
        {"special_0xa0", {0xA0}, "\xEF\xA3\xB0"},
        {"special_0xfd", {0xFD}, "\xEF\xA3\xB1"},
        {"special_0xfe", {0xFE}, "\xEF\xA3\xB2"},
        {"special_0xff", {0xFF}, "\xEF\xA3\xB3"},
        {"a0_does_not_swallow_following_byte", {0xA0, 0x41}, "\xEF\xA3\xB0" "A"},
        {"halfwidth_kana_low_bound_0xa1", {0xA1}, "｡"},
        {"halfwidth_kana_high_bound_0xdf", {0xDF}, "ﾟ"},
        {"two_byte_hiragana_a", {0x82, 0xA0}, "あ"},
        {"two_byte_open_quote", {0x81, 0x75}, "「"},
        {"two_byte_kanji_nichi", {0x93, 0xFA}, "日"},
        {"two_byte_0x5c_trail_so", {0x83, 0x5C}, "ソ"},
        {"mixed_special_singles_in_opcode_run",
         {0xB5, 0xFF, 0xFF, 0xFF, 0x20, 0x03},
         "ｵ\xEF\xA3\xB3\xEF\xA3\xB3\xEF\xA3\xB3 \x03"},
        {"ascii_around_0xff", {'a', 0xFF, 'b'}, "a\xEF\xA3\xB3" "b"},
        {"two_byte_adjacent_to_0xff", {0x82, 0xA0, 0xFF}, "あ\xEF\xA3\xB3"},
    };

    for (const DecodeCase& tc : kCases) {
        SCOPED_TRACE(tc.label);
        const std::optional<std::string> got = cp932_to_utf8_strict(tc.input);
        ASSERT_TRUE(got.has_value());
        EXPECT_EQ(*got, tc.expected);
    }
}

TEST(Cp932, StrictDecodeRejectsInvalidAndTruncatedLeadTrailSequences) {
    const RejectCase kRejectCases[] = {
        {"trail_below_0x40", {0x86, 0x3A}},
        {"trail_0x7f_forbidden", {0x81, 0x7F}},
        {"trail_above_0xfc", {0x81, 0xFD}},
        {"trail_nul_0x00", {0x81, 0x00}},
        {"truncated_lead_at_eof", {0x82}},
    };

    for (const RejectCase& tc : kRejectCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_FALSE(cp932_to_utf8_strict(tc.input).has_value());
    }
}

TEST(Cp932, ReplaceDecodeAndStrictEncodeMatchCanonicalCp932Bytes) {
    // Lossy decode preserves valid 0xFF special single, emits U+FFFD for invalid
    // lead 0x86, and decodes the following 0x3A (':') cleanly.
    const Bytes mixed{0xFF, 0x86, 0x3A};
    EXPECT_EQ(cp932_to_utf8_replace(mixed.data(), mixed.size()),
              "\xEF\xA3\xB3\xEF\xBF\xBD:");

    // Strict UTF-8 -> CP932 encode preserves empty and matches pinned bytes.
    const auto empty_encoded = utf8_to_cp932_strict("");
    ASSERT_TRUE(empty_encoded.has_value());
    EXPECT_TRUE(empty_encoded->empty());

    const auto valid_encoded = utf8_to_cp932_strict("あソ「日");
    ASSERT_TRUE(valid_encoded.has_value());
    EXPECT_EQ(*valid_encoded, (Bytes{0x82, 0xA0, 0x83, 0x5C, 0x81, 0x75, 0x93, 0xFA}));

    // Strict encode rejects invalid UTF-8 and valid UTF-8 unmappable in CP932.
    EXPECT_FALSE(utf8_to_cp932_strict("\xFF").has_value());
    EXPECT_FALSE(utf8_to_cp932_strict("\xE3\x81").has_value());
    EXPECT_FALSE(utf8_to_cp932_strict("€").has_value());
    EXPECT_FALSE(utf8_to_cp932_strict("😊").has_value());

    // Lossy encode substitutes '?' for unmappable characters.
    EXPECT_EQ(utf8_to_cp932_replace("あ€"), (Bytes{0x82, 0xA0, '?'}));
}
