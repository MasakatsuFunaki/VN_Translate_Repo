// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests for FVP 2D pixel text layout: calibrated engine math
// (CreateFontA lfHeight, GetGlyphOutlineA glyph advance, ruby_mode vertical
// pitch), deterministic coupled X/Y seam tests via IFvpGlyphMeasurer, '~'
// escaping and flag clearing, default proportional font upgrade vs. explicit
// Options preservation, dynamic tier stepdown across all surfaces, unfittable
// container reporting, and real Win32 GdiFvpGlyphMeasurer metrics.
#include "fvp_text_layout.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace {

using translator_logic::ComputeFvpGdiLfHeight;
using translator_logic::ComputeFvpGlyphWidth;
using translator_logic::ComputeFvpTotalHeightPx;
using translator_logic::ComputeNaturalEnglishCharSpace;
using translator_logic::FvpLayoutResult;
using translator_logic::FvpTextBoxMetrics;
using translator_logic::GdiFvpGlyphMeasurer;
using translator_logic::IFvpGlyphMeasurer;
using translator_logic::kCp932FaceMsGothic;
using translator_logic::kCp932FaceMsMincho;
using translator_logic::kCp932FaceMsPGothic;
using translator_logic::kCp932FaceMsPMincho;
using translator_logic::kCp932WaveDashCode;
using translator_logic::kCp932WaveDashLead;
using translator_logic::kCp932WaveDashTrail;
using translator_logic::kEnglishStyleTiers;
using translator_logic::kFvpBacklogSafeHeightPx;
using translator_logic::kFvpChoiceBufHeightPx;
using translator_logic::kFvpChoiceBufWidthPx;
using translator_logic::kFvpDialogueLeftMarginPx;
using translator_logic::kFvpDialogueSafeHeightPx;
using translator_logic::kFvpDialogueUsableWidthPx;
using translator_logic::kFvpFontIdGlobalDefault;
using translator_logic::kFvpFontIdMsGothic;
using translator_logic::kFvpFontIdMsMincho;
using translator_logic::kFvpFontIdMsPGothic;
using translator_logic::kFvpFontIdMsPMincho;
using translator_logic::kFvpGenericBottomGuardPx;
using translator_logic::kFvpHorizontalWrapGuardPx;
using translator_logic::kFvpModeDisabled;
using translator_logic::kFvpNameplateBufHeightPx;
using translator_logic::kFvpNameplateBufWidthPx;
using translator_logic::kFvpNewlineChar;
using translator_logic::kFvpNvlSafeHeightPx;
using translator_logic::kFvpRubyModeInline;
using translator_logic::kFvpRubyModeReservedBand;
using translator_logic::kFvpStockBacklogFontSizePx;
using translator_logic::kFvpStockBacklogLineSpacePx;
using translator_logic::kFvpStockBacklogRubySizePx;
using translator_logic::kFvpStockBacklogRubyYOffsetPx;
using translator_logic::kFvpStockChoiceFontSizePx;
using translator_logic::kFvpStockDialogueFontSizePx;
using translator_logic::kFvpStockDialogueLineSpacePx;
using translator_logic::kFvpStockDialogueOutlinePx;
using translator_logic::kFvpStockDialogueShadowPx;
using translator_logic::kFvpStockRubySizePx;
using translator_logic::kFvpStockRubyYOffsetPx;
using translator_logic::kFvpWaitModeEnabled;
using translator_logic::LayoutEnglishForFvpBox;
using translator_logic::MakeBacklogBoxMetrics;
using translator_logic::MakeChoiceBoxMetrics;
using translator_logic::MakeDialogueBoxMetrics;
using translator_logic::MakeNameplateBoxMetrics;
using translator_logic::MakeNvlBoxMetrics;
using translator_logic::ResolveBuiltinFvpFontFace;

// CP932 byte sequence for "メイリオ" (Meiryo).
constexpr std::string_view kCp932FaceMeiryo = "\x83\x81\x83\x43\x83\x8A\x83\x49";
constexpr std::string_view kAsciiFaceArial = "Arial";

constexpr std::uint8_t kCp932LeadRange1Min = 0x81u;
constexpr std::uint8_t kCp932LeadRange1Max = 0x9Fu;
constexpr std::uint8_t kCp932LeadRange2Min = 0xE0u;
constexpr std::uint8_t kCp932LeadRange2Max = 0xFCu;

constexpr std::uint8_t kTier33FontSize = 33u;
constexpr std::uint8_t kTier30FontSize = 30u;
constexpr std::uint8_t kTier28FontSize = 28u;
constexpr std::uint8_t kTier26FontSize = 26u;
constexpr std::uint8_t kTier12FontSize = 12u;
constexpr std::uint8_t kDramaticShoutFontSize = 49u;
constexpr std::uint8_t kSmallSaveLoadFontSize = 14u;
constexpr int kStockFourRowTopY = 140;
constexpr int kStockFourRowTotalHeightPx = 173;
constexpr int kTier33SpaciousLineSpace = 2;
constexpr int kTier33CompactLineSpace = 0;
constexpr int kTier30LineSpace = 2;
constexpr int kTier28LineSpace = 1;
constexpr int kTier26LineSpace = 1;
constexpr int kTier33ThreeRowHeightPx = 103;
constexpr int kTier33FourRowSpaciousHeightPx = 138;
constexpr int kTier33FourRowCompactHeightPx = 132;
constexpr int kTier30ThreeRowHeightPx = 94;
constexpr int kTier28FourRowHeightPx = 115;
constexpr int kTier26FiveRowHeightPx = 134;
constexpr std::int16_t kTier33NaturalCharSpace = -3;
constexpr std::int16_t kStockOutline5NaturalCharSpace = -4;

bool IsCp932Lead(unsigned char byte) noexcept {
    return (byte >= kCp932LeadRange1Min && byte <= kCp932LeadRange1Max) ||
           (byte >= kCp932LeadRange2Min && byte <= kCp932LeadRange2Max);
}

std::string EscapeLiteralTildesToWaveDash(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        if (ch == kFvpNewlineChar) {
            out.push_back(static_cast<char>(kCp932WaveDashLead));
            out.push_back(static_cast<char>(kCp932WaveDashTrail));
            continue;
        }
        out.push_back(ch);
    }
    return out;
}

int CountNewlineTildesCp932Aware(std::string_view cp932) noexcept {
    int count = 0;
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto byte = static_cast<unsigned char>(cp932[i]);
        if (IsCp932Lead(byte) && i + 1u < cp932.size()) {
            ++i;
            continue;
        }
        if (cp932[i] == kFvpNewlineChar) {
            ++count;
        }
    }
    return count;
}

