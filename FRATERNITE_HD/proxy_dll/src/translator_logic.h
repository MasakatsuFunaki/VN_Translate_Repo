// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// Shared translation, segmentation, layout calibration, and stateful turn-tracking
// facade for the FRATERNITE_HD proxy DLL and test suites.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace translator_logic {

using TranslationMap = std::unordered_map<std::string, std::string>;

// Returns true iff `b` is a CP932 double-byte lead byte ([0x81..0x9F] or [0xE0..0xFC]).
// Pure, total over all uint8_t values [0x00..0xFF].
bool IsCp932LeadByte(unsigned char b) noexcept;

// Returns true iff CP932 2-byte pair `(a, b)` is a sentence-ending terminator:
// '。' (81 42), '？' (81 48), '！' (81 49), '」' (81 76), or '…' (81 63).
// Excludes chouon/wave-dash because they appear mid-word.
bool IsCp932Terminator(unsigned char a, unsigned char b) noexcept;

// Returns true iff `(a, b)` starts a new YSTB text unit:
// '「' (81 75), '　' (81 40), or ASCII '\n' (`a == '\n'`).
bool IsCp932EntryStart(unsigned char a, unsigned char b) noexcept;

// Unescapes `\r`, `\n`, `\t`, and `\\` sequences in `s` in place while stepping
// 2 bytes over every valid CP932 lead+trail pair so CP932 `0x5C` ('\') trail bytes
// (e.g. '―' 81 5C, 'ソ' 83 5C, '表' 95 5C, '噂' 89 5C) are preserved verbatim.
// Unknown `\x` escapes and trailing single `\` or truncated lead bytes at EOF are kept.
void UnescapeInPlace(std::string& s);

// Parses `<jp_cp932>\t<en_cp932>` lines from `data[0..len)` (LF or CRLF), unescaping
// each column via UnescapeInPlace and inserting into `out`.
// Preconditions: `len == 0` or `data != nullptr`.
// Postconditions: Skips malformed/tabless lines, empty keys/values, and semantic
// poison value `"(garbled data)"`. Overwrites duplicate keys with later rows and
// returns the number of accepted rows (>= 0).
int ParseTsvBuffer(const char* data, std::size_t len, TranslationMap& out);

// Atomically loads a CP932 TSV file from UTF-8 path `path` into `out`.
// Postconditions: On success (file exists, non-empty, >= 1 valid row), replaces
// `out` completely (clearing any stale keys from prior loads) and returns true.
// On failure, returns false and leaves `out` unmodified (strong rollback).
bool LoadTsvFile(const std::string& path, TranslationMap& out);

// Splits combined `SPEAKER「QUOTE」` entries in `map` where both JP and EN contain
// non-empty speaker prefixes before `「` (81 75) and end with `」` (81 76) into
// independent speaker and quote entries using `emplace` (never overwriting existing
// standalone keys such as homograph prose `"愛" -> "Love"`).
// Returns the number of newly inserted keys (>= 0).
int SplitSpeakerQuote(TranslationMap& map);

// Walks `buf3c[0..opcount)` YU-RIS text opcodes (`0x31` = 1-byte text, `0x32` = 2-byte
// CP932 text; all other opcodes skipped) and concatenates the corresponding bytes from
// `buf38[0..buf38_cap)`.
// Preconditions: If `!buf38 || !buf3c || opcount <= 0 || opcount > buf3c_cap`, returns `""`.
// Postconditions: Never reads past `buf38_cap` or `buf3c_cap`; stops cleanly if a
// trailing opcode exceeds `buf38_cap`.
std::string ReconstructJpFromBuffers(const char* buf38, std::size_t buf38_cap,
                                     const char* buf3c, std::size_t buf3c_cap,
                                     int opcount);

struct Segment {
    std::string jp;
    std::string en;
};

// Segments CP932 `msg` into ordered translated units by greedy longest-prefix lookup
// in 2-byte steps against `map`, gated so matches only commit at end-of-message,
// after a CP932 terminator, or immediately before an entry-start/terminator.
// Unmatched 2-byte glyphs are skipped without aborting subsequent matches.
std::vector<Segment> SegmentMessage(const std::string& msg,
                                    const TranslationMap& map);

// Counts complete 2-byte CP932 glyphs (`IsCp932LeadByte(s[i]) && i + 1 < s.size()`).
// Single-byte ASCII characters and trailing 1-byte truncated lead bytes contribute 0.
int CountCp932Glyphs(const std::string& s) noexcept;

