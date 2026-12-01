// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "fvp_text_layout.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef _MSC_VER
#pragma comment(lib, "gdi32.lib")
#endif
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace translator_logic {

namespace {

constexpr std::uint16_t kAsciiPrintableMin = 0x20u;
constexpr std::uint16_t kAsciiPrintableMax = 0x7Eu;
constexpr std::size_t kAsciiTableSize = 128u;
constexpr std::uint16_t kAsciiSpaceCode = 0x20u;
constexpr std::uint16_t kAsciiTabCode = 0x09u;
constexpr std::uint16_t kAsciiCrCode = 0x0Du;
constexpr std::uint16_t kAsciiLfCode = 0x0Au;
constexpr std::uint16_t kAsciiTildeCode = static_cast<std::uint16_t>(kFvpNewlineChar);

constexpr unsigned char kCp932LeadLowMin = 0x81u;
constexpr unsigned char kCp932LeadLowMax = 0x9Fu;
constexpr unsigned char kCp932LeadHighMin = 0xE0u;
constexpr unsigned char kCp932LeadHighMax = 0xFCu;
constexpr unsigned int kByteShiftBits = 8u;
constexpr std::uint16_t kByteMask16 = 0x00FFu;
constexpr std::uint16_t kMaxSingleByteCode = 0x00FFu;

constexpr std::size_t kMaxCachedFontTables = 64u;
constexpr int kMinPositiveWidthPx = 1;
constexpr int kHalfwidthFallbackMultiplier = 2;
constexpr int kFullwidthFallbackMultiplier = 4;
constexpr std::int16_t kShoutMinLineSpacePx = 2;
constexpr std::int16_t kMultiLineMinLineSpacePx = 1;
constexpr std::size_t kWrappedExtraReserveBytes = 32u;

#ifdef _WIN32
constexpr DWORD kShiftJisCharset = SHIFTJIS_CHARSET;
constexpr int kFaceBufferChars = 128;
constexpr int kDefaultFontArg = 0;
constexpr UINT kGgoMetricsFormat = GGO_METRICS;
#endif

constexpr bool IsCp932LeadByte(unsigned char b) noexcept {
    return (b >= kCp932LeadLowMin && b <= kCp932LeadLowMax) ||
           (b >= kCp932LeadHighMin && b <= kCp932LeadHighMax);
}

int ClampFontSize(int size) noexcept {
    if (size < kFvpMinFontSizePx) {
        return kFvpMinFontSizePx;
    }
    if (size > kFvpMaxFontSizePx) {
        return kFvpMaxFontSizePx;
    }
    return size;
}

int ClampOutline(int outline) noexcept {
    if (outline < 0) {
        return 0;
    }
    if (outline > kFvpMaxOutlinePx) {
        return kFvpMaxOutlinePx;
    }
    return outline;
}

int ClampShadow(int shadow) noexcept {
    if (shadow < 0) {
        return 0;
    }
    if (shadow > kFvpMaxShadowPx) {
        return kFvpMaxShadowPx;
    }
    return shadow;
}

int FallbackGlyphWidthPx(int font_size,
                         int outline,
                         int shadow,
                         std::uint16_t cp932_code) noexcept {
    const int mult = (cp932_code > kMaxSingleByteCode)
                         ? kFullwidthFallbackMultiplier
                         : kHalfwidthFallbackMultiplier;
    const int gm_inc = ClampFontSize(font_size) * mult;
    return (std::max)(kMinPositiveWidthPx, ComputeFvpGlyphWidth(gm_inc, outline, shadow));
}

struct FontCacheKey {
    std::string face;
    int font_size = 0;
    int outline = 0;
    int shadow = 0;

    bool operator==(const FontCacheKey& other) const noexcept {
        return font_size == other.font_size && outline == other.outline &&
               shadow == other.shadow && face == other.face;
    }
};

struct FontCacheKeyHash {
    std::size_t operator()(const FontCacheKey& k) const noexcept {
        std::size_t h = std::hash<std::string>{}(k.face);
        constexpr std::size_t kHashMix = 0x9E3779B9u;
        constexpr unsigned int kLeftShift = 6u;
        constexpr unsigned int kRightShift = 2u;
        auto combine = [&](int v) {
            h ^= std::hash<int>{}(v) + kHashMix + (h << kLeftShift) + (h >> kRightShift);
        };
        combine(k.font_size);
        combine(k.outline);
        combine(k.shadow);
        return h;
    }
};

struct FontGlyphTable {
    std::array<int, kAsciiTableSize> ascii_widths{};
    int wave_dash_width = 0;
    std::unordered_map<std::uint16_t, int> extra_widths;
    std::string resolved_face_a;
};

#ifdef _WIN32
MAT2 MakeIdentityMat2() noexcept {
    MAT2 mat{};
    mat.eM11.value = 1;
    mat.eM22.value = 1;
    return mat;
}

HFONT CreateFvpGdiFont(const std::string& face_cp932,
                       int font_size,
                       int outline,
                       int shadow) noexcept {
    const int lf_height = ComputeFvpGdiLfHeight(font_size, outline, shadow);
    const char* const face_cstr =
        face_cp932.empty() ? kCp932FaceMsGothic.data() : face_cp932.c_str();
    return CreateFontA(
        lf_height,
        kDefaultFontArg,
        kDefaultFontArg,
        kDefaultFontArg,
        kDefaultFontArg,
        kDefaultFontArg,
        kDefaultFontArg,
        kDefaultFontArg,
        kShiftJisCharset,
        kDefaultFontArg,
        kDefaultFontArg,
        kDefaultFontArg,
        kDefaultFontArg,
        face_cstr);
}

int MeasureSingleGlyphSelected(HDC hdc,
                               int font_size,
                               int outline,
                               int shadow,
                               std::uint16_t cp932_code) noexcept {
    GLYPHMETRICS gm{};
    const MAT2 identity = MakeIdentityMat2();
    const DWORD rc = GetGlyphOutlineA(
        hdc,
        static_cast<UINT>(cp932_code),
        kGgoMetricsFormat,
        &gm,
        0u,
        nullptr,
        &identity);
    if (rc == GDI_ERROR) {
        return FallbackGlyphWidthPx(font_size, outline, shadow, cp932_code);
    }
    const int width = ComputeFvpGlyphWidth(static_cast<int>(gm.gmCellIncX), outline, shadow);
    return (std::max)(kMinPositiveWidthPx, width);
}
#endif

struct ResolvedFontChoice {
    std::int16_t font_id = kFvpFontIdGlobalDefault;
    std::string face_cp932;
};

ResolvedFontChoice ResolveEnglishFontChoice(const FvpTextBoxMetrics& box) {
    ResolvedFontChoice choice{};
    choice.font_id = box.style.font_id;

    if (box.style.font_id == kFvpFontIdGlobalDefault) {
        const std::string_view global_face =
            box.resolved_global_face.empty()
                ? kCp932FaceMsGothic
                : std::string_view(box.resolved_global_face);
        if (global_face == kCp932FaceMsGothic) {
            choice.font_id = kFvpFontIdMsPGothic;
            choice.face_cp932 = std::string(kCp932FaceMsPGothic);
            return choice;
        }
        if (global_face == kCp932FaceMsMincho) {
            choice.font_id = kFvpFontIdMsPMincho;
            choice.face_cp932 = std::string(kCp932FaceMsPMincho);
            return choice;
        }
        choice.face_cp932 = std::string(global_face);
        return choice;
    }

    const std::string_view builtin = ResolveBuiltinFvpFontFace(box.style.font_id);
    if (!builtin.empty()) {
        choice.face_cp932 = std::string(builtin);
        return choice;
    }

    choice.face_cp932 =
        box.resolved_global_face.empty()
            ? std::string(kCp932FaceMsGothic)
            : box.resolved_global_face;
    return choice;
}

// Sanitized stream token: either a literal CP932/ASCII glyph code or a hard newline.
struct TextToken {
    std::uint16_t code = 0u;
    bool is_hard_newline = false;
    bool is_space = false;
};

std::vector<TextToken> TokenizeForFvp(std::string_view text) {
    std::vector<TextToken> tokens;
    tokens.reserve(text.size());

    std::size_t i = 0u;
    const std::size_t n = text.size();
    while (i < n) {
        const unsigned char b = static_cast<unsigned char>(text[i]);
        if (b == static_cast<unsigned char>(kAsciiCrCode)) {
            if (i + 1u < n &&
                static_cast<unsigned char>(text[i + 1u]) ==
                    static_cast<unsigned char>(kAsciiLfCode)) {
                ++i;
            }
            tokens.push_back({0u, true, false});
            ++i;
            continue;
        }
        if (b == static_cast<unsigned char>(kAsciiLfCode)) {
            tokens.push_back({0u, true, false});
            ++i;
            continue;
        }
        if (b == static_cast<unsigned char>(kAsciiSpaceCode) ||
            b == static_cast<unsigned char>(kAsciiTabCode)) {
            tokens.push_back({kAsciiSpaceCode, false, true});
            ++i;
            continue;
        }
        if (b == static_cast<unsigned char>(kAsciiTildeCode)) {
            tokens.push_back({kCp932WaveDashCode, false, false});
            ++i;
            continue;
        }
        if (IsCp932LeadByte(b) && i + 1u < n) {
            const unsigned char trail = static_cast<unsigned char>(text[i + 1u]);
            const auto code = static_cast<std::uint16_t>(
                (static_cast<std::uint16_t>(b) << kByteShiftBits) | trail);
            tokens.push_back({code, false, false});
            i += 2u;
            continue;
        }
        if (b != 0u) {
            tokens.push_back({static_cast<std::uint16_t>(b), false, false});
        }
        ++i;
    }
    return tokens;
}

void AppendCp932Code(std::string& out, std::uint16_t code) {
    if (code > kMaxSingleByteCode) {
        out.push_back(static_cast<char>((code >> kByteShiftBits) & kByteMask16));
        out.push_back(static_cast<char>(code & kByteMask16));
        return;
    }
    out.push_back(static_cast<char>(code & kByteMask16));
}

struct WrapAttempt {
    std::string wrapped_cp932;
    int row_count = 0;
    int max_line_width_px = 0;
    int total_height_px = 0;
    bool fits = false;
};

WrapAttempt WrapTokensForStyle(const std::vector<TextToken>& tokens,
                               const FvpTextStyle& style,
                               std::string_view face_cp932,
                               int wrap_limit_w,
                               int eff_h,
                               int initial_rel_x,
                               IFvpGlyphMeasurer& measurer) {
    WrapAttempt attempt{};
    if (tokens.empty()) {
        attempt.row_count = 0;
        attempt.fits = true;
        return attempt;
    }

    const int font_size = static_cast<int>(style.font_size);
    const int outline = static_cast<int>(style.outline_size);
    const int shadow = static_cast<int>(style.shadow_dist);
    const int char_space = static_cast<int>(style.char_space);
    const int line_space = static_cast<int>(style.line_space);

    auto glyph_width = [&](std::uint16_t code) -> int {
        const int gw = measurer.MeasureGlyphWidthPx(
            face_cp932, font_size, outline, shadow, code);
        return (std::max)(kMinPositiveWidthPx, gw);
    };
    auto glyph_step = [&](int gw) -> int {
        return gw + char_space;
    };

    // Check whether tokens[lo..hi) starting at `start_x` fits without any glyph
    // exceeding `wrap_limit_w` (matching FUN_00432b60's `cursor_x + glyph_w > max_x`).
    auto word_fits_at = [&](std::size_t lo,
                            std::size_t hi,
                            int start_x,
                            int& out_end_x,
                            int& out_max_extent) -> bool {
        int x = start_x;
        int max_ext = start_x;
        for (std::size_t k = lo; k < hi; ++k) {
            const int gw = glyph_width(tokens[k].code);
            const int ext = x + gw;
            if (ext > max_ext) {
                max_ext = ext;
            }
            if (ext > wrap_limit_w) {
                return false;
            }
            x += glyph_step(gw);
        }
        out_end_x = x;
        out_max_extent = max_ext;
        return true;
    };

    const int space_gw = glyph_width(kAsciiSpaceCode);
    const int space_step = glyph_step(space_gw);

    attempt.wrapped_cp932.reserve(tokens.size() + kWrappedExtraReserveBytes);
    int rows = 1;
    int rel_x = initial_rel_x;
    int line_max_ext = initial_rel_x;
    int global_max_ext = initial_rel_x;
    bool row_has_content = (initial_rel_x > 0);
    std::size_t pending_spaces = 0u;

    auto commit_row_break = [&]() {
        if (line_max_ext > global_max_ext) {
            global_max_ext = line_max_ext;
        }
        attempt.wrapped_cp932.push_back(kFvpNewlineChar);
        ++rows;
        rel_x = 0;
        line_max_ext = 0;
        row_has_content = false;
        pending_spaces = 0u;
    };

    auto emit_glyph = [&](std::uint16_t code) {
        const int gw = glyph_width(code);
        const int ext = rel_x + gw;
        if (ext > line_max_ext) {
            line_max_ext = ext;
        }
        AppendCp932Code(attempt.wrapped_cp932, code);
        rel_x += glyph_step(gw);
        row_has_content = true;
    };

    std::size_t i = 0u;
    const std::size_t n = tokens.size();
    while (i < n) {
        if (tokens[i].is_hard_newline) {
            commit_row_break();
            ++i;
            continue;
        }
        if (tokens[i].is_space) {
            ++pending_spaces;
            ++i;
            continue;
        }

        const std::size_t word_start = i;
        while (i < n && !tokens[i].is_space && !tokens[i].is_hard_newline) {
            ++i;
        }
        const std::size_t word_end = i;

        const std::size_t spaces_to_emit = pending_spaces;
        pending_spaces = 0u;

        // Compute horizontal position after any pending spaces.
        const int space_advance = static_cast<int>(spaces_to_emit) * space_step;
        const int candidate_start_x = rel_x + space_advance;

        int end_x = 0;
        int max_ext = 0;
        const bool spaces_fit =
            (spaces_to_emit == 0u) ||
            (rel_x + static_cast<int>(spaces_to_emit - 1u) * space_step + space_gw <=
             wrap_limit_w);

        if (spaces_fit && word_fits_at(word_start, word_end, candidate_start_x, end_x, max_ext)) {
            for (std::size_t s = 0u; s < spaces_to_emit; ++s) {
                emit_glyph(kAsciiSpaceCode);
            }
            for (std::size_t k = word_start; k < word_end; ++k) {
                emit_glyph(tokens[k].code);
            }
            continue;
        }

        // Word did not fit on the current row: wrap if row already has content.
        if (row_has_content) {
            commit_row_break();
        }

        // Try placing the whole word at column 0 of the fresh row.
        if (word_fits_at(word_start, word_end, 0, end_x, max_ext)) {
            for (std::size_t k = word_start; k < word_end; ++k) {
                emit_glyph(tokens[k].code);
            }
            continue;
        }

        // Single unbroken token exceeds wrap_limit_w: break cleanly at char boundary.
        for (std::size_t k = word_start; k < word_end; ++k) {
            const int gw = glyph_width(tokens[k].code);
            if (row_has_content && rel_x + gw > wrap_limit_w) {
                commit_row_break();
            }
            emit_glyph(tokens[k].code);
        }
    }

    if (line_max_ext > global_max_ext) {
        global_max_ext = line_max_ext;
    }

    attempt.row_count = rows;
    attempt.max_line_width_px = global_max_ext;
    attempt.total_height_px = ComputeFvpTotalHeightPx(
        rows, font_size, line_space, kFvpModeDisabled, 0, 0);
    attempt.fits = (attempt.max_line_width_px <= wrap_limit_w) &&
                   (attempt.total_height_px <= eff_h);
    return attempt;
}

FvpTextStyle ApplyTierToStyle(const FvpTextStyle& base_style,
                              std::int16_t chosen_font_id,
                              const FvpStyleTier& tier) noexcept {
    FvpTextStyle out = base_style;
    out.font_id = chosen_font_id;
    out.font_size = tier.font_size;
    out.outline_size = tier.outline_size;
    out.shadow_dist = tier.shadow_dist;
    out.ruby_mode = kFvpModeDisabled;
    out.gaiji_mode = kFvpModeDisabled;
    out.wait_mode = kFvpModeDisabled;
    out.char_space = tier.char_space;
    out.line_space = tier.line_space;
    return out;
}

FvpTextStyle MakeNativeEnglishStyle(const FvpTextStyle& base_style,
                                    std::int16_t chosen_font_id,
                                    std::int16_t min_line_space) noexcept {
    FvpTextStyle out = base_style;
    out.font_id = chosen_font_id;
    out.ruby_mode = kFvpModeDisabled;
    out.gaiji_mode = kFvpModeDisabled;
    out.wait_mode = kFvpModeDisabled;
    const std::int16_t natural_char_space =
        ComputeNaturalEnglishCharSpace(out.outline_size, out.shadow_dist);
    if (out.char_space < natural_char_space) {
        out.char_space = natural_char_space;
    }
    if (out.line_space < min_line_space) {
        out.line_space = min_line_space;
    }
    return out;
}

#ifdef _WIN32
// RAII owner for an HFONT selected into an HDC. Restores the previous GDI font
// and deletes the owned HFONT unconditionally on scope exit or exception unwind.
class ScopedSelectedFont {
public:
    ScopedSelectedFont(HDC hdc, HFONT hfont) noexcept
        : hdc_(hdc), hfont_(hfont) {
        if (hdc_ != nullptr && hfont_ != nullptr) {
            old_font_ = SelectObject(hdc_, hfont_);
        }
    }

    ScopedSelectedFont(const ScopedSelectedFont&) = delete;
    ScopedSelectedFont& operator=(const ScopedSelectedFont&) = delete;

    ~ScopedSelectedFont() {
        if (hdc_ != nullptr && old_font_ != nullptr && old_font_ != HGDI_ERROR) {
            SelectObject(hdc_, old_font_);
        }
        if (hfont_ != nullptr) {
            DeleteObject(hfont_);
        }
    }

    bool valid() const noexcept {
        return hfont_ != nullptr && old_font_ != nullptr && old_font_ != HGDI_ERROR;
    }

private:
    HDC hdc_ = nullptr;
    HFONT hfont_ = nullptr;
    HGDIOBJ old_font_ = nullptr;
};
#endif

}  // namespace

struct GdiFvpGlyphMeasurer::Impl {
    std::mutex mutex_;
#ifdef _WIN32
    HDC hdc_ = nullptr;
#endif
    std::unordered_map<FontCacheKey, FontGlyphTable, FontCacheKeyHash> cache_;

    ~Impl() {
        ReleaseAllLocked();
    }

    void ReleaseAllLocked() noexcept {
        cache_.clear();
#ifdef _WIN32
        if (hdc_ != nullptr) {
            DeleteDC(hdc_);
            hdc_ = nullptr;
        }
#endif
    }

    // REQUIRES: mutex_ is held.
    FontGlyphTable& GetOrBuildTableLocked(std::string_view face_cp932,
                                          int font_size,
                                          int outline,
                                          int shadow) {
        const int clamped_size = ClampFontSize(font_size);
        const int clamped_outline = ClampOutline(outline);
        const int clamped_shadow = ClampShadow(shadow);

        FontCacheKey key{};
        key.face = face_cp932.empty() ? std::string(kCp932FaceMsGothic)
                                      : std::string(face_cp932);
        key.font_size = clamped_size;
        key.outline = clamped_outline;
        key.shadow = clamped_shadow;

        const auto it = cache_.find(key);
        if (it != cache_.end()) {
            return it->second;
        }

        if (cache_.size() >= kMaxCachedFontTables) {
            cache_.clear();
        }

        FontGlyphTable table{};
#ifdef _WIN32
        if (hdc_ == nullptr) {
            hdc_ = CreateCompatibleDC(nullptr);
        }
        if (hdc_ != nullptr) {
            bool measured = false;
            {
                const ScopedSelectedFont selected(
                    hdc_,
                    CreateFvpGdiFont(
                        key.face, clamped_size, clamped_outline, clamped_shadow));
                if (selected.valid()) {
                    char actual_face[kFaceBufferChars]{};
                    const int face_len = GetTextFaceA(hdc_, kFaceBufferChars, actual_face);
                    if (face_len > 0) {
                        table.resolved_face_a.assign(
                            actual_face, static_cast<std::size_t>(face_len));
                    }

                    for (std::uint16_t ch = kAsciiPrintableMin; ch <= kAsciiPrintableMax; ++ch) {
                        table.ascii_widths[ch] = MeasureSingleGlyphSelected(
                            hdc_, clamped_size, clamped_outline, clamped_shadow, ch);
                    }
                    table.wave_dash_width = MeasureSingleGlyphSelected(
                        hdc_, clamped_size, clamped_outline, clamped_shadow, kCp932WaveDashCode);
                    measured = true;
                }
            }
            if (measured) {
                auto [inserted_it, _] = cache_.emplace(std::move(key), std::move(table));
                return inserted_it->second;
            }
        }
#endif
        for (std::uint16_t ch = kAsciiPrintableMin; ch <= kAsciiPrintableMax; ++ch) {
            table.ascii_widths[ch] = FallbackGlyphWidthPx(
                clamped_size, clamped_outline, clamped_shadow, ch);
        }
        table.wave_dash_width = FallbackGlyphWidthPx(
            clamped_size, clamped_outline, clamped_shadow, kCp932WaveDashCode);
        auto [inserted_it, _] = cache_.emplace(std::move(key), std::move(table));
        return inserted_it->second;
    }

    // REQUIRES: mutex_ is held.
    int MeasureExtraGlyphLocked(const std::string& face_cp932,
                                int font_size,
                                int outline,
                                int shadow,
                                std::uint16_t cp932_code) noexcept {
        const int clamped_size = ClampFontSize(font_size);
        const int clamped_outline = ClampOutline(outline);
        const int clamped_shadow = ClampShadow(shadow);
#ifdef _WIN32
        if (hdc_ == nullptr) {
            hdc_ = CreateCompatibleDC(nullptr);
        }
        if (hdc_ != nullptr) {
            const ScopedSelectedFont selected(
                hdc_,
                CreateFvpGdiFont(
                    face_cp932, clamped_size, clamped_outline, clamped_shadow));
            if (selected.valid()) {
                return MeasureSingleGlyphSelected(
                    hdc_, clamped_size, clamped_outline, clamped_shadow, cp932_code);
            }
        }
#endif
        return FallbackGlyphWidthPx(clamped_size, clamped_outline, clamped_shadow, cp932_code);
    }
};

std::string_view ResolveBuiltinFvpFontFace(std::int16_t font_id) noexcept {
    switch (font_id) {
    case kFvpFontIdMsGothic:
        return kCp932FaceMsGothic;
    case kFvpFontIdMsMincho:
        return kCp932FaceMsMincho;
    case kFvpFontIdMsPGothic:
        return kCp932FaceMsPGothic;
    case kFvpFontIdMsPMincho:
        return kCp932FaceMsPMincho;
    default:
        return {};
    }
}

FvpTextBoxMetrics MakeDialogueBoxMetrics(std::string_view global_face_cp932) {
    FvpTextBoxMetrics box{};
    box.buf_width = kFvpDialogueBufWidthPx;
    box.buf_height = kFvpDialogueBufHeightPx;
    box.cursor_x = kFvpDialogueLeftMarginPx;
    box.cursor_y = 0;
    box.style = FvpTextStyle{};
    box.resolved_global_face = std::string(global_face_cp932);
    return box;
}

FvpTextBoxMetrics MakeBacklogBoxMetrics(std::string_view global_face_cp932) {
    FvpTextBoxMetrics box{};
    box.buf_width = kFvpBacklogBufWidthPx;
    box.buf_height = kFvpBacklogBufHeightPx;
    box.cursor_x = 0;
    box.cursor_y = 0;
    box.style.font_id = kFvpFontIdGlobalDefault;
    box.style.font_size = static_cast<std::uint8_t>(kFvpStockBacklogFontSizePx);
    box.style.ruby_size = static_cast<std::uint8_t>(kFvpStockBacklogRubySizePx);
    box.style.outline_size = static_cast<std::uint8_t>(kFvpStockDialogueOutlinePx);
    box.style.ruby_outline_size = static_cast<std::uint8_t>(kFvpStockRubyOutlinePx);
    box.style.shadow_dist = static_cast<std::uint8_t>(kFvpStockDialogueShadowPx);
    box.style.ruby_mode = kFvpRubyModeReservedBand;
    box.style.gaiji_mode = kFvpModeDisabled;
    box.style.wait_mode = kFvpWaitModeEnabled;
    box.style.char_space = static_cast<std::int16_t>(kFvpStockBacklogCharSpacePx);
    box.style.line_space = static_cast<std::int16_t>(kFvpStockBacklogLineSpacePx);
    box.style.left_margin = 0;
    box.style.right_margin = 0;
    box.style.ruby_char_space = static_cast<std::int16_t>(kFvpStockBacklogRubyCharSpacePx);
    box.style.ruby_y_offset = static_cast<std::int16_t>(kFvpStockBacklogRubyYOffsetPx);
    box.resolved_global_face = std::string(global_face_cp932);
    return box;
}

FvpTextBoxMetrics MakeNvlBoxMetrics(std::string_view global_face_cp932) {
    FvpTextBoxMetrics box = MakeDialogueBoxMetrics(global_face_cp932);
    box.buf_width = kFvpNvlBufWidthPx;
    box.buf_height = kFvpNvlBufHeightPx;
    return box;
}

FvpTextBoxMetrics MakeChoiceBoxMetrics(std::string_view global_face_cp932) {
    FvpTextBoxMetrics box{};
    box.buf_width = kFvpChoiceBufWidthPx;
    box.buf_height = kFvpChoiceBufHeightPx;
    box.cursor_x = 0;
    box.cursor_y = 0;
    box.style.font_id = kFvpFontIdGlobalDefault;
    box.style.font_size = static_cast<std::uint8_t>(kFvpStockChoiceFontSizePx);
    box.style.ruby_size = 0u;
    box.style.outline_size = static_cast<std::uint8_t>(kFvpStockDialogueOutlinePx);
    box.style.ruby_outline_size = static_cast<std::uint8_t>(kFvpStockRubyOutlinePx);
    box.style.shadow_dist = static_cast<std::uint8_t>(kFvpStockDialogueShadowPx);
    box.style.ruby_mode = kFvpModeDisabled;
    box.style.gaiji_mode = kFvpModeDisabled;
    box.style.wait_mode = kFvpModeDisabled;
    box.style.char_space = 0;
    box.style.line_space = 0;
    box.style.left_margin = 0;
    box.style.right_margin = 0;
    box.style.ruby_char_space = 0;
    box.style.ruby_y_offset = 0;
    box.resolved_global_face = std::string(global_face_cp932);
    return box;
}

FvpTextBoxMetrics MakeNameplateBoxMetrics(std::string_view global_face_cp932) {
    FvpTextBoxMetrics box{};
    box.buf_width = kFvpNameplateBufWidthPx;
    box.buf_height = kFvpNameplateBufHeightPx;
    box.cursor_x = 0;
    box.cursor_y = 0;
    box.style.font_id = kFvpFontIdGlobalDefault;
    box.style.font_size = static_cast<std::uint8_t>(kFvpStockDialogueFontSizePx);
    box.style.ruby_size = 0u;
    box.style.outline_size = static_cast<std::uint8_t>(kFvpStockDialogueOutlinePx);
    box.style.ruby_outline_size = static_cast<std::uint8_t>(kFvpStockRubyOutlinePx);
    box.style.shadow_dist = static_cast<std::uint8_t>(kFvpStockDialogueShadowPx);
    box.style.ruby_mode = kFvpModeDisabled;
    box.style.gaiji_mode = kFvpModeDisabled;
    box.style.wait_mode = kFvpModeDisabled;
    box.style.char_space = static_cast<std::int16_t>(kFvpStockDialogueCharSpacePx);
    box.style.line_space = 0;
    box.style.left_margin = 0;
    box.style.right_margin = 0;
    box.style.ruby_char_space = 0;
    box.style.ruby_y_offset = 0;
    box.resolved_global_face = std::string(global_face_cp932);
    return box;
}

IFvpGlyphMeasurer::~IFvpGlyphMeasurer() = default;

GdiFvpGlyphMeasurer::GdiFvpGlyphMeasurer() : impl_(std::make_unique<Impl>()) {}
GdiFvpGlyphMeasurer::~GdiFvpGlyphMeasurer() = default;
GdiFvpGlyphMeasurer::GdiFvpGlyphMeasurer(GdiFvpGlyphMeasurer&&) noexcept = default;
GdiFvpGlyphMeasurer& GdiFvpGlyphMeasurer::operator=(GdiFvpGlyphMeasurer&&) noexcept = default;

int GdiFvpGlyphMeasurer::MeasureGlyphWidthPx(std::string_view face_cp932,
                                             int font_size,
                                             int outline,
                                             int shadow,
                                             std::uint16_t cp932_code) {
    std::lock_guard<std::mutex> lock(impl_->mutex_);
    FontGlyphTable& table =
        impl_->GetOrBuildTableLocked(face_cp932, font_size, outline, shadow);
    if (cp932_code >= kAsciiPrintableMin && cp932_code <= kAsciiPrintableMax) {
        return table.ascii_widths[cp932_code];
    }
    if (cp932_code == kCp932WaveDashCode) {
        return table.wave_dash_width;
    }
    const auto it = table.extra_widths.find(cp932_code);
    if (it != table.extra_widths.end()) {
        return it->second;
    }
    const std::string face_key = face_cp932.empty() ? std::string(kCp932FaceMsGothic)
                                                    : std::string(face_cp932);
    const int width = impl_->MeasureExtraGlyphLocked(
        face_key, font_size, outline, shadow, cp932_code);
    table.extra_widths.emplace(cp932_code, width);
    return width;
}

std::string GdiFvpGlyphMeasurer::ResolveActiveFontFaceA(std::string_view face_cp932,
                                                        int font_size,
                                                        int outline,
                                                        int shadow) {
    std::lock_guard<std::mutex> lock(impl_->mutex_);
    const FontGlyphTable& table =
        impl_->GetOrBuildTableLocked(face_cp932, font_size, outline, shadow);
    return table.resolved_face_a;
}

void GdiFvpGlyphMeasurer::ClearCache() {
    std::lock_guard<std::mutex> lock(impl_->mutex_);
    impl_->ReleaseAllLocked();
}

FvpLayoutResult LayoutEnglishForFvpBox(std::string_view en_text,
                                       const FvpTextBoxMetrics& box,
                                       IFvpGlyphMeasurer& measurer) {
    FvpLayoutResult result{};

    const int left_margin = (std::max)(0, static_cast<int>(box.style.left_margin));
    const int right_margin = (std::max)(0, static_cast<int>(box.style.right_margin));
    int usable_w = box.buf_width - left_margin - right_margin;
    if (usable_w <= 0) {
        usable_w = (std::max)(kMinPositiveWidthPx, box.buf_width);
    }
    const int wrap_limit_w = (std::max)(kMinPositiveWidthPx, usable_w - kFvpHorizontalWrapGuardPx);

    const int orig_size = ClampFontSize(static_cast<int>(box.style.font_size));

    const bool is_main_adv_dialogue =
        (box.buf_width == kFvpDialogueBufWidthPx) &&
        (box.buf_height == kFvpDialogueBufHeightPx);
    const int safe_total_h =
        is_main_adv_dialogue
            ? kFvpDialogueSafeHeightPx
            : ((box.buf_height >= orig_size + kFvpGenericBottomGuardPx)
                   ? (box.buf_height - kFvpGenericBottomGuardPx)
                   : (std::max)(kMinPositiveWidthPx, box.buf_height));
    const int used_y = (std::max)(0, box.cursor_y);
    const int eff_h = (std::max)(kFvpMinFontSizePx, safe_total_h - used_y);
    const int initial_rel_x = (std::max)(0, box.cursor_x - left_margin);

    result.usable_width_px = usable_w;
    result.effective_height_px = eff_h;

    const ResolvedFontChoice font_choice = ResolveEnglishFontChoice(box);
    const std::vector<TextToken> tokens = TokenizeForFvp(en_text);

    if (tokens.empty()) {
        result.chosen_style = MakeNativeEnglishStyle(
            box.style, font_choice.font_id, box.style.line_space);
        result.fits_box = true;
        return result;
    }

    std::vector<FvpTextStyle> candidates;
    candidates.reserve(kEnglishStyleTierCount + 2u);

    // Preserve dramatic shout sizes (> 33 px) when the line fits; preserve
    // non-ruby UI sizes (nameplates, choices, save/load) when a single row fits.
    const bool is_dramatic_shout = (orig_size > kFvpStockDialogueFontSizePx);
    const bool is_non_ruby_surface = (box.style.ruby_mode == kFvpModeDisabled);
    if (is_dramatic_shout) {
        candidates.push_back(MakeNativeEnglishStyle(
            box.style, font_choice.font_id, kShoutMinLineSpacePx));
    } else if (is_non_ruby_surface) {
        candidates.push_back(MakeNativeEnglishStyle(
            box.style, font_choice.font_id, kMultiLineMinLineSpacePx));
    }

    for (const FvpStyleTier& tier : kEnglishStyleTiers) {
        if (static_cast<int>(tier.font_size) <= orig_size) {
            candidates.push_back(ApplyTierToStyle(box.style, font_choice.font_id, tier));
        }
    }

    if (candidates.empty()) {
        candidates.push_back(MakeNativeEnglishStyle(
            box.style, font_choice.font_id, kMultiLineMinLineSpacePx));
    }

    const std::size_t non_ruby_native_idx =
        (!is_dramatic_shout && is_non_ruby_surface && candidates.size() > 1u)
            ? 0u
            : candidates.size();

    WrapAttempt fallback_attempt{};
    FvpTextStyle fallback_style = candidates.back();

    for (std::size_t idx = 0u; idx < candidates.size(); ++idx) {
        const FvpTextStyle& candidate = candidates[idx];
        WrapAttempt attempt = WrapTokensForStyle(
            tokens,
            candidate,
            font_choice.face_cp932,
            wrap_limit_w,
            eff_h,
            initial_rel_x,
            measurer);

        // On non-ruby UI surfaces (nameplate/choices/save slots), keep the
        // original stock font size when it fits cleanly on 1 row; otherwise
        // prefer the balanced English tier ladder.
        const bool accept =
            (idx == non_ruby_native_idx)
                ? (attempt.fits && attempt.row_count <= 1)
                : attempt.fits;

        if (accept) {
            result.wrapped_cp932_text = std::move(attempt.wrapped_cp932);
            result.chosen_style = candidate;
            result.row_count = attempt.row_count;
            result.max_line_width_px = attempt.max_line_width_px;
            result.total_height_px = attempt.total_height_px;
            result.fits_box = true;
            return result;
        }

        fallback_attempt = std::move(attempt);
        fallback_style = candidate;
    }

    // Never truncate translated text even if an extreme synthetic surface
    // cannot fit the smallest floor tier.
    result.wrapped_cp932_text = std::move(fallback_attempt.wrapped_cp932);
    result.chosen_style = fallback_style;
    result.row_count = fallback_attempt.row_count;
    result.max_line_width_px = fallback_attempt.max_line_width_px;
    result.total_height_px = fallback_attempt.total_height_px;
    result.fits_box = false;
    return result;
}

}  // namespace translator_logic