int CountWaveDashesCp932Aware(std::string_view cp932) noexcept {
    int count = 0;
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto byte = static_cast<unsigned char>(cp932[i]);
        if (IsCp932Lead(byte) && i + 1u < cp932.size()) {
            const auto trail = static_cast<unsigned char>(cp932[i + 1u]);
            if (byte == kCp932WaveDashLead && trail == kCp932WaveDashTrail) {
                ++count;
            }
            ++i;
        }
    }
    return count;
}

// Reconstruct wrapped CP932 text by replacing wrap newlines '~' with ASCII space.
std::string ReplaceWrapTildesWithSpace(std::string_view cp932) {
    std::string out;
    out.reserve(cp932.size());
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto byte = static_cast<unsigned char>(cp932[i]);
        if (IsCp932Lead(byte) && i + 1u < cp932.size()) {
            out.push_back(cp932[i]);
            out.push_back(cp932[i + 1u]);
            ++i;
            continue;
        }
        out.push_back(cp932[i] == kFvpNewlineChar ? ' ' : cp932[i]);
    }
    return out;
}

// Reconstruct char-broken text by erasing wrap newlines '~' while preserving CP932 pairs.
std::string EraseWrapTildes(std::string_view cp932) {
    std::string out;
    out.reserve(cp932.size());
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto byte = static_cast<unsigned char>(cp932[i]);
        if (IsCp932Lead(byte) && i + 1u < cp932.size()) {
            out.push_back(cp932[i]);
            out.push_back(cp932[i + 1u]);
            ++i;
            continue;
        }
        if (cp932[i] != kFvpNewlineChar) {
            out.push_back(cp932[i]);
        }
    }
    return out;
}

// Strip ASCII spaces and wrap '~' bytes to verify lossless character preservation
// across both space-based word wraps and mid-token character breaks.
std::string StripSpacesAndWrapTildes(std::string_view cp932) {
    std::string out;
    out.reserve(cp932.size());
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto byte = static_cast<unsigned char>(cp932[i]);
        if (IsCp932Lead(byte) && i + 1u < cp932.size()) {
            out.push_back(cp932[i]);
            out.push_back(cp932[i + 1u]);
            ++i;
            continue;
        }
        if (cp932[i] != ' ' && cp932[i] != kFvpNewlineChar) {
            out.push_back(cp932[i]);
        }
    }
    return out;
}

// Deterministic fake at the OS/GDI boundary (IFvpGlyphMeasurer).
// Computes exact hand-verifiable screen-pixel widths before char_space:
//   - At font_size == 33 (outline=4, shadow=4, char_space = -3):
//       'i' -> gw = 12 (step = 9), 'w' -> gw = 14 (step = 11),
//       wave dash 0x8160 -> gw = 31 (step = 28), all other ASCII -> gw = 13 (step = 10).
//   - At any other font_size:
//       proportional scaling based on font_size so smaller tiers fit tighter boxes cleanly.
class DeterministicGlyphMeasurer final : public IFvpGlyphMeasurer {
public:
    int MeasureGlyphWidthPx(std::string_view face_cp932,
                            int font_size,
                            int outline,
                            int shadow,
                            std::uint16_t cp932_code) override {
        last_face_ = std::string(face_cp932);
        if (cp932_code == kCp932WaveDashCode) {
            wave_dash_measured_ = true;
            return font_size - 2;
        }
        if (font_size == static_cast<int>(kTier33FontSize)) {
            if (cp932_code == static_cast<std::uint16_t>('i')) {
                return 12;
            }
            if (cp932_code == static_cast<std::uint16_t>('w')) {
                return 14;
            }
            return 13;
        }
        // Monotonically shrinking width: step = glyph_w + char_space equals (font_size / 2) - 5
        // (e.g., 30px->step 10/gw 13, 28px->step 9/gw 12, 26px->step 8/gw 11).
        const int base_advance = (font_size / 2) - 5;
        const int pad = -static_cast<int>(ComputeNaturalEnglishCharSpace(outline, shadow));
        return (base_advance > 1 ? base_advance : 1) + pad;
    }

    const std::string& last_face() const noexcept { return last_face_; }
    bool wave_dash_measured() const noexcept { return wave_dash_measured_; }

private:
    std::string last_face_;
    bool wave_dash_measured_ = false;
};

// Monotonic linear measurer used to exercise every rung of the 12-tier ladder
// from 33px(ls=2) down to 12px(ls=1) deterministically without GDI font variance.
class TierLadderGlyphMeasurer final : public IFvpGlyphMeasurer {
public:
    int MeasureGlyphWidthPx(std::string_view /*face_cp932*/,
                            int font_size,
                            int outline,
                            int shadow,
                            std::uint16_t cp932_code) override {
        const int pad = -static_cast<int>(ComputeNaturalEnglishCharSpace(outline, shadow));
        if (cp932_code == kCp932WaveDashCode) {
            return font_size + pad;
        }
        // Ensures step = glyph_w + char_space == font_size / 2 + 1 across all tiers.
        // At 33px: step=17, 30px: 16, 28px: 15, 26px: 14, 24px: 13, 22px: 12,
        // 20px: 11, 18px: 10, 16px: 9, 14px: 8, 12px: 7.
        return (font_size / 2) + 1 + pad;
    }
};

std::string MakeRepeatedWordLine(std::size_t word_count, std::string_view word) {
    std::string out;
    out.reserve(word_count * (word.size() + 1u));
    for (std::size_t i = 0u; i < word_count; ++i) {
        if (i > 0u) {
            out.push_back(' ');
        }
        out.append(word);
    }
    return out;
}

bool IsInstalledFontMatch(std::string_view resolved,
                          std::string_view cp932_name,
                          std::string_view ascii_alias) noexcept {
    return resolved == cp932_name || resolved == ascii_alias;
}

}  // namespace

