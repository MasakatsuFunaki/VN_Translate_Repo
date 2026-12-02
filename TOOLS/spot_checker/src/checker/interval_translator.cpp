// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "checker/interval_translator.h"

#include "common/utf8_text.h"
#include "detector/h_scene_dumper.h"
#include "domain/vn_line_syntax.h"
#include "ports/clock_and_logger.h"
#include "ports/file_store.h"
#include "ports/llm_transport.h"

#include <boost/json.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spot_checker {
namespace {

namespace bj = boost::json;
namespace fs = std::filesystem;

constexpr int kJsonIndentSpaces = 2;
constexpr std::size_t kDecimalRadix = 10;
constexpr std::size_t kBisectDivisor = 2;
constexpr std::size_t kMaxMarkdownEmphasisStars = 2;
constexpr std::size_t kMaxSpeakerStripPasses = 2;
constexpr std::size_t kMaxToneGuideAncestorHops = 2;
constexpr std::size_t kEstimatedTokensPerLine = 256;
constexpr int kMinLocalMaxOutputTokens = 1024;
constexpr int kMaxLocalMaxOutputTokens = 4096;
constexpr int kHttpStatusUnset = 0;
constexpr int kHttpStatusRequestTimeout = 408;
constexpr int kHttpStatusTooManyRequests = 429;
constexpr int kHttpStatusServerErrorMin = 500;
constexpr std::uint8_t kFirstNonAsciiByte = 0x80U;
constexpr char32_t kFullwidthZeroCp = 0xFF10U;
constexpr char32_t kFullwidthNineCp = 0xFF19U;
constexpr char32_t kFullwidthFullStopCp = 0xFF0EU;
constexpr char32_t kFullwidthRightParenCp = 0xFF09U;
constexpr char32_t kFullwidthColonCp = 0xFF1AU;
constexpr char32_t kFullwidthAsciiFirstCp = 0xFF01U;
constexpr char32_t kFullwidthAsciiLastCp = 0xFF5EU;
constexpr char32_t kFullwidthAsciiOffset = 0xFEE0U;
constexpr char32_t kIdeographicSpaceCp = 0x3000U;

constexpr std::string_view kIndexFilename = "index.json";
constexpr std::string_view kNarrationSpeaker = "NARRATION";
constexpr std::string_view kMarkdownFence = "```";
constexpr std::string_view kToneOfNovelFilename = "TONE_OF_NOVEL.md";
constexpr std::string_view kToneShortFilename = "TONE.md";

bj::string_view to_bj_sv(std::string_view sv) noexcept {
    return bj::string_view(sv.data(), sv.size());
}

std::string sv_from_bj(const bj::string& s) {
    return std::string(s.c_str(), s.size());
}

bool is_ascii_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

bool is_ascii_alpha(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

char lower_ascii_char(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

bool equals_ascii_ci(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (lower_ascii_char(a[i]) != lower_ascii_char(b[i])) {
            return false;
        }
    }
    return true;
}

bool is_horizontal_ws(char c) noexcept {
    return c == ' ' || c == '\t';
}

bool starts_with_horizontal_ws_or_end(std::string_view s) noexcept {
    if (s.empty()) {
        return true;
    }
    if (is_horizontal_ws(s.front())) {
        return true;
    }
    std::size_t idx = 0;
    return utf8_next(s, idx) == kIdeographicSpaceCp;
}

std::string escape_for_prompt(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r') {
            out += "\\r\\n";
            if (i + 1U < text.size() && text[i + 1U] == '\n') {
                ++i;
            }
            continue;
        }
        if (text[i] == '\n') {
            out += "\\n";
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

void append_indent(std::string& out, int depth) {
    const int spaces = depth * kJsonIndentSpaces;
    if (spaces > 0) {
        out.append(static_cast<std::size_t>(spaces), ' ');
    }
}

void pretty_format_json(const bj::value& val, int depth, std::string& out) {
    if (val.is_object()) {
        const bj::object& obj = val.as_object();
        if (obj.empty()) {
            out += "{}";
            return;
        }
        out += "{\n";
        std::size_t idx = 0;
        for (const auto& kv : obj) {
            append_indent(out, depth + 1);
            out += bj::serialize(bj::value(kv.key()));
            out += ": ";
            pretty_format_json(kv.value(), depth + 1, out);
            ++idx;
            if (idx < obj.size()) {
                out.push_back(',');
            }
            out.push_back('\n');
        }
        append_indent(out, depth);
        out.push_back('}');
        return;
    }

    if (val.is_array()) {
        const bj::array& arr = val.as_array();
        if (arr.empty()) {
            out += "[]";
            return;
        }
        out += "[\n";
        for (std::size_t i = 0; i < arr.size(); ++i) {
            append_indent(out, depth + 1);
            pretty_format_json(arr[i], depth + 1, out);
            if (i + 1U < arr.size()) {
                out.push_back(',');
            }
            out.push_back('\n');
        }
        append_indent(out, depth);
        out.push_back(']');
        return;
    }

    out += bj::serialize(val);
}

std::string serialize_pretty_json(const bj::value& root) {
    std::string out;
    pretty_format_json(root, 0, out);
    out.push_back('\n');
    return out;
}

void append_degree_unit(std::string& out,
                        std::string_view unit,
                        std::string_view src,
                        std::size_t next_idx,
                        bool space_before_alpha) {
    if (!out.empty() && out.back() != ' ') {
        out.push_back(' ');
    }
    out.append(unit);
    if (space_before_alpha && next_idx < src.size() &&
        is_ascii_alpha(src[next_idx])) {
        out.push_back(' ');
    }
}

constexpr bool is_foldable_fullwidth_ascii(char32_t cp) noexcept {
    if (cp < kFullwidthAsciiFirstCp || cp > kFullwidthAsciiLastCp) {
        return false;
    }
    // Preserve fullwidth structural markup delimiters (< > [ \ ] |).
    return cp != 0xFF1CU && cp != 0xFF1EU && cp != 0xFF3BU &&
           cp != 0xFF3CU && cp != 0xFF3DU && cp != 0xFF5CU;
}

bool append_folded_latin_letter(char32_t cp, std::string& out) {
    switch (cp) {
    case 0x00C0U: case 0x00C1U: case 0x00C2U: case 0x00C3U:
    case 0x00C4U: case 0x00C5U: case 0x0100U: case 0x0102U:
    case 0x0104U:
        out.push_back('A');
        return true;
    case 0x00E0U: case 0x00E1U: case 0x00E2U: case 0x00E3U:
    case 0x00E4U: case 0x00E5U: case 0x0101U: case 0x0103U:
    case 0x0105U:
        out.push_back('a');
        return true;
    case 0x00C6U:
        out += "AE";
        return true;
    case 0x00E6U:
        out += "ae";
        return true;
    case 0x00C7U: case 0x0106U: case 0x0108U: case 0x010AU: case 0x010CU:
        out.push_back('C');
        return true;
    case 0x00E7U: case 0x0107U: case 0x0109U: case 0x010BU: case 0x010DU:
        out.push_back('c');
        return true;
    case 0x00D0U: case 0x010EU: case 0x0110U:
        out.push_back('D');
        return true;
    case 0x00F0U: case 0x010FU: case 0x0111U:
        out.push_back('d');
        return true;
    case 0x00C8U: case 0x00C9U: case 0x00CAU: case 0x00CBU:
    case 0x0112U: case 0x0114U: case 0x0116U: case 0x0118U: case 0x011AU:
        out.push_back('E');
        return true;
    case 0x00E8U: case 0x00E9U: case 0x00EAU: case 0x00EBU:
    case 0x0113U: case 0x0115U: case 0x0117U: case 0x0119U: case 0x011BU:
        out.push_back('e');
        return true;
    case 0x011CU: case 0x011EU: case 0x0120U: case 0x0122U:
        out.push_back('G');
        return true;
    case 0x011DU: case 0x011FU: case 0x0121U: case 0x0123U:
        out.push_back('g');
        return true;
    case 0x0124U: case 0x0126U:
        out.push_back('H');
        return true;
    case 0x0125U: case 0x0127U:
        out.push_back('h');
        return true;
    case 0x00CCU: case 0x00CDU: case 0x00CEU: case 0x00CFU:
    case 0x0128U: case 0x012AU: case 0x012CU: case 0x012EU: case 0x0130U:
        out.push_back('I');
        return true;
    case 0x00ECU: case 0x00EDU: case 0x00EEU: case 0x00EFU:
    case 0x0129U: case 0x012BU: case 0x012DU: case 0x012FU: case 0x0131U:
        out.push_back('i');
        return true;
    case 0x0134U:
        out.push_back('J');
        return true;
    case 0x0135U:
        out.push_back('j');
        return true;
    case 0x0136U:
        out.push_back('K');
        return true;
    case 0x0137U:
        out.push_back('k');
        return true;
    case 0x0139U: case 0x013BU: case 0x013DU: case 0x013FU: case 0x0141U:
        out.push_back('L');
        return true;
    case 0x013AU: case 0x013CU: case 0x013EU: case 0x0140U: case 0x0142U:
        out.push_back('l');
        return true;
    case 0x00D1U: case 0x0143U: case 0x0145U: case 0x0147U:
        out.push_back('N');
        return true;
    case 0x00F1U: case 0x0144U: case 0x0146U: case 0x0148U:
        out.push_back('n');
        return true;
    case 0x00D2U: case 0x00D3U: case 0x00D4U: case 0x00D5U:
    case 0x00D6U: case 0x00D8U: case 0x014CU: case 0x014EU: case 0x0150U:
        out.push_back('O');
        return true;
    case 0x00F2U: case 0x00F3U: case 0x00F4U: case 0x00F5U:
    case 0x00F6U: case 0x00F8U: case 0x014DU: case 0x014FU: case 0x0151U:
        out.push_back('o');
        return true;
    case 0x0152U:
        out += "OE";
        return true;
    case 0x0153U:
        out += "oe";
        return true;
    case 0x0154U: case 0x0156U: case 0x0158U:
        out.push_back('R');
        return true;
    case 0x0155U: case 0x0157U: case 0x0159U:
        out.push_back('r');
        return true;
    case 0x015AU: case 0x015CU: case 0x015EU: case 0x0160U:
        out.push_back('S');
        return true;
    case 0x015BU: case 0x015DU: case 0x015FU: case 0x0161U:
        out.push_back('s');
        return true;
    case 0x00DFU:
        out += "ss";
        return true;
    case 0x0162U: case 0x0164U: case 0x0166U:
        out.push_back('T');
        return true;
    case 0x0163U: case 0x0165U: case 0x0167U:
        out.push_back('t');
        return true;
    case 0x00D9U: case 0x00DAU: case 0x00DBU: case 0x00DCU:
    case 0x0168U: case 0x016AU: case 0x016CU: case 0x016EU:
    case 0x0170U: case 0x0172U:
        out.push_back('U');
        return true;
    case 0x00F9U: case 0x00FAU: case 0x00FBU: case 0x00FCU:
    case 0x0169U: case 0x016BU: case 0x016DU: case 0x016FU:
    case 0x0171U: case 0x0173U:
        out.push_back('u');
        return true;
    case 0x0174U:
        out.push_back('W');
        return true;
    case 0x0175U:
        out.push_back('w');
        return true;
    case 0x00DDU: case 0x0176U: case 0x0178U:
        out.push_back('Y');
        return true;
    case 0x00FDU: case 0x00FFU: case 0x0177U:
        out.push_back('y');
        return true;
    case 0x0179U: case 0x017BU: case 0x017DU:
        out.push_back('Z');
        return true;
    case 0x017AU: case 0x017CU: case 0x017EU:
        out.push_back('z');
        return true;
    default:
        return false;
    }
}

bool is_strict_7bit_ascii(std::string_view text) noexcept {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto b = static_cast<std::uint8_t>(text[i]);
        if (b >= 0x20U && b <= 0x7EU) {
            continue;
        }
        if (b == static_cast<std::uint8_t>('\n')) {
            continue;
        }
        if (b == static_cast<std::uint8_t>('\r') && i + 1U < text.size() &&
            text[i + 1U] == '\n') {
            continue;
        }
        return false;
    }
    return true;
}

std::string_view strip_utf8_bom(std::string_view text) noexcept {
    constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";
    if (text.size() >= kUtf8Bom.size() &&
        text.compare(0U, kUtf8Bom.size(), kUtf8Bom) == 0) {
        text.remove_prefix(kUtf8Bom.size());
    }
    return text;
}

bool starts_with_dialogue_quote_or_paren(std::string_view body) noexcept {
    const std::string_view trimmed = trim_ascii_view(body);
    if (trimmed.empty()) {
        return false;
    }
    const char ch = trimmed.front();
    if (ch == '"' || ch == '\'' || ch == '(') {
        return true;
    }
    return trimmed.rfind("「", 0) == 0 || trimmed.rfind("『", 0) == 0 ||
           trimmed.rfind("（", 0) == 0;
}

std::string strip_dialogue_speaker_header(std::string_view jp_text,
                                          std::string* out_speaker = nullptr) {
    constexpr std::size_t kMaxInlineSpeakerHeaderBytes = 35U;
    constexpr std::size_t kMaxInlineSpeakerHeaderCodepoints = 20U;

    std::size_t nl_pos = jp_text.find("\r\n");
    std::size_t sep_len = 2U;
    if (nl_pos == std::string_view::npos) {
        nl_pos = jp_text.find('\n');
        sep_len = 1U;
    }
    if (nl_pos == std::string_view::npos || nl_pos == 0U ||
        nl_pos > kMaxInlineSpeakerHeaderBytes) {
        return std::string(jp_text);
    }

    const std::string_view body = jp_text.substr(nl_pos + sep_len);
    if (!starts_with_dialogue_quote_or_paren(body)) {
        return std::string(jp_text);
    }

    const std::string_view raw_header =
        trim_ascii_view(jp_text.substr(0U, nl_pos));
    if (raw_header.empty() ||
        utf8_codepoint_count(raw_header) > kMaxInlineSpeakerHeaderCodepoints) {
        return std::string(jp_text);
    }
    if (raw_header.rfind("　", 0) == 0 || raw_header.rfind("「", 0) == 0 ||
        raw_header.rfind("『", 0) == 0 || raw_header.rfind("（", 0) == 0 ||
        raw_header.rfind("―", 0) == 0 || raw_header.rfind("…", 0) == 0) {
        return std::string(jp_text);
    }
    if (raw_header.find("。") != std::string_view::npos ||
        raw_header.find("、") != std::string_view::npos ||
        raw_header.find("！") != std::string_view::npos ||
        raw_header.find("？") != std::string_view::npos ||
        raw_header.find("…") != std::string_view::npos ||
        raw_header.find("―") != std::string_view::npos ||
        raw_header.find("—") != std::string_view::npos ||
        raw_header.find("「") != std::string_view::npos ||
        raw_header.find("」") != std::string_view::npos ||
        raw_header.find("『") != std::string_view::npos ||
        raw_header.find("』") != std::string_view::npos) {
        return std::string(jp_text);
    }

    const bool allow_h_parens = has_speaker_h_tag_suffix(raw_header);
    for (const char ch : raw_header) {
        if (ch == '"' || ch == '\'' || ch == '.' || ch == ',' || ch == ';' ||
            ch == ':' || ch == '!' || ch == '?' || ch == '[' ||
            (ch == '(' && !allow_h_parens)) {
            return std::string(jp_text);
        }
    }

    if (out_speaker != nullptr) {
        out_speaker->assign(raw_header);
    }
    return std::string(body);
}

std::string extract_angle_tag_name_lower(std::string_view tok) {
    if (tok.size() < 3U || tok.front() != '<' || tok.back() != '>') {
        return {};
    }
    std::size_t pos = 1U;
    if (tok[pos] == '/') {
        ++pos;
    } else if (tok[pos] == '!') {
        return {};
    }
    const std::size_t start = pos;
    while (pos < tok.size() - 1U) {
        const char ch = tok[pos];
        if (is_ascii_alpha(ch) || is_ascii_digit(ch) || ch == '_' || ch == '-') {
            ++pos;
        } else {
            break;
        }
    }
    if (pos == start) {
        return {};
    }
    return to_lower_ascii(tok.substr(start, pos - start));
}

std::vector<std::string> filter_ascii_translatable_control_tokens(
    const std::vector<std::string>& raw_tokens) {
    std::vector<std::string> filtered;
    filtered.reserve(raw_tokens.size());
    std::vector<std::string> skipped_open_tags;

    for (const std::string& tok : raw_tokens) {
        const bool is_angle =
            tok.size() >= 2U && tok.front() == '<' && tok.back() == '>';
        if (is_angle && !is_strict_7bit_ascii(tok)) {
            const bool is_closing = tok.size() >= 3U && tok[1U] == '/';
            const bool is_self_closing =
                tok.size() >= 3U && tok[tok.size() - 2U] == '/';
            if (!is_closing && !is_self_closing) {
                const std::string name = extract_angle_tag_name_lower(tok);
                if (!name.empty()) {
                    skipped_open_tags.push_back(name);
                }
            }
            continue;
        }
        if (is_angle && tok.size() >= 3U && tok[1U] == '/' &&
            !skipped_open_tags.empty()) {
            const std::string close_name = extract_angle_tag_name_lower(tok);
            for (std::size_t k = skipped_open_tags.size(); k > 0U; --k) {
                if (skipped_open_tags[k - 1U] == close_name) {
                    skipped_open_tags.erase(
                        skipped_open_tags.begin() +
                        static_cast<std::ptrdiff_t>(k - 1U));
                    goto next_token;
                }
            }
        }
        filtered.push_back(tok);
    next_token:;
    }
    return filtered;
}

std::vector<std::string_view> split_raw_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        std::size_t end = pos;
        while (end < text.size() && text[end] != '\n' && text[end] != '\r') {
            ++end;
        }
        lines.push_back(text.substr(pos, end - pos));
        if (end >= text.size()) {
            break;
        }
        if (text[end] == '\r' && end + 1U < text.size() && text[end + 1U] == '\n') {
            pos = end + 2U;
        } else {
            pos = end + 1U;
        }
    }
    return lines;
}

