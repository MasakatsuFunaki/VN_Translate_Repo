// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// UT — Algorithmic contracts for chrome_text_logic (dual-encoded CP932/UTF-8
// UI routing, "%N" tooltip word-wrapping, and 1280x720 modal layout math).
#include "chrome_text_logic.h"
#include "translator_logic.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

TEST(ChromeTextLogicEngineUiTest, AcceptsBothCp932AndUtf8KeysAndRoutesTooltips) {
    // Dual-encoding lookup: canonical CP932 bytes ("\x82\xCD\x82\xA2" = "はい")
    // and UTF-8 bytes must resolve identically.
    constexpr std::string_view kYesCp932("\x82\xCD\x82\xA2", 4u);
    const auto from_cp932 = chrome_text_logic::TranslateEngineUiCp932(kYesCp932);
    const auto from_utf8 = chrome_text_logic::TranslateEngineUiCp932("はい");
    ASSERT_TRUE(from_cp932.has_value());
    ASSERT_TRUE(from_utf8.has_value());
    EXPECT_EQ(*from_cp932, "Yes");
    EXPECT_EQ(*from_cp932, *from_utf8);

    // TranslateConfigTooltipCp932 rejects non-tooltip UI keys, whereas
    // TranslateEngineUiCp932 routes tooltip keys through default 28-col wrapping.
    EXPECT_FALSE(
        chrome_text_logic::TranslateConfigTooltipCp932(kYesCp932).has_value());
    EXPECT_FALSE(
        chrome_text_logic::TranslateConfigTooltipCp932("").has_value());

    const std::string bgm_tip_cp932 = translator_logic::Utf8ToCp932(
        "ゲーム中に流れるＢＧＭのボリュームを設定します。%N%N"
        "『ＭＩＮ』の方に設定するほど、小さな音で再生されます。%N%N"
        "『ＭＡＸ』の方に設定するほど、大きな音で再生されます。");
    const auto via_ui = chrome_text_logic::TranslateEngineUiCp932(bgm_tip_cp932);
    const auto via_tip_default =
        chrome_text_logic::TranslateConfigTooltipCp932(bgm_tip_cp932);
    const auto via_tip_narrow =
        chrome_text_logic::TranslateConfigTooltipCp932(bgm_tip_cp932, 16u);
    ASSERT_TRUE(via_ui.has_value());
    ASSERT_TRUE(via_tip_default.has_value());
    ASSERT_TRUE(via_tip_narrow.has_value());
    EXPECT_EQ(*via_ui, *via_tip_default);
    EXPECT_NE(*via_tip_narrow, *via_tip_default);

    // Empty and unknown/already-English strings return std::nullopt.
    EXPECT_FALSE(chrome_text_logic::TranslateEngineUiCp932("").has_value());
    EXPECT_FALSE(chrome_text_logic::TranslateEngineUiCp932("Yes").has_value());
    EXPECT_FALSE(
        chrome_text_logic::TranslateEngineUiCp932("CROSS POINT").has_value());
}

TEST(ChromeTextLogicTooltipWrapTest, EnforcesColumnBoundaryParagraphsAndHardSplits) {
    struct Case {
        const char* label;
        std::string_view input;
        std::size_t max_cols;
        std::string_view expected;
    };
    constexpr Case kCases[] = {
        {"below_col_limit", "abcd efgh", 10u, "abcd efgh"},
        {"exact_col_limit", "abcd efghi", 10u, "abcd efghi"},
        {"one_over_col_limit", "abcd efghij", 10u, "abcd%Nefghij"},
        {"collapses_spaces", "   one    two   ", 10u, "one two"},
        {"preserves_blank_paragraph",
         "Alpha beta.%N%NGamma delta.",
         8u,
         "Alpha%Nbeta.%N%NGamma%Ndelta."},
        {"empty_passthrough", "", 10u, ""},
        {"zero_cols_passthrough", "abcd efghij", 0u, "abcd efghij"},
        {"exact_multiple_hard_split",
         "ABCDEFGHIJKLMNOPQRST",
         10u,
         "ABCDEFGHIJ%NKLMNOPQRST"},
        {"remainder_hard_split",
         "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345",
         10u,
         "ABCDEFGHIJ%NKLMNOPQRST%NUVWXYZ0123%N45"},
    };
    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(chrome_text_logic::WrapEngineTooltipCp932(tc.input, tc.max_cols),
                  tc.expected);
    }
}