TEST(FvpTextLayoutMath, EngineFontHeightGlyphAdvanceRubyPitchAndBuiltinFaces) {
    struct LfHeightCase {
        const char* name;
        int font_size;
        int outline;
        int shadow;
        int expected_lf_height;
    };
    constexpr LfHeightCase kLfHeightCases[] = {
        // Stock dialogue: -(((4*33 - 2*5 - 5) * 95) / 100) = -(117 * 95 / 100) = -111.
        {"stock_dialogue_33_5_5",
         kFvpStockDialogueFontSizePx,
         kFvpStockDialogueOutlinePx,
         kFvpStockDialogueShadowPx,
         -111},
        // Primary English tier: -(((4*33 - 2*4 - 4) * 95) / 100) = -(120 * 95 / 100) = -114 (+20% vs -95).
        {"tier_33_4_4", 33, 4, 4, -114},
        // Prior reduced tier: -(((4*28 - 2*4 - 4) * 95) / 100) = -(100 * 95 / 100) = -95.
        {"tier_28_4_4", 28, 4, 4, -95},
        // Below minimum font size (7 -> clamped to 8): -(32 * 95 / 100) = -30.
        {"below_min_size_clamped", 7, 0, 0, -30},
        {"exact_min_size_8", 8, 0, 0, -30},
        // Above maximum size/outline/shadow (80, 20, 20 -> clamped 64, 12, 12): -(220*95/100) = -209.
        {"above_max_clamped", 80, 20, 20, -209},
        {"exact_max_64_12_12", 64, 12, 12, -209},
        // Negative outline/shadow clamped to 0: -(80 * 95 / 100) = -76.
        {"negative_outline_shadow_clamped", 20, -5, -3, -76},
    };
    for (const auto& c : kLfHeightCases) {
        SCOPED_TRACE(c.name);
        EXPECT_EQ(ComputeFvpGdiLfHeight(c.font_size, c.outline, c.shadow), c.expected_lf_height);
    }

    struct NaturalCharSpaceCase {
        const char* name;
        int outline;
        int shadow;
        std::int16_t expected_char_space;
    };
    constexpr NaturalCharSpaceCase kCharSpaceCases[] = {
        {"negative_clamped_to_zero", -5, -3, 0},
        {"zero_outline_shadow", 0, 0, 0},
        {"tier_12_outline1_shadow1", 1, 1, -1},
        {"tier_18_outline2_shadow2", 2, 2, -1},
        {"tier_24_outline3_shadow3", 3, 3, -2},
        {"tier_33_outline4_shadow4", 4, 4, -3},
        {"stock_outline5_shadow5", 5, 5, -4},
        {"max_clamped_12_12", 12, 12, -9},
        {"over_max_clamped_20_20", 20, 20, -9},
    };
    for (const auto& c : kCharSpaceCases) {
        SCOPED_TRACE(c.name);
        EXPECT_EQ(ComputeNaturalEnglishCharSpace(c.outline, c.shadow), c.expected_char_space);
    }

    struct GlyphWidthCase {
        const char* name;
        int gm_cell_inc_x;
        int outline;
        int shadow;
        int expected_width;
    };
    constexpr GlyphWidthCase kGlyphWidthCases[] = {
        // Stock MS Gothic ASCII: (56 + 2*5 + 5 + 3) / 4 = 74 / 4 = 18.
        {"stock_ms_gothic_56_5_5", 56, 5, 5, 18},
        // 4x supersample ceiling rounding seams (0, 1, 4, 5).
        {"round_seam_0", 0, 0, 0, 0},
        {"round_seam_1", 1, 0, 0, 1},
        {"round_seam_4", 4, 0, 0, 1},
        {"round_seam_5", 5, 0, 0, 2},
        {"negative_outline_shadow_clamped", 40, -2, -1, 10},
        {"oversized_outline_shadow_clamped", 40, 20, 20, 19},
    };
    for (const auto& c : kGlyphWidthCases) {
        SCOPED_TRACE(c.name);
        EXPECT_EQ(ComputeFvpGlyphWidth(c.gm_cell_inc_x, c.outline, c.shadow), c.expected_width);
    }

    struct HeightCase {
        const char* name;
        int rows;
        int font_size;
        int line_space;
        std::uint8_t ruby_mode;
        int ruby_size;
        int ruby_y_offset;
        int expected_height;
    };
    constexpr HeightCase kHeightCases[] = {
        {"zero_rows", 0, 33, -5, kFvpRubyModeReservedBand, 16, -2, 0},
        {"negative_rows", -2, 33, -5, kFvpRubyModeReservedBand, 16, -2, 0},
        // Stock dialogue: ruby_band=14, pitch=42. 1 row=47, 3 rows=131 <= 134, 4 rows=173 (row 4 top=140 > 134).
        {"stock_dialogue_1_row",
         1,
         kFvpStockDialogueFontSizePx,
         kFvpStockDialogueLineSpacePx,
         kFvpRubyModeReservedBand,
         kFvpStockRubySizePx,
         kFvpStockRubyYOffsetPx,
         47},
        {"stock_dialogue_3_rows_fits",
         3,
         kFvpStockDialogueFontSizePx,
         kFvpStockDialogueLineSpacePx,
         kFvpRubyModeReservedBand,
         kFvpStockRubySizePx,
         kFvpStockRubyYOffsetPx,
         131},
        {"stock_dialogue_4_rows_clips",
         4,
         kFvpStockDialogueFontSizePx,
         kFvpStockDialogueLineSpacePx,
         kFvpRubyModeReservedBand,
         kFvpStockRubySizePx,
         kFvpStockRubyYOffsetPx,
         kStockFourRowTotalHeightPx},
        // Primary English tier 33px (ls=2) with ruby_mode=0: pitch=35, 3 rows = 103 <= 134, 4 rows = 138 > 134.
        {"english_tier33_3_rows_spacious_fits_dialogue",
         3,
         kTier33FontSize,
         kTier33SpaciousLineSpace,
         kFvpModeDisabled,
         kFvpStockRubySizePx,
         kFvpStockRubyYOffsetPx,
         kTier33ThreeRowHeightPx},
        {"english_tier33_4_rows_spacious_exceeds_safe_height",
         4,
         kTier33FontSize,
         kTier33SpaciousLineSpace,
         kFvpModeDisabled,
         0,
         0,
         kTier33FourRowSpaciousHeightPx},
        // Compact 33px tier (ls=0) fits 4 rows at full 33px: pitch=33, 4 rows = 132 <= 134.
        {"english_tier33_4_rows_compact_fits_dialogue",
         4,
         kTier33FontSize,
         kTier33CompactLineSpace,
         kFvpModeDisabled,
         0,
         0,
         kTier33FourRowCompactHeightPx},
        // Inline ruby_mode=1 does not add reserved ruby_band: 3*(33-5)+33 = 117.
        {"inline_ruby_mode_no_reserved_band",
         4,
         kFvpStockDialogueFontSizePx,
         kFvpStockDialogueLineSpacePx,
         kFvpRubyModeInline,
         kFvpStockRubySizePx,
         kFvpStockRubyYOffsetPx,
         117},
        // Stock backlog: ruby_band=11, pitch=37. 3 rows=115 <= 116, 4 rows=152 > 116.
        {"stock_backlog_4_rows_clips",
         4,
         kFvpStockBacklogFontSizePx,
         kFvpStockBacklogLineSpacePx,
         kFvpRubyModeReservedBand,
         kFvpStockBacklogRubySizePx,
         kFvpStockBacklogRubyYOffsetPx,
         152},
        // Backlog primary 30px (ls=2): pitch=32, 3 rows = 94 <= 116.
        {"english_tier30_3_rows_fits_backlog",
         3,
         kTier30FontSize,
         kTier30LineSpace,
         kFvpModeDisabled,
         0,
         0,
         kTier30ThreeRowHeightPx},
        // English tier 28px (ls=1) for 4-row backlog: pitch=29, 4 rows = 3*29 + 28 = 115 <= 116.
        {"english_tier28_4_rows_fits_backlog",
         4,
         kTier28FontSize,
         kTier28LineSpace,
         kFvpModeDisabled,
         0,
         0,
         kTier28FourRowHeightPx},
        // English tier 26px (ls=1) for 5-row dialogue: pitch=27, 5 rows = 4*27 + 26 = 134 <= 134.
        {"english_tier26_5_rows_fits_dialogue",
         5,
         kTier26FontSize,
         kTier26LineSpace,
         kFvpModeDisabled,
         0,
         0,
         kTier26FiveRowHeightPx},
    };
    for (const auto& c : kHeightCases) {
        SCOPED_TRACE(c.name);
        EXPECT_EQ(ComputeFvpTotalHeightPx(
                      c.rows, c.font_size, c.line_space, c.ruby_mode, c.ruby_size, c.ruby_y_offset),
                  c.expected_height);
    }

    // Explicitly prove the stock 4-row ruby_mode=2 overflow vs. 33px (ls=0) ruby_mode=0 fit.
    const int stock_four_row_total = ComputeFvpTotalHeightPx(4,
                                                             kFvpStockDialogueFontSizePx,
                                                             kFvpStockDialogueLineSpacePx,
                                                             kFvpRubyModeReservedBand,
                                                             kFvpStockRubySizePx,
                                                             kFvpStockRubyYOffsetPx);
    const int stock_row4_top_y = stock_four_row_total - kFvpStockDialogueFontSizePx;
    EXPECT_EQ(stock_row4_top_y, kStockFourRowTopY);
    EXPECT_GT(stock_row4_top_y, kFvpDialogueSafeHeightPx);
    EXPECT_GT(stock_four_row_total, kFvpDialogueSafeHeightPx);

    const int english_four_row_total = ComputeFvpTotalHeightPx(
        4, kTier33FontSize, kTier33CompactLineSpace, kFvpModeDisabled, 0, 0);
    EXPECT_EQ(english_four_row_total, kTier33FourRowCompactHeightPx);
    EXPECT_LE(english_four_row_total, kFvpDialogueSafeHeightPx);

    // Built-in font ID table seam [-6 .. 0].
    EXPECT_EQ(ResolveBuiltinFvpFontFace(kFvpFontIdMsGothic), kCp932FaceMsGothic);
    EXPECT_EQ(ResolveBuiltinFvpFontFace(kFvpFontIdMsMincho), kCp932FaceMsMincho);
    EXPECT_EQ(ResolveBuiltinFvpFontFace(kFvpFontIdMsPGothic), kCp932FaceMsPGothic);
    EXPECT_EQ(ResolveBuiltinFvpFontFace(kFvpFontIdMsPMincho), kCp932FaceMsPMincho);
    EXPECT_TRUE(ResolveBuiltinFvpFontFace(kFvpFontIdGlobalDefault).empty());
    EXPECT_TRUE(ResolveBuiltinFvpFontFace(0).empty());
    EXPECT_TRUE(ResolveBuiltinFvpFontFace(-6).empty());
}