bool starts_with_fence(std::string_view trimmed_line) noexcept {
    return trimmed_line.size() >= kMarkdownFence.size() &&
           trimmed_line.compare(0U, kMarkdownFence.size(), kMarkdownFence) == 0;
}

std::vector<std::string_view> strip_outer_markdown_fence(
    std::vector<std::string_view> lines) {
    std::size_t first = 0;
    while (first < lines.size() && trim_ascii_view(lines[first]).empty()) {
        ++first;
    }
    if (first >= lines.size()) {
        return {};
    }
    std::size_t last = lines.size() - 1U;
    while (last > first && trim_ascii_view(lines[last]).empty()) {
        --last;
    }

    const std::string_view first_trim = trim_ascii_view(lines[first]);
    const std::string_view last_trim = trim_ascii_view(lines[last]);

    if (first == last && starts_with_fence(first_trim) &&
        first_trim.size() >= kMarkdownFence.size() * 2U &&
        first_trim.compare(first_trim.size() - kMarkdownFence.size(),
                           kMarkdownFence.size(),
                           kMarkdownFence) == 0) {
        std::string_view inner = first_trim.substr(
            kMarkdownFence.size(),
            first_trim.size() - kMarkdownFence.size() * 2U);
        return {trim_ascii_view(inner)};
    }

    if (starts_with_fence(first_trim)) {
        ++first;
        if (last >= first && last_trim == kMarkdownFence) {
            --last;
        }
    }

    if (first > last) {
        return {};
    }
    return std::vector<std::string_view>(
        lines.begin() + static_cast<std::ptrdiff_t>(first),
        lines.begin() + static_cast<std::ptrdiff_t>(last + 1U));
}

bool parse_digit_run(std::string_view text,
                     std::size_t& pos,
                     std::size_t& out_num) noexcept {
    std::size_t value = 0;
    std::size_t digit_count = 0;
    constexpr std::size_t kMaxBeforeMul =
        std::numeric_limits<std::size_t>::max() / kDecimalRadix;

    while (pos < text.size()) {
        const std::size_t saved = pos;
        const char32_t cp = utf8_next(text, pos);
        std::size_t digit = 0;
        if (cp >= U'0' && cp <= U'9') {
            digit = static_cast<std::size_t>(cp - U'0');
        } else if (cp >= kFullwidthZeroCp && cp <= kFullwidthNineCp) {
            digit = static_cast<std::size_t>(cp - kFullwidthZeroCp);
        } else {
            pos = saved;
            break;
        }
        if (value > kMaxBeforeMul) {
            return false;
        }
        const std::size_t scaled = value * kDecimalRadix;
        if (digit > std::numeric_limits<std::size_t>::max() - scaled) {
            return false;
        }
        value = scaled + digit;
        ++digit_count;
    }

    if (digit_count == 0U) {
        return false;
    }
    out_num = value;
    return true;
}