// Converts a CP932 English string to printable ASCII (`0x20..0x7E`):
//   - Maps CP932 `0x81` punctuation pairs to ASCII equivalents:
//     `「`/`」`/`“`/`”` -> `"`, `‘`/`’` -> `'`, `。` -> `.`, `、` -> `,`,
//     `…` -> `"..."`, `‥` -> `".."`, `―` (81 5C) -> `"--"`, `－`/`‐` -> `'-'`,
//     `～` -> `'~'`, `！` -> `'!'`, `？` -> `'?'`, `　`/other `0x81` -> `' '`.
//   - Drops any non-`0x81` 2-byte CP932 characters cleanly without leaking trail bytes.
std::string FlattenEnToAscii(const std::string& en);

// Distributes `en` across `slots` fixed-width chunks of `chars_per_slot` ASCII chars,
// right-padding short chunks and remaining slots with `' '` and truncating at
// `slots * chars_per_slot`.
// Preconditions: If `slots <= 0 || chars_per_slot <= 0`, leaves `out` unchanged.
// Postconditions: When `slots > 0 && chars_per_slot > 0`, appends exact `slots`
// strings, each of length `chars_per_slot`.
void SpreadEnAcrossSlots(const std::string& en, int slots, int chars_per_slot,
                         std::vector<std::string>& out);

// Splits any combined `SPEAKER「QUOTE...` segment in `segs` into two independent
// segments `(speaker, quote)` using `map` lookups or quote-delimiter fallback.
void ResplitSpeakerQuote(std::vector<Segment>& segs,
                         const TranslationMap& map);

// Builds a per-CP932-glyph-slot render plan for `jp` at `chars_per_slot` width.
// Preconditions: If `chars_per_slot <= 0`, clears `chunks` and returns.
// Postconditions: When `chars_per_slot > 0`, `chunks.size() == CountCp932Glyphs(jp)`
// and every element has length `chars_per_slot` (hidden `／`-prefixed segments blanked).
void BuildRenderPlan(const std::string& jp, const TranslationMap& map,
                     int chars_per_slot,
                     std::vector<std::string>& chunks);

struct OverflowedSegment {
    std::string seg_jp;
    std::string seg_en;
    int         slots_available = 0;
    int         chars_needed    = 0;
};

// Returns all non-hidden segments whose flattened ASCII length exceeds their extended
// slot budget at `chars_per_slot` when the tight pack plan does not fit.
// Preconditions: If `chars_per_slot <= 0`, returns empty vector.
// Postconditions: Empty return means every segment fits without truncation.
std::vector<OverflowedSegment>
DetectOverflows(const std::string& jp, const TranslationMap& map,
                int chars_per_slot);

// Returns the smallest `cps` in `[min_cps, max_cps]` where `DetectOverflows(jp, map, cps)`
// is empty, or `max_cps` if even `max_cps` overflows (`min_cps` when `max_cps < min_cps`).
int ComputeAutoFitCharsPerSlot(const std::string& jp,
                               const TranslationMap& map,
                               int min_cps, int max_cps);

struct PlacedSeg {
    std::size_t seg_idx  = 0u;
    std::string en;
    std::size_t place_at = 0u;
    std::size_t en_slots = 0u;
};

// Computes tight left-packed slot placements for visible segments, breaking pack
// between a known speaker segment (`seg 0`) and an opening `「` quote (`seg 1`).
// Preconditions: If `chars_per_slot <= 0`, returns empty vector.
std::vector<PlacedSeg>
ComputePackPlan(const std::string& jp, const TranslationMap& map,
                int chars_per_slot);

struct EnglishLine {
    bool        valid         = false;
    std::string speaker;
    std::string body;
    int         speaker_slots = 0;
};

// Reconstructs full speaker + collapsed-whitespace ASCII English body for the overlay
// (including `／`-prefixed dialogue/speaker variants emitted by 02_build_tsv).
// Postconditions: `valid == true` iff at least one translated body segment produced
// non-empty ASCII text.
EnglishLine ReconstructEnglish(const std::string& jp, const TranslationMap& map);

// ── Calibrated Overlay Box Geometry & Dynamic Font Fitting ─────────────

struct OverlayBoxMetrics {
    int speaker_left   = 0;
    int speaker_top    = 0;
    int speaker_right  = 0;
    int speaker_bottom = 0;
    int body_left      = 0;
    int body_top       = 0;
    int body_right     = 0;
    int body_bottom    = 0;
    int base_font_px   = 12;
    int min_font_px    = 12;
};

// Computes calibrated speaker and dialogue-body pixel rectangles and `[min_font_px, base_font_px]`
// font em-height bounds for client dimensions `(client_w, client_h)` (clamped >= 0, native `1728x1080`):
//   - Horizontal span (speaker & body): `[int(0.18 * W), int(0.84 * W)]`
//   - Speaker vertical span: `[int(0.725 * H), int(0.78 * H)]`
//   - Body vertical span: `[int(0.78 * H), int(0.97 * H)]`
//   - `base_font_px = clamp(int(0.032 * H + 0.5), 12, 72)`, `min_font_px = 12`.
OverlayBoxMetrics ComputeOverlayBoxMetrics(int client_w, int client_h) noexcept;

