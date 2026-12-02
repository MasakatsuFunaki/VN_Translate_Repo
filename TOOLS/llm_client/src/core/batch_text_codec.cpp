// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "vn/llm/batch_text_codec.h"

#include "core/ascii_text.h"
#include "core/utf8_dfa.h"

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace vn::llm {
namespace {

constexpr std::string_view kMarkdownCodeFence = "```";
constexpr std::string_view kNbspUtf8 = "\xC2\xA0";
constexpr std::string_view kIdeographicSpaceUtf8 = "\xE3\x80\x80";
constexpr std::size_t kMaxMarkdownEmphasisStars = 3U;
constexpr int kDecimalRadix = 10;

constexpr char32_t kFullwidthDigitZero = U'\uFF10';
constexpr char32_t kFullwidthDigitNine = U'\uFF19';
constexpr char32_t kFullwidthRightParen = U'\uFF09';
constexpr char32_t kFullwidthFullStop = U'\uFF0E';
constexpr char32_t kFullwidthColon = U'\uFF1A';

[[nodiscard]] constexpr bool is_ascii_alpha(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

[[nodiscard]] constexpr bool is_ascii_digit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

[[nodiscard]] constexpr bool is_valid_fence_info_char(char ch) noexcept {
    return is_ascii_alpha(ch) || is_ascii_digit(ch) || ch == '_' || ch == '-' ||
           ch == ' ' || ch == '\t' || ch == '\r';
}

[[nodiscard]] std::string_view trim_ascii_and_unicode_spaces(
    std::string_view text) noexcept {
    while (!text.empty()) {
        if (detail::is_ascii_whitespace(text.front())) {
            text.remove_prefix(1U);
            continue;
        }
        if (text.size() >= kNbspUtf8.size() &&
            text.substr(0U, kNbspUtf8.size()) == kNbspUtf8) {
            text.remove_prefix(kNbspUtf8.size());
            continue;
        }
        if (text.size() >= kIdeographicSpaceUtf8.size() &&
            text.substr(0U, kIdeographicSpaceUtf8.size()) ==
                kIdeographicSpaceUtf8) {
            text.remove_prefix(kIdeographicSpaceUtf8.size());
            continue;
        }
        break;
    }

    while (!text.empty()) {
        if (detail::is_ascii_whitespace(text.back())) {
            text.remove_suffix(1U);
            continue;
        }
        if (text.size() >= kNbspUtf8.size() &&
            text.substr(text.size() - kNbspUtf8.size()) == kNbspUtf8) {
            text.remove_suffix(kNbspUtf8.size());
            continue;
        }
        if (text.size() >= kIdeographicSpaceUtf8.size() &&
            text.substr(text.size() - kIdeographicSpaceUtf8.size()) ==
                kIdeographicSpaceUtf8) {
            text.remove_suffix(kIdeographicSpaceUtf8.size());
            continue;
        }
        break;
    }
    return text;
}

[[nodiscard]] constexpr int opener_digit_value(char32_t cp) noexcept {
    if (cp >= U'0' && cp <= U'9') {
        return static_cast<int>(cp - U'0');
    }
    if (cp >= kFullwidthDigitZero && cp <= kFullwidthDigitNine) {
        return static_cast<int>(cp - kFullwidthDigitZero);
    }
    return -1;
}

[[nodiscard]] constexpr bool is_opener_delimiter(char32_t cp) noexcept {
    return cp == U'.' || cp == U')' || cp == U':' || cp == kFullwidthFullStop ||
           cp == kFullwidthRightParen || cp == kFullwidthColon;
}

[[nodiscard]] constexpr bool is_decimal_or_time_delimiter(char32_t cp) noexcept {
    return cp == U'.' || cp == U':' || cp == kFullwidthFullStop ||
           cp == kFullwidthColon;
}

[[nodiscard]] std::size_t consume_markdown_stars(std::string_view text,
                                                 std::size_t pos,
                                                 std::size_t max_stars) noexcept {
    std::size_t count = 0U;
    while (pos + count < text.size() && text[pos + count] == '*' &&
           count < max_stars) {
        ++count;
    }
    return pos + count;
}

[[nodiscard]] char32_t decode_or_raw_byte(std::string_view text,
                                          std::size_t& idx) noexcept {
    char32_t cp = 0U;
    if (try_decode_utf8_codepoint(text, idx, cp)) {
        return cp;
    }
    const auto raw = static_cast<unsigned char>(text[idx]);
    ++idx;
    return static_cast<char32_t>(raw);
}

}  // namespace

bool try_decode_utf8_codepoint(std::string_view text,
                               std::size_t& index,
                               char32_t& codepoint_out) noexcept {
    if (index >= text.size()) {
        return false;
    }
    std::uint32_t state = detail::kUtf8DfaAccept;
    char32_t cp = 0U;
    std::size_t cursor = index;
    while (cursor < text.size()) {
        const auto byte = static_cast<unsigned char>(text[cursor]);
        ++cursor;
        if (detail::utf8_dfa_step(state, cp, byte) == detail::kUtf8DfaReject) {
            return false;
        }
        if (state == detail::kUtf8DfaAccept) {
            index = cursor;
            codepoint_out = cp;
            return true;
        }
    }
    return false;
}

bool append_folded_latin_diacritic(char32_t cp, std::string& out) {
    switch (cp) {
    case U'\u00C0':
    case U'\u00C1':
    case U'\u00C2':
    case U'\u00C3':
    case U'\u00C4':
    case U'\u00C5':
    case U'\u0100':
    case U'\u0102':
    case U'\u0104':
        out.push_back('A');
        return true;
    case U'\u00E0':
    case U'\u00E1':
    case U'\u00E2':
    case U'\u00E3':
    case U'\u00E4':
    case U'\u00E5':
    case U'\u0101':
    case U'\u0103':
    case U'\u0105':
        out.push_back('a');
        return true;
    case U'\u00C6':
        out += "AE";
        return true;
    case U'\u00E6':
        out += "ae";
        return true;
    case U'\u00C7':
    case U'\u0106':
    case U'\u0108':
    case U'\u010A':
    case U'\u010C':
        out.push_back('C');
        return true;
    case U'\u00E7':
    case U'\u0107':
    case U'\u0109':
    case U'\u010B':
    case U'\u010D':
        out.push_back('c');
        return true;
    case U'\u00C8':
    case U'\u00C9':
    case U'\u00CA':
    case U'\u00CB':
    case U'\u0112':
    case U'\u0114':
    case U'\u0116':
    case U'\u0118':
    case U'\u011A':
        out.push_back('E');
        return true;
    case U'\u00E8':
    case U'\u00E9':
    case U'\u00EA':
    case U'\u00EB':
    case U'\u0113':
    case U'\u0115':
    case U'\u0117':
    case U'\u0119':
    case U'\u011B':
        out.push_back('e');
        return true;
    case U'\u00CC':
    case U'\u00CD':
    case U'\u00CE':
    case U'\u00CF':
    case U'\u0128':
    case U'\u012A':
    case U'\u012C':
    case U'\u012E':
    case U'\u0130':
        out.push_back('I');
        return true;
    case U'\u00EC':
    case U'\u00ED':
    case U'\u00EE':
    case U'\u00EF':
    case U'\u0129':
    case U'\u012B':
    case U'\u012D':
    case U'\u012F':
    case U'\u0131':
        out.push_back('i');
        return true;
    case U'\u00D1':
    case U'\u0143':
    case U'\u0145':
    case U'\u0147':
        out.push_back('N');
        return true;
    case U'\u00F1':
    case U'\u0144':
    case U'\u0146':
    case U'\u0148':
        out.push_back('n');
        return true;
    case U'\u00D2':
    case U'\u00D3':
    case U'\u00D4':
    case U'\u00D5':
    case U'\u00D6':
    case U'\u00D8':
    case U'\u014C':
    case U'\u014E':
    case U'\u0150':
        out.push_back('O');
        return true;
    case U'\u00F2':
    case U'\u00F3':
    case U'\u00F4':
    case U'\u00F5':
    case U'\u00F6':
    case U'\u00F8':
    case U'\u014D':
    case U'\u014F':
    case U'\u0151':
        out.push_back('o');
        return true;
    case U'\u0152':
        out += "OE";
        return true;
    case U'\u0153':
        out += "oe";
        return true;
    case U'\u00DF':
        out += "ss";
        return true;
    case U'\u00D9':
    case U'\u00DA':
    case U'\u00DB':
    case U'\u00DC':
    case U'\u0168':
    case U'\u016A':
    case U'\u016C':
    case U'\u016E':
    case U'\u0170':
    case U'\u0172':
        out.push_back('U');
        return true;
    case U'\u00F9':
    case U'\u00FA':
    case U'\u00FB':
    case U'\u00FC':
    case U'\u0169':
    case U'\u016B':
    case U'\u016D':
    case U'\u016F':
    case U'\u0171':
    case U'\u0173':
        out.push_back('u');
        return true;
    case U'\u00DD':
    case U'\u0178':
        out.push_back('Y');
        return true;
    case U'\u00FD':
    case U'\u00FF':
        out.push_back('y');
        return true;
    default:
        return false;
    }
}

bool append_folded_common_typography(char32_t cp, std::string& out) {
    switch (cp) {
    case U'\u2018':
    case U'\u2019':
    case U'\u201A':
    case U'\u201B':
    case U'\u2032':
    case U'\u2039':
    case U'\u203A':
    case U'\uFF07':
        out.push_back('\'');
        return true;
    case U'\u00AB':
    case U'\u00BB':
    case U'\u201C':
    case U'\u201D':
    case U'\u201E':
    case U'\u201F':
    case U'\u2033':
    case U'\uFF02':
        out.push_back('"');
        return true;
    case U'\u2013':
    case U'\u2014':
    case U'\u2015':
    case U'\u2500':
    case U'\u2501':
    case U'\u2E3A':
    case U'\u2E3B':
        out += "--";
        return true;
    case U'\u2010':
    case U'\u2011':
    case U'\u2012':
    case U'\u2212':
        out.push_back('-');
        return true;
    case U'\u301C':
    case U'\uFF5E':
        out.push_back('~');
        return true;
    case U'\u2026':
    case U'\u22EF':
        out += "...";
        return true;
    case U'\u00A0':
    case U'\u1680':
    case U'\u2000':
    case U'\u2001':
    case U'\u2002':
    case U'\u2003':
    case U'\u2004':
    case U'\u2005':
    case U'\u2006':
    case U'\u2007':
    case U'\u2008':
    case U'\u2009':
    case U'\u200A':
    case U'\u202F':
    case U'\u205F':
    case U'\u3000':
        out.push_back(' ');
        return true;
    case U'\u00AD':
    case U'\u200B':
    case U'\u200C':
    case U'\u200D':
    case U'\u2060':
    case U'\uFEFF':
        return true;
    default:
        return false;
    }
}

std::string_view unwrap_markdown_code_fence(std::string_view text) noexcept {
    const std::string_view trimmed = trim_ascii_and_unicode_spaces(text);
    if (trimmed.size() < kMarkdownCodeFence.size() ||
        trimmed.substr(0U, kMarkdownCodeFence.size()) != kMarkdownCodeFence) {
        return text;
    }

    const std::size_t first_nl = trimmed.find('\n');
    const std::size_t header_end =
        (first_nl == std::string_view::npos) ? trimmed.size() : first_nl;
    for (std::size_t i = kMarkdownCodeFence.size(); i < header_end; ++i) {
        if (!is_valid_fence_info_char(trimmed[i])) {
            return text;
        }
    }

    if (first_nl == std::string_view::npos) {
        return {};
    }

    std::string_view body = trimmed.substr(first_nl + 1U);
    if (body.size() >= kMarkdownCodeFence.size() &&
        body.substr(body.size() - kMarkdownCodeFence.size()) ==
            kMarkdownCodeFence) {
        body.remove_suffix(kMarkdownCodeFence.size());
    }
    return body;
}

ParsedNumberedOpener parse_numbered_line_opener(std::string_view trimmed_line) {
    ParsedNumberedOpener out;
    std::size_t idx = 0U;
    const std::size_t after_lead_stars =
        consume_markdown_stars(trimmed_line, idx, kMaxMarkdownEmphasisStars);
    const std::size_t lead_stars = after_lead_stars - idx;
    idx = after_lead_stars;

    bool negative_sign = false;
    if (idx < trimmed_line.size() && trimmed_line[idx] == '-') {
        negative_sign = true;
        ++idx;
    }

    int parsed_num = 0;
    bool has_digit = false;
    bool overflowed = false;
    while (idx < trimmed_line.size()) {
        const std::size_t before = idx;
        const char32_t cp = decode_or_raw_byte(trimmed_line, idx);
        const int dv = opener_digit_value(cp);
        if (dv < 0) {
            idx = before;
            break;
        }
        has_digit = true;
        if (parsed_num > (std::numeric_limits<int>::max() - dv) / kDecimalRadix) {
            overflowed = true;
        } else {
            parsed_num = parsed_num * kDecimalRadix + dv;
        }
    }

    if (!has_digit) {
        return out;
    }

    std::size_t stars_closed = 0U;
    if (lead_stars > 0U) {
        const std::size_t after_stars =
            consume_markdown_stars(trimmed_line, idx, lead_stars);
        stars_closed = after_stars - idx;
        idx = after_stars;
    }

    if (idx >= trimmed_line.size()) {
        return out;
    }

    const char32_t delim_cp = decode_or_raw_byte(trimmed_line, idx);
    if (!is_opener_delimiter(delim_cp)) {
        return out;
    }

    if (is_decimal_or_time_delimiter(delim_cp) && idx < trimmed_line.size()) {
        std::size_t peek = idx;
        const char32_t next_cp = decode_or_raw_byte(trimmed_line, peek);
        if (opener_digit_value(next_cp) >= 0) {
            return out;
        }
    }

    if (negative_sign || overflowed) {
        out.kind = NumberedOpenerKind::MalformedOpener;
        return out;
    }

    if (lead_stars > stars_closed) {
        idx = consume_markdown_stars(
            trimmed_line, idx, lead_stars - stars_closed);
    }

    const std::string_view rest =
        trim_ascii_and_unicode_spaces(trimmed_line.substr(idx));
    if (rest.empty()) {
        out.kind = NumberedOpenerKind::BareOpenerOnly;
        out.number = parsed_num;
        return out;
    }

    out.kind = NumberedOpenerKind::ValidItem;
    out.number = parsed_num;
    out.body.assign(rest.data(), rest.size());
    return out;
}

}  // namespace vn::llm