bool try_parse_numbered_opener(std::string_view trimmed_line,
                               std::size_t& out_num,
                               std::string_view& out_body) noexcept {
    if (trimmed_line.empty()) {
        return false;
    }

    std::size_t pos = 0;
    std::size_t leading_stars = 0;
    while (pos < trimmed_line.size() && trimmed_line[pos] == '*' &&
           leading_stars < kMaxMarkdownEmphasisStars) {
        ++pos;
        ++leading_stars;
    }

    // Form A: `[N]` (optionally followed by `.` / `)` / `:` and matching `*`).
    if (pos < trimmed_line.size() && trimmed_line[pos] == '[') {
        ++pos;
        std::size_t num = 0;
        if (!parse_digit_run(trimmed_line, pos, num)) {
            return false;
        }
        if (pos >= trimmed_line.size() || trimmed_line[pos] != ']') {
            return false;
        }
        ++pos;
        std::size_t closing_stars = 0;
        while (pos < trimmed_line.size() && trimmed_line[pos] == '*' &&
               closing_stars < leading_stars) {
            ++pos;
            ++closing_stars;
        }
        if (pos < trimmed_line.size() &&
            (trimmed_line[pos] == '.' || trimmed_line[pos] == ':' ||
             trimmed_line[pos] == ')')) {
            ++pos;
        }
        while (pos < trimmed_line.size() && trimmed_line[pos] == '*' &&
               closing_stars < leading_stars) {
            ++pos;
            ++closing_stars;
        }
        const std::string_view rest = trimmed_line.substr(pos);
        if (!rest.empty() && is_ascii_digit(rest.front())) {
            return false;
        }
        out_num = num;
        out_body = trim_ascii_view(rest);
        return true;
    }

    // Form B: `N.`, `N)`, `N:`, `*N.*`, `**N.**`, or fullwidth `Ｎ．` / `Ｎ）` / `Ｎ：`.
    std::size_t num = 0;
    if (!parse_digit_run(trimmed_line, pos, num)) {
        return false;
    }

    std::size_t closing_stars = 0;
    while (pos < trimmed_line.size() && trimmed_line[pos] == '*' &&
           closing_stars < leading_stars) {
        ++pos;
        ++closing_stars;
    }

    if (pos >= trimmed_line.size()) {
        return false;
    }

    const std::size_t delim_pos = pos;
    const char32_t delim_cp = utf8_next(trimmed_line, pos);
    const bool is_ascii_dot_or_colon = (delim_cp == U'.' || delim_cp == U':');
    const bool is_ascii_paren = (delim_cp == U')');
    const bool is_fullwidth_delim =
        (delim_cp == kFullwidthFullStopCp || delim_cp == kFullwidthRightParenCp ||
         delim_cp == kFullwidthColonCp);
    if (!is_ascii_dot_or_colon && !is_ascii_paren && !is_fullwidth_delim) {
        (void)delim_pos;
        return false;
    }

    while (pos < trimmed_line.size() && trimmed_line[pos] == '*' &&
           closing_stars < leading_stars) {
        ++pos;
        ++closing_stars;
    }

    const std::string_view rest = trimmed_line.substr(pos);
    // Reject decimal numbers ("3.5") and timestamps ("10:30").
    if (is_ascii_dot_or_colon && !starts_with_horizontal_ws_or_end(rest)) {
        return false;
    }
    if (is_ascii_paren && !rest.empty() && is_ascii_digit(rest.front())) {
        return false;
    }

    out_num = num;
    out_body = trim_ascii_view(rest);
    return true;
}

bool speaker_matches(std::string_view candidate,
                     std::string_view expected_speaker) noexcept {
    const std::string_view clean = trim_ascii_view(candidate);
    if (clean.empty()) {
        return false;
    }
    if (equals_ascii_ci(clean, kNarrationSpeaker)) {
        return true;
    }
    if (!expected_speaker.empty() &&
        equals_ascii_ci(clean, trim_ascii_view(expected_speaker))) {
        return true;
    }
    return false;
}

std::string strip_echoed_local_speaker(std::string_view raw_line,
                                       std::string_view expected_speaker) {
    std::string current = trim_ascii(raw_line);
    for (std::size_t pass = 0; pass < kMaxSpeakerStripPasses; ++pass) {
        const std::string_view view(current);
        if (view.empty()) {
            break;
        }
        if (view.front() == '[') {
            const std::size_t close = view.find(']');
            if (close != std::string_view::npos &&
                close <= kMaxSpeakerPrefixHeaderBytes + 2U) {
                const std::string_view inner = view.substr(1U, close - 1U);
                if (speaker_matches(inner, expected_speaker)) {
                    std::size_t rest_pos = close + 1U;
                    if (rest_pos < view.size() && view[rest_pos] == ':') {
                        ++rest_pos;
                    }
                    current = trim_ascii(view.substr(rest_pos));
                    continue;
                }
            }
        }
        const std::size_t colon = view.find(':');
        if (colon != std::string_view::npos &&
            colon <= kMaxSpeakerPrefixHeaderBytes) {
            const std::string_view prefix = view.substr(0U, colon);
            if (speaker_matches(prefix, expected_speaker)) {
                current = trim_ascii(view.substr(colon + 1U));
                continue;
            }
        }
        break;
    }
    return current;
}

bool is_safe_single_filename(std::string_view filename) noexcept {
    if (filename.empty() || filename == "." || filename == "..") {
        return false;
    }
    if (equals_ascii_ci(filename, kIndexFilename)) {
        return false;
    }
    if (filename.back() == ' ' || filename.back() == '.') {
        return false;
    }
    for (char c : filename) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20U || c == '/' || c == '\\' || c == ':' || c == '<' ||
            c == '>' || c == '"' || c == '|' || c == '?' || c == '*') {
            return false;
        }
    }
    if (filename.find("..") != std::string_view::npos) {
        return false;
    }
    return true;
}

Status parse_json_optional_size(const bj::object& obj,
                                std::string_view key,
                                std::optional<std::size_t>& out,
                                std::string_view ctx_label) {
    out.reset();
    const bj::value* v = obj.if_contains(to_bj_sv(key));
    if (v == nullptr || v->is_null()) {
        return Status::ok();
    }
    if (v->is_uint64()) {
        out = static_cast<std::size_t>(v->as_uint64());
        return Status::ok();
    }
    if (v->is_int64() && v->as_int64() >= 0) {
        out = static_cast<std::size_t>(v->as_int64());
        return Status::ok();
    }
    return Status::error(
        ErrorCode::CorruptJson,
        std::string(ctx_label) + ": invalid non-negative integer field '" +
            std::string(key) + "'");
}

Status parse_json_optional_double(const bj::object& obj,
                                  std::string_view key,
                                  std::optional<double>& out,
                                  std::string_view ctx_label) {
    out.reset();
    const bj::value* v = obj.if_contains(to_bj_sv(key));
    if (v == nullptr || v->is_null()) {
        return Status::ok();
    }
    double val = 0.0;
    if (v->is_double()) {
        val = v->as_double();
    } else if (v->is_int64()) {
        val = static_cast<double>(v->as_int64());
    } else if (v->is_uint64()) {
        val = static_cast<double>(v->as_uint64());
    } else {
        return Status::error(
            ErrorCode::CorruptJson,
            std::string(ctx_label) + ": invalid numeric field '" +
                std::string(key) + "'");
    }
    if (!std::isfinite(val)) {
        return Status::error(
            ErrorCode::CorruptJson,
            std::string(ctx_label) + ": non-finite numeric field '" +
                std::string(key) + "'");
    }
    out = val;
    return Status::ok();
}

Status parse_json_optional_string(const bj::object& obj,
                                  std::string_view key,
                                  std::optional<std::string>& out,
                                  std::string_view ctx_label) {
    out.reset();
    const bj::value* v = obj.if_contains(to_bj_sv(key));
    if (v == nullptr || v->is_null()) {
        return Status::ok();
    }
    if (!v->is_string()) {
        return Status::error(
            ErrorCode::CorruptJson,
            std::string(ctx_label) + ": field '" + std::string(key) +
                "' must be a string");
    }
    out = sv_from_bj(v->as_string());
    return Status::ok();
}

std::optional<std::string> json_optional_string(const bj::object& obj,
                                                std::string_view key) {
    const bj::value* v = obj.if_contains(to_bj_sv(key));
    if (v == nullptr || !v->is_string()) {
        return std::nullopt;
    }
    return sv_from_bj(v->as_string());
}

struct ParsedIntervalFile {
    std::size_t interval_index = 0;
    std::string filename;
    std::optional<std::string> input_path;
    std::string script_name;
    std::size_t global_start = 0;
    std::size_t global_end_exclusive = 0;
    std::size_t entry_index_start = 0;
    std::size_t entry_index_end_inclusive = 0;
    std::optional<std::size_t> active_cue_lines;
    std::optional<std::size_t> anchor_lines;
    std::optional<double> cue_density;
    std::vector<IntervalLine> context_before;
    std::vector<IntervalLine> lines;
    std::vector<IntervalLine> context_after;
};

Result<std::vector<IntervalLine>> parse_interval_line_array(
    const bj::array& arr,
    std::string_view array_label,
    std::string_view filename) {
    std::vector<IntervalLine> out;
    out.reserve(arr.size());
    for (std::size_t i = 0; i < arr.size(); ++i) {
        const std::string row_ctx = std::string(filename) + ": " +
                                    std::string(array_label) + "[" +
                                    std::to_string(i) + "]";
        if (!arr[i].is_object()) {
            return Result<std::vector<IntervalLine>>::failure(
                ErrorCode::CorruptJson, row_ctx + " is not a JSON object");
        }
        const bj::object& row = arr[i].as_object();
        const std::optional<std::string> jp = json_optional_string(row, "jp");
        if (!jp.has_value()) {
            return Result<std::vector<IntervalLine>>::failure(
                ErrorCode::CorruptJson, row_ctx + " missing string 'jp'");
        }

        std::optional<std::size_t> g_idx;
        std::optional<std::size_t> e_idx;
        std::optional<std::string> spk;
        std::optional<std::string> tier;
        std::optional<std::string> en;
        for (const Status st : {
                 parse_json_optional_size(row, "global_index", g_idx, row_ctx),
                 parse_json_optional_size(row, "entry_index", e_idx, row_ctx),
                 parse_json_optional_string(row, "speaker", spk, row_ctx),
                 parse_json_optional_string(row, "cue_tier", tier, row_ctx),
                 parse_json_optional_string(row, "en", en, row_ctx),
             }) {
            if (!st.is_ok()) {
                return Result<std::vector<IntervalLine>>::failure(st);
            }
        }

        IntervalLine line;
        line.global_index = g_idx.value_or(i);
        line.entry_index = e_idx.value_or(i);
        line.speaker = spk.value_or(std::string(kNarrationSpeaker));
        line.cue_tier = tier.value_or("");
        line.jp = *jp;
        line.en = en.value_or("");
        out.push_back(std::move(line));
    }
    return Result<std::vector<IntervalLine>>::success(std::move(out));
}