// Converts a CP932 byte string to UTF-16 via explicit code page 932 (`MultiByteToWideChar(932, ...)`).
std::wstring Cp932ToWideString(std::string_view cp932);

// RAII bank of Segoe UI Bold `HFONT`s indexed by pixel em-height `[12..72]` supporting
// zero-churn per-line dynamic font-size shrink (`DrawTextW(DT_CALCRECT)`).
class OverlayFontBank {
public:
    static constexpr int kMinFontPx = 12;
    static constexpr int kMaxFontPx = 72;

    OverlayFontBank();
    ~OverlayFontBank();

    OverlayFontBank(const OverlayFontBank&) = delete;
    OverlayFontBank& operator=(const OverlayFontBank&) = delete;
    OverlayFontBank(OverlayFontBank&&) noexcept;
    OverlayFontBank& operator=(OverlayFontBank&&) noexcept;

    // Releases all cached GDI HFONT handles (must be called before module unload or in dtor).
    void Clear() noexcept;

    // Returns a cached Segoe UI Bold HFONT for clamped `em_height_px` in `[12..72]`.
    HFONT GetFont(int em_height_px) noexcept;

    // Finds the largest integer pixel em-height in `[metrics.min_font_px, metrics.base_font_px]`
    // whose wrapped `DrawTextW(DT_CALCRECT)` height fits within `[body_top, body_bottom]`.
    // Writes the resulting wrapped pixel height to `*out_measured_height_px` when non-null.
    int FitBodyFontPx(HDC measure_dc,
                      std::wstring_view body_wide,
                      int client_w,
                      int client_h,
                      int* out_measured_height_px = nullptr) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ── Stateful Runtime Component Facade (PIMPL-insulated) ────────────────

struct GlyphDecision {
    bool                     is_new_message         = false;
    bool                     has_translation        = false;
    std::uint32_t            message_hash           = 0u;
    int                      slot_index             = 0;
    int                      total_slots            = 0;
    int                      chars_per_slot         = 4;
    int                      speaker_slots          = 0;
    std::size_t              blank_width            = 0u;
    std::string              reconstructed_jp;
    std::string              speaker_en;
    std::string              body_en;
    std::vector<std::string> plan_chunks;
    // Diagnostic summary for the message that just finished when `is_new_message` transitions:
    bool                     prev_had_message       = false;
    bool                     prev_had_translation   = false;
    int                      prev_max_slot_index    = -1;
    int                      prev_total_slots       = 0;
    int                      prev_oor_glyphs        = 0;
};

struct SessionStats {
    int loaded_entries       = 0;
    int speaker_quote_splits = 0;
    int plan_builds          = 0;
    int plan_misses          = 0;
    int glyph_substitutions  = 0;
    int out_of_range_glyphs  = 0;
};

// Encapsulates TSV table ownership, speaker/quote splitting, per-message FNV-1a turn
// tracking, 4-pass glyph slot indexing, render-plan construction, and overlay English
// reconstruction behind a PIMPL boundary.
class TranslationSession {
public:
    static constexpr int kDefaultPassesPerGlyph  = 4;
    static constexpr int kDefaultMinCharsPerSlot = 4;
    static constexpr int kDefaultMaxCharsPerSlot = 7;

    explicit TranslationSession(
        int passes_per_glyph = kDefaultPassesPerGlyph,
        int min_chars_per_slot = kDefaultMinCharsPerSlot,
        int max_chars_per_slot = kDefaultMaxCharsPerSlot);
    ~TranslationSession();

    TranslationSession(const TranslationSession&) = delete;
    TranslationSession& operator=(const TranslationSession&) = delete;
    TranslationSession(TranslationSession&&) noexcept;
    TranslationSession& operator=(TranslationSession&&) noexcept;

    // Atomically loads or reloads a CP932 TSV file or memory buffer, replacing any
    // previous table and resetting active turn state. On failure, returns false and
    // preserves any previously loaded table intact.
    bool LoadTsvFile(const std::string& utf8_path);
    bool LoadTsvBuffer(const char* data, std::size_t len);

    // Clears all loaded translations and resets active turn state and statistics.
    void Clear() noexcept;

    // Resets only the active message hash and per-glyph call counters.
    void ResetTurnState() noexcept;

    bool IsLoaded() const noexcept;
    std::size_t EntryCount() const noexcept;
    SessionStats GetStats() const noexcept;

    // Evaluates one 2-byte CP932 TextOutA glyph call against snapshotted
    // `buf38[0..msg_len)` and `buf3c[0..opc_len)` YU-RIS state buffers.
    GlyphDecision OnCp932Glyph(const char* buf38, std::size_t msg_len,
                               const char* buf3c, std::size_t opc_len);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace translator_logic
