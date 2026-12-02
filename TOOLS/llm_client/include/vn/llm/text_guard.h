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

[[nodiscard]] std::string_view reject_reason_name(
    PreCacheRejectReason reason) noexcept;

// Invariant: `accepted == (reason == PreCacheRejectReason::None)`.
struct PreCacheVerdict {
    bool accepted = true;
    PreCacheRejectReason reason = PreCacheRejectReason::None;
    std::string detail;

    [[nodiscard]] explicit constexpr operator bool() const noexcept {
        return accepted;
    }

    [[nodiscard]] static PreCacheVerdict accept() noexcept {
        return PreCacheVerdict{true, PreCacheRejectReason::None, {}};
    }

    [[nodiscard]] static PreCacheVerdict reject(PreCacheRejectReason why,
                                                std::string diagnostic) {
        return PreCacheVerdict{false, why, std::move(diagnostic)};
    }
};

struct LeakedJapaneseOptions {
    bool allow_outer_corner_quotes = false;
    bool reject_fullwidth_ascii = true;
    bool allow_leading_fullwidth_space = false;
    bool allow_siglus_namae_macros = false;
    bool reject_malformed_utf8 = true;
};

struct GlossaryGuardRule {
    std::string_view jp;
    std::vector<std::string_view> canonical_en;
    std::vector<std::string_view> forbidden_drifts;
    std::vector<std::string_view> negative_jp_guards;
    bool is_person_name = true;
};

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
//     (`(TL:...)`, `[TL:...]`, `(T/N...)`, `(Note:...)`, `(lit. ...)`,
//     `(romaji:...)`) and unwhitelisted kinship/interjection romaji (`aniki`,
//     `onee-?(chan|san|sama)`, `onii-?(chan|san|sama)`, `nee-?(chan|san)`,
//     `nii-?(chan|san)`, `imouto`, `otouto`, `ojou-?sama`, `naruhodo`,
//     `yappari`, `sasuga`, `masaka`).
[[nodiscard]] PreCacheVerdict check_romaji_or_note_leak(
    std::string_view jp,
    std::string_view en,
    const std::vector<std::string_view>& allowed_romaji_tokens = {});

// Guard 2: Single-pass UTF-8 DFA scanner rejecting Hiragana (`U+3040..U+309F`),
// Katakana (`U+30A0..U+30FF`), Halfwidth Katakana (`U+FF66..U+FF9F`), CJK
// Unified/Ext-A/Ext-B..F/Compat (`U+4E00..U+9FFF`, `U+3400..U+4DBF`,
// `U+20000..U+2EBEF`, `U+F900..U+FAFF`), prolonged/iteration marks (`U+30FC`,
// `U+FF70`, `U+3005`, `U+309D..U+309E`, `U+30FD..U+30FE`), Fullwidth ASCII /
// punctuation (`U+FF01..U+FF65` unless opted out), CJK Symbols/Punctuation
// (`U+3000..U+303F`, allowing matched outer `「...」`/`『...』` when
// `allow_outer_corner_quotes == true`), and ill-formed UTF-8 byte sequences.
[[nodiscard]] bool has_leaked_japanese(
    std::string_view en,
    bool allow_outer_corner_quotes = false,
    bool reject_fullwidth_ascii = true) noexcept;

[[nodiscard]] bool has_leaked_japanese(
    std::string_view en,
    const LeakedJapaneseOptions& opts) noexcept;

// Guard 3: Proper-noun & surname anti-drift guard:
//   - 3A: Rejects whole-word matches of `rule.forbidden_drifts` when `jp`
//     contains `rule.jp` outside `rule.negative_jp_guards` (treating inline
//     `%N` / `\n` line-break prefixes before a word as word boundaries).
//   - 3B: Rejects missing `rule.canonical_en` on `!is_person_name` rules; on
//     `is_person_name` rules (`>= 2` JP codepoints, accepting English family
//     plurals `<Surname>s`/`<Surname>es`) where `canonical_en` is absent from
//     `en`, allows English pronouns/titles while rejecting non-clause-initial
//     unknown `[A-Z][a-z]{2,}` proper nouns.
[[nodiscard]] PreCacheVerdict check_glossary_drift(
    std::string_view jp,
    std::string_view en,
    const std::vector<GlossaryGuardRule>& rules,
    const std::vector<std::string_view>& extra_known_proper_nouns = {});

[[nodiscard]] PreCacheVerdict check_glossary_drift(
    std::string_view jp,
    std::string_view en,
    const GlossaryGuardRule* rules,
    std::size_t rule_count,
    const std::vector<std::string_view>& extra_known_proper_nouns = {});

// Guard 4: Verifies exact count parity of inline engine control tokens (`%N`,
// `%s`, `%d`, `$&`, `$str<digits>`, `[r]`, `[p]`, `[l]`, `[np]`, `\n`, `\@`,
// `＊Ａ`, `＊Ｂ`, `<N>`), balanced unescaped ASCII `"` quotes, and outer quote
// envelopes when `jp` is wrapped in `「...」` or `『...』`.
[[nodiscard]] PreCacheVerdict check_control_and_quote_parity(
    std::string_view jp,
    std::string_view en,
    const ControlQuoteParityOptions& opts = {});

// Unified $0 pre-cache guard evaluating empty/NUL/echo checks plus Guards 1-4.
[[nodiscard]] PreCacheVerdict check_pre_cache_line(
    std::string_view jp,
    std::string_view en,
    const PreCacheGuardOptions& opts = {});

}  // namespace vn::llm