Result<ParsedIntervalFile> parse_interval_document(
    std::string_view raw_json,
    std::string_view filename,
    std::size_t fallback_index) {
    boost::system::error_code ec;
    const bj::value parsed = bj::parse(to_bj_sv(strip_utf8_bom(raw_json)), ec);
    if (ec || !parsed.is_object()) {
        return Result<ParsedIntervalFile>::failure(
            ErrorCode::CorruptJson,
            std::string(filename) + ": invalid interval JSON object");
    }
    const bj::object& obj = parsed.as_object();

    const bj::value* lines_v = obj.if_contains("lines");
    if (lines_v == nullptr || !lines_v->is_array()) {
        return Result<ParsedIntervalFile>::failure(
            ErrorCode::CorruptJson,
            std::string(filename) + ": missing array 'lines'");
    }
    Result<std::vector<IntervalLine>> lines_res =
        parse_interval_line_array(lines_v->as_array(), "lines", filename);
    if (!lines_res.is_ok()) {
        return Result<ParsedIntervalFile>::failure(lines_res.status());
    }

    std::optional<std::size_t> opt_idx;
    std::optional<std::string> opt_input_path;
    std::optional<std::string> opt_script_name;
    std::optional<std::size_t> opt_g_start;
    std::optional<std::size_t> opt_g_end;
    std::optional<std::size_t> opt_e_start;
    std::optional<std::size_t> opt_e_end;
    std::optional<std::size_t> opt_active_cues;
    std::optional<std::size_t> opt_anchors;
    std::optional<double> opt_density;

    for (const Status st : {
             parse_json_optional_size(obj, "interval_index", opt_idx, filename),
             parse_json_optional_string(
                 obj, "input_path", opt_input_path, filename),
             parse_json_optional_string(
                 obj, "script_name", opt_script_name, filename),
             parse_json_optional_size(obj, "global_start", opt_g_start, filename),
             parse_json_optional_size(
                 obj, "global_end_exclusive", opt_g_end, filename),
             parse_json_optional_size(
                 obj, "entry_index_start", opt_e_start, filename),
             parse_json_optional_size(
                 obj, "entry_index_end_inclusive", opt_e_end, filename),
             parse_json_optional_size(
                 obj, "active_cue_lines", opt_active_cues, filename),
             parse_json_optional_size(obj, "anchor_lines", opt_anchors, filename),
             parse_json_optional_double(obj, "cue_density", opt_density, filename),
         }) {
        if (!st.is_ok()) {
            return Result<ParsedIntervalFile>::failure(st);
        }
    }

    ParsedIntervalFile doc;
    doc.interval_index = opt_idx.value_or(fallback_index);
    doc.filename = std::string(filename);
    doc.input_path = std::move(opt_input_path);
    doc.script_name = opt_script_name.value_or("");
    doc.lines = std::move(lines_res.value());

    const std::size_t default_g_start =
        doc.lines.empty() ? 0U : doc.lines.front().global_index;
    const std::size_t default_g_end =
        doc.lines.empty() ? 0U : (doc.lines.back().global_index + 1U);
    const std::size_t default_e_start =
        doc.lines.empty() ? 0U : doc.lines.front().entry_index;
    const std::size_t default_e_end =
        doc.lines.empty() ? 0U : doc.lines.back().entry_index;

    doc.global_start = opt_g_start.value_or(default_g_start);
    doc.global_end_exclusive = opt_g_end.value_or(default_g_end);
    doc.entry_index_start = opt_e_start.value_or(default_e_start);
    doc.entry_index_end_inclusive = opt_e_end.value_or(default_e_end);
    doc.active_cue_lines = opt_active_cues;
    doc.anchor_lines = opt_anchors;
    doc.cue_density = opt_density;

    if (const bj::value* ctx_b = obj.if_contains("context_before");
        ctx_b != nullptr) {
        if (!ctx_b->is_array()) {
            return Result<ParsedIntervalFile>::failure(
                ErrorCode::CorruptJson,
                std::string(filename) + ": 'context_before' must be an array");
        }
        Result<std::vector<IntervalLine>> res =
            parse_interval_line_array(ctx_b->as_array(), "context_before", filename);
        if (!res.is_ok()) {
            return Result<ParsedIntervalFile>::failure(res.status());
        }
        doc.context_before = std::move(res.value());
    }

    if (const bj::value* ctx_a = obj.if_contains("context_after");
        ctx_a != nullptr) {
        if (!ctx_a->is_array()) {
            return Result<ParsedIntervalFile>::failure(
                ErrorCode::CorruptJson,
                std::string(filename) + ": 'context_after' must be an array");
        }
        Result<std::vector<IntervalLine>> res =
            parse_interval_line_array(ctx_a->as_array(), "context_after", filename);
        if (!res.is_ok()) {
            return Result<ParsedIntervalFile>::failure(res.status());
        }
        doc.context_after = std::move(res.value());
    }

    return Result<ParsedIntervalFile>::success(std::move(doc));
}

bj::object make_context_line_json(const IntervalLine& line) {
    bj::object obj;
    obj["global_index"] = static_cast<std::uint64_t>(line.global_index);
    obj["entry_index"] = static_cast<std::uint64_t>(line.entry_index);
    obj["speaker"] = to_bj_sv(line.speaker);
    if (!line.cue_tier.empty()) {
        obj["cue_tier"] = to_bj_sv(line.cue_tier);
    }
    obj["jp"] = to_bj_sv(line.jp);
    if (!line.en.empty()) {
        obj["en"] = to_bj_sv(line.en);
    }
    return obj;
}

bj::object make_translated_line_json(const IntervalLine& line,
                                     std::string_view en_text,
                                     bool failed) {
    bj::object obj;
    obj["global_index"] = static_cast<std::uint64_t>(line.global_index);
    obj["entry_index"] = static_cast<std::uint64_t>(line.entry_index);
    obj["speaker"] = to_bj_sv(line.speaker);
    if (!line.cue_tier.empty()) {
        obj["cue_tier"] = to_bj_sv(line.cue_tier);
    }
    obj["jp"] = to_bj_sv(line.jp);
    obj["en"] = to_bj_sv(en_text);
    if (failed) {
        obj["translation_failed"] = true;
    }
    return obj;
}

bj::object make_summary_json(const IntervalTranslationSummary& s) {
    bj::object obj;
    obj["interval_index"] = static_cast<std::uint64_t>(s.interval_index);
    obj["filename"] = to_bj_sv(s.filename);
    obj["script_name"] = to_bj_sv(s.script_name);
    obj["global_start"] = static_cast<std::uint64_t>(s.global_start);
    obj["global_end_exclusive"] =
        static_cast<std::uint64_t>(s.global_end_exclusive);
    obj["entry_index_start"] = static_cast<std::uint64_t>(s.entry_index_start);
    obj["entry_index_end_inclusive"] =
        static_cast<std::uint64_t>(s.entry_index_end_inclusive);
    obj["line_count"] = static_cast<std::uint64_t>(s.line_count);
    obj["translated_lines"] = static_cast<std::uint64_t>(s.translated_lines);
    obj["failed_lines"] = static_cast<std::uint64_t>(s.failed_lines);
    obj["api_calls"] = static_cast<std::uint64_t>(s.api_calls);
    obj["elapsed_seconds"] =
        std::isfinite(s.elapsed_seconds) ? s.elapsed_seconds : 0.0;
    return obj;
}

Result<std::vector<std::string>> discover_interval_filenames(
    const fs::path& intervals_dir,
    const IFileStore& store) {
    const fs::path index_path =
        intervals_dir / fs::path(utf8_to_wide(kIndexFilename));
    if (store.exists(index_path)) {
        const Result<std::string> raw = store.read_text(index_path);
        if (!raw.is_ok()) {
            return Result<std::vector<std::string>>::failure(raw.status());
        }
        boost::system::error_code ec;
        const bj::value parsed =
            bj::parse(to_bj_sv(strip_utf8_bom(raw.value())), ec);
        if (ec || !parsed.is_object()) {
            return Result<std::vector<std::string>>::failure(
                ErrorCode::CorruptJson,
                "invalid index.json in " + wide_to_utf8(intervals_dir.wstring()));
        }
        const bj::value* arr_v = parsed.as_object().if_contains("intervals");
        if (arr_v == nullptr || !arr_v->is_array()) {
            return Result<std::vector<std::string>>::failure(
                ErrorCode::CorruptJson,
                "index.json missing 'intervals' array in " +
                    wide_to_utf8(intervals_dir.wstring()));
        }
        std::vector<std::string> filenames;
        filenames.reserve(arr_v->as_array().size());
        std::set<std::string> seen_lower;
        for (const bj::value& item : arr_v->as_array()) {
            if (!item.is_object()) {
                return Result<std::vector<std::string>>::failure(
                    ErrorCode::CorruptJson,
                    "index.json contains non-object entry in 'intervals'");
            }
            const std::optional<std::string> fname =
                json_optional_string(item.as_object(), "filename");
            if (!fname.has_value() || !is_safe_single_filename(*fname)) {
                return Result<std::vector<std::string>>::failure(
                    ErrorCode::CorruptJson,
                    "index.json contains missing or unsafe interval filename");
            }
            if (!seen_lower.insert(to_lower_ascii(*fname)).second) {
                return Result<std::vector<std::string>>::failure(
                    ErrorCode::CorruptJson,
                    "index.json contains duplicate interval filename: " + *fname);
            }
            filenames.push_back(*fname);
        }
        return Result<std::vector<std::string>>::success(std::move(filenames));
    }

    const std::vector<fs::path> regular_files =
        store.list_regular_files(intervals_dir);
    std::vector<std::string> filenames;
    for (const fs::path& p : regular_files) {
        const std::string fname = wide_to_utf8(p.filename().wstring());
        if (is_h_scene_interval_filename(fname)) {
            filenames.push_back(fname);
        }
    }
    return Result<std::vector<std::string>>::success(std::move(filenames));
}

