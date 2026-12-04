// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Deterministic $0 pre-cache translation guards shared across VN_TRANSLATE
// pipelines (`vn_llm_core`, Level 1):
//   1. Untagged romaji pronouns, `鉱`-exempt JP-gated `ore`, kinship/notes
//   2. Single-pass 6-block Japanese script & CJK/fullwidth punctuation scanner
//   3. Cast/terminology proper-noun & surname anti-drift guard
//   4. Inline engine control-token, quote-balance, and outer-envelope parity
//
// Pure C++17 STL interface -- zero Boost, OpenSSL, or OS headers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vn::llm {

enum class PreCacheRejectReason {
    None = 0,
    EmptyTranslation,
    EmbeddedNullByte,
    UntranslatedEcho,
    LeakedJapanese,
    RomajiPronoun,
    RomajiOreHomograph,
    RomajiKinshipOrInterjection,
    TranslatorNote,
    GlossaryForbiddenDrift,
    GlossaryMissingCanonical,
    GlossaryUnknownAlias,
    ControlTokenMismatch,
    UnbalancedQuotes,
    OuterQuoteEnvelopeMismatch,
};

// Returns the exact PascalCase enumerator name for each of the 15 defined
// `PreCacheRejectReason` values, or `"Unknown"` for any out-of-range integer.
[[nodiscard]] std::string_view reject_reason_name(
    PreCacheRejectReason reason) noexcept;

// Verdict returned by pre-cache guards.
// Invariant: `accepted == (reason == PreCacheRejectReason::None)`; `detail` is
// empty on `accept()` and carries a human-readable diagnostic on `reject()`.
struct PreCacheVerdict {
    bool accepted = true;
    PreCacheRejectReason reason = PreCacheRejectReason::None;
    std::string detail;

    // Returns `accepted` (`true` iff `reason == PreCacheRejectReason::None`).
    [[nodiscard]] explicit constexpr operator bool() const noexcept {
        return accepted;
    }

    // Postcondition: `accepted == true`, `reason == None`, `detail.empty()`.
    [[nodiscard]] static PreCacheVerdict accept() noexcept {
        return PreCacheVerdict{true, PreCacheRejectReason::None, {}};
    }

    // REQUIRES: `why != PreCacheRejectReason::None`.
    // Postcondition: `accepted == false`, `reason == why`.
    [[nodiscard]] static PreCacheVerdict reject(PreCacheRejectReason why,
                                                std::string diagnostic) {
        return PreCacheVerdict{false, why, std::move(diagnostic)};
    }
};

// Configuration for Guard 2 (`has_leaked_japanese` UTF-8 codepoint & byte scan):
//   - `allow_outer_corner_quotes`: When `true`, strips one matched outer
//     `「...」` or `『...』` envelope (after trimming outer ASCII whitespace)
//     before scanning; unclosed or interior corner brackets are still rejected.
//   - `reject_fullwidth_ascii`: When `true`, rejects fullwidth ASCII and CJK
//     halfwidth punctuation (`U+FF01..U+FF65`); when `false`, permits
//     `U+FF01..U+FF65` while still rejecting halfwidth Katakana
//     (`U+FF66..U+FF9F`, including `U+FF70`).
//   - `allow_leading_fullwidth_space`: When `true`, strips leading ideographic
//     spaces (`U+3000`, `"\xE3\x80\x80"`) at the start of `en` before outer
//     corner-quote stripping and scanning; interior or trailing `U+3000`
//     codepoints are still rejected.
//   - `allow_siglus_namae_macros`: When `true`, skips literal SiglusEngine
//     speaker-name macros `＊Ａ` (`"\xEF\xBC\x8A\xEF\xBC\xA1"`) and `＊Ｂ`
//     (`"\xEF\xBC\x8A\xEF\xBC\xA2"`) at UTF-8 codepoint boundaries even when
//     `reject_fullwidth_ascii == true`; any other fullwidth characters (such
//     as `＊Ｃ`) remain subject to `reject_fullwidth_ascii`.
//   - `reject_malformed_utf8`: When `true`, returns `true` (leaked/invalid) on
//     any ill-formed or truncated UTF-8 byte sequence; when `false`, resets the
//     UTF-8 decoder after each ill-formed sequence and continues scanning
//     subsequent valid codepoints.
struct LeakedJapaneseOptions {
    bool allow_outer_corner_quotes = false;
    bool reject_fullwidth_ascii = true;
    bool allow_leading_fullwidth_space = false;
    bool allow_siglus_namae_macros = false;
    bool reject_malformed_utf8 = true;
};

// Rule descriptor for Guard 3 (`check_glossary_drift`):
//   - `jp`: Source Japanese proper noun or term triggering this rule.
//   - `canonical_en`: Allowed canonical English spellings.
//   - `forbidden_drifts`: Whole-word English spellings rejected whenever `jp`
//     is active.
//   - `negative_jp_guards`: Superstrings covering `jp` (e.g. `"丁寧"` for `"寧"`)
//     or disjoint co-occurring tokens (e.g. `"十夜"` for `"遠矢"`) that suppress
//     this rule when matched in source `jp`.
//   - `is_person_name`: `true` for character names (permits pronouns/titles and
//     `<Surname>s`/`<Surname>es` plurals); `false` for places/organizations
//     requiring at least one `canonical_en` match.
struct GlossaryGuardRule {
    std::string_view jp;
    std::vector<std::string_view> canonical_en;
    std::vector<std::string_view> forbidden_drifts;
    std::vector<std::string_view> negative_jp_guards;
    bool is_person_name = true;
};

