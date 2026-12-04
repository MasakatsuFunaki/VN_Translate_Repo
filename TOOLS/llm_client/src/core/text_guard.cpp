// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "vn/llm/text_guard.h"

#include "core/ascii_text.h"
#include "core/utf8_dfa.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace vn::llm {
namespace {

constexpr int kHexFormattingBufferSize = 16;

constexpr char32_t kCjkSymbolsFirst = 0x3000;
constexpr char32_t kKatakanaLast = 0x30FF;
constexpr char32_t kKatakanaPhoneticExtFirst = 0x31F0;
constexpr char32_t kKatakanaPhoneticExtLast = 0x31FF;
constexpr char32_t kCjkExtAFirst = 0x3400;
constexpr char32_t kCjkExtALast = 0x4DBF;
constexpr char32_t kCjkUnifiedFirst = 0x4E00;
constexpr char32_t kCjkUnifiedLast = 0x9FFF;
constexpr char32_t kCjkCompatIdeographsFirst = 0xF900;
constexpr char32_t kCjkCompatIdeographsLast = 0xFAFF;
constexpr char32_t kFullwidthAsciiFirst = 0xFF01;
constexpr char32_t kHalfwidthKatakanaFirst = 0xFF66;
constexpr char32_t kHalfwidthKatakanaLast = 0xFF9F;
constexpr char32_t kCjkExtBFirst = 0x20000;
constexpr char32_t kCjkExtFLast = 0x2EBEF;

constexpr std::string_view kFullwidthSpaceUtf8 = "\xE3\x80\x80";
constexpr std::string_view kCornerQuoteSingleOpen = "\xE3\x80\x8C";
constexpr std::string_view kCornerQuoteSingleClose = "\xE3\x80\x8D";
constexpr std::string_view kCornerQuoteDoubleOpen = "\xE3\x80\x8E";
constexpr std::string_view kCornerQuoteDoubleClose = "\xE3\x80\x8F";
constexpr std::string_view kCurlyDoubleQuoteOpen = "\xE2\x80\x9C";
constexpr std::string_view kCurlyDoubleQuoteClose = "\xE2\x80\x9D";
constexpr std::string_view kDoublePrimeQuoteOpen = "\xE3\x80\x9D";
constexpr std::string_view kDoublePrimeQuoteClose1 = "\xE3\x80\x9E";
constexpr std::string_view kDoublePrimeQuoteClose2 = "\xE3\x80\x9F";
constexpr std::string_view kSiglusNamaeA = "\xEF\xBC\x8A\xEF\xBC\xA1";
constexpr std::string_view kSiglusNamaeB = "\xEF\xBC\x8A\xEF\xBC\xA2";
constexpr std::string_view kMetalinguisticRomajiJp = "ローマ字";
constexpr std::string_view kMineralKouKanji = "鉱";
constexpr std::string_view kOreKanji = "俺";
constexpr std::string_view kOreKatakana = "オレ";
constexpr std::string_view kOreHiragana = "おれ";

constexpr std::size_t kMinPersonNameGuardCodepoints = 2U;
constexpr std::size_t kMinUnknownProperNounLength = 3U;
constexpr std::size_t kDoubleHyphenLength = 2U;
constexpr std::size_t kPossessiveSuffixLength = 2U;
constexpr std::size_t kFourCharControlTokenLength = 4U;

constexpr std::array<std::string_view, 16> kUnconditionalRomajiPronouns = {
    "boku",    "watashi", "watakushi", "atashi", "atai",  "washi",
    "oira",    "uchi",    "sessha",    "wagahai","omae",  "kisama",
    "temee",   "aitsu",   "koitsu",    "soitsu",
};

// Canonical kinship/honorific & interjection lexicon: entries containing `'-'`
// match both hyphenated compounds (`onii-chan`) and unhyphenated forms
// (`oniichan`) via `equals_romaji_ci_hyphen_agnostic`.
constexpr std::array<std::string_view, 18> kBannedKinshipAndInterjections = {
    "onee-chan", "onee-san", "onee-sama",
    "onii-chan", "onii-san", "onii-sama",
    "nee-chan",  "nee-san",
    "nii-chan",  "nii-san",
    "ojou-sama", "aniki",    "imouto",   "otouto",
    "naruhodo",  "yappari",  "sasuga",   "masaka",
};

constexpr std::array<std::string_view, 9> kTranslatorNotePrefixes = {
    "tl:",
    "tl/",
    "tl note",
    "t/n",
    "tn:",
    "note:",
    "lit.",
    "lit:",
    "romaji:",
};

constexpr std::array<std::string_view, 107> kStandardEnglishCapitalizedWords = {
    "Monday",      "Tuesday",     "Wednesday",   "Thursday",    "Friday",
    "Saturday",    "Sunday",      "January",     "February",    "March",
    "April",       "May",         "June",        "July",        "August",
    "September",   "October",     "November",    "December",    "God",
    "Lord",        "Christ",      "Jesus",       "Heaven",      "Hell",
    "Mr",          "Mrs",         "Ms",          "Miss",        "Dr",
    "Prof",        "Professor",   "Sir",         "Madam",       "Lady",
    "Saint",       "Senpai",      "Sensei",      "Sama",        "San",
    "Kun",         "Chan",        "Dono",        "Mom",         "Mother",
    "Dad",         "Father",      "Grandma",     "Grandmother", "Grandpa",
    "Grandfather", "Aunt",        "Uncle",       "Brother",     "Sister",
    "President",   "Captain",     "Coach",       "Principal",   "Chairman",
    "Master",      "Mistress",    "Nurse",       "Doctor",      "Officer",
    "Cadet",       "Detective",   "Inspector",   "Christmas",   "Easter",
    "Halloween",   "Valentine",   "Japan",       "Japanese",    "English",
    "Tokyo",       "French",      "France",      "German",      "Germany",
    "Latin",       "Europe",      "European",    "Western",     "Chinese",
    "America",     "American",    "New",         "Year",        "Eve",
    "Golden",      "Week",        "White",       "Day",         "Mount",
    "Shinto",      "Buddha",      "Yen",         "Internet",    "Earth",
    "Sun",         "Moon",        "North",       "South",       "East",
    "West",        "Okay",
};

struct FixedControlTokenSpec {
    std::string_view pattern;
    std::string_view label;
    bool ControlQuoteParityOptions::* enabled_option;
    bool require_unescaped_backslash = false;
};

constexpr std::array<FixedControlTokenSpec, 14> kFixedControlTokens = {{
    {"%N", "%N", &ControlQuoteParityOptions::check_percent_tokens, false},
    {"%s", "%s", &ControlQuoteParityOptions::check_percent_tokens, false},
    {"%d", "%d", &ControlQuoteParityOptions::check_percent_tokens, false},
    {"$&", "$&", &ControlQuoteParityOptions::check_dollar_tokens, false},
    {"[r]", "[r]", &ControlQuoteParityOptions::check_bracket_tags, false},
    {"[p]", "[p]", &ControlQuoteParityOptions::check_bracket_tags, false},
    {"[l]", "[l]", &ControlQuoteParityOptions::check_bracket_tags, false},
    {"[np]", "[np]", &ControlQuoteParityOptions::check_bracket_tags, false},
    {"\n", "\\n", &ControlQuoteParityOptions::check_newline_parity, false},
    {"\\n", "\\n", &ControlQuoteParityOptions::check_newline_parity, true},
    {"\\@", "\\@", &ControlQuoteParityOptions::check_backslash_at, true},
    {kSiglusNamaeA, kSiglusNamaeA,
     &ControlQuoteParityOptions::check_siglus_namae, false},
    {kSiglusNamaeB, kSiglusNamaeB,
     &ControlQuoteParityOptions::check_siglus_namae, false},
    {"<N>", "<N>", &ControlQuoteParityOptions::check_angle_n_token, false},
}};

struct ControlTokenProfile {
    std::array<std::size_t, kFixedControlTokens.size()> counts{};
    std::vector<std::string_view> dollar_str_vars;
    std::size_t unescaped_double_quotes = 0U;
};

struct MalformedUtf8Hit {};
using LeakedScanOutcome =
    std::variant<std::monostate, MalformedUtf8Hit, char32_t>;

}  // namespace

