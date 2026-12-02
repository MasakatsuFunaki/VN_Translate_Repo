// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// @PURPOSE: Provide OS-independent TSV parsing, CP932 lookup key normalization,
//           and 58-column word-wrap utilities for the FAVORITE proxy DLL.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

namespace translator_logic {

using TranslationMap = std::unordered_map<std::string, std::string>;

inline constexpr std::size_t kDefaultFvpColumnGridWidth = 58u;
inline constexpr unsigned int kRequiredJapaneseCodePage = 932u;
inline constexpr char kContextKeySeparator = '\x1F';

// Idempotent 2-slot normalized CP932 dialogue predecessor ring:
//   - Advances `(prev_before_cur, cur) <- (cur, norm_key)` ONLY when `norm_key`
//     is non-empty, non-asset (`_` prefix or `/` path), contains no
//     `kContextKeySeparator`, and `norm_key != cur`.
//   - Repeated per-frame or Alt-Tab redraws of the active line (`norm_key == cur`)
//     reuse `prev_before_cur` without shifting state.
struct DialogueContextRing {
    std::string prev_before_cur;
    std::string cur;

    std::string_view ObserveMainDialogueTurn(std::string_view norm_key);

    void Reset() noexcept {
        prev_before_cur.clear();
        cur.clear();
    }
};

// True iff the host Windows ANSI code page is Japanese Shift-JIS (CP932),
// which Sakura.exe requires for RT_STRING save paths, GDI font enumeration,
// and CRT MBCS lead-byte classification.
bool IsSupportedHostCodePage(unsigned int acp) noexcept;

// Format a plain-English user-facing error message naming the detected ANSI
// code page and the two supported remediation options (Locale Emulator or
// Windows Japanese System Locale).
std::wstring FormatUnsupportedCodePageMessage(unsigned int acp);

// Undo TSV escape sequences (\r, \n, \t, \\) in-place on a UTF-8 string.
void UnescapeInPlace(std::string& s);

// Parse a UTF-8 TSV buffer in memory into a translation map.
// Format per line: "<jp>\t<en>\n" (or \r\n). Skips a leading UTF-8 BOM
// (EF BB BF) if present, unescapes both fields, and drops empty entries.
// Returns the number of entries inserted; `out` is appended to, not cleared.
int ParseTsvBuffer(const char* data, std::size_t len, TranslationMap& out);

// Open a UTF-8 file by UTF-8 path, read its contents, and call ParseTsvBuffer.
// Returns true iff the file was opened and at least one entry was parsed.
bool LoadTsvFile(const std::string& path, TranslationMap& out);

// Strictly convert a UTF-8 string to CP932 (Shift-JIS).
// Rejects invalid UTF-8 (MB_ERR_INVALID_CHARS) and any character that cannot be
// represented in CP932 without best-fit substitution (WC_NO_BEST_FIT_CHARS).
// Empty input clears `out` and returns true; on failure clears `out` and
// returns false.
bool Utf8ToCp932Strict(std::string_view utf8, std::string& out);

// Compare two NUL-terminated CP932 strings using Japanese (ja-JP, LCID 0x0411)
// collation, independent of the host process ACP and user default locale.
// Preserves Windows ja-JP word-sort order for both Japanese and ASCII strings
// (e.g., `line_c` < `line2_a`, `staff_frame2` < `staff1`, `私` < `制`).
// Null-pointer contract matches Win32 lstrcmpA/lstrcmpiA:
//   - a == b (including both nullptr) -> 0
//   - a == nullptr, b != nullptr      -> -1
//   - a != nullptr, b == nullptr      -> +1
// Returns < 0 if a < b, 0 if a == b, > 0 if a > b.
int CompareCp932JaJp(const char* a, const char* b, bool ignore_case) noexcept;

// Find the translation for `src` in `map`. Returns nullptr if no hit.
const std::string* FindTranslation(const TranslationMap& map,
                                   const std::string& src);

// Build `<prev_norm>\x1F<cur_norm>` when both normalized CP932 keys are
// non-empty; returns empty string otherwise.
std::string MakeCompositeLookupKey(std::string_view prev_norm,
                                   std::string_view cur_norm);

// Resolve a runtime CP932 string against `map` with predecessor disambiguation:
//   1. When both `prev_norm` and `cur_norm` are non-empty, probes the composite
//      homograph key `<prev_norm>\x1F<cur_norm>` first.
//   2. Falls back to exact `raw_src`.
//   3. When `cur_norm` is non-empty and differs from `raw_src`, falls back to
//      `cur_norm`.
// Populates optional hit-kind flags (`out_was_context_hit`, `out_was_norm_hit`).
const std::string* FindTranslationContextual(
    const TranslationMap& map,
    std::string_view prev_norm,
    const std::string& raw_src,
    std::string_view cur_norm,
    bool* out_was_context_hit = nullptr,
    bool* out_was_norm_hit = nullptr);

// Normalize a runtime CP932 lookup key by tokenizing forward along CP932
// character boundaries, stripping leading and trailing ASCII and fullwidth
// whitespace (0x81 0x40), unwrapping one outer pair of corner brackets
// (「...」 0x81 0x75..0x81 0x76 or 『...』 0x81 0x77..0x81 0x78), and
// re-stripping inner leading/trailing whitespace.
std::string NormalizeCp932LookupKey(const char* src, std::size_t len);

// Pad each fixed-column row with ASCII spaces before any word that would cross
// `max_cols` so FVP's fixed-column glyph layout wraps on word boundaries.
std::string WrapAsciiToColumnGrid(
    const std::string& text,
    std::size_t max_cols = kDefaultFvpColumnGridWidth);

}  // namespace translator_logic
