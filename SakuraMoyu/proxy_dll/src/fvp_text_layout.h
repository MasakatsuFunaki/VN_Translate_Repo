// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// @PURPOSE: Provide calibrated FVP 2D text-box geometry, exact engine font and
//           glyph-advance math, a PIMPL-insulated Win32 GDI glyph measurer,
//           and pixel-accurate dynamic word-wrapping for SakuraMoyu.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>

namespace translator_logic {

// Verified FVP viewport and dialogue-window geometry (1280x720, Sakura.hcb).
inline constexpr int kFvpViewportWidthPx = 1280;
inline constexpr int kFvpViewportHeightPx = 720;

// Main ADV dialogue surface (TextBuff 0: PrimSetText(551, 0, 220, 577),
// TextBuff(0, 851, 150), TextFormat(0, -5, -5, 42, 42, -2, -2)).
// Right-side auto/wait bar (icon_play_bar) starts at X=1041 and the FUNCTION
// panel (fc_lock_1) starts at X=1114; keeping margins 42/42 pins text strictly
// to screen X=262..1029.
inline constexpr int kFvpDialogueScreenX = 220;
inline constexpr int kFvpDialogueScreenY = 577;
inline constexpr int kFvpDialogueBufWidthPx = 851;
inline constexpr int kFvpDialogueBufHeightPx = 150;
inline constexpr int kFvpDialogueVisibleHeightPx =
    kFvpViewportHeightPx - kFvpDialogueScreenY;  // 143 px
inline constexpr int kFvpDialogueBottomGuardPx = 9;
inline constexpr int kFvpDialogueSafeHeightPx =
    kFvpDialogueVisibleHeightPx - kFvpDialogueBottomGuardPx;  // 134 px
inline constexpr int kFvpDialogueLeftMarginPx = 42;
inline constexpr int kFvpDialogueRightMarginPx = 42;
inline constexpr int kFvpDialogueUsableWidthPx =
    kFvpDialogueBufWidthPx - kFvpDialogueLeftMarginPx - kFvpDialogueRightMarginPx;  // 767 px
inline constexpr int kFvpDialoguePlayBarX = 1041;
inline constexpr int kFvpDialogueFunctionPanelX = 1114;

// Backlog (LOG: TextBuff(id, 800, 120), TextFormat(id, -3, -4, 0, 0, -4, -1)).
inline constexpr int kFvpBacklogBufWidthPx = 800;
inline constexpr int kFvpBacklogBufHeightPx = 120;
inline constexpr int kFvpGenericBottomGuardPx = 4;
inline constexpr int kFvpBacklogSafeHeightPx =
    kFvpBacklogBufHeightPx - kFvpGenericBottomGuardPx;  // 116 px

// NVL fullscreen text surface (TextBuff 0 resized to 830x360 at (230, 283)).
inline constexpr int kFvpNvlBufWidthPx = 830;
inline constexpr int kFvpNvlBufHeightPx = 360;
inline constexpr int kFvpNvlSafeHeightPx =
    kFvpNvlBufHeightPx - kFvpGenericBottomGuardPx;  // 356 px

// Speaker nameplate (TextBuff 8: 330x99) and choice buttons (TextBuff 1..6: 660x70).
inline constexpr int kFvpNameplateBufWidthPx = 330;
inline constexpr int kFvpNameplateBufHeightPx = 99;
inline constexpr int kFvpChoiceBufWidthPx = 660;
inline constexpr int kFvpChoiceBufHeightPx = 70;

// Safety guard subtracted from usable horizontal width so FVP's own auto-wrap
// check (FUN_00432b60 @ 0x00433472) never fires on the same character as an
// explicit '~' (0x7E) line break.
inline constexpr int kFvpHorizontalWrapGuardPx = 2;

// FVP font parameter clamps verified in FUN_00432b60 (0x00432cfe..0x00432d83).
inline constexpr int kFvpMinFontSizePx = 8;
inline constexpr int kFvpMaxFontSizePx = 64;
inline constexpr int kFvpMaxOutlinePx = 12;
inline constexpr int kFvpMaxShadowPx = 12;
inline constexpr int kFvpStockDialogueFontSizePx = 33;
inline constexpr int kFvpStockDialogueOutlinePx = 5;
inline constexpr int kFvpStockDialogueShadowPx = 5;
inline constexpr int kFvpStockDialogueCharSpacePx = -5;
inline constexpr int kFvpStockDialogueLineSpacePx = -5;
inline constexpr int kFvpStockRubySizePx = 16;
inline constexpr int kFvpStockRubyOutlinePx = 4;
inline constexpr int kFvpStockRubyCharSpacePx = -2;
inline constexpr int kFvpStockRubyYOffsetPx = -2;
inline constexpr int kFvpStockBacklogFontSizePx = 30;
inline constexpr int kFvpStockBacklogRubySizePx = 15;
inline constexpr int kFvpStockBacklogCharSpacePx = -3;
inline constexpr int kFvpStockBacklogLineSpacePx = -4;
inline constexpr int kFvpStockBacklogRubyYOffsetPx = -4;
inline constexpr int kFvpStockBacklogRubyCharSpacePx = -1;
inline constexpr int kFvpStockChoiceFontSizePx = 32;

// FVP 4x supersampled glyph rasterization constants (FUN_0042d1f0 & FUN_00432770).
inline constexpr int kFvpOversampleFactor = 4;
inline constexpr int kFvpBothSidesMultiplier = 2;
inline constexpr int kFvpFontHeightScaleNum = 95;
inline constexpr int kFvpFontHeightScaleDen = 100;
inline constexpr int kFvpOversampleRoundBias = 3;
inline constexpr int kFvpNaturalCharSpaceRoundBias = 1;

// Built-in FVP font IDs (FUN_00432b60 @ 0x00432c67..0x00432ca0, table at RVA 0x07F07C).
inline constexpr std::int16_t kFvpFontIdGlobalDefault = -1;
inline constexpr std::int16_t kFvpFontIdMsGothic = -2;
inline constexpr std::int16_t kFvpFontIdMsMincho = -3;
inline constexpr std::int16_t kFvpFontIdMsPGothic = -4;
inline constexpr std::int16_t kFvpFontIdMsPMincho = -5;

// Verified TextObj member offsets inside Sakura.exe (RVA 0x033610 / 0x032B60 / 0x03CC10).
inline constexpr std::size_t kFvpTextObjStyleOffset = 0x590u;
inline constexpr std::size_t kFvpTextObjBufWidthOffset = 0x5DCu;
inline constexpr std::size_t kFvpTextObjBufHeightOffset = 0x5DEu;
inline constexpr std::size_t kFvpTextObjCursorXOffset = 0x5E8u;
inline constexpr std::size_t kFvpTextObjCursorYOffset = 0x5EAu;
inline constexpr std::size_t kFvpTextObjMinReadableBytes = 0x5ECu;

// FVP style mode flag values (TextFunction syscall @ RVA 0x03CCF0).
inline constexpr std::uint8_t kFvpModeDisabled = 0u;
inline constexpr std::uint8_t kFvpRubyModeInline = 1u;
inline constexpr std::uint8_t kFvpRubyModeReservedBand = 2u;
inline constexpr std::uint8_t kFvpWaitModeEnabled = 2u;

// FVP native newline control byte (FUN_00432b60 @ 0x004333c9).
inline constexpr char kFvpNewlineChar = '~';
// CP932 fullwidth wave dash '～' (0x81 0x60) used to escape literal '~' in English text.
inline constexpr std::uint16_t kCp932WaveDashCode = 0x8160u;
inline constexpr unsigned char kCp932WaveDashLead = 0x81u;
inline constexpr unsigned char kCp932WaveDashTrail = 0x60u;

// Raw CP932 byte sequences matching Sakura.exe's built-in font table (RVA 0x05D5AC..0x05D5E8).
inline constexpr std::string_view kCp932FaceMsGothic =
    "\x82\x6C\x82\x72\x20\x83\x53\x83\x56\x83\x62\x83\x4E";
inline constexpr std::string_view kCp932FaceMsMincho =
    "\x82\x6C\x82\x72\x20\x96\xBE\x92\xA9";
inline constexpr std::string_view kCp932FaceMsPGothic =
    "\x82\x6C\x82\x72\x20\x82\x6F\x83\x53\x83\x56\x83\x62\x83\x4E";
inline constexpr std::string_view kCp932FaceMsPMincho =
    "\x82\x6C\x82\x72\x20\x82\x6F\x96\xBE\x92\xA9";

// Exact 40-byte FVP TextStyle snapshot layout at [TextObj + 0x590 .. +0x5B7].
struct FvpTextStyle {
    std::int16_t font_id = kFvpFontIdGlobalDefault;
    std::uint8_t font_size = static_cast<std::uint8_t>(kFvpStockDialogueFontSizePx);
    std::int8_t ruby_font_id = 0;
    std::uint8_t ruby_size = static_cast<std::uint8_t>(kFvpStockRubySizePx);
    std::uint8_t outline_size = static_cast<std::uint8_t>(kFvpStockDialogueOutlinePx);
    std::uint8_t ruby_outline_size = static_cast<std::uint8_t>(kFvpStockRubyOutlinePx);
    std::uint8_t shadow_dist = static_cast<std::uint8_t>(kFvpStockDialogueShadowPx);
    std::uint32_t text_color = 0u;
    std::uint32_t outline_color = 0u;
    std::uint32_t shadow_color = 0u;
    std::uint8_t ruby_mode = kFvpRubyModeReservedBand;
    std::uint8_t gaiji_mode = kFvpModeDisabled;
    std::uint8_t wait_mode = kFvpWaitModeEnabled;
    std::uint8_t reserved_17 = 0u;
    std::int16_t char_space = static_cast<std::int16_t>(kFvpStockDialogueCharSpacePx);
    std::int16_t line_space = static_cast<std::int16_t>(kFvpStockDialogueLineSpacePx);
    std::int16_t left_margin = static_cast<std::int16_t>(kFvpDialogueLeftMarginPx);
    std::int16_t right_margin = static_cast<std::int16_t>(kFvpDialogueRightMarginPx);
    std::int16_t ruby_char_space = static_cast<std::int16_t>(kFvpStockRubyCharSpacePx);
    std::int16_t reserved_22 = 0;
    std::int16_t ruby_y_offset = static_cast<std::int16_t>(kFvpStockRubyYOffsetPx);
    std::int16_t reserved_26 = 0;
};

static_assert(sizeof(FvpTextStyle) == 40u, "FvpTextStyle must be exactly 40 bytes");
static_assert(std::is_trivially_copyable_v<FvpTextStyle>,
              "FvpTextStyle must be trivially copyable for TextObj snapshots");
static_assert(offsetof(FvpTextStyle, font_id) == 0x00u);
static_assert(offsetof(FvpTextStyle, font_size) == 0x02u);
static_assert(offsetof(FvpTextStyle, ruby_font_id) == 0x03u);
static_assert(offsetof(FvpTextStyle, ruby_size) == 0x04u);
static_assert(offsetof(FvpTextStyle, outline_size) == 0x05u);
static_assert(offsetof(FvpTextStyle, ruby_outline_size) == 0x06u);
static_assert(offsetof(FvpTextStyle, shadow_dist) == 0x07u);
static_assert(offsetof(FvpTextStyle, text_color) == 0x08u);
static_assert(offsetof(FvpTextStyle, outline_color) == 0x0Cu);
static_assert(offsetof(FvpTextStyle, shadow_color) == 0x10u);
static_assert(offsetof(FvpTextStyle, ruby_mode) == 0x14u);
static_assert(offsetof(FvpTextStyle, gaiji_mode) == 0x15u);
static_assert(offsetof(FvpTextStyle, wait_mode) == 0x16u);
static_assert(offsetof(FvpTextStyle, char_space) == 0x18u);
static_assert(offsetof(FvpTextStyle, line_space) == 0x1Au);
static_assert(offsetof(FvpTextStyle, left_margin) == 0x1Cu);
static_assert(offsetof(FvpTextStyle, right_margin) == 0x1Eu);
static_assert(offsetof(FvpTextStyle, ruby_char_space) == 0x20u);
static_assert(offsetof(FvpTextStyle, ruby_y_offset) == 0x24u);

// Exact FVP CreateFontA height calculation (FUN_0042d1f0 @ RVA 0x02D208..0x02D24C).
constexpr int ComputeFvpGdiLfHeight(int font_size, int outline, int shadow) noexcept {
    const int clamped_size =
        (font_size < kFvpMinFontSizePx)
            ? kFvpMinFontSizePx
            : ((font_size > kFvpMaxFontSizePx) ? kFvpMaxFontSizePx : font_size);
    const int clamped_outline =
        (outline < 0) ? 0 : ((outline > kFvpMaxOutlinePx) ? kFvpMaxOutlinePx : outline);
    const int clamped_shadow =
        (shadow < 0) ? 0 : ((shadow > kFvpMaxShadowPx) ? kFvpMaxShadowPx : shadow);
    const int scaled =
        (kFvpOversampleFactor * clamped_size - kFvpBothSidesMultiplier * clamped_outline -
         clamped_shadow) *
        kFvpFontHeightScaleNum / kFvpFontHeightScaleDen;
    return -scaled;
}

// Exact FVP screen-pixel glyph advance width before char_space
// (FUN_00432770 @ RVA 0x0328A5..0x0328DF).
constexpr int ComputeFvpGlyphWidth(int gm_cell_inc_x, int outline, int shadow) noexcept {
    const int clamped_outline =
        (outline < 0) ? 0 : ((outline > kFvpMaxOutlinePx) ? kFvpMaxOutlinePx : outline);
    const int clamped_shadow =
        (shadow < 0) ? 0 : ((shadow > kFvpMaxShadowPx) ? kFvpMaxShadowPx : shadow);
    const int total =
        gm_cell_inc_x + kFvpBothSidesMultiplier * clamped_outline +
        clamped_shadow + kFvpOversampleRoundBias;
    return total / kFvpOversampleFactor;
}

// Exact vertical pixel span consumed by `row_count` rendered rows in FVP
// (FUN_00424550 @ 0x00424590 + FUN_00432af0 @ 0x00432b09).
constexpr int ComputeFvpTotalHeightPx(int row_count,
                                      int font_size,
                                      int line_space,
                                      std::uint8_t ruby_mode,
                                      int ruby_size,
                                      int ruby_y_offset) noexcept {
    if (row_count <= 0) {
        return 0;
    }
    const int ruby_band =
        (ruby_mode == kFvpRubyModeReservedBand) ? (ruby_size + ruby_y_offset) : 0;
    const int row_pitch = ruby_band + font_size + line_space;
    return (row_count - 1) * row_pitch + ruby_band + font_size;
}

// Minimum natural char_space offsetting FVP's (2*outline + shadow) / 4 bitmap
// padding so English glyphs advance at their natural GDI width with subtle
// breathing room (+1 px over stock Japanese -5 / prior English -4).
constexpr std::int16_t ComputeNaturalEnglishCharSpace(int outline, int shadow) noexcept {
    const int clamped_outline =
        (outline < 0) ? 0 : ((outline > kFvpMaxOutlinePx) ? kFvpMaxOutlinePx : outline);
    const int clamped_shadow =
        (shadow < 0) ? 0 : ((shadow > kFvpMaxShadowPx) ? kFvpMaxShadowPx : shadow);
    const int pad_px =
        (kFvpBothSidesMultiplier * clamped_outline + clamped_shadow +
         kFvpNaturalCharSpaceRoundBias) /
        kFvpOversampleFactor;
    return static_cast<std::int16_t>(-pad_px);
}

// Dynamic tightening tier profile (descending (font_size, line_space), ruby_mode = 0).
struct FvpStyleTier {
    std::uint8_t font_size = 33u;
    std::uint8_t outline_size = 4u;
    std::uint8_t shadow_dist = 4u;
    std::int16_t char_space = -3;
    std::int16_t line_space = 2;
};

inline constexpr std::size_t kEnglishStyleTierCount = 12u;
inline constexpr std::array<FvpStyleTier, kEnglishStyleTierCount> kEnglishStyleTiers = {{
    {33u, 4u, 4u, -3, 2},  // pitch 35: 3 rows = 103 px <= 134 px (Dialogue 1-3 rows; lfHeight -114 = +20% vs -95)
    {33u, 4u, 4u, -3, 0},  // pitch 33: 4 rows = 132 px <= 134 px (Dialogue 4-row at full 33px)
    {30u, 4u, 4u, -3, 2},  // pitch 32: 3 rows =  94 px <= 116 px (Backlog primary / long Dialogue)
    {28u, 4u, 4u, -3, 1},  // pitch 29: 4 rows = 115 px <= 116 px (Backlog 4-row)
    {26u, 4u, 4u, -3, 1},  // pitch 27: 5 rows = 134 px <= 134 px (Dialogue 5-row / long Backlog)
    {24u, 3u, 3u, -2, 2},  // pitch 26: 5 rows = 128 px <= 134 px
    {22u, 3u, 3u, -2, 1},  // pitch 23: 5 rows = 114 px <= 116 px (Backlog 5-row)
    {20u, 3u, 3u, -2, 1},  // pitch 21: 6 rows = 125 px <= 134 px
    {18u, 2u, 2u, -1, 1},  // pitch 19: 7 rows = 132 px <= 134 px
    {16u, 2u, 2u, -1, 1},  // pitch 17: 7 rows = 118 px <= 134 px
    {14u, 2u, 2u, -1, 1},  // pitch 15: 9 rows = 134 px <= 134 px (stress floor)
    {12u, 1u, 1u, -1, 1},  // pitch 13: 10 rows = 129 px <= 134 px (emergency floor)
}};

constexpr bool AreEnglishStyleTiersWellFormed() noexcept {
    for (std::size_t i = 0u; i < kEnglishStyleTiers.size(); ++i) {
        const FvpStyleTier& tier = kEnglishStyleTiers[i];
        if (tier.char_space !=
            ComputeNaturalEnglishCharSpace(tier.outline_size, tier.shadow_dist)) {
            return false;
        }
        if (i > 0u) {
            const FvpStyleTier& prev = kEnglishStyleTiers[i - 1u];
            if (tier.font_size > prev.font_size) {
                return false;
            }
            if (tier.font_size == prev.font_size && tier.line_space >= prev.line_space) {
                return false;
            }
        }
    }
    return true;
}

// Compile-time invariants pinning SakuraMoyu's 2D box and tier fit math.
static_assert(kFvpDialogueScreenX + kFvpDialogueLeftMarginPx + kFvpDialogueUsableWidthPx <
                  kFvpDialoguePlayBarX,
              "Dialogue text area must stay clear of icon_play_bar (X=1041)");
static_assert(kFvpDialogueScreenX + kFvpDialogueBufWidthPx < kFvpDialogueFunctionPanelX,
              "Dialogue buffer must stay clear of FUNCTION panel (X=1114)");
static_assert(kFvpDialogueVisibleHeightPx == 143);
static_assert(kFvpDialogueSafeHeightPx == 134);
static_assert(kFvpDialogueUsableWidthPx == 767);
static_assert(kFvpBacklogSafeHeightPx == 116);
static_assert(ComputeFvpGdiLfHeight(kFvpStockDialogueFontSizePx,
                                    kFvpStockDialogueOutlinePx,
                                    kFvpStockDialogueShadowPx) == -111);
static_assert(ComputeFvpGdiLfHeight(33, 4, 4) == -114);
static_assert(ComputeFvpGdiLfHeight(28, 4, 4) == -95);
static_assert(ComputeFvpGdiLfHeight(33, 4, 4) * 100 == ComputeFvpGdiLfHeight(28, 4, 4) * 120,
              "Primary 33px(4,4) tier must be exactly +20% taller in GDI lfHeight than prior 28px(4,4)");
static_assert(ComputeNaturalEnglishCharSpace(5, 5) == -4);
static_assert(ComputeNaturalEnglishCharSpace(4, 4) == -3);
static_assert(ComputeNaturalEnglishCharSpace(3, 3) == -2);
static_assert(ComputeNaturalEnglishCharSpace(2, 2) == -1);
static_assert(ComputeNaturalEnglishCharSpace(1, 1) == -1);
static_assert(ComputeNaturalEnglishCharSpace(0, 0) == 0);
static_assert(AreEnglishStyleTiersWellFormed(),
              "kEnglishStyleTiers must be strictly descending with natural English char_space");
static_assert(ComputeFvpGlyphWidth(56,
                                   kFvpStockDialogueOutlinePx,
                                   kFvpStockDialogueShadowPx) == 18);
static_assert(ComputeFvpTotalHeightPx(3, 33, -5, kFvpRubyModeReservedBand, 16, -2) == 131);
static_assert(ComputeFvpTotalHeightPx(4, 33, -5, kFvpRubyModeReservedBand, 16, -2) == 173);
static_assert(ComputeFvpTotalHeightPx(3, 33, 2, kFvpModeDisabled, 0, 0) <=
              kFvpDialogueSafeHeightPx);
static_assert(ComputeFvpTotalHeightPx(4, 33, 0, kFvpModeDisabled, 0, 0) <=
              kFvpDialogueSafeHeightPx);
static_assert(ComputeFvpTotalHeightPx(3, 30, 2, kFvpModeDisabled, 0, 0) <=
              kFvpBacklogSafeHeightPx);
static_assert(ComputeFvpTotalHeightPx(4, 28, 1, kFvpModeDisabled, 0, 0) <=
              kFvpBacklogSafeHeightPx);
static_assert(ComputeFvpTotalHeightPx(5, 26, 1, kFvpModeDisabled, 0, 0) <=
              kFvpDialogueSafeHeightPx);
static_assert(ComputeFvpTotalHeightPx(5, 24, 2, kFvpModeDisabled, 0, 0) <=
              kFvpDialogueSafeHeightPx);
static_assert(ComputeFvpTotalHeightPx(5, 22, 1, kFvpModeDisabled, 0, 0) <=
              kFvpBacklogSafeHeightPx);

// Live FVP TextObj surface parameters consumed by LayoutEnglishForFvpBox.
struct FvpTextBoxMetrics {
    int buf_width = kFvpDialogueBufWidthPx;
    int buf_height = kFvpDialogueBufHeightPx;
    int cursor_x = kFvpDialogueLeftMarginPx;
    int cursor_y = 0;
    FvpTextStyle style{};
    // CP932-encoded active font face name resolved from FVP's global font
    // table ([g_engine + 0x6a6b1c] when font_id == -1, or font_list when
    // font_id >= 0). Empty defaults to MS Gothic.
    std::string resolved_global_face;
};

// Output of pixel-accurate FVP English layout and dynamic tier selection.
struct FvpLayoutResult {
    std::string wrapped_cp932_text;
    FvpTextStyle chosen_style{};
    int row_count = 0;
    int max_line_width_px = 0;
    int total_height_px = 0;
    int usable_width_px = 0;
    int effective_height_px = 0;
    bool fits_box = true;
};

// Return the built-in CP932 face name for font_id in [-5, -2], or empty if not built-in.
std::string_view ResolveBuiltinFvpFontFace(std::int16_t font_id) noexcept;

// Factory helpers returning calibrated FvpTextBoxMetrics for SakuraMoyu's surfaces.
FvpTextBoxMetrics MakeDialogueBoxMetrics(
    std::string_view global_face_cp932 = kCp932FaceMsGothic);
FvpTextBoxMetrics MakeBacklogBoxMetrics(
    std::string_view global_face_cp932 = kCp932FaceMsGothic);
FvpTextBoxMetrics MakeNvlBoxMetrics(
    std::string_view global_face_cp932 = kCp932FaceMsGothic);
FvpTextBoxMetrics MakeChoiceBoxMetrics(
    std::string_view global_face_cp932 = kCp932FaceMsGothic);
FvpTextBoxMetrics MakeNameplateBoxMetrics(
    std::string_view global_face_cp932 = kCp932FaceMsGothic);

// Strategy protocol for measuring FVP glyph advance width (before char_space),
// matching FUN_00432770's screen-pixel return value.
// Implementations shared across runtime hooks must be thread-safe.
class IFvpGlyphMeasurer {
public:
    virtual ~IFvpGlyphMeasurer();