TEST(FvpTextLayout, CoupledHorizontalVerticalSeamsAndOverlongTokenCharBreak) {
    DeterministicGlyphMeasurer measurer;

    // 1. Exact horizontal boundary seams (limit - 1, limit, limit + 1) at primary tier 33px (cs=-3).
    // usable_w = 105 -> wrap ceiling = usable_w - 2 = 103 px.
    // With step = 10 px ('a' gw=13, cs=-3), 9 steps + last glyph width:
    //   "aaaa bbbbi" -> 90 + 12 = 102 px (limit - 1) -> 1 row
    //   "aaaa bbbba" -> 90 + 13 = 103 px (limit)     -> 1 row
    //   "aaaa bbbbw" -> 90 + 14 = 104 px (limit + 1) -> 2 rows ("aaaa~bbbbw")
    struct HorizSeamCase {
        const char* name;
        std::string_view text;
        int expected_rows;
        int expected_max_width;
        std::string_view expected_wrapped;
    };
    constexpr HorizSeamCase kHorizCases[] = {
        {"limit_minus_1_stays_single_row", "aaaa bbbbi", 1, 102, "aaaa bbbbi"},
        {"limit_exact_stays_single_row", "aaaa bbbba", 1, 103, "aaaa bbbba"},
        {"limit_plus_1_wraps_to_two_rows", "aaaa bbbbw", 2, 54, "aaaa~bbbbw"},
    };

    FvpTextBoxMetrics horiz_box = MakeDialogueBoxMetrics();
    horiz_box.buf_width = 105;
    horiz_box.buf_height = 100;
    horiz_box.cursor_x = 0;
    horiz_box.cursor_y = 0;
    horiz_box.style.left_margin = 0;
    horiz_box.style.right_margin = 0;

    for (const auto& c : kHorizCases) {
        SCOPED_TRACE(c.name);
        const FvpLayoutResult res = LayoutEnglishForFvpBox(c.text, horiz_box, measurer);
        EXPECT_TRUE(res.fits_box);
        EXPECT_EQ(res.chosen_style.font_size, kTier33FontSize);
        EXPECT_EQ(res.chosen_style.char_space, kTier33NaturalCharSpace);
        EXPECT_EQ(res.chosen_style.line_space, kTier33SpaciousLineSpace);
        EXPECT_EQ(res.row_count, c.expected_rows);
        EXPECT_EQ(res.max_line_width_px, c.expected_max_width);
        EXPECT_LE(res.max_line_width_px, res.usable_width_px - kFvpHorizontalWrapGuardPx);
        EXPECT_EQ(res.wrapped_cp932_text, c.expected_wrapped);
        EXPECT_EQ(ReplaceWrapTildesWithSpace(res.wrapped_cp932_text), c.text);
    }

    // 2. Coupled X -> Y vertical capacity seam on a 4-row Dialogue wrap (eff_h = 138, 137, 132, 131).
    // Four 5-char words in usable_w = 58 (wrap limit 56): each word is 4*10+13 = 53 px <= 56,
    // two words are 10*10+13 = 113 > 56 -> strictly 4 rows at 33px:
    //   buf_height = 142 -> eff_h = 138 -> stays at 33px (ls=2, 138 <= 138)
    //   buf_height = 141 -> eff_h = 137 -> tightens leading to 33px (ls=0, 132 <= 137)
    //   buf_height = 136 -> eff_h = 132 -> stays at 33px (ls=0, 132 <= 132)
    //   buf_height = 135 -> eff_h = 131 -> steps down to 30px (ls=2, 126 <= 131)
    struct VertSeamCase {
        const char* name;
        int buf_height;
        int expected_eff_h;
        std::uint8_t expected_font_size;
        std::int16_t expected_line_space;
    };
    constexpr VertSeamCase kVertCases[] = {
        {"eff_h_exact_4row_33px_spacious", 142, 138, kTier33FontSize, kTier33SpaciousLineSpace},
        {"eff_h_below_33px_spacious_tightens_leading", 141, 137, kTier33FontSize, kTier33CompactLineSpace},
        {"eff_h_exact_4row_33px_compact", 136, 132, kTier33FontSize, kTier33CompactLineSpace},
        {"eff_h_below_4row_33px_compact_steps_to_30px", 135, 131, kTier30FontSize, kTier30LineSpace},
    };
    constexpr std::string_view kFourWords = "aaaaa bbbbb ccccc ddddd";
    for (const auto& c : kVertCases) {
        SCOPED_TRACE(c.name);
        FvpTextBoxMetrics vert_box = MakeDialogueBoxMetrics();
        vert_box.buf_width = 58;
        vert_box.buf_height = c.buf_height;
        vert_box.cursor_x = 0;
        vert_box.cursor_y = 0;
        vert_box.style.left_margin = 0;
        vert_box.style.right_margin = 0;
        const FvpLayoutResult res = LayoutEnglishForFvpBox(kFourWords, vert_box, measurer);
        EXPECT_TRUE(res.fits_box);
        EXPECT_EQ(res.effective_height_px, c.expected_eff_h);
        EXPECT_EQ(res.chosen_style.font_size, c.expected_font_size);
        EXPECT_EQ(res.chosen_style.line_space, c.expected_line_space);
        EXPECT_EQ(res.chosen_style.char_space, kTier33NaturalCharSpace);
        EXPECT_LE(res.total_height_px, res.effective_height_px);
        EXPECT_LE(res.max_line_width_px, res.usable_width_px - kFvpHorizontalWrapGuardPx);
        EXPECT_EQ(StripSpacesAndWrapTildes(res.wrapped_cp932_text),
                  StripSpacesAndWrapTildes(kFourWords));
    }

    // 3. Coupled X->Y backlog seam (orig_size=30, safe_h=116): 3 rows fit at 30px (94 <= 116),
    // adding 1 word pushes onto 4 rows (126 > 116) -> steps down to 28px ls=1 (115 <= 116).
    {
        FvpTextBoxMetrics backlog_seam = MakeBacklogBoxMetrics();
        backlog_seam.buf_width = 58;  // 1 word (53px) per row at 30px
        const FvpLayoutResult three_rows =
            LayoutEnglishForFvpBox("aaaaa bbbbb ccccc", backlog_seam, measurer);
        EXPECT_TRUE(three_rows.fits_box);
        EXPECT_EQ(three_rows.row_count, 3);
        EXPECT_EQ(three_rows.chosen_style.font_size, kTier30FontSize);
        EXPECT_EQ(three_rows.chosen_style.char_space, kTier33NaturalCharSpace);
        EXPECT_EQ(three_rows.total_height_px, kTier30ThreeRowHeightPx);

        const FvpLayoutResult four_rows =
            LayoutEnglishForFvpBox("aaaaa bbbbb ccccc ddddd", backlog_seam, measurer);
        EXPECT_TRUE(four_rows.fits_box);
        EXPECT_EQ(four_rows.chosen_style.font_size, kTier28FontSize);
        EXPECT_EQ(four_rows.chosen_style.line_space, kTier28LineSpace);
        EXPECT_EQ(four_rows.chosen_style.char_space, kTier33NaturalCharSpace);
        EXPECT_LE(four_rows.total_height_px, kFvpBacklogSafeHeightPx);
        EXPECT_EQ(StripSpacesAndWrapTildes(four_rows.wrapped_cp932_text),
                  StripSpacesAndWrapTildes("aaaaa bbbbb ccccc ddddd"));
    }

    // 4. Overlong unbroken token without spaces must char-break losslessly within usable_w - 2.
    {
        const std::string unbroken(22u, 'a');
        const FvpLayoutResult res = LayoutEnglishForFvpBox(unbroken, horiz_box, measurer);
        EXPECT_TRUE(res.fits_box);
        EXPECT_GT(res.row_count, 1);
        EXPECT_LE(res.max_line_width_px, res.usable_width_px - kFvpHorizontalWrapGuardPx);
        EXPECT_EQ(CountNewlineTildesCp932Aware(res.wrapped_cp932_text), res.row_count - 1);
        EXPECT_EQ(EraseWrapTildes(res.wrapped_cp932_text), unbroken);
    }

    // 5. Empty text returns clean zero-row fit.
    {
        const FvpLayoutResult empty_res =
            LayoutEnglishForFvpBox("", MakeDialogueBoxMetrics(), measurer);
        EXPECT_TRUE(empty_res.fits_box);
        EXPECT_TRUE(empty_res.wrapped_cp932_text.empty());
        EXPECT_EQ(empty_res.row_count, 0);
        EXPECT_EQ(empty_res.max_line_width_px, 0);
        EXPECT_EQ(empty_res.total_height_px, 0);
    }
}

