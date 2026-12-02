// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Flag-free (`m = 0`) UTF-8 decoding, Latin/typographic ASCII canonicalization,
// outer Markdown code-fence unwrapping, and shift-proof numbered-line opener
// parsing shared across VN_TRANSLATE pipelines (`vn_llm_core`, Level 1).
//
// Pure C++17 STL interface -- zero Boost, OpenSSL, or OS headers.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace vn::llm {

// Decodes one RFC 3629 UTF-8 scalar value starting at `index` in `text`.
//
// Preconditions:
//   - `index <= text.size()`.
// Postconditions:
//   - Returns `true`, writes the decoded scalar (`U+0000..U+10FFFF`, excluding
//     surrogates `U+D800..U+DFFF`) to `codepoint_out`, and advances `index`
//     past the 1-4 byte sequence iff a well-formed UTF-8 codepoint starts at
//     `index`.
//   - Returns `false` and leaves `index` and `codepoint_out` unchanged at end
//     of input or on ill-formed UTF-8 (lone continuation, overlong encoding,
//     UTF-16 surrogate, codepoint `> U+10FFFF`, or truncated multi-byte tail).
[[nodiscard]] bool try_decode_utf8_codepoint(std::string_view text,
                                             std::size_t& index,
                                             char32_t& codepoint_out) noexcept;

// Folds a single accented Latin-1 Supplement (`U+00C0..U+00FF` letters and
// ligatures `AE`/`ae`/`ss`, excluding `U+00D7` multiplication and `U+00F7`
// division) or Latin Extended-A (`U+0100..U+017F` macrons, breves, ogoneks,
// carons, acute/circumflex/tilde variants, dotless `i`, and `OE`/`oe`) scalar
// value into plain 7-bit ASCII and appends it to `out`.
//
// Postconditions:
//   - Returns `true` and appends 1-2 ASCII characters (`'A'..'Z'` / `'a'..'z'`)
//     to `out` when `cp` is a foldable Latin letter/ligature.
//   - Returns `false` and leaves `out` untouched for ASCII (`< 0x80`) and all
//     non-Latin/unmapped codepoints.
[[nodiscard]] bool append_folded_latin_diacritic(char32_t cp, std::string& out);

// Folds universal non-ASCII English typography shared across all VN pipelines
// into plain 7-bit ASCII and appends the replacement to `out`:
//   - Curly/angled/fullwidth single quotes (`U+2018..U+201B`, `U+2032`,
//     `U+2039`, `U+203A`, `U+FF07`) -> `'`
//   - Curly/guillemet/fullwidth double quotes (`U+00AB`, `U+00BB`,
//     `U+201C..U+201F`, `U+2033`, `U+FF02`) -> `"`
//   - En/em/horizontal/box/two-em/three-em dashes (`U+2013..U+2015`, `U+2500`,
//     `U+2501`, `U+2E3A`, `U+2E3B`) -> `"--"`
//   - Unicode hyphens & minus (`U+2010..U+2012`, `U+2212`) -> `'-'`
//   - Wave dash & fullwidth tilde (`U+301C`, `U+FF5E`) -> `'~'`
//   - Three-dot horizontal/midline ellipses (`U+2026`, `U+22EF`) -> `"..."`
//   - Non-breaking, typographic, & ideographic spaces (`U+00A0`, `U+1680`,
//     `U+2000..U+200A`, `U+202F`, `U+205F`, `U+3000`) -> `' '`
//   - Soft hyphen & zero-width format chars (`U+00AD`, `U+200B..U+200D`,
//     `U+2060`, `U+FEFF`) -> `""` (stripped; returns `true`)
//
// Engine-specific punctuation (`U+2025` two-dot leader, `「」`/`『』` corner
// brackets, `℃`/`℉`/`°`, bullets, fullwidth ASCII) intentionally returns
// `false` so each engine applies its own charset policy without mode flags.
[[nodiscard]] bool append_folded_common_typography(char32_t cp,
                                                   std::string& out);

// Strips an outer triple-backtick Markdown code fence (```` ``` ```` or
// ```` ```lang ```` with `[A-Za-z0-9_-\t\r ]*` info string) when `text` (after
// trimming outer ASCII + `U+00A0` + `U+3000` whitespace) begins with ```` ``` ````.
//
// Postconditions:
//   - Returns `text` unchanged when no valid opening fence header is present
//     (including single-line inline backticks like ```` ```code``` ````).
//   - Unwraps both closed fences and `MAX_TOKENS`-truncated unclosed fences;
//     returns an empty view if truncated inside the opening ```` ```lang ````
//     header line before any `'\n'`.
[[nodiscard]] std::string_view unwrap_markdown_code_fence(
    std::string_view text) noexcept;

enum class NumberedOpenerKind {
    ValidItem,
    BareOpenerOnly,
    MalformedOpener,
    Continuation,
};

struct ParsedNumberedOpener {
    NumberedOpenerKind kind = NumberedOpenerKind::Continuation;
    int number = 0;
    std::string body;
};

// Classifies a whitespace-trimmed physical response line as a numbered batch
// item opener or a wrapped continuation line:
//   - Accepts optional Markdown emphasis (`*1.*`, `**1.**`, up to 3 `'*'`),
//     ASCII (`0-9`) or fullwidth (`０-９`) digits in `1..INT_MAX` (`0` is
//     returned with `number == 0` so strict callers can reject `number < 1`),
//     and `.` / `)` / `:` / `．` / `）` / `：` delimiters.
//   - Rejects negative (`-1.`) and `> INT_MAX` (`2147483648.`) openers as
//     `MalformedOpener`.
//   - Treats bare integers (`"12"`), decimals (`"3.5"`), clock times
//     (`"10:30"`), and prose (`"20 minutes"`) as `Continuation`.
//   - Returns `BareOpenerOnly` when the opener has an empty post-delimiter body
//     (after trimming ASCII + `U+00A0` + `U+3000` whitespace).
[[nodiscard]] ParsedNumberedOpener parse_numbered_line_opener(
    std::string_view trimmed_line);

}  // namespace vn::llm