TEST(ChromeTextLogicModalLayoutTest, MeasuresCp932UnitsAndComputesSymmetricHitRectCoords) {
    // Independent canonical CP932 byte sequences exercising both lead-byte
    // ranges (0x81..0x9F and 0xE0..0xFC), "%N" / NUL stops, literal '%', and
    // truncated trailing lead bytes without reading out of bounds.
    struct UnitCase {
        const char* label;
        std::string_view bytes;
        std::size_t expected_units;
    };
    constexpr UnitCase kUnitCases[] = {
        {"empty", std::string_view("", 0u), 0u},
        {"ascii", std::string_view("Yes", 3u), 3u},
        {"range1_stops_at_percent_n",
         std::string_view("\x82\xCD\x82\xA2%N\x82\xA2\x82\xA2", 10u),
         4u},
        {"range2_boundaries_0xE0_0xFC",
         std::string_view("\xE0\x40\xFC\x40", 4u),
         4u},
        {"literal_percent_not_newline", std::string_view("50% off", 7u), 7u},
        {"embedded_nul_stops", std::string_view("AB\0CD", 5u), 2u},
        {"truncated_range1_lead", std::string_view("\x81", 1u), 1u},
        {"truncated_range2_lead", std::string_view("\xE0", 1u), 1u},
    };
    for (const auto& tc : kUnitCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(chrome_text_logic::MeasureEngineDisplayUnits(tc.bytes),
                  tc.expected_units);
    }

    // 34-char ASCII line at step_x = 24.0f (12 px/unit => 408 px wide):
    // centered on 640.0f => x = 640 - 204 = 436.0f; with +20 offset => 456.0f.
    const std::string prompt = "Any unsaved progress will be lost.";
    ASSERT_EQ(prompt.size(), 34u);
    EXPECT_FLOAT_EQ(chrome_text_logic::ComputeModalLineX(prompt, 0, 24.0f),
                    436.0f);
    EXPECT_FLOAT_EQ(chrome_text_logic::ComputeModalLineX(prompt, 20, 24.0f),
                    456.0f);

    // Native vertical centering parity:
    //   1 line w/ buttons:  0x55 - ((1*0x26 - 2)/2) = 85 - 18 = 67
    //   3 lines w/ buttons: 0x55 - ((3*0x26 - 2)/2) = 85 - 56 = 29
    //   1 line no buttons:  0x68 - ((1*0x26 - 2)/2) = 104 - 18 = 86
    EXPECT_EQ(chrome_text_logic::ComputeModalFirstLineOffsetY(1, true), 67);
    EXPECT_EQ(chrome_text_logic::ComputeModalFirstLineOffsetY(3, true), 29);
    EXPECT_EQ(chrome_text_logic::ComputeModalFirstLineOffsetY(1, false), 86);

    // Button layout at modal origin (0, 260), step_x = 24.0f (12 px/unit):
    //   Yes ("Yes", 36 px) centered in [535, 607] => x = 553.0f
    //   "/" (12 px) centered in gap [607, 643]    => x = 619.0f
    //   No ("No", 24 px) symmetric across "/"     => x = 661.0f (inside [643, 751])
    //   y = 260 + 0x8E (142) = 402.0f
    const auto btn = chrome_text_logic::ComputeModalButtonLayout(0, 260, 24.0f);
    EXPECT_FLOAT_EQ(btn.yes_x, 553.0f);
    EXPECT_FLOAT_EQ(btn.slash_x, 619.0f);
    EXPECT_FLOAT_EQ(btn.no_x, 661.0f);
    EXPECT_FLOAT_EQ(btn.y, 402.0f);
}