TEST(FvpTextLayout, EscapesLiteralTildesToWaveDashAndClearsControlModeFlags) {
    DeterministicGlyphMeasurer measurer;
    FvpTextBoxMetrics box = MakeDialogueBoxMetrics();
    box.style.ruby_mode = kFvpRubyModeReservedBand;
    box.style.gaiji_mode = 1u;
    box.style.wait_mode = kFvpWaitModeEnabled;

    struct EscapeCase {
        const char* name;
        std::string_view input;
        int expected_wave_dashes;
        std::string_view expected_single_line;
    };
    constexpr EscapeCase kCases[] = {
        {"single_tilde", "Ehh~?", 1, "Ehh\x81\x60?"},
        {"multiple_tildes_and_edge_positions",
         "~Ehehe~ Taiga~~",
         4,
         "\x81\x60" "Ehehe\x81\x60 Taiga\x81\x60\x81\x60"},
        {"preserves_fvp_control_delimiters_verbatim",
         "Test <gaiji>, [ruby|base], and {wait:500}~!",
         1,
         "Test <gaiji>, [ruby|base], and {wait:500}\x81\x60!"},
    };

    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        const FvpLayoutResult res = LayoutEnglishForFvpBox(c.input, box, measurer);
        EXPECT_TRUE(res.fits_box);
        EXPECT_EQ(res.row_count, 1);
        EXPECT_EQ(res.chosen_style.ruby_mode, kFvpModeDisabled);
        EXPECT_EQ(res.chosen_style.gaiji_mode, kFvpModeDisabled);
        EXPECT_EQ(res.chosen_style.wait_mode, kFvpModeDisabled);
        EXPECT_EQ(CountWaveDashesCp932Aware(res.wrapped_cp932_text), c.expected_wave_dashes);
        EXPECT_EQ(CountNewlineTildesCp932Aware(res.wrapped_cp932_text), 0);
        EXPECT_EQ(res.wrapped_cp932_text, c.expected_single_line);
    }
    EXPECT_TRUE(measurer.wave_dash_measured());

    // Multi-row wrap with literal '~': wave dashes preserved AND only wrap breaks use '~'.
    FvpTextBoxMetrics narrow_box = MakeDialogueBoxMetrics();
    narrow_box.buf_width = 160;
    narrow_box.cursor_x = 0;
    narrow_box.style.left_margin = 0;
    narrow_box.style.right_margin = 0;
    constexpr std::string_view kMultiRowTilde =
        "Ehh~? You call that perfect? Let's test <tag>, [ruby], and {wait} too~!";
    const FvpLayoutResult wrapped = LayoutEnglishForFvpBox(kMultiRowTilde, narrow_box, measurer);
    EXPECT_TRUE(wrapped.fits_box);
    EXPECT_GT(wrapped.row_count, 1);
    EXPECT_EQ(CountWaveDashesCp932Aware(wrapped.wrapped_cp932_text), 2);
    EXPECT_EQ(CountNewlineTildesCp932Aware(wrapped.wrapped_cp932_text), wrapped.row_count - 1);
    EXPECT_EQ(ReplaceWrapTildesWithSpace(wrapped.wrapped_cp932_text),
              EscapeLiteralTildesToWaveDash(kMultiRowTilde));
    EXPECT_NE(wrapped.wrapped_cp932_text.find("<tag>"), std::string::npos);
    EXPECT_NE(wrapped.wrapped_cp932_text.find("[ruby]"), std::string::npos);
    EXPECT_NE(wrapped.wrapped_cp932_text.find("{wait}"), std::string::npos);
}