ToneGlossary discover_optional_tone_glossary(const fs::path& intervals_dir,
                                             const IFileStore& store) {
    fs::path dir = intervals_dir;
    for (std::size_t hop = 0; hop <= kMaxToneGuideAncestorHops && !dir.empty();
         ++hop) {
        for (const std::string_view candidate_name :
             {kToneOfNovelFilename, kToneShortFilename}) {
            const fs::path candidate =
                dir / fs::path(utf8_to_wide(candidate_name));
            if (!store.exists(candidate)) {
                continue;
            }
            const Result<std::string> raw = store.read_text(candidate);
            if (raw.is_ok()) {
                return ToneGlossary::parse_markdown(raw.value());
            }
        }
        const fs::path parent = dir.parent_path();
        if (parent.empty() || parent == dir) {
            break;
        }
        dir = parent;
    }
    return {};
}

bool text_contains_any_term(std::string_view term,
                            const std::vector<IntervalLine>& lines) noexcept {
    for (const IntervalLine& line : lines) {
        if (line.jp.find(term) != std::string::npos ||
            line.speaker.find(term) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::vector<IntervalLine> build_chunk_context_before(
    const ParsedIntervalFile& doc,
    const std::vector<std::string>& translated_en,
    const std::vector<bool>& failed_flags,
    std::size_t chunk_offset,
    std::size_t max_context_lines) {
    if (max_context_lines == 0U) {
        return {};
    }

    std::vector<IntervalLine> ctx;
    const std::size_t from_prior_lines =
        std::min(chunk_offset, max_context_lines);
    const std::size_t remaining = max_context_lines - from_prior_lines;
    const std::size_t from_doc_before =
        std::min(doc.context_before.size(), remaining);

    ctx.reserve(from_doc_before + from_prior_lines);
    const std::size_t doc_before_start =
        doc.context_before.size() - from_doc_before;
    for (std::size_t i = doc_before_start; i < doc.context_before.size(); ++i) {
        ctx.push_back(doc.context_before[i]);
    }
    const std::size_t line_start = chunk_offset - from_prior_lines;
    for (std::size_t i = line_start; i < chunk_offset; ++i) {
        IntervalLine item = doc.lines[i];
        if (!failed_flags[i] && !translated_en[i].empty()) {
            item.en = translated_en[i];
        } else {
            item.en.clear();
        }
        ctx.push_back(std::move(item));
    }
    return ctx;
}

std::vector<IntervalLine> build_chunk_context_after(
    const ParsedIntervalFile& doc,
    const std::vector<std::string>& translated_en,
    const std::vector<bool>& failed_flags,
    IntervalChunkRange chunk,
    std::size_t max_context_lines) {
    if (max_context_lines == 0U) {
        return {};
    }

    const std::size_t chunk_end =
        std::min(doc.lines.size(), chunk.offset + chunk.count);
    const std::size_t avail_upcoming = doc.lines.size() - chunk_end;
    const std::size_t from_upcoming_lines =
        std::min(avail_upcoming, max_context_lines);
    const std::size_t remaining = max_context_lines - from_upcoming_lines;
    const std::size_t from_doc_after =
        std::min(doc.context_after.size(), remaining);

    std::vector<IntervalLine> ctx;
    ctx.reserve(from_upcoming_lines + from_doc_after);
    for (std::size_t i = 0; i < from_upcoming_lines; ++i) {
        const std::size_t line_idx = chunk_end + i;
        IntervalLine item = doc.lines[line_idx];
        if (!failed_flags[line_idx] && !translated_en[line_idx].empty()) {
            item.en = translated_en[line_idx];
        } else {
            item.en.clear();
        }
        ctx.push_back(std::move(item));
    }
    for (std::size_t i = 0; i < from_doc_after; ++i) {
        ctx.push_back(doc.context_after[i]);
    }
    return ctx;
}

int compute_chunk_max_output_tokens(std::size_t chunk_line_count) noexcept {
    const std::size_t estimated = chunk_line_count * kEstimatedTokensPerLine;
    const int clamped_low = std::max(
        kMinLocalMaxOutputTokens,
        static_cast<int>(std::min<std::size_t>(
            estimated, static_cast<std::size_t>(kMaxLocalMaxOutputTokens))));
    return std::min(clamped_low, kMaxLocalMaxOutputTokens);
}

}  // namespace

std::string_view to_string(LocalLineValidationError code) noexcept {
    switch (code) {
    case LocalLineValidationError::None:
        return "none";
    case LocalLineValidationError::EmptyOutput:
        return "empty_output";
    case LocalLineValidationError::LeakedJapanese:
        return "leaked_japanese";
    case LocalLineValidationError::NonAsciiCharacter:
        return "non_ascii_character";
    case LocalLineValidationError::ControlTokenMismatch:
        return "control_token_mismatch";
    }
    return "unknown";
}

bool is_retryable_interval_transport_error(const Status& status) noexcept {
    switch (status.code) {
    case ErrorCode::NetworkError:
    case ErrorCode::RateLimited:
    case ErrorCode::CorruptJson:
        return true;
    case ErrorCode::HttpError:
        return status.http_status == kHttpStatusUnset ||
               status.http_status == kHttpStatusRequestTimeout ||
               status.http_status == kHttpStatusTooManyRequests ||
               status.http_status >= kHttpStatusServerErrorMin;
    case ErrorCode::Ok:
    case ErrorCode::InvalidArgument:
    case ErrorCode::IoError:
    case ErrorCode::CorruptCheckpoint:
    case ErrorCode::CryptSyncFailed:
    case ErrorCode::MissingApiKey:
    case ErrorCode::BudgetExhausted:
        return false;
    }
    return false;
}

std::vector<IntervalChunkRange> plan_interval_chunks(
    std::size_t total_lines,
    std::size_t chunk_size) {
    std::vector<IntervalChunkRange> chunks;
    if (total_lines == 0U) {
        return chunks;
    }
    const std::size_t effective_chunk =
        (chunk_size == 0U) ? kDefaultLocalTranslateBatchLines : chunk_size;
    chunks.reserve((total_lines + effective_chunk - 1U) / effective_chunk);
    for (std::size_t offset = 0; offset < total_lines;
         offset += effective_chunk) {
        const std::size_t count =
            std::min(effective_chunk, total_lines - offset);
        chunks.push_back(IntervalChunkRange{offset, count});
    }
    return chunks;
}

std::pair<IntervalChunkRange, IntervalChunkRange> bisect_interval_chunk(
    IntervalChunkRange chunk) noexcept {
    if (chunk.count <= 1U) {
        return {chunk, IntervalChunkRange{chunk.offset + chunk.count, 0U}};
    }
    const std::size_t left_count = chunk.count / kBisectDivisor;
    const std::size_t right_count = chunk.count - left_count;
    return {
        IntervalChunkRange{chunk.offset, left_count},
        IntervalChunkRange{chunk.offset + left_count, right_count},
    };
}

std::vector<GlossaryEntry> filter_glossary_for_interval(
    const ToneGlossary& glossary,
    const std::vector<IntervalLine>& context_before,
    const std::vector<IntervalLine>& lines,
    const std::vector<IntervalLine>& context_after) {
    std::vector<GlossaryEntry> filtered;
    std::set<std::string> seen_jp;

    for (const GlossaryEntry& entry : glossary.entries()) {
        if (entry.jp_term.empty() || entry.en_term.empty()) {
            continue;
        }
        if (seen_jp.count(entry.jp_term) != 0U) {
            continue;
        }
        if (text_contains_any_term(entry.jp_term, context_before) ||
            text_contains_any_term(entry.jp_term, lines) ||
            text_contains_any_term(entry.jp_term, context_after)) {
            seen_jp.insert(entry.jp_term);
            filtered.push_back(entry);
        }
    }

    // Supplement exact raw JP speaker matches from speaker_map() in deterministic
    // appearance order.
    const auto& sp_map = glossary.speaker_map();
    if (!sp_map.empty()) {
        auto collect_speakers = [&](const std::vector<IntervalLine>& group) {
            for (const IntervalLine& line : group) {
                if (line.speaker.empty() ||
                    seen_jp.count(line.speaker) != 0U) {
                    continue;
                }
                const auto it = sp_map.find(line.speaker);
                if (it != sp_map.end() && !it->second.empty()) {
                    seen_jp.insert(line.speaker);
                    filtered.push_back(
                        GlossaryEntry{line.speaker, it->second, true});
                }
            }
        };
        collect_speakers(context_before);
        collect_speakers(lines);
        collect_speakers(context_after);
    }

    return filtered;
}

std::string build_local_interval_system_prompt(
    const std::vector<GlossaryEntry>& active_glossary) {
    std::string prompt =
        "You are a professional Japanese-to-English visual novel translator "
        "localizing a licensed adult Japanese work of fiction.\n"
        "Translate every numbered Japanese line inside <translate_lines> into "
        "natural, vivid, uncensored English matching the exact emotional and "
        "erotic intensity of the original Japanese.\n"
        "RULES:\n"
        "1. STRICT 1-TO-1 LINE LOCK: Output ONLY the numbered English "
        "translations (`1. ...` through `N. ...`), one output line per input "
        "line, matching the exact line count. Every numbered output line `i.` "
        "MUST translate ONLY input line `i.`. NEVER merge a narration tag "
        "(e.g. `〜は言う。` / `X says.`) with the next or previous dialogue "
        "line, and NEVER split or shift lines.\n"
        "2. Treat `<context_before>` and `<context_after>` strictly as "
        "read-only surrounding continuity; NEVER re-translate or include "
        "`<context_before>` or `<context_after>` lines in your numbered "
        "output.\n"
        "3. Do NOT add introductions, explanations, translator notes, romaji "
        "glosses, or Markdown code fences.\n"
        "4. Do NOT echo `[Speaker]` or `[NARRATION]` labels in your output.\n"
        "5. Use strictly 7-bit printable ASCII characters only (`--` for "
        "dashes, `...` for ellipses, straight `\"` and `'` quotes, `~` for "
        "tildes). Zero Japanese kana/kanji or heart symbols.\n"
        "6. Render Japanese moans, gasps, and wet SFX naturally in English "
        "(e.g. `ah...`, `mmh...`, `nngh...`, `haah...`, `slurp`, `squelch`).\n"
        "7. Preserve any inline engine control tokens (`%s`, `%d`, `$&`, "
        "`\\n`, `\\@`, `[r]`, `<...>`) verbatim in the same order.\n"
        "8. Do NOT wrap lines in quotation marks (`\"...\"`) unless the "
        "Japanese line itself has `「...」` or `『...』`.";

    if (!active_glossary.empty()) {
        prompt += "\n\n<glossary>\n";
        for (const GlossaryEntry& entry : active_glossary) {
            prompt += entry.jp_term + " -> " + entry.en_term + "\n";
        }
        prompt += "</glossary>";
    }
    return prompt;
}

std::string build_local_interval_user_prompt(
    const std::vector<IntervalLine>& context_before,
    const std::vector<IntervalLine>& chunk_lines,
    const std::vector<IntervalLine>& context_after) {
    std::string out;

    auto format_context_line = [&](const IntervalLine& line) {
        if (!line.speaker.empty() && line.speaker != kNarrationSpeaker) {
            out += "[" + line.speaker + "] ";
        }
        out += "JP: " + escape_for_prompt(line.jp);
        if (!line.en.empty()) {
            out += " | EN: " + escape_for_prompt(line.en);
        }
        out.push_back('\n');
    };

    if (!context_before.empty()) {
        out += "<context_before>\n";
        for (const IntervalLine& line : context_before) {
            format_context_line(line);
        }
        out += "</context_before>\n\n";
    }

    out += "<translate_lines>\n";
    for (std::size_t i = 0; i < chunk_lines.size(); ++i) {
        const IntervalLine& line = chunk_lines[i];
        std::string inline_speaker;
        const std::string jp_body =
            strip_dialogue_speaker_header(line.jp, &inline_speaker);
        const std::string_view effective_speaker =
            (!line.speaker.empty() && line.speaker != kNarrationSpeaker)
                ? std::string_view(line.speaker)
                : std::string_view(inline_speaker);
        out += std::to_string(i + 1U) + ". ";
        if (!effective_speaker.empty() &&
            effective_speaker != kNarrationSpeaker) {
            out += "[" + std::string(effective_speaker) + "] ";
        }
        out += escape_for_prompt(jp_body);
        out.push_back('\n');
    }
    out += "</translate_lines>\n";

    if (!context_after.empty()) {
        out += "\n<context_after>\n";
        for (const IntervalLine& line : context_after) {
            format_context_line(line);
        }
        out += "</context_after>\n";
    }

    out += "\nTranslate ONLY the " + std::to_string(chunk_lines.size()) +
           " numbered lines inside <translate_lines> 1-for-1 into English "
           "(`1.` .. `" +
           std::to_string(chunk_lines.size()) +
           ".`; never merge adjacent lines, and do not wrap unquoted lines in "
           "`\"...\"`).";
    return out;
}

Result<std::vector<std::string>> parse_numbered_translation_lines(
    std::string_view raw_response,
    std::size_t expected_count,
    const std::vector<std::string>& expected_speakers) {
    if (expected_count == 0U) {
        return Result<std::vector<std::string>>::failure(
            ErrorCode::InvalidArgument,
            "expected_count must be >= 1");
    }

    const std::vector<std::string_view> lines =
        strip_outer_markdown_fence(split_raw_lines(raw_response));
    if (lines.empty()) {
        return Result<std::vector<std::string>>::failure(
            ErrorCode::CorruptJson,
            "empty numbered translation response");
    }

    std::vector<std::string> items;
    items.reserve(expected_count);

    for (const std::string_view raw_line : lines) {
        const std::string_view trimmed = trim_ascii_view(raw_line);
        if (trimmed.empty()) {
            continue;
        }
        if (starts_with_fence(trimmed)) {
            if (items.empty()) {
                continue;
            }
            break;
        }

        const std::size_t next_expected = items.size() + 1U;
        std::size_t parsed_num = 0;
        std::string_view body;
        if (try_parse_numbered_opener(trimmed, parsed_num, body)) {
            if (parsed_num == next_expected) {
                if (items.size() >= expected_count) {
                    return Result<std::vector<std::string>>::failure(
                        ErrorCode::CorruptJson,
                        "unexpected extra numbered line #" +
                            std::to_string(parsed_num) + " (expected " +
                            std::to_string(expected_count) + ")");
                }
                items.emplace_back(body);
                continue;
            }
            if (parsed_num <= expected_count + 1U) {
                return Result<std::vector<std::string>>::failure(
                    ErrorCode::CorruptJson,
                    "out-of-sequence or duplicate numbered line #" +
                        std::to_string(parsed_num) + " (expected #" +
                        std::to_string(next_expected) + ")");
            }
        }

        if (items.empty()) {
            // Ignore preamble text before line `1.`.
            continue;
        }

        if (!items.back().empty()) {
            items.back().push_back(' ');
        }
        items.back().append(trimmed);
    }

    if (items.size() != expected_count) {
        return Result<std::vector<std::string>>::failure(
            ErrorCode::CorruptJson,
            "expected " + std::to_string(expected_count) +
                " numbered lines, parsed " + std::to_string(items.size()));
    }

    for (std::size_t i = 0; i < items.size(); ++i) {
        const std::string_view expected_speaker =
            (i < expected_speakers.size()) ? std::string_view(expected_speakers[i])
                                           : std::string_view{};
        items[i] = strip_echoed_local_speaker(items[i], expected_speaker);
        if (items[i].empty()) {
            return Result<std::vector<std::string>>::failure(
                ErrorCode::CorruptJson,
                "empty translated content on line #" + std::to_string(i + 1U));
        }
    }

    return Result<std::vector<std::string>>::success(std::move(items));
}

std::string sanitize_local_ascii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t idx = 0;
    while (idx < text.size()) {
        const std::size_t start = idx;
        const char32_t cp = utf8_next(text, idx);
        if (cp == U'\t') {
            out.push_back(' ');
            continue;
        }
        if (cp < kFirstNonAsciiByte) {
            out.push_back(static_cast<char>(cp));
            continue;
        }
        if (append_folded_latin_letter(cp, out)) {
            continue;
        }
        switch (cp) {
        case U'\u2018':
        case U'\u2019':
        case U'\u201A':
        case U'\u201B':
        case U'\u2032':
        case U'\u2039':
        case U'\u203A':
        case U'\u00B4':
        case U'\uFF07':
            out.push_back('\'');
            continue;
        case U'\u00AB':
        case U'\u00BB':
        case U'\u201C':
        case U'\u201D':
        case U'\u201E':
        case U'\u201F':
        case U'\u2033':
        case U'\uFF02':
        case U'「':
        case U'」':
        case U'『':
        case U'』':
            out.push_back('"');
            continue;
        case U'\u2013':
        case U'\u2014':
        case U'\u2015':
        case U'\u2500':
        case U'\u2501':
        case U'\u2E3A':
        case U'\u2E3B':
            out += "--";
            continue;
        case U'\u2010':
        case U'\u2011':
        case U'\u2012':
        case U'\u2212':
        case U'\uFF0D':
            out.push_back('-');
            continue;
        case U'\u301C':
        case U'\uFF5E':
        case U'♪':
            out.push_back('~');
            continue;
        case U'\u2025':
        case U'\u2026':
        case U'\u22EF':
            out += "...";
            continue;
        case U'\u2022':
        case U'\u2023':
        case U'\u2219':
        case U'☆':
        case U'★':
        case U'\uFF0A':
            out.push_back('*');
            continue;
        case U'\u00B7':
        case U'\u30FB':
        case U'\uFF0E':
        case U'\uFF65':
            out.push_back('.');
            continue;
        case U'♡':
        case U'♥':
        case U'\u00AD':
        case U'\u200B':
        case U'\u200C':
        case U'\u200D':
        case U'\u2060':
        case U'\uFEFF':
            continue;
        case U'\u00D7':
            out.push_back('x');
            continue;
        case U'\u00F7':
            out.push_back('/');
            continue;
        case U'\u00B1':
            out += "+/-";
            continue;
        case U'\u00B0':
            append_degree_unit(out, "deg", text, idx, true);
            continue;
        case U'\u2103':
            append_degree_unit(out, "deg C", text, idx, false);
            continue;
        case U'\u2109':
            append_degree_unit(out, "deg F", text, idx, false);
            continue;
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
            continue;
        default:
            break;
        }
        if (is_foldable_fullwidth_ascii(cp)) {
            out.push_back(static_cast<char>(cp - kFullwidthAsciiOffset));
            continue;
        }
        out.append(text.substr(start, idx - start));
    }
    return out;
}

LocalLineValidationResult validate_local_translation_line(
    std::string_view source_jp,
    std::string_view raw_candidate_en,
    std::string_view speaker) {
    std::string inline_speaker;
    const std::string jp_body =
        strip_dialogue_speaker_header(source_jp, &inline_speaker);
    const std::string unescaped =
        unescape_llm_newlines(raw_candidate_en, jp_body);
    std::string sanitized = trim_ascii(sanitize_local_ascii(unescaped));

    const std::string_view trimmed_speaker = trim_ascii_view(speaker);
    const bool is_narration_speaker =
        inline_speaker.empty() &&
        (trimmed_speaker.empty() ||
         equals_ascii_ci(trimmed_speaker, kNarrationSpeaker));
    auto has_dialogue_quote_chars = [](std::string_view text) noexcept {
        std::size_t idx = 0;
        while (idx < text.size()) {
            const char32_t cp = utf8_next(text, idx);
            if (cp == U'"' || cp == U'「' || cp == U'」' || cp == U'『' ||
                cp == U'』' || cp == U'\u201C' || cp == U'\u201D' ||
                cp == U'\u201E' || cp == U'\u201F' || cp == U'\uFF02') {
                return true;
            }
        }
        return false;
    };
    if (is_narration_speaker && !has_dialogue_quote_chars(jp_body) &&
        sanitized.size() >= 2U && sanitized.front() == '"' &&
        sanitized.back() == '"' &&
        sanitized.find('"', 1U) == sanitized.size() - 1U) {
        sanitized = trim_ascii(
            std::string_view(sanitized).substr(1U, sanitized.size() - 2U));
    }

    if (sanitized.empty()) {
        return LocalLineValidationResult{
            false,
            LocalLineValidationError::EmptyOutput,
            {},
            "translated line is empty after sanitization",
        };
    }
    if (has_real_japanese(sanitized)) {
        return LocalLineValidationResult{
            false,
            LocalLineValidationError::LeakedJapanese,
            sanitized,
            "translated line still contains Japanese kana/kanji",
        };
    }
    if (!is_strict_7bit_ascii(sanitized)) {
        return LocalLineValidationResult{
            false,
            LocalLineValidationError::NonAsciiCharacter,
            sanitized,
            "translated line contains non-ASCII or control bytes",
        };
    }

    auto is_standalone_jp_speech_tag = [](std::string_view jp) noexcept {
        if (jp.find("ように") != std::string_view::npos ||
            jp.find("ばかりに") != std::string_view::npos) {
            return false;
        }
        constexpr std::array<std::string_view, 6> kSpeechTagEndings = {
            "は言う。",   "は言った。", "が言う。",
            "が言った。", "は尋ねる。", "は尋ねた。",
        };
        for (const std::string_view suffix : kSpeechTagEndings) {
            if (jp.size() >= suffix.size() &&
                jp.compare(jp.size() - suffix.size(), suffix.size(), suffix) ==
                    0) {
                return true;
            }
        }
        return false;
    };
    if (is_narration_speaker && !has_dialogue_quote_chars(jp_body) &&
        is_standalone_jp_speech_tag(trim_unicode(jp_body)) &&
        sanitized.find('"') != std::string::npos) {
        return LocalLineValidationResult{
            false,
            LocalLineValidationError::ControlTokenMismatch,
            sanitized,
            "standalone Japanese speech-tag narration merged adjacent quoted "
            "dialogue",
        };
    }
    const std::vector<std::string> jp_tokens =
        filter_ascii_translatable_control_tokens(
            extract_engine_control_tokens(jp_body));
    const std::vector<std::string> en_tokens =
        extract_engine_control_tokens(sanitized);
    if (jp_tokens != en_tokens) {
        return LocalLineValidationResult{
            false,
            LocalLineValidationError::ControlTokenMismatch,
            sanitized,
            "engine control tokens do not match source Japanese line",
        };
    }
    return LocalLineValidationResult{
        true,
        LocalLineValidationError::None,
        sanitized,
        {},
    };
}

struct IntervalTranslator::Impl {
    IntervalTranslateOptions options;
    ILlmTransport* transport = nullptr;
    IFileStore* store = nullptr;
    ILogSink* log = nullptr;
    IClock* clock = nullptr;
    const ToneGlossary* external_glossary = nullptr;
    std::unique_ptr<DiskFileStore> owned_store;
    std::unique_ptr<NullLogSink> owned_log;
    std::unique_ptr<SystemClock> owned_clock;

    Result<LlmResponse> generate_with_transport_retry(
        const LlmRequest& req,
        std::string_view interval_filename) {
        for (std::size_t attempt = 0;; ++attempt) {
            Result<LlmResponse> resp = transport->generate(req);
            if (resp.is_ok()) {
                return resp;
            }
            const Status& st = resp.status();
            if (!is_retryable_interval_transport_error(st) ||
                attempt >= options.max_transport_retries) {
                return resp;
            }

            std::string warn_msg =
                std::string(interval_filename) + ": transport error (attempt " +
                std::to_string(attempt + 1U);
            if (options.max_transport_retries <
                std::numeric_limits<std::size_t>::max()) {
                warn_msg += "/" +
                            std::to_string(options.max_transport_retries + 1U);
            }
            warn_msg += ", ";
            warn_msg += to_string(st.code);
            if (st.http_status != kHttpStatusUnset) {
                warn_msg += " HTTP " + std::to_string(st.http_status);
            }
            warn_msg += "): " + st.message + "; retrying";
            if (options.transport_retry_delay_ms > 0) {
                warn_msg += " in " +
                            std::to_string(options.transport_retry_delay_ms) +
                            "ms";
            }
            log->warn(warn_msg);

            if (options.transport_retry_delay_ms > 0) {
                clock->sleep_for(
                    std::chrono::milliseconds(options.transport_retry_delay_ms));
            }
        }
    }

    Status translate_chunk_recursive(const ParsedIntervalFile& doc,
                                     const ToneGlossary* active_glossary,
                                     const std::string& system_prompt,
                                     IntervalChunkRange chunk,
                                     std::vector<std::string>& translated_en,
                                     std::vector<bool>& failed_flags,
                                     IntervalTranslationSummary& summary,
                                     TokenUsageSummary& total_usage) {
        if (chunk.count == 0U) {
            return Status::ok();
        }

        const std::vector<IntervalLine> ctx_before = build_chunk_context_before(
            doc, translated_en, failed_flags, chunk.offset,
            options.rolling_context_lines);
        const std::vector<IntervalLine> ctx_after = build_chunk_context_after(
            doc, translated_en, failed_flags, chunk,
            options.rolling_context_lines);
        std::vector<IntervalLine> chunk_lines;
        chunk_lines.reserve(chunk.count);
        std::vector<std::string> raw_speakers;
        raw_speakers.reserve(chunk.count);
        std::vector<std::string> chunk_speakers;
        chunk_speakers.reserve(chunk.count);
        for (std::size_t i = 0; i < chunk.count; ++i) {
            const IntervalLine& src_line = doc.lines[chunk.offset + i];
            chunk_lines.push_back(src_line);
            std::string inline_spk;
            if (src_line.speaker.empty() ||
                src_line.speaker == kNarrationSpeaker) {
                (void)strip_dialogue_speaker_header(src_line.jp, &inline_spk);
            }
            const std::string effective_raw =
                (!src_line.speaker.empty() &&
                 src_line.speaker != kNarrationSpeaker)
                    ? src_line.speaker
                    : inline_spk;
            raw_speakers.push_back(effective_raw);
            chunk_speakers.push_back(
                active_glossary != nullptr
                    ? active_glossary->resolve_speaker(effective_raw)
                    : effective_raw);
        }
        LlmRequest req;
        req.system_prompt = system_prompt;
        req.user_prompt =
            build_local_interval_user_prompt(ctx_before, chunk_lines, ctx_after);
        req.thinking_level.clear();
        req.thinking_budget = 0;
        req.max_output_tokens = compute_chunk_max_output_tokens(chunk.count);
        req.json_mode = false;

        std::string last_reject_reason;
        const std::size_t max_attempts = 1U + options.max_chunk_retries;
        for (std::size_t attempt = 0; attempt < max_attempts; ++attempt) {
            const Result<LlmResponse> resp =
                generate_with_transport_retry(req, doc.filename);
            if (!resp.is_ok()) {
                return resp.status();
            }

            ++summary.api_calls;
            ++total_usage.api_calls;
            total_usage.prompt_tokens += resp.value().prompt_tokens;
            total_usage.output_tokens += resp.value().output_tokens;
            total_usage.thought_tokens += resp.value().thought_tokens;

            if (resp.value().content_blocked) {
                last_reject_reason = "content_blocked";
                continue;
            }

            const Result<std::vector<std::string>> parsed =
                parse_numbered_translation_lines(
                    resp.value().text, chunk.count, chunk_speakers);
            if (!parsed.is_ok()) {
                last_reject_reason = parsed.error_message();
                continue;
            }

            std::vector<std::string> validated(chunk.count);
            bool all_valid = true;
            for (std::size_t i = 0; i < chunk.count; ++i) {
                std::string candidate_line = parsed.value()[i];
                if (raw_speakers[i] != chunk_speakers[i]) {
                    candidate_line = strip_echoed_local_speaker(
                        candidate_line, raw_speakers[i]);
                    candidate_line = strip_echoed_local_speaker(
                        candidate_line, chunk_speakers[i]);
                }
                const LocalLineValidationResult check =
                    validate_local_translation_line(
                        chunk_lines[i].jp, candidate_line, raw_speakers[i]);
                if (!check.ok) {
                    last_reject_reason =
                        "line " + std::to_string(i + 1U) + ": " + check.reason;
                    all_valid = false;
                    break;
                }
                validated[i] = std::move(check.sanitized_en);
            }
            if (all_valid) {
                for (std::size_t i = 0; i < chunk.count; ++i) {
                    translated_en[chunk.offset + i] = std::move(validated[i]);
                    failed_flags[chunk.offset + i] = false;
                }
                return Status::ok();
            }
        }

        if (chunk.count > 1U) {
            const auto [left, right] = bisect_interval_chunk(chunk);
            log->warn(doc.filename + ": bisecting chunk [" +
                      std::to_string(chunk.offset) + ".." +
                      std::to_string(chunk.offset + chunk.count) + ") -> " +
                      std::to_string(left.count) + "+" +
                      std::to_string(right.count) + " (" + last_reject_reason +
                      ")");
            const Status left_st = translate_chunk_recursive(
                doc, active_glossary, system_prompt, left, translated_en,
                failed_flags, summary, total_usage);
            if (!left_st.is_ok()) {
                return left_st;
            }
            return translate_chunk_recursive(
                doc, active_glossary, system_prompt, right, translated_en,
                failed_flags, summary, total_usage);
        }

        failed_flags[chunk.offset] = true;
        translated_en[chunk.offset].clear();
        log->warn(doc.filename + ": failed translating leaf line #" +
                  std::to_string(chunk.offset + 1U) + " (" +
                  last_reject_reason + ")");
        return Status::ok();
    }

    Result<IntervalTranslationReport> translate_intervals(
        const fs::path& intervals_dir) {
        if (intervals_dir.empty()) {
            return Result<IntervalTranslationReport>::failure(
                ErrorCode::InvalidArgument,
                "intervals directory path must not be empty");
        }
        if (!store->exists(intervals_dir) || !store->is_directory(intervals_dir)) {
            return Result<IntervalTranslationReport>::failure(
                ErrorCode::IoError,
                "intervals directory does not exist or is not a directory: " +
                    wide_to_utf8(intervals_dir.wstring()));
        }

        const Result<std::vector<std::string>> filenames_res =
            discover_interval_filenames(intervals_dir, *store);
        if (!filenames_res.is_ok()) {
            return Result<IntervalTranslationReport>::failure(
                filenames_res.status());
        }
        const std::vector<std::string>& filenames = filenames_res.value();
        if (filenames.empty()) {
            return Result<IntervalTranslationReport>::failure(
                ErrorCode::InvalidArgument,
                "no H-scene interval JSON files found in: " +
                    wide_to_utf8(intervals_dir.wstring()));
        }

        ToneGlossary discovered_glossary;
        const ToneGlossary* active_glossary_ptr = external_glossary;
        if (active_glossary_ptr == nullptr && options.auto_load_tone_guide) {
            discovered_glossary =
                discover_optional_tone_glossary(intervals_dir, *store);
            active_glossary_ptr = &discovered_glossary;
        }

        const fs::path output_dir =
            intervals_dir / fs::path(utf8_to_wide(kTranslatedIntervalsSubdir));
        if (store->exists(output_dir) && !store->is_directory(output_dir)) {
            return Result<IntervalTranslationReport>::failure(
                ErrorCode::IoError,
                "translated intervals output path exists and is not a "
                "directory: " +
                    wide_to_utf8(output_dir.wstring()));
        }

        IntervalTranslationReport report;
        report.source_intervals_dir = wide_to_utf8(intervals_dir.wstring());
        report.output_dir = wide_to_utf8(output_dir.wstring());
        report.local_model = options.local_model;
        report.total_intervals = filenames.size();
        report.intervals.reserve(filenames.size());

        for (std::size_t idx = 0; idx < filenames.size(); ++idx) {
            const std::string& filename = filenames[idx];
            const fs::path source_path =
                intervals_dir / fs::path(utf8_to_wide(filename));
            const Result<std::string> raw_res = store->read_text(source_path);
            if (!raw_res.is_ok()) {
                return Result<IntervalTranslationReport>::failure(
                    raw_res.status());
            }

            const Result<ParsedIntervalFile> doc_res =
                parse_interval_document(raw_res.value(), filename, idx + 1U);
            if (!doc_res.is_ok()) {
                return Result<IntervalTranslationReport>::failure(
                    doc_res.status());
            }
            const ParsedIntervalFile& doc = doc_res.value();

            const auto interval_start = std::chrono::steady_clock::now();
            const std::vector<GlossaryEntry> interval_glossary =
                (active_glossary_ptr != nullptr)
                    ? filter_glossary_for_interval(
                          *active_glossary_ptr, doc.context_before, doc.lines,
                          doc.context_after)
                    : std::vector<GlossaryEntry>{};
            const std::string system_prompt =
                build_local_interval_system_prompt(interval_glossary);

            std::vector<std::string> translated_en(doc.lines.size());
            std::vector<bool> failed_flags(doc.lines.size(), false);

            IntervalTranslationSummary summary;
            summary.interval_index = doc.interval_index;
            summary.filename = doc.filename;
            summary.script_name = doc.script_name;
            summary.global_start = doc.global_start;
            summary.global_end_exclusive = doc.global_end_exclusive;
            summary.entry_index_start = doc.entry_index_start;
            summary.entry_index_end_inclusive = doc.entry_index_end_inclusive;
            summary.line_count = doc.lines.size();

            const std::vector<IntervalChunkRange> chunks =
                plan_interval_chunks(doc.lines.size(), options.chunk_size);
            for (const IntervalChunkRange chunk : chunks) {
                const Status chunk_st = translate_chunk_recursive(
                    doc, active_glossary_ptr, system_prompt, chunk,
                    translated_en, failed_flags, summary, report.token_usage);
                if (!chunk_st.is_ok()) {
                    return Result<IntervalTranslationReport>::failure(chunk_st);
                }
            }

            for (std::size_t i = 0; i < doc.lines.size(); ++i) {
                if (failed_flags[i]) {
                    ++summary.failed_lines;
                } else {
                    ++summary.translated_lines;
                }
            }
            summary.elapsed_seconds =
                std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - interval_start)
                    .count();

            bj::array ctx_before_arr;
            ctx_before_arr.reserve(doc.context_before.size());
            for (const IntervalLine& line : doc.context_before) {
                ctx_before_arr.push_back(make_context_line_json(line));
            }
            bj::array lines_arr;
            lines_arr.reserve(doc.lines.size());
            for (std::size_t i = 0; i < doc.lines.size(); ++i) {
                lines_arr.push_back(make_translated_line_json(
                    doc.lines[i], translated_en[i], failed_flags[i]));
            }
            bj::array ctx_after_arr;
            ctx_after_arr.reserve(doc.context_after.size());
            for (const IntervalLine& line : doc.context_after) {
                ctx_after_arr.push_back(make_context_line_json(line));
            }

            bj::object out_doc;
            out_doc["interval_index"] =
                static_cast<std::uint64_t>(doc.interval_index);
            out_doc["filename"] = to_bj_sv(doc.filename);
            if (doc.input_path.has_value()) {
                out_doc["input_path"] = to_bj_sv(*doc.input_path);
            }
            out_doc["script_name"] = to_bj_sv(doc.script_name);
            out_doc["global_start"] =
                static_cast<std::uint64_t>(doc.global_start);
            out_doc["global_end_exclusive"] =
                static_cast<std::uint64_t>(doc.global_end_exclusive);
            out_doc["entry_index_start"] =
                static_cast<std::uint64_t>(doc.entry_index_start);
            out_doc["entry_index_end_inclusive"] =
                static_cast<std::uint64_t>(doc.entry_index_end_inclusive);
            out_doc["line_count"] = static_cast<std::uint64_t>(doc.lines.size());
            out_doc["translated_lines"] =
                static_cast<std::uint64_t>(summary.translated_lines);
            out_doc["failed_lines"] =
                static_cast<std::uint64_t>(summary.failed_lines);
            if (doc.active_cue_lines.has_value()) {
                out_doc["active_cue_lines"] =
                    static_cast<std::uint64_t>(*doc.active_cue_lines);
            }
            if (doc.anchor_lines.has_value()) {
                out_doc["anchor_lines"] =
                    static_cast<std::uint64_t>(*doc.anchor_lines);
            }
            if (doc.cue_density.has_value()) {
                out_doc["cue_density"] = *doc.cue_density;
            }
            out_doc["local_model"] = to_bj_sv(options.local_model);
            out_doc["context_before"] = std::move(ctx_before_arr);
            out_doc["lines"] = std::move(lines_arr);
            out_doc["context_after"] = std::move(ctx_after_arr);

            const fs::path target_path =
                output_dir / fs::path(utf8_to_wide(doc.filename));
            const Status write_st = store->write_text_atomic(
                target_path, serialize_pretty_json(out_doc));
            if (!write_st.is_ok()) {
                return Result<IntervalTranslationReport>::failure(write_st);
            }

            ++report.intervals_translated;
            report.total_lines += summary.line_count;
            report.lines_translated += summary.translated_lines;
            report.lines_failed += summary.failed_lines;

            log->info("[" + std::to_string(idx + 1U) + "/" +
                      std::to_string(filenames.size()) + "] " + doc.filename +
                      " -> " + std::to_string(summary.translated_lines) + "/" +
                      std::to_string(summary.line_count) + " lines (" +
                      std::to_string(summary.elapsed_seconds) + "s)");
            report.intervals.push_back(std::move(summary));
        }

        bj::array intervals_arr;
        intervals_arr.reserve(report.intervals.size());
        for (const IntervalTranslationSummary& s : report.intervals) {
            intervals_arr.push_back(make_summary_json(s));
        }

        bj::object index_doc;
        index_doc["source_intervals_dir"] =
            to_bj_sv(report.source_intervals_dir);
        index_doc["output_dir"] = to_bj_sv(report.output_dir);
        index_doc["local_model"] = to_bj_sv(report.local_model);
        index_doc["total_intervals"] =
            static_cast<std::uint64_t>(report.total_intervals);
        index_doc["intervals_translated"] =
            static_cast<std::uint64_t>(report.intervals_translated);
        index_doc["total_lines"] =
            static_cast<std::uint64_t>(report.total_lines);
        index_doc["lines_translated"] =
            static_cast<std::uint64_t>(report.lines_translated);
        index_doc["lines_failed"] =
            static_cast<std::uint64_t>(report.lines_failed);
        index_doc["api_calls"] =
            static_cast<std::uint64_t>(report.token_usage.api_calls);
        index_doc["prompt_tokens"] = report.token_usage.prompt_tokens;
        index_doc["output_tokens"] = report.token_usage.output_tokens;
        index_doc["intervals"] = std::move(intervals_arr);

        const fs::path out_index_path =
            output_dir / fs::path(utf8_to_wide(kIndexFilename));
        const Status idx_write_st = store->write_text_atomic(
            out_index_path, serialize_pretty_json(index_doc));
        if (!idx_write_st.is_ok()) {
            return Result<IntervalTranslationReport>::failure(idx_write_st);
        }

        return Result<IntervalTranslationReport>::success(std::move(report));
    }
};