using detail::is_ascii_alnum;
using detail::is_ascii_alpha;
using detail::is_ascii_digit;
using detail::is_ascii_lower;
using detail::is_ascii_upper;
using detail::kUtf8DfaAccept;
using detail::kUtf8DfaReject;
using detail::utf8_dfa_step;

[[nodiscard]] static constexpr bool has_outer_envelope(
    std::string_view text,
    std::string_view open,
    std::string_view close) noexcept {
    return text.size() >= open.size() + close.size() &&
           text.starts_with(open) && text.ends_with(close);
}

[[nodiscard]] static constexpr bool is_disallowed_japanese_codepoint(
    char32_t cp,
    bool reject_fullwidth_ascii) noexcept {
    if (cp < kCjkSymbolsFirst) {
        return false;
    }
    const char32_t ff_first =
        reject_fullwidth_ascii ? kFullwidthAsciiFirst : kHalfwidthKatakanaFirst;
    return (cp <= kKatakanaLast) ||
           (cp >= kKatakanaPhoneticExtFirst &&
            cp <= kKatakanaPhoneticExtLast) ||
           (cp >= kCjkExtAFirst && cp <= kCjkExtALast) ||
           (cp >= kCjkUnifiedFirst && cp <= kCjkUnifiedLast) ||
           (cp >= kCjkCompatIdeographsFirst &&
            cp <= kCjkCompatIdeographsLast) ||
           (cp >= ff_first && cp <= kHalfwidthKatakanaLast) ||
           (cp >= kCjkExtBFirst && cp <= kCjkExtFLast);
}

[[nodiscard]] static std::string_view trim_ascii_and_u3000(
    std::string_view text) noexcept {
    while (!text.empty()) {
        if (detail::is_ascii_whitespace(text.front())) {
            text.remove_prefix(1U);
            continue;
        }
        if (text.starts_with(kFullwidthSpaceUtf8)) {
            text.remove_prefix(kFullwidthSpaceUtf8.size());
            continue;
        }
        break;
    }
    while (!text.empty()) {
        if (detail::is_ascii_whitespace(text.back())) {
            text.remove_suffix(1U);
            continue;
        }
        if (text.ends_with(kFullwidthSpaceUtf8)) {
            text.remove_suffix(kFullwidthSpaceUtf8.size());
            continue;
        }
        break;
    }
    return text;
}

[[nodiscard]] static std::size_t count_utf8_codepoints(
    std::string_view text) noexcept {
    std::uint32_t state = kUtf8DfaAccept;
    char32_t cp = 0;
    std::size_t count = 0U;
    for (const char ch : text) {
        if (utf8_dfa_step(state, cp, static_cast<unsigned char>(ch)) ==
            kUtf8DfaAccept) {
            ++count;
        } else if (state == kUtf8DfaReject) {
            state = kUtf8DfaAccept;
        }
    }
    return count;
}

[[nodiscard]] static std::string format_codepoint_hex(char32_t cp) {
    char buf[kHexFormattingBufferSize]{};
    std::snprintf(buf, sizeof(buf), "U+%04X", static_cast<unsigned int>(cp));
    return std::string(buf);
}