TEST(FvpTextLayout, UpgradesMonospacedDefaultFontWhileRespectingExplicitOptions) {
    struct FontCase {
        const char* name;
        std::int16_t input_font_id;
        std::string_view global_face;
        std::int16_t expected_font_id;
        std::string_view expected_measured_face;
    };
    constexpr FontCase kCases[] = {
        {"default_ms_gothic_upgrades_to_ms_pgothic",
         kFvpFontIdGlobalDefault,
         kCp932FaceMsGothic,
         kFvpFontIdMsPGothic,
         kCp932FaceMsPGothic},
        {"default_empty_face_upgrades_to_ms_pgothic",
         kFvpFontIdGlobalDefault,
         "",
         kFvpFontIdMsPGothic,
         kCp932FaceMsPGothic},
        {"default_ms_mincho_upgrades_to_ms_pmincho",
         kFvpFontIdGlobalDefault,
         kCp932FaceMsMincho,
         kFvpFontIdMsPMincho,
         kCp932FaceMsPMincho},
        {"default_meiryo_preserved",
         kFvpFontIdGlobalDefault,
         kCp932FaceMeiryo,
         kFvpFontIdGlobalDefault,
         kCp932FaceMeiryo},
        {"default_ms_pgothic_preserved",
         kFvpFontIdGlobalDefault,
         kCp932FaceMsPGothic,
         kFvpFontIdGlobalDefault,
         kCp932FaceMsPGothic},
        {"explicit_options_font_id_0_preserved",
         0,
         kCp932FaceMsGothic,
         0,
         kCp932FaceMsGothic},
        {"explicit_options_font_id_3_meiryo_preserved",
         3,
         kCp932FaceMeiryo,
         3,
         kCp932FaceMeiryo},
        {"explicit_builtin_ms_gothic_preserved",
         kFvpFontIdMsGothic,
         kCp932FaceMeiryo,
         kFvpFontIdMsGothic,
         kCp932FaceMsGothic},
    };

    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        DeterministicGlyphMeasurer measurer;
        FvpTextBoxMetrics box = MakeDialogueBoxMetrics(c.global_face);
        box.style.font_id = c.input_font_id;
        const FvpLayoutResult res = LayoutEnglishForFvpBox("Short dialogue line.", box, measurer);
        EXPECT_TRUE(res.fits_box);
        EXPECT_EQ(res.chosen_style.font_id, c.expected_font_id);
        EXPECT_EQ(measurer.last_face(), c.expected_measured_face);
    }
}

TEST(FvpTextLayout, DynamicTierLadderStepsDownLosslesslyThroughAllTwelveTiers) {
    TierLadderGlyphMeasurer measurer;
    const FvpTextBoxMetrics dialogue = MakeDialogueBoxMetrics();

    struct ObservedTier {
        std::uint8_t font_size = 0u;
        std::int16_t line_space = 0;
        std::int16_t char_space = 0;
    };
    std::vector<ObservedTier> observed_tiers;
    std::uint8_t prev_size = kTier33FontSize;

    // Progressively increase 2-char word count to visit every rung from 33px(ls=2) down to 12px(ls=1).
    constexpr std::size_t kMinWords = 5u;
    constexpr std::size_t kMaxWords = 370u;
    for (std::size_t words = kMinWords; words <= kMaxWords; ++words) {
        const std::string text = MakeRepeatedWordLine(words, "ab");
        const FvpLayoutResult res = LayoutEnglishForFvpBox(text, dialogue, measurer);
        if (!res.fits_box) {
            break;
        }
        EXPECT_LE(res.chosen_style.font_size, prev_size) << "words=" << words;
        EXPECT_EQ(res.chosen_style.char_space,
                  ComputeNaturalEnglishCharSpace(res.chosen_style.outline_size,
                                                 res.chosen_style.shadow_dist))
            << "words=" << words;
        EXPECT_LE(res.max_line_width_px, res.usable_width_px - kFvpHorizontalWrapGuardPx)
            << "words=" << words;
        EXPECT_LE(res.total_height_px, kFvpDialogueSafeHeightPx) << "words=" << words;
        EXPECT_EQ(ReplaceWrapTildesWithSpace(res.wrapped_cp932_text), text) << "words=" << words;

        const bool is_new_tier =
            observed_tiers.empty() ||
            observed_tiers.back().font_size != res.chosen_style.font_size ||
            observed_tiers.back().line_space != res.chosen_style.line_space;
        if (is_new_tier) {
            observed_tiers.push_back({res.chosen_style.font_size,
                                      res.chosen_style.line_space,
                                      res.chosen_style.char_space});
        }
        prev_size = res.chosen_style.font_size;
    }

    ASSERT_EQ(observed_tiers.size(), kEnglishStyleTiers.size());
    for (std::size_t i = 0u; i < kEnglishStyleTiers.size(); ++i) {
        EXPECT_EQ(observed_tiers[i].font_size, kEnglishStyleTiers[i].font_size) << "tier_index=" << i;
        EXPECT_EQ(observed_tiers[i].line_space, kEnglishStyleTiers[i].line_space) << "tier_index=" << i;
        EXPECT_EQ(observed_tiers[i].char_space, kEnglishStyleTiers[i].char_space) << "tier_index=" << i;
    }
}