// Feature toggles for Guard 4 (`check_control_and_quote_parity`).
struct ControlQuoteParityOptions {
    bool check_percent_tokens = true;
    bool check_dollar_tokens = true;
    bool check_bracket_tags = true;
    bool check_newline_parity = true;
    bool check_backslash_at = true;
    bool check_siglus_namae = true;
    bool check_angle_n_token = true;
    bool check_balanced_ascii_quotes = true;
    bool require_outer_quotes_when_jp_bracketed = true;
    bool allow_outer_corner_quotes = false;
};

// Aggregated options for `check_pre_cache_line` across Guards 1-4:
//   - `allowed_romaji_tokens`: Forwarded to Guard 1 (`check_romaji_or_note_leak`)
//     as case-insensitive (and hyphen-agnostic for kinship terms) exemptions.
//   - `glossary_rules`, `known_proper_nouns`: Forwarded to Guard 3
//     (`check_glossary_drift`) as active rules and extra known proper-noun roots.
//   - `parity`: Forwarded to Guard 4 (`check_control_and_quote_parity`); when
//     `parity.check_siglus_namae == true` and `jp` contains `＊Ａ` or `＊Ｂ`,
//     Guard 2 also enables `LeakedJapaneseOptions::allow_siglus_namae_macros`.
//   - `allow_outer_corner_quotes`: Combined (`opts.allow_outer_corner_quotes ||
//     opts.parity.allow_outer_corner_quotes`) and forwarded to both Guard 2 and
//     Guard 4 so matched outer corner quotes pass both checks consistently.
//   - `reject_fullwidth_ascii`: Forwarded to Guard 2 (`reject_malformed_utf8`
//     is always enforced as `true` inside `check_pre_cache_line`).
//   - `allow_leading_fullwidth_space`: Forwarded to Guard 2 iff `jp` itself
//     begins with `U+3000` (`"\xE3\x80\x80"`).
struct PreCacheGuardOptions {
    std::vector<std::string_view> allowed_romaji_tokens;
    std::vector<GlossaryGuardRule> glossary_rules;
    std::vector<std::string_view> known_proper_nouns;
    ControlQuoteParityOptions parity;
    bool allow_outer_corner_quotes = false;
    bool reject_fullwidth_ascii = true;
    bool allow_leading_fullwidth_space = false;
};

// Guard 1: Case-insensitive ASCII word-boundary scanner (`!is_ascii_alnum` on
// both sides; hyphen-aware for `onee-chan` / `onii-chan` / `ojou-sama` etc.):
//   - 1A: Rejects unconditional pronouns (`boku`, `watashi`, `watakushi`,
//     `atashi`, `atai`, `washi`, `oira`, `uchi`, `sessha`, `wagahai`, `omae`,
//     `kisama`, `temee`, `aitsu`, `koitsu`, `soitsu`) unless literal ASCII
//     token appears in `jp`, `jp` contains `"ローマ字"`, or token is in
//     `allowed_romaji_tokens`.
//   - 1B: Rejects `\bore\b` iff (`jp` contains `"俺"`/`"オレ"`/`"おれ"` OR
//     `"Ore"` appears capitalized after non-sentence-opening text OR `"ore's"`)
//     AND `jp` does NOT contain mineral kanji `"鉱"`.
//   - 1C: Rejects parenthetical/bracketed translator or romaji notes
//     (`(TL:...)`, `[TL:...]`, `(TL note...)`, `(T/N...)`, `(Note:...)`,
//     `(lit. ...)`, `(romaji:...)`) and unwhitelisted kinship/interjection
//     romaji (`aniki`, `onee-?(chan|san|sama)`, `onii-?(chan|san|sama)`,
//     `nee-?(chan|san)`, `nii-?(chan|san)`, `imouto`, `otouto`, `ojou-?sama`,
//     `naruhodo`, `yappari`, `sasuga`, `masaka`).
[[nodiscard]] PreCacheVerdict check_romaji_or_note_leak(
    std::string_view jp,
    std::string_view en,
    const std::vector<std::string_view>& allowed_romaji_tokens = {});