[[nodiscard]] static LeakedScanOutcome scan_leaked_japanese_detail(
    std::string_view en,
    const LeakedJapaneseOptions& opts) noexcept {
    std::string_view view = en;
    if (opts.allow_leading_fullwidth_space) {
        while (view.starts_with(kFullwidthSpaceUtf8)) {
            view.remove_prefix(kFullwidthSpaceUtf8.size());
        }
    }
    if (opts.allow_outer_corner_quotes) {
        const std::string_view trimmed = detail::trim_ascii_view(view);
        if (has_outer_envelope(trimmed, kCornerQuoteSingleOpen,
                               kCornerQuoteSingleClose)) {
            view = trimmed.substr(
                kCornerQuoteSingleOpen.size(),
                trimmed.size() - kCornerQuoteSingleOpen.size() -
                    kCornerQuoteSingleClose.size());
        } else if (has_outer_envelope(trimmed, kCornerQuoteDoubleOpen,
                                      kCornerQuoteDoubleClose)) {
            view = trimmed.substr(
                kCornerQuoteDoubleOpen.size(),
                trimmed.size() - kCornerQuoteDoubleOpen.size() -
                    kCornerQuoteDoubleClose.size());
        }
    }

    std::uint32_t state = kUtf8DfaAccept;
    char32_t cp = 0;
    for (std::size_t i = 0U; i < view.size(); ++i) {
        if (opts.allow_siglus_namae_macros && state == kUtf8DfaAccept) {
            const std::string_view tail = view.substr(i);
            if (tail.starts_with(kSiglusNamaeA)) {
                i += kSiglusNamaeA.size() - 1U;
                continue;
            }
            if (tail.starts_with(kSiglusNamaeB)) {
                i += kSiglusNamaeB.size() - 1U;
                continue;
            }
        }

        const auto byte = static_cast<unsigned char>(view[i]);
        const std::uint32_t next_state = utf8_dfa_step(state, cp, byte);
        if (next_state == kUtf8DfaReject) {
            if (opts.reject_malformed_utf8) {
                return MalformedUtf8Hit{};
            }
            state = kUtf8DfaAccept;
            continue;
        }
        if (next_state == kUtf8DfaAccept &&
            is_disallowed_japanese_codepoint(cp, opts.reject_fullwidth_ascii)) {
            return cp;
        }
    }

    if (state != kUtf8DfaAccept && opts.reject_malformed_utf8) {
        return MalformedUtf8Hit{};
    }
    return std::monostate{};
}

[[nodiscard]] static bool is_preceded_by_inline_linebreak_token(
    std::string_view haystack,
    std::size_t pos) noexcept {
    if (pos < 2U) {
        return false;
    }
    const char prev2 = haystack[pos - 2U];
    const char prev1 = haystack[pos - 1U];
    return (prev2 == '%' && prev1 == 'N') ||
           (prev2 == '\\' && (prev1 == 'n' || prev1 == 'r'));
}

[[nodiscard]] static bool contains_whole_word_ascii_ci(
    std::string_view haystack,
    std::string_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    const bool check_left = is_ascii_alnum(needle.front());
    const bool check_right = is_ascii_alnum(needle.back());
    const std::size_t limit = haystack.size() - needle.size();
    for (std::size_t pos = 0U; pos <= limit; ++pos) {
        if (!detail::equals_ascii_ci(haystack.substr(pos, needle.size()),
                                     needle)) {
            continue;
        }
        if (check_left && pos > 0U && is_ascii_alnum(haystack[pos - 1U]) &&
            !is_preceded_by_inline_linebreak_token(haystack, pos)) {
            continue;
        }
        const std::size_t end = pos + needle.size();
        if (check_right && end < haystack.size() &&
            is_ascii_alnum(haystack[end])) {
            continue;
        }
        return true;
    }
    return false;
}