TEST(FvpTextLayout, MultiSurfaceIsolationMidLineContinuationAndUnfittableSeam) {
    TierLadderGlyphMeasurer measurer;

    // 1. Nameplate (330x99): keeps orig_size=33 with relaxed char_space (-5 -> -4) on 1 row;
    // wraps cleanly on long labels.
    {
        const FvpTextBoxMetrics nameplate = MakeNameplateBoxMetrics();
        EXPECT_EQ(nameplate.buf_width, kFvpNameplateBufWidthPx);
        EXPECT_EQ(nameplate.buf_height, kFvpNameplateBufHeightPx);

        const FvpLayoutResult short_name = LayoutEnglishForFvpBox("Kuro", nameplate, measurer);
        EXPECT_TRUE(short_name.fits_box);
        EXPECT_EQ(short_name.row_count, 1);
        EXPECT_EQ(short_name.chosen_style.font_size, kFvpStockDialogueFontSizePx);
        EXPECT_EQ(short_name.chosen_style.char_space, kStockOutline5NaturalCharSpace);
        EXPECT_EQ(short_name.wrapped_cp932_text, "Kuro");

        const std::string long_name = "Mysterious Cat-Eared Stranger From The Night";
        const FvpLayoutResult wrapped_name = LayoutEnglishForFvpBox(long_name, nameplate, measurer);
        EXPECT_TRUE(wrapped_name.fits_box);
        EXPECT_GT(wrapped_name.row_count, 1);
        EXPECT_LE(wrapped_name.chosen_style.font_size, kTier33FontSize);
        EXPECT_EQ(wrapped_name.chosen_style.char_space,
                  ComputeNaturalEnglishCharSpace(wrapped_name.chosen_style.outline_size,
                                                 wrapped_name.chosen_style.shadow_dist));
        EXPECT_LE(wrapped_name.max_line_width_px,
                  wrapped_name.usable_width_px - kFvpHorizontalWrapGuardPx);
        EXPECT_LE(wrapped_name.total_height_px,
                  kFvpNameplateBufHeightPx - kFvpGenericBottomGuardPx);
        EXPECT_EQ(ReplaceWrapTildesWithSpace(wrapped_name.wrapped_cp932_text), long_name);
    }

    // 2. Choices (660x70): keeps orig_size=32 and spacious char_space=0 when 1 line fits;
    // wraps cleanly on multi-row choices.
    {
        const FvpTextBoxMetrics choice = MakeChoiceBoxMetrics();
        EXPECT_EQ(choice.buf_width, kFvpChoiceBufWidthPx);
        EXPECT_EQ(choice.buf_height, kFvpChoiceBufHeightPx);

        const FvpLayoutResult short_choice =
            LayoutEnglishForFvpBox("Go to the rooftop", choice, measurer);
        EXPECT_TRUE(short_choice.fits_box);
        EXPECT_EQ(short_choice.row_count, 1);
        EXPECT_EQ(short_choice.chosen_style.font_size, kFvpStockChoiceFontSizePx);
        EXPECT_EQ(short_choice.chosen_style.char_space, 0);

        const std::string long_choice =
            "Wait here beneath the cherry tree until the night bell rings across the hill";
        const FvpLayoutResult wrapped_choice =
            LayoutEnglishForFvpBox(long_choice, choice, measurer);
        EXPECT_TRUE(wrapped_choice.fits_box);
        EXPECT_GT(wrapped_choice.row_count, 1);
        EXPECT_LE(wrapped_choice.max_line_width_px,
                  wrapped_choice.usable_width_px - kFvpHorizontalWrapGuardPx);
        EXPECT_LE(wrapped_choice.total_height_px,
                  kFvpChoiceBufHeightPx - kFvpGenericBottomGuardPx);
        EXPECT_EQ(ReplaceWrapTildesWithSpace(wrapped_choice.wrapped_cp932_text), long_choice);
    }

    // 3. NVL (830x360): full 356px safe height fits large multi-row passages at 33px (ls=2, cs=-3).
    {
        const FvpTextBoxMetrics nvl = MakeNvlBoxMetrics();
        const std::string nvl_passage = MakeRepeatedWordLine(60u, "story");
        const FvpLayoutResult res = LayoutEnglishForFvpBox(nvl_passage, nvl, measurer);
        EXPECT_TRUE(res.fits_box);
        EXPECT_EQ(res.effective_height_px, kFvpNvlSafeHeightPx);
        EXPECT_EQ(res.chosen_style.font_size, kTier33FontSize);
        EXPECT_EQ(res.chosen_style.char_space, kTier33NaturalCharSpace);
        EXPECT_EQ(res.chosen_style.line_space, kTier33SpaciousLineSpace);
        EXPECT_LE(res.total_height_px, kFvpNvlSafeHeightPx);
        EXPECT_LE(res.max_line_width_px, res.usable_width_px - kFvpHorizontalWrapGuardPx);
        EXPECT_EQ(ReplaceWrapTildesWithSpace(res.wrapped_cp932_text), nvl_passage);
    }

    // 4. Dramatic shout (orig_size = 49 > 33): tries 49px with relaxed char_space (-5 -> -4) first.
    {
        FvpTextBoxMetrics shout = MakeDialogueBoxMetrics();
        shout.style.font_size = kDramaticShoutFontSize;
        shout.style.ruby_mode = kFvpModeDisabled;

        const FvpLayoutResult short_shout = LayoutEnglishForFvpBox("STOP!", shout, measurer);
        EXPECT_TRUE(short_shout.fits_box);
        EXPECT_EQ(short_shout.chosen_style.font_size, kDramaticShoutFontSize);
        EXPECT_EQ(short_shout.chosen_style.char_space, kStockOutline5NaturalCharSpace);
        EXPECT_EQ(short_shout.row_count, 1);

        const std::string long_shout = MakeRepeatedWordLine(26u, "scream");
        const FvpLayoutResult stepped_shout = LayoutEnglishForFvpBox(long_shout, shout, measurer);
        EXPECT_TRUE(stepped_shout.fits_box);
        EXPECT_LT(stepped_shout.chosen_style.font_size, kDramaticShoutFontSize);
        EXPECT_LE(stepped_shout.total_height_px, kFvpDialogueSafeHeightPx);
        EXPECT_EQ(ReplaceWrapTildesWithSpace(stepped_shout.wrapped_cp932_text), long_shout);
    }

    // 5. Small Save/Load surface (orig_size = 14) must never enlarge above orig_size.
    {
        FvpTextBoxMetrics small_ui = MakeBacklogBoxMetrics();
        small_ui.buf_width = 800;
        small_ui.buf_height = 82;
        small_ui.style.font_size = kSmallSaveLoadFontSize;
        small_ui.style.ruby_mode = kFvpModeDisabled;

        const FvpLayoutResult res = LayoutEnglishForFvpBox("Save Slot 01", small_ui, measurer);
        EXPECT_TRUE(res.fits_box);
        EXPECT_LE(res.chosen_style.font_size, kSmallSaveLoadFontSize);
    }

    // 6. Mid-line continuation (cursor_x > left_margin AND cursor_y > 0).
    {
        DeterministicGlyphMeasurer det_measurer;
        FvpTextBoxMetrics cont = MakeDialogueBoxMetrics();
        cont.cursor_x = kFvpDialogueLeftMarginPx + 600;
        cont.cursor_y = 62;

        // Remaining row-1 width = 765 - 600 = 165 px; remaining height = 134 - 62 = 72 px.
        // At 33px (step=10, gw=13, ls=2): "hello world again" is 173px (> 165px) -> wraps to row 2,
        // while 2 rows (33+2+33 = 68px) still fits within 72px at full 33px!
        constexpr std::string_view kContText = "hello world again";
        const FvpLayoutResult res = LayoutEnglishForFvpBox(kContText, cont, det_measurer);
        EXPECT_TRUE(res.fits_box);
        EXPECT_EQ(res.chosen_style.font_size, kTier33FontSize);
        EXPECT_EQ(res.effective_height_px, kFvpDialogueSafeHeightPx - 62);
        EXPECT_GE(res.row_count, 2);
        EXPECT_LE(res.max_line_width_px, kFvpDialogueUsableWidthPx - kFvpHorizontalWrapGuardPx);
        EXPECT_LE(res.total_height_px, res.effective_height_px);
        EXPECT_EQ(ReplaceWrapTildesWithSpace(res.wrapped_cp932_text), kContText);
    }

    // 7. Unfittable container seam (100x20 box with long text): MUST report fits_box == false
    //    and preserve 100% of text losslessly without truncating.
    {
        FvpTextBoxMetrics tiny = MakeBacklogBoxMetrics();
        tiny.buf_width = 100;
        tiny.buf_height = 20;  // eff_h = 16 px
        const std::string long_text = MakeRepeatedWordLine(12u, "overflow");
        const FvpLayoutResult res = LayoutEnglishForFvpBox(long_text, tiny, measurer);
        EXPECT_FALSE(res.fits_box);
        EXPECT_EQ(res.chosen_style.font_size, kTier12FontSize);
        EXPECT_GT(res.total_height_px, res.effective_height_px);
        EXPECT_LE(res.max_line_width_px, res.usable_width_px - kFvpHorizontalWrapGuardPx);
        EXPECT_EQ(StripSpacesAndWrapTildes(res.wrapped_cp932_text),
                  StripSpacesAndWrapTildes(long_text));
    }
}