// Guard 2: Single-pass UTF-8 DFA scanner rejecting Hiragana (`U+3040..U+309F`),
// Katakana (`U+30A0..U+30FF`, `U+31F0..U+31FF`), Halfwidth Katakana
// (`U+FF66..U+FF9F`), CJK Unified/Ext-A/Ext-B..F/Compat (`U+4E00..U+9FFF`,
// `U+3400..U+4DBF`, `U+20000..U+2EBEF`, `U+F900..U+FAFF`), prolonged/iteration
// marks (`U+30FC`, `U+FF70`, `U+3005`, `U+309D..U+309E`, `U+30FD..U+30FE`),
// Fullwidth ASCII / punctuation (`U+FF01..U+FF65` when
// `reject_fullwidth_ascii == true`), CJK Symbols/Punctuation (`U+3000..U+303F`),
// and ill-formed UTF-8 byte sequences (when `reject_malformed_utf8 == true`).
//
// Convenience overload delegating to `has_leaked_japanese(en, opts)` with
// `allow_leading_fullwidth_space = false`, `allow_siglus_namae_macros = false`,
// and `reject_malformed_utf8 = true`.
[[nodiscard]] bool has_leaked_japanese(
    std::string_view en,
    bool allow_outer_corner_quotes = false,
    bool reject_fullwidth_ascii = true) noexcept;

// Full-options Guard 2 overload honoring all five `LeakedJapaneseOptions` flags
// (`allow_leading_fullwidth_space` applied first, then `allow_outer_corner_quotes`
// on ASCII-trimmed bounds, then codepoint-boundary `allow_siglus_namae_macros`,
// `reject_fullwidth_ascii`, and `reject_malformed_utf8`).
// Postcondition: returns `true` iff any non-exempt Japanese/CJK/fullwidth
// codepoint or rejected malformed UTF-8 sequence occurs in `en`.
[[nodiscard]] bool has_leaked_japanese(
    std::string_view en,
    const LeakedJapaneseOptions& opts) noexcept;

// Guard 3: Proper-noun & surname anti-drift guard:
//   - 3A: Rejects whole-word matches of `rule.forbidden_drifts` when `jp`
//     contains `rule.jp` outside `rule.negative_jp_guards` (treating inline
//     `%N`, `\n`, and `\r` line-break prefixes before a word as word boundaries).
//   - 3B: Rejects missing `rule.canonical_en` on `!is_person_name` rules; on
//     `is_person_name` rules (`>= 2` JP codepoints, accepting English family
//     plurals `<Surname>s`/`<Surname>es` and tail-letter elongations) where
//     `canonical_en` is absent from `en`, allows English pronouns/titles while
//     rejecting non-clause-initial unknown `[A-Z][a-z]{2,}` proper nouns not
//     present in any `rules[i].canonical_en` or `extra_known_proper_nouns`.
[[nodiscard]] PreCacheVerdict check_glossary_drift(
    std::string_view jp,
    std::string_view en,
    const std::vector<GlossaryGuardRule>& rules,
    const std::vector<std::string_view>& extra_known_proper_nouns = {});

// Pointer+count Guard 3 overload for contiguous `GlossaryGuardRule` spans.
// Precondition: Either `rules == nullptr || rule_count == 0` (in which case
// `PreCacheVerdict::accept()` is returned immediately without dereferencing
// `rules`), or `[rules, rules + rule_count)` is a valid readable range.
// Alphabetic words in `extra_known_proper_nouns` register additional known
// proper-noun roots (including hyphenated honorific compounds such as
// `"Tanaka-san"` when `"Tanaka"` is listed) for Guard 3B's unknown-alias check.
[[nodiscard]] PreCacheVerdict check_glossary_drift(
    std::string_view jp,
    std::string_view en,
    const GlossaryGuardRule* rules,
    std::size_t rule_count,
    const std::vector<std::string_view>& extra_known_proper_nouns = {});

// Guard 4: Verifies exact count parity of inline engine control tokens (`%N`,
// `%s`, `%d`, `$&`, `$str<digits>` multiset, `[r]`, `[p]`, `[l]`, `[np]`, raw
// `'\n'` and unescaped 2-char `\n` tracked separately, unescaped `\@`, `＊Ａ`,
// `＊Ｂ`, `<N>`, ignoring escaped `\\n` and `\\@`), balanced unescaped ASCII `"`
// quotes whenever `jp`'s own quotation delimiters (`「`/`」`, `『`/`』`, `“`/`”`,
// `〝`/`〟`/`〞`, unescaped `"`) are balanced (allowing multi-textbox split quotes
// when `jp` itself has an unclosed/unopened quote), and outer quote envelopes
// when `jp` is wrapped in `「...」` (requiring `"..."`, or `「...」` when
// `allow_outer_corner_quotes == true`) or `『...』` (requiring `"..."` or
// `'...'`, or `『...』`/`「...」` when `allow_outer_corner_quotes == true`).
[[nodiscard]] PreCacheVerdict check_control_and_quote_parity(
    std::string_view jp,
    std::string_view en,
    const ControlQuoteParityOptions& opts = {});

// Unified $0 pre-cache guard evaluating embedded-NUL (`EmbeddedNullByte`),
// empty/whitespace (`EmptyTranslation`), verbatim JP echo (`UntranslatedEcho`),
// and Guards 2 (`LeakedJapanese`), 1 (`Romaji*` / `TranslatorNote`),
// 3 (`Glossary*`), and 4 (`ControlTokenMismatch` / `*Quote*`) in order.
[[nodiscard]] PreCacheVerdict check_pre_cache_line(
    std::string_view jp,
    std::string_view en,
    const PreCacheGuardOptions& opts = {});

}  // namespace vn::llm