[[nodiscard]] static bool equals_or_elongates_tail_ci(
    std::string_view token,
    std::string_view canon) noexcept {
    if (token.size() < canon.size() || canon.empty()) {
        return false;
    }
    if (!detail::equals_ascii_ci(token.substr(0U, canon.size()), canon)) {
        return false;
    }
    const char last_lower = detail::to_lower_ascii_char(canon.back());
    for (std::size_t i = canon.size(); i < token.size(); ++i) {
        if (detail::to_lower_ascii_char(token[i]) != last_lower) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] static bool contains_person_name_or_plural_ci(
    std::string_view haystack,
    std::string_view canon) noexcept {
    if (canon.empty() || haystack.size() < canon.size()) {
        return false;
    }
    const bool check_left = is_ascii_alnum(canon.front());
    const bool check_right = is_ascii_alnum(canon.back());
    const std::size_t limit = haystack.size() - canon.size();
    for (std::size_t pos = 0U; pos <= limit; ++pos) {
        if (!detail::equals_ascii_ci(haystack.substr(pos, canon.size()),
                                     canon)) {
            continue;
        }
        if (check_left && pos > 0U && is_ascii_alnum(haystack[pos - 1U]) &&
            !is_preceded_by_inline_linebreak_token(haystack, pos)) {
            continue;
        }
        if (!check_right) {
            return true;
        }
        std::size_t end = pos + canon.size();
        while (end < haystack.size() && is_ascii_alnum(haystack[end])) {
            ++end;
        }
        const std::string_view suffix =
            haystack.substr(pos + canon.size(), end - (pos + canon.size()));
        if (suffix.empty()) {
            return true;
        }
        if (!is_ascii_alpha(canon.back())) {
            continue;
        }
        const char expected = detail::to_lower_ascii_char(canon.back());
        if (detail::equals_ascii_ci(suffix, "s") ||
            detail::equals_ascii_ci(suffix, "es") ||
            std::ranges::all_of(suffix, [expected](char ch) noexcept {
                return detail::to_lower_ascii_char(ch) == expected;
            })) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] static bool equals_romaji_ci_hyphen_agnostic(
    std::string_view lhs,
    std::string_view rhs) noexcept {
    std::size_t li = 0U;
    std::size_t ri = 0U;
    while (li < lhs.size() || ri < rhs.size()) {
        if (li < lhs.size() && lhs[li] == '-') {
            ++li;
            continue;
        }
        if (ri < rhs.size() && rhs[ri] == '-') {
            ++ri;
            continue;
        }
        if (li >= lhs.size() || ri >= rhs.size()) {
            return false;
        }
        if (detail::to_lower_ascii_char(lhs[li]) !=
            detail::to_lower_ascii_char(rhs[ri])) {
            return false;
        }
        ++li;
        ++ri;
    }
    return true;
}

[[nodiscard]] static bool is_token_in_list_ci(
    std::string_view token,
    const std::vector<std::string_view>& list) noexcept {
    return std::ranges::any_of(list, [token](std::string_view item) noexcept {
        return detail::equals_ascii_ci(token, item);
    });
}

[[nodiscard]] static bool is_kinship_in_list_ci(
    std::string_view token,
    const std::vector<std::string_view>& list) noexcept {
    return std::ranges::any_of(list, [token](std::string_view item) noexcept {
        return equals_romaji_ci_hyphen_agnostic(token, item);
    });
}

template <std::size_t N>
[[nodiscard]] static bool is_token_in_fixed_table_ci(
    std::string_view token,
    const std::array<std::string_view, N>& table) noexcept {
    return std::ranges::any_of(table, [token](std::string_view item) noexcept {
        return detail::equals_ascii_ci(token, item);
    });
}

[[nodiscard]] static bool is_sentence_opening_position(
    std::string_view text,
    std::size_t word_start) noexcept {
    std::size_t p = word_start;
    while (p > 0U && detail::is_ascii_whitespace(text[p - 1U])) {
        --p;
    }
    while (p > 0U &&
           (text[p - 1U] == '"' || text[p - 1U] == '(' || text[p - 1U] == '[' ||
            text[p - 1U] == '{' ||
            (text[p - 1U] == '\'' &&
             (p - 1U == 0U || !is_ascii_alnum(text[p - 2U]))))) {
        --p;
        while (p > 0U && detail::is_ascii_whitespace(text[p - 1U])) {
            --p;
        }
    }
    if (p == 0U) {
        return true;
    }
    const char prev = text[p - 1U];
    return prev == '.' || prev == '!' || prev == '?';
}

[[nodiscard]] static std::string_view find_translator_note_marker(
    std::string_view en) noexcept {
    for (std::size_t i = 0U; i < en.size(); ++i) {
        if (en[i] != '(' && en[i] != '[') {
            continue;
        }
        std::size_t inner = i + 1U;
        while (inner < en.size() && detail::is_ascii_whitespace(en[inner])) {
            ++inner;
        }
        const std::string_view tail = en.substr(inner);
        for (const std::string_view prefix : kTranslatorNotePrefixes) {
            if (tail.size() < prefix.size() ||
                !detail::equals_ascii_ci(tail.substr(0U, prefix.size()),
                                         prefix)) {
                continue;
            }
            if (prefix == "t/n" && tail.size() > prefix.size()) {
                const char next = tail[prefix.size()];
                if (is_ascii_alnum(next)) {
                    continue;
                }
            }
            return en.substr(i, (inner - i) + prefix.size());
        }
    }
    return {};
}

[[nodiscard]] static bool is_rule_jp_present_outside_negative_guards(
    std::string_view jp,
    const GlossaryGuardRule& rule) noexcept {
    if (rule.jp.empty() || jp.find(rule.jp) == std::string_view::npos) {
        return false;
    }
    if (rule.negative_jp_guards.empty()) {
        return true;
    }

    for (const std::string_view neg : rule.negative_jp_guards) {
        // Disjoint co-occurring guard (e.g. `遠矢` suppresses `Toya` ban when
        // `十夜` also appears in `jp`).
        if (!neg.empty() && neg.find(rule.jp) == std::string_view::npos &&
            jp.find(neg) != std::string_view::npos) {
            return false;
        }
    }

    for (std::size_t hit = 0U;
         (hit = jp.find(rule.jp, hit)) != std::string_view::npos;
         ++hit) {
        for (std::size_t k = 0U; k < rule.jp.size(); ++k) {
            const std::size_t b = hit + k;
            const bool covered = std::ranges::any_of(
                rule.negative_jp_guards,
                [jp, b, rule_jp = rule.jp](std::string_view neg) noexcept {
                    if (neg.empty() ||
                        neg.find(rule_jp) == std::string_view::npos) {
                        return false;
                    }
                    const std::size_t lo =
                        (b + 1U > neg.size()) ? (b + 1U - neg.size()) : 0U;
                    const std::size_t hi =
                        (jp.size() - b > neg.size()) ? (b + neg.size())
                                                     : jp.size();
                    return jp.substr(lo, hi - lo).find(neg) !=
                           std::string_view::npos;
                });
            if (!covered) {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] static bool is_clause_initial_capital_position(
    std::string_view en,
    std::size_t word_start) noexcept {
    if (word_start == 0U) {
        return true;
    }
    const char adj = en[word_start - 1U];
    if (adj == '"' || adj == '(' || adj == '[' || adj == '{' || adj == '*' ||
        (adj == '\'' &&
         (word_start == 1U || !is_ascii_alnum(en[word_start - 2U])))) {
        return true;
    }

    std::size_t p = word_start;
    while (p > 0U && detail::is_ascii_whitespace(en[p - 1U])) {
        --p;
    }
    if (p == 0U) {
        return true;
    }

    std::size_t q = p;
    while (q > 0U &&
           (en[q - 1U] == '"' || en[q - 1U] == '\'' || en[q - 1U] == ')' ||
            en[q - 1U] == ']' || en[q - 1U] == '}' || en[q - 1U] == '*')) {
        --q;
    }
    if (q == 0U) {
        return true;
    }

    const char punct = en[q - 1U];
    if (punct == '.' || punct == '!' || punct == '?' || punct == ':' ||
        punct == '~') {
        return true;
    }
    return q >= kDoubleHyphenLength && en[q - 1U] == '-' && en[q - 2U] == '-';
}

static void collect_alpha_words(std::string_view phrase,
                                std::vector<std::string_view>& out) {
    std::size_t i = 0U;
    while (i < phrase.size()) {
        if (!is_ascii_alpha(phrase[i])) {
            ++i;
            continue;
        }
        const std::size_t start = i;
        while (i < phrase.size() && is_ascii_alpha(phrase[i])) {
            ++i;
        }
        out.push_back(phrase.substr(start, i - start));
    }
}

[[nodiscard]] static std::string_view find_unknown_non_clause_proper_noun(
    std::string_view en,
    const std::vector<std::string_view>& known_words) noexcept {
    std::size_t i = 0U;
    while (i < en.size()) {
        if (!is_ascii_alnum(en[i])) {
            ++i;
            continue;
        }
        const std::size_t start = i;
        while (i < en.size() && is_ascii_alnum(en[i])) {
            ++i;
        }
        const std::string_view word = en.substr(start, i - start);
        if (word.size() < kMinUnknownProperNounLength ||
            !is_ascii_upper(word.front())) {
            continue;
        }
        const bool rest_all_lower =
            std::ranges::all_of(word.substr(1U), is_ascii_lower);
        if (!rest_all_lower) {
            continue;
        }
        if (is_clause_initial_capital_position(en, start)) {
            continue;
        }
        if (start > 0U && en[start - 1U] == '-') {
            // Hyphenated compound (e.g. `God-Virgin`, `All-Rounder`) where the
            // left component is already known or clause-initial.
            std::size_t left = start - 1U;
            while (left > 0U && is_ascii_alnum(en[left - 1U])) {
                --left;
            }
            const std::string_view lhs = en.substr(left, (start - 1U) - left);
            if (!lhs.empty() &&
                (is_clause_initial_capital_position(en, left) ||
                 is_token_in_fixed_table_ci(lhs, kStandardEnglishCapitalizedWords) ||
                 is_token_in_list_ci(lhs, known_words))) {
                continue;
            }
        }
        if (is_token_in_fixed_table_ci(word, kStandardEnglishCapitalizedWords) ||
            std::ranges::any_of(known_words, [word](std::string_view kw) noexcept {
                return equals_or_elongates_tail_ci(word, kw);
            }) ||
            (word.size() >= 4U && word.back() == 's' &&
             is_token_in_list_ci(word.substr(0U, word.size() - 1U), known_words)) ||
            (word.size() >= 5U && word.ends_with("es") &&
             is_token_in_list_ci(word.substr(0U, word.size() - 2U), known_words))) {
            continue;
        }
        return word;
    }
    return {};
}

// Single-pass Mealy control-token & unescaped-quote scanner driven by the
// declarative `kFixedControlTokens` catalog (`J_bypass == 0` on quote escapes).
[[nodiscard]] static ControlTokenProfile scan_control_profile(
    std::string_view text) {
    ControlTokenProfile profile;
    bool escaped = false;

    for (std::size_t i = 0U; i < text.size(); ++i) {
        const char ch = text[i];
        const bool escaped_before = escaped;
        escaped = (ch == '\\') && !escaped_before;
        if (ch == '"' && !escaped_before) {
            ++profile.unescaped_double_quotes;
        }

        const std::string_view tail = text.substr(i);
        for (std::size_t tok_idx = 0U; tok_idx < kFixedControlTokens.size();
             ++tok_idx) {
            const FixedControlTokenSpec& spec = kFixedControlTokens[tok_idx];
            if (ch == spec.pattern.front() &&
                (!spec.require_unescaped_backslash || !escaped_before) &&
                tail.starts_with(spec.pattern)) {
                ++profile.counts[tok_idx];
                break;
            }
        }

        if (ch == '$' && tail.starts_with("$str") &&
            tail.size() > kFourCharControlTokenLength &&
            is_ascii_digit(tail[kFourCharControlTokenLength])) {
            std::size_t len = kFourCharControlTokenLength;
            while (len < tail.size() && is_ascii_digit(tail[len])) {
                ++len;
            }
            profile.dollar_str_vars.push_back(tail.substr(0U, len));
        }
    }

    std::ranges::sort(profile.dollar_str_vars);
    return profile;
}

std::string_view reject_reason_name(PreCacheRejectReason reason) noexcept {
    switch (reason) {
    case PreCacheRejectReason::None:
        return "None";
    case PreCacheRejectReason::EmptyTranslation:
        return "EmptyTranslation";
    case PreCacheRejectReason::EmbeddedNullByte:
        return "EmbeddedNullByte";
    case PreCacheRejectReason::UntranslatedEcho:
        return "UntranslatedEcho";
    case PreCacheRejectReason::LeakedJapanese:
        return "LeakedJapanese";
    case PreCacheRejectReason::RomajiPronoun:
        return "RomajiPronoun";
    case PreCacheRejectReason::RomajiOreHomograph:
        return "RomajiOreHomograph";
    case PreCacheRejectReason::RomajiKinshipOrInterjection:
        return "RomajiKinshipOrInterjection";
    case PreCacheRejectReason::TranslatorNote:
        return "TranslatorNote";
    case PreCacheRejectReason::GlossaryForbiddenDrift:
        return "GlossaryForbiddenDrift";
    case PreCacheRejectReason::GlossaryMissingCanonical:
        return "GlossaryMissingCanonical";
    case PreCacheRejectReason::GlossaryUnknownAlias:
        return "GlossaryUnknownAlias";
    case PreCacheRejectReason::ControlTokenMismatch:
        return "ControlTokenMismatch";
    case PreCacheRejectReason::UnbalancedQuotes:
        return "UnbalancedQuotes";
    case PreCacheRejectReason::OuterQuoteEnvelopeMismatch:
        return "OuterQuoteEnvelopeMismatch";
    }
    return "Unknown";
}

PreCacheVerdict check_romaji_or_note_leak(
    std::string_view jp,
    std::string_view en,
    const std::vector<std::string_view>& allowed_romaji_tokens) {
    const std::string_view note_hit = find_translator_note_marker(en);
    if (!note_hit.empty()) {
        return PreCacheVerdict::reject(
            PreCacheRejectReason::TranslatorNote,
            "parenthetical translator/romaji note leaked: '" +
                std::string(note_hit) + "'");
    }

    if (jp.find(kMetalinguisticRomajiJp) != std::string_view::npos) {
        return PreCacheVerdict::accept();
    }

    const bool jp_has_mineral_kou =
        jp.find(kMineralKouKanji) != std::string_view::npos;
    const bool jp_has_ore_pronoun =
        jp.find(kOreKanji) != std::string_view::npos ||
        jp.find(kOreKatakana) != std::string_view::npos ||
        jp.find(kOreHiragana) != std::string_view::npos;

    std::size_t i = 0U;
    while (i < en.size()) {
        if (!is_ascii_alnum(en[i])) {
            ++i;
            continue;
        }
        const std::size_t start = i;
        while (i < en.size() && is_ascii_alnum(en[i])) {
            ++i;
        }

        std::string_view token = en.substr(start, i - start);
        if (i + 1U < en.size() && en[i] == '-' && is_ascii_alnum(en[i + 1U])) {
            std::size_t compound_end = i + 1U;
            while (compound_end < en.size() &&
                   is_ascii_alnum(en[compound_end])) {
                ++compound_end;
            }
            const std::string_view compound =
                en.substr(start, compound_end - start);
            if (is_token_in_fixed_table_ci(compound,
                                           kBannedKinshipAndInterjections)) {
                token = compound;
                i = compound_end;
            }
        }

        if (is_token_in_fixed_table_ci(token, kUnconditionalRomajiPronouns)) {
            if (!is_token_in_list_ci(token, allowed_romaji_tokens) &&
                !contains_whole_word_ascii_ci(jp, token)) {
                return PreCacheVerdict::reject(
                    PreCacheRejectReason::RomajiPronoun,
                    "untranslated romaji pronoun leaked: '" +
                        std::string(token) + "'");
            }
            continue;
        }

        if (detail::equals_ascii_ci(token, "ore")) {
            if (!jp_has_mineral_kou &&
                !is_token_in_list_ci(token, allowed_romaji_tokens) &&
                !contains_whole_word_ascii_ci(jp, token)) {
                const bool is_possessive_ores =
                    (i + kPossessiveSuffixLength <= en.size()) &&
                    en[i] == '\'' &&
                    detail::to_lower_ascii_char(en[i + 1U]) == 's' &&
                    (i + kPossessiveSuffixLength == en.size() ||
                     !is_ascii_alnum(en[i + kPossessiveSuffixLength]));
                const bool is_mid_sentence_cap_ore =
                    token == "Ore" &&
                    !is_sentence_opening_position(en, start);

                if (jp_has_ore_pronoun || is_possessive_ores ||
                    is_mid_sentence_cap_ore) {
                    return PreCacheVerdict::reject(
                        PreCacheRejectReason::RomajiOreHomograph,
                        "romaji first-person pronoun 'ore' leaked without '鉱' mineral context");
                }
            }
            continue;
        }

        if (std::ranges::any_of(
                kBannedKinshipAndInterjections,
                [token](std::string_view item) noexcept {
                    return equals_romaji_ci_hyphen_agnostic(token, item);
                }) &&
            !is_kinship_in_list_ci(token, allowed_romaji_tokens) &&
            !contains_whole_word_ascii_ci(jp, token)) {
            return PreCacheVerdict::reject(
                PreCacheRejectReason::RomajiKinshipOrInterjection,
                "unwhitelisted romaji kinship/interjection leaked: '" +
                    std::string(token) + "'");
        }
    }

    return PreCacheVerdict::accept();
}

bool has_leaked_japanese(std::string_view en,
                         bool allow_outer_corner_quotes,
                         bool reject_fullwidth_ascii) noexcept {
    LeakedJapaneseOptions opts;
    opts.allow_outer_corner_quotes = allow_outer_corner_quotes;
    opts.reject_fullwidth_ascii = reject_fullwidth_ascii;
    return has_leaked_japanese(en, opts);
}

bool has_leaked_japanese(std::string_view en,
                         const LeakedJapaneseOptions& opts) noexcept {
    return !std::holds_alternative<std::monostate>(
        scan_leaked_japanese_detail(en, opts));
}

PreCacheVerdict check_glossary_drift(
    std::string_view jp,
    std::string_view en,
    const std::vector<GlossaryGuardRule>& rules,
    const std::vector<std::string_view>& extra_known_proper_nouns) {
    return check_glossary_drift(jp, en, rules.data(), rules.size(),
                                extra_known_proper_nouns);
}

PreCacheVerdict check_glossary_drift(
    std::string_view jp,
    std::string_view en,
    const GlossaryGuardRule* rules,
    std::size_t rule_count,
    const std::vector<std::string_view>& extra_known_proper_nouns) {
    if (rules == nullptr || rule_count == 0U) {
        return PreCacheVerdict::accept();
    }

    bool unknown_alias_checked = false;

    for (std::size_t idx = 0U; idx < rule_count; ++idx) {
        const GlossaryGuardRule& rule = rules[idx];
        if (!is_rule_jp_present_outside_negative_guards(jp, rule)) {
            continue;
        }

        for (const std::string_view drift : rule.forbidden_drifts) {
            if (contains_whole_word_ascii_ci(en, drift)) {
                return PreCacheVerdict::reject(
                    PreCacheRejectReason::GlossaryForbiddenDrift,
                    "forbidden glossary spelling '" + std::string(drift) +
                        "' used for '" + std::string(rule.jp) + "'");
            }
        }

        if (rule.canonical_en.empty()) {
            continue;
        }
        const bool has_canonical = std::ranges::any_of(
            rule.canonical_en,
            [en, is_person = rule.is_person_name](std::string_view canon) {
                return is_person ? contains_person_name_or_plural_ci(en, canon)
                                 : contains_whole_word_ascii_ci(en, canon);
            });
        if (has_canonical) {
            continue;
        }

        if (!rule.is_person_name) {
            return PreCacheVerdict::reject(
                PreCacheRejectReason::GlossaryMissingCanonical,
                "missing required canonical term '" +
                    std::string(rule.canonical_en.front()) + "' for '" +
                    std::string(rule.jp) + "'");
        }

        if (count_utf8_codepoints(rule.jp) < kMinPersonNameGuardCodepoints) {
            continue;
        }

        if (!unknown_alias_checked) {
            unknown_alias_checked = true;
            std::vector<std::string_view> known_words;
            for (std::size_t r_idx = 0U; r_idx < rule_count; ++r_idx) {
                for (const std::string_view canon : rules[r_idx].canonical_en) {
                    collect_alpha_words(canon, known_words);
                }
            }
            for (const std::string_view extra : extra_known_proper_nouns) {
                collect_alpha_words(extra, known_words);
            }
            const std::string_view unknown_alias =
                find_unknown_non_clause_proper_noun(en, known_words);
            if (!unknown_alias.empty()) {
                return PreCacheVerdict::reject(
                    PreCacheRejectReason::GlossaryUnknownAlias,
                    "unknown proper-noun alias '" + std::string(unknown_alias) +
                        "' appeared when canonical name for '" +
                        std::string(rule.jp) + "' was absent");
            }
        }
    }

    return PreCacheVerdict::accept();
}

[[nodiscard]] static std::size_t count_non_overlapping(
    std::string_view text,
    std::string_view needle) noexcept {
    if (needle.empty() || text.size() < needle.size()) {
        return 0U;
    }
    std::size_t count = 0U;
    std::size_t pos = 0U;
    while ((pos = text.find(needle, pos)) != std::string_view::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

[[nodiscard]] static bool has_unbalanced_source_quotes(
    std::string_view jp,
    std::size_t jp_unescaped_ascii_double_quotes) noexcept {
    if ((jp_unescaped_ascii_double_quotes & 1U) != 0U) {
        return true;
    }
    if (count_non_overlapping(jp, kCornerQuoteSingleOpen) !=
        count_non_overlapping(jp, kCornerQuoteSingleClose)) {
        return true;
    }
    if (count_non_overlapping(jp, kCornerQuoteDoubleOpen) !=
        count_non_overlapping(jp, kCornerQuoteDoubleClose)) {
        return true;
    }
    if (count_non_overlapping(jp, kCurlyDoubleQuoteOpen) !=
        count_non_overlapping(jp, kCurlyDoubleQuoteClose)) {
        return true;
    }
    const std::size_t prime_open =
        count_non_overlapping(jp, kDoublePrimeQuoteOpen);
    const std::size_t prime_close =
        count_non_overlapping(jp, kDoublePrimeQuoteClose1) +
        count_non_overlapping(jp, kDoublePrimeQuoteClose2);
    return prime_open != prime_close;
}

PreCacheVerdict check_control_and_quote_parity(
    std::string_view jp,
    std::string_view en,
    const ControlQuoteParityOptions& opts) {
    const ControlTokenProfile jp_prof = scan_control_profile(jp);
    const ControlTokenProfile en_prof = scan_control_profile(en);

    for (std::size_t idx = 0U; idx < kFixedControlTokens.size(); ++idx) {
        const FixedControlTokenSpec& spec = kFixedControlTokens[idx];
        if (!(opts.*(spec.enabled_option))) {
            continue;
        }
        if (jp_prof.counts[idx] != en_prof.counts[idx]) {
            return PreCacheVerdict::reject(
                PreCacheRejectReason::ControlTokenMismatch,
                "inline control token '" + std::string(spec.label) +
                    "' count mismatch (jp=" +
                    std::to_string(jp_prof.counts[idx]) + ", en=" +
                    std::to_string(en_prof.counts[idx]) + ")");
        }
    }

    if (opts.check_dollar_tokens &&
        jp_prof.dollar_str_vars != en_prof.dollar_str_vars) {
        return PreCacheVerdict::reject(
            PreCacheRejectReason::ControlTokenMismatch,
            "inline '$str<digits>' variable token multiset mismatch between jp and en");
    }

    if (opts.check_balanced_ascii_quotes &&
        (en_prof.unescaped_double_quotes & 1U) != 0U &&
        !has_unbalanced_source_quotes(jp, jp_prof.unescaped_double_quotes)) {
        return PreCacheVerdict::reject(
            PreCacheRejectReason::UnbalancedQuotes,
            "unbalanced unescaped ASCII '\"' count in en (" +
                std::to_string(en_prof.unescaped_double_quotes) + ")");
    }

    if (opts.require_outer_quotes_when_jp_bracketed) {
        const std::string_view jp_trim = trim_ascii_and_u3000(jp);
        const std::string_view en_trim = trim_ascii_and_u3000(en);

        if (has_outer_envelope(jp_trim, kCornerQuoteSingleOpen,
                               kCornerQuoteSingleClose)) {
            const bool valid_envelope =
                has_outer_envelope(en_trim, "\"", "\"") ||
                (opts.allow_outer_corner_quotes &&
                 has_outer_envelope(en_trim, kCornerQuoteSingleOpen,
                                    kCornerQuoteSingleClose));
            if (!valid_envelope) {
                return PreCacheVerdict::reject(
                    PreCacheRejectReason::OuterQuoteEnvelopeMismatch,
                    "jp wrapped in '「...」' requires outer '\"...\"' envelope in en");
            }
        } else if (has_outer_envelope(jp_trim, kCornerQuoteDoubleOpen,
                                      kCornerQuoteDoubleClose)) {
            const bool valid_envelope =
                has_outer_envelope(en_trim, "\"", "\"") ||
                has_outer_envelope(en_trim, "'", "'") ||
                (opts.allow_outer_corner_quotes &&
                 (has_outer_envelope(en_trim, kCornerQuoteDoubleOpen,
                                     kCornerQuoteDoubleClose) ||
                  has_outer_envelope(en_trim, kCornerQuoteSingleOpen,
                                     kCornerQuoteSingleClose)));
            if (!valid_envelope) {
                return PreCacheVerdict::reject(
                    PreCacheRejectReason::OuterQuoteEnvelopeMismatch,
                    "jp wrapped in '『...』' requires outer '\"...\"' or \"'...'\" envelope in en");
            }
        }
    }

    return PreCacheVerdict::accept();
}

PreCacheVerdict check_pre_cache_line(std::string_view jp,
                                     std::string_view en,
                                     const PreCacheGuardOptions& opts) {
    if (en.find('\0') != std::string_view::npos) {
        return PreCacheVerdict::reject(
            PreCacheRejectReason::EmbeddedNullByte,
            "embedded NUL byte in translated text");
    }

    const std::string_view jp_trim = trim_ascii_and_u3000(jp);
    const std::string_view en_trim = trim_ascii_and_u3000(en);
    if (!jp_trim.empty() && en_trim.empty()) {
        return PreCacheVerdict::reject(
            PreCacheRejectReason::EmptyTranslation,
            "empty or whitespace-only translation for non-empty source line");
    }

    if (en_trim == jp_trim &&
        has_leaked_japanese(jp, /*allow_outer_corner_quotes=*/false,
                            /*reject_fullwidth_ascii=*/true)) {
        return PreCacheVerdict::reject(
            PreCacheRejectReason::UntranslatedEcho,
            "untranslated Japanese source line echoed verbatim");
    }

    LeakedJapaneseOptions leaked_opts;
    leaked_opts.allow_outer_corner_quotes =
        opts.allow_outer_corner_quotes || opts.parity.allow_outer_corner_quotes;
    leaked_opts.reject_fullwidth_ascii = opts.reject_fullwidth_ascii;
    leaked_opts.allow_leading_fullwidth_space =
        opts.allow_leading_fullwidth_space &&
        jp.starts_with(kFullwidthSpaceUtf8);
    leaked_opts.allow_siglus_namae_macros =
        opts.parity.check_siglus_namae &&
        (jp.find(kSiglusNamaeA) != std::string_view::npos ||
         jp.find(kSiglusNamaeB) != std::string_view::npos);
    leaked_opts.reject_malformed_utf8 = true;

    const LeakedScanOutcome leaked =
        scan_leaked_japanese_detail(en, leaked_opts);
    if (std::holds_alternative<MalformedUtf8Hit>(leaked)) {
        return PreCacheVerdict::reject(
            PreCacheRejectReason::LeakedJapanese,
            "malformed UTF-8 byte sequence in translated text");
    }
    if (const auto* leaked_cp = std::get_if<char32_t>(&leaked)) {
        return PreCacheVerdict::reject(
            PreCacheRejectReason::LeakedJapanese,
            "leaked Japanese/CJK codepoint " +
                format_codepoint_hex(*leaked_cp) + " in translated text");
    }

    PreCacheVerdict romaji_verdict =
        check_romaji_or_note_leak(jp, en, opts.allowed_romaji_tokens);
    if (!romaji_verdict.accepted) {
        return romaji_verdict;
    }

    PreCacheVerdict glossary_verdict = check_glossary_drift(
        jp, en, opts.glossary_rules, opts.known_proper_nouns);
    if (!glossary_verdict.accepted) {
        return glossary_verdict;
    }

    ControlQuoteParityOptions parity_opts = opts.parity;
    parity_opts.allow_outer_corner_quotes = leaked_opts.allow_outer_corner_quotes;
    return check_control_and_quote_parity(jp, en, parity_opts);
}

}  // namespace vn::llm