TEST(FvpTextLayoutGdi, RealGdiMeasurerRespectsInstalledFontsFallbackGuardAndCacheLifecycle) {
    GdiFvpGlyphMeasurer measurer;

    struct FontProbe {
        const char* label;
        std::string_view request_face;
        std::string_view ascii_alias;
        bool expect_proportional_when_installed;
    };
    constexpr FontProbe kProbes[] = {
        {"ms_pgothic", kCp932FaceMsPGothic, "MS PGothic", true},
        {"ms_gothic", kCp932FaceMsGothic, "MS Gothic", false},
        {"meiryo", kCp932FaceMeiryo, "Meiryo", true},
        {"ms_mincho", kCp932FaceMsMincho, "MS Mincho", false},
        {"ms_pmincho", kCp932FaceMsPMincho, "MS PMincho", true},
        {"arial", kAsciiFaceArial, "Arial", true},
    };

    constexpr std::string_view kSampleDialogue =
        "Just like someone speaking to another person for the first time after shutting "
        "themselves away for a long, long while, she sometimes stumbles over her words "
        "here and there until her tongue warms up.";

    for (const auto& probe : kProbes) {
        SCOPED_TRACE(probe.label);
        const std::string active_face =
            measurer.ResolveActiveFontFaceA(probe.request_face, kTier33FontSize, 4, 4);
        EXPECT_FALSE(active_face.empty());

        const int w_space = measurer.MeasureGlyphWidthPx(probe.request_face, kTier33FontSize, 4, 4, ' ');
        const int w_i = measurer.MeasureGlyphWidthPx(probe.request_face, kTier33FontSize, 4, 4, 'i');
        const int w_w = measurer.MeasureGlyphWidthPx(probe.request_face, kTier33FontSize, 4, 4, 'W');
        const int w_w_28 = measurer.MeasureGlyphWidthPx(probe.request_face, kTier28FontSize, 4, 4, 'W');
        const int w_wave =
            measurer.MeasureGlyphWidthPx(probe.request_face, kTier33FontSize, 4, 4, kCp932WaveDashCode);

        EXPECT_GT(w_space, 0);
        EXPECT_GT(w_i, 0);
        EXPECT_GT(w_w, 0);
        EXPECT_GT(w_w, w_w_28) << "33px primary tier must render wider glyphs than prior 28px tier";
        EXPECT_GT(w_wave, 0);

        if (IsInstalledFontMatch(active_face, probe.request_face, probe.ascii_alias)) {
            if (probe.expect_proportional_when_installed) {
                EXPECT_LT(w_i, w_w) << "Expected proportional advance for " << active_face;
            } else {
                EXPECT_EQ(w_i, w_w) << "Expected monospaced advance for " << active_face;
            }
        }

        // Always verify pixel-fit invariants even if GDI fell back on a bare CI host.
        FvpTextBoxMetrics box = MakeDialogueBoxMetrics(probe.request_face);
        box.style.font_id = 0;  // Explicit face request (tests exact probe face, no upgrade).
        const FvpLayoutResult res = LayoutEnglishForFvpBox(kSampleDialogue, box, measurer);
        EXPECT_TRUE(res.fits_box) << "active_face=" << active_face;
        EXPECT_EQ(res.chosen_style.char_space,
                  ComputeNaturalEnglishCharSpace(res.chosen_style.outline_size,
                                                 res.chosen_style.shadow_dist));
        EXPECT_LE(res.max_line_width_px, kFvpDialogueUsableWidthPx - kFvpHorizontalWrapGuardPx);
        EXPECT_LE(res.total_height_px, kFvpDialogueSafeHeightPx);
        EXPECT_EQ(ReplaceWrapTildesWithSpace(res.wrapped_cp932_text), kSampleDialogue);
        if (IsInstalledFontMatch(active_face, kCp932FaceMsPGothic, "MS PGothic")) {
            EXPECT_EQ(res.chosen_style.font_size, kTier33FontSize);
            EXPECT_EQ(res.chosen_style.char_space, kTier33NaturalCharSpace);
        }
    }

    // Verify cache clear + move semantics recreate memory HDC and preserve exact metrics.
    const int before_clear = measurer.MeasureGlyphWidthPx(kAsciiFaceArial, kTier33FontSize, 4, 4, 'W');
    measurer.ClearCache();
    GdiFvpGlyphMeasurer moved(std::move(measurer));
    const int after_clear = moved.MeasureGlyphWidthPx(kAsciiFaceArial, kTier33FontSize, 4, 4, 'W');
    EXPECT_EQ(after_clear, before_clear);
}