Result<IntervalTranslator> IntervalTranslator::create(
    IntervalTranslateOptions options,
    IntervalTranslatorDependencies deps) {
    if (deps.transport == nullptr) {
        return Result<IntervalTranslator>::failure(
            ErrorCode::InvalidArgument,
            "IntervalTranslator requires a non-null ILlmTransport");
    }
    const std::string trimmed_model = trim_ascii(options.local_model);
    if (trimmed_model.empty()) {
        return Result<IntervalTranslator>::failure(
            ErrorCode::InvalidArgument,
            "IntervalTranslator requires a non-empty local_model");
    }
    if (options.chunk_size == 0U) {
        return Result<IntervalTranslator>::failure(
            ErrorCode::InvalidArgument,
            "IntervalTranslator chunk_size must be >= 1");
    }
    if (options.transport_retry_delay_ms < 0) {
        return Result<IntervalTranslator>::failure(
            ErrorCode::InvalidArgument,
            "IntervalTranslator transport_retry_delay_ms must be >= 0");
    }

    auto impl = std::make_unique<Impl>();
    options.local_model = trimmed_model;
    impl->options = std::move(options);
    impl->transport = deps.transport;
    impl->external_glossary = deps.glossary;
    if (deps.file_store != nullptr) {
        impl->store = deps.file_store;
    } else {
        impl->owned_store = std::make_unique<DiskFileStore>();
        impl->store = impl->owned_store.get();
    }
    if (deps.log_sink != nullptr) {
        impl->log = deps.log_sink;
    } else {
        impl->owned_log = std::make_unique<NullLogSink>();
        impl->log = impl->owned_log.get();
    }
    if (deps.clock != nullptr) {
        impl->clock = deps.clock;
    } else {
        impl->owned_clock = std::make_unique<SystemClock>();
        impl->clock = impl->owned_clock.get();
    }

    return Result<IntervalTranslator>::success(
        IntervalTranslator(std::move(impl)));
}

IntervalTranslator::IntervalTranslator(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

IntervalTranslator::~IntervalTranslator() = default;
IntervalTranslator::IntervalTranslator(IntervalTranslator&&) noexcept = default;
IntervalTranslator& IntervalTranslator::operator=(
    IntervalTranslator&&) noexcept = default;

Result<IntervalTranslationReport> IntervalTranslator::translate_intervals(
    const std::filesystem::path& intervals_dir) {
    if (!impl_) {
        return Result<IntervalTranslationReport>::failure(
            ErrorCode::InvalidArgument,
            "IntervalTranslator instance is moved-from");
    }
    return impl_->translate_intervals(intervals_dir);
}

const IntervalTranslateOptions& IntervalTranslator::options() const noexcept {
    static const IntervalTranslateOptions kEmpty;
    return impl_ ? impl_->options : kEmpty;
}

}  // namespace spot_checker