    // Measure the FVP glyph advance width (before char_space) for `cp932_code`
    // (1-byte ASCII 0x20..0x7E or 2-byte CP932 such as 0x8160) rendered in
    // `face_cp932` at `(font_size, outline, shadow)`.
    virtual int MeasureGlyphWidthPx(std::string_view face_cp932,
                                    int font_size,
                                    int outline,
                                    int shadow,
                                    std::uint16_t cp932_code) = 0;
};

// Thread-safe Win32 GDI implementation of IFvpGlyphMeasurer.
// Uses a lazily-created memory HDC and GetGlyphOutlineA(GGO_METRICS) with
// FVP's exact CreateFontA lfHeight and 4x supersampled advance math, caching
// ASCII 0x20..0x7E and CP932 0x8160 widths per (face, font_size, outline, shadow)
// so steady-state lookups perform zero GDI calls and hold zero HFONT handles.
class GdiFvpGlyphMeasurer final : public IFvpGlyphMeasurer {
public:
    GdiFvpGlyphMeasurer();
    ~GdiFvpGlyphMeasurer() override;

    GdiFvpGlyphMeasurer(const GdiFvpGlyphMeasurer&) = delete;
    GdiFvpGlyphMeasurer& operator=(const GdiFvpGlyphMeasurer&) = delete;
    GdiFvpGlyphMeasurer(GdiFvpGlyphMeasurer&&) noexcept;
    GdiFvpGlyphMeasurer& operator=(GdiFvpGlyphMeasurer&&) noexcept;

    int MeasureGlyphWidthPx(std::string_view face_cp932,
                            int font_size,
                            int outline,
                            int shadow,
                            std::uint16_t cp932_code) override;

    // Query the actual font face name selected by GDI (GetTextFaceA) for the
    // given CP932 face request under SHIFTJIS_CHARSET.
    std::string ResolveActiveFontFaceA(std::string_view face_cp932,
                                       int font_size,
                                       int outline,
                                       int shadow);

    // Clear all cached glyph tables and release the memory HDC (recreated on
    // next measurement).
    void ClearCache();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Escape literal '~' (0x7E) to CP932 fullwidth wave dash '～' (0x81 0x60),
// upgrade monospaced default global fonts (MS Gothic / MS Mincho) to their
// built-in proportional counterparts (-4 / -5) while respecting explicit
// Options font choices, clear dead ruby/control flags on English prose, and
// select the largest readable style tier whose pixel-accurate '~'-wrapped
// lines fit strictly within `box` without cutting or truncating any text.
FvpLayoutResult LayoutEnglishForFvpBox(std::string_view en_text,
                                       const FvpTextBoxMetrics& box,
                                       IFvpGlyphMeasurer& measurer);

}  // namespace translator_logic
