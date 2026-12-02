// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "translate_core.h"

#include "build_tsv/build_tsv.h"
#include "common/util.h"
#include "glossary.h"
#include "speaker_gate.h"
#include "vn/llm/batch_text_codec.h"
#include "vn/llm/text_guard.h"

#include <boost/regex.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace fav::translate {

namespace bj = boost::json;
namespace fs = std::filesystem;

namespace {

constexpr int kMinValidBatchSize = 1;
constexpr int kMinNonNegativeOptionValue = 0;
constexpr double kMinNonNegativeBudgetEur = 0.0;
constexpr int kDefaultPrettyIndent = 2;
constexpr unsigned char kNullByte = 0x00u;
constexpr unsigned char kNonAsciiByteMin = 0x80u;
constexpr int kMinBatchNumberForNumberedLog = 1;
constexpr int kBatchNumberDisplayOffset = 1;
constexpr int kGateFailureExitCode = 2;
constexpr int kRuntimeFailureExitCode = 1;
constexpr std::size_t kContextRetentionMultiplier = 2;
constexpr std::size_t kBinarySplitDivisor = 2;
constexpr std::size_t kMaxSamplePreviewLines = 2;
constexpr std::size_t kMaxSamplePreviewChars = 110;
constexpr int kRateLimitSleepSeconds = 60;
constexpr int kMaxOuterRateLimitCooldowns = 3;
constexpr std::size_t kProgressBufferBytes = 256;
constexpr std::size_t kSizeBufferBytes = 64;
constexpr double kBytesPerKilobyte = 1024.0;
constexpr std::size_t kShortHomographMaxCodepoints = 25u;
constexpr std::size_t kMaxInlineReadOnlyBridgeLines =
    static_cast<std::size_t>(CONTEXT_AFTER);
constexpr char32_t kFullwidthAsciiOffset = 0xFEE0;

constexpr const char* kBlockedReasonProhibited = "PROHIBITED_CONTENT";
constexpr const char* kBlockedReasonNoTextOutput = "NO_TEXT_OUTPUT";
constexpr std::string_view kEmptyCandidateErrorNeedle = "no non-thought text output";

struct BlockedLeaf {
    std::string jp;
    std::string reason;
};

struct BatchCallOptions {
    bool is_top_level = true;
    bool use_neutral_prompt = false;
    bool retry_on_zero_thoughts = true;
};

constexpr char ascii_tolower(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

constexpr bool is_ascii_alpha(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

std::size_t utf8_codepoint_count(const std::string& s) {
    std::size_t count = 0u;
    std::size_t idx = 0u;
    while (idx < s.size()) {
        (void)utf8_next(s, idx);
        ++count;
    }
    return count;
}

void append_degree_unit(std::string& out,
                        std::string_view unit,
                        const std::string& src,
                        std::size_t next_idx,
                        bool space_before_alpha) {
    if (!out.empty() && out.back() != ' ') {
        out.push_back(' ');
    }
    out.append(unit.data(), unit.size());
    if (space_before_alpha && next_idx < src.size() && is_ascii_alpha(src[next_idx])) {
        out.push_back(' ');
    }
}

constexpr bool is_foldable_fullwidth_ascii(char32_t cp) noexcept {
    if (cp < 0xFF01 || cp > 0xFF5E) {
        return false;
    }
    // Exclude fullwidth <, >, [, \, ], | so ruby/markup structural tokens are
    // never synthesized from fullwidth text.
    return cp != 0xFF1C && cp != 0xFF1E && cp != 0xFF3B &&
           cp != 0xFF3C && cp != 0xFF3D && cp != 0xFF5C;
}

std::string fold_utf8_to_ascii_pass(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    std::size_t idx = 0;
    while (idx < text.size()) {
        const std::size_t start = idx;
        const char32_t cp = utf8_next(text, idx);
        if (cp < kNonAsciiByteMin) {
            out.push_back(static_cast<char>(cp));
            continue;
        }
        if (vn::llm::append_folded_latin_diacritic(cp, out) ||
            vn::llm::append_folded_common_typography(cp, out)) {
            continue;
        }
        switch (cp) {
        case U'\u00B4':
        case U'『':
        case U'』':
            out.push_back('\'');
            break;
        case U'「':
        case U'」':
            out.push_back('"');
            break;
        case U'\uFF0D':
            out.push_back('-');
            break;
        case U'♪':
            out.push_back('~');
            break;
        case U'\u2025':
            out += "...";
            break;
        case U'\u2022':
        case U'\u2023':
        case U'\u2219':
        case U'☆':
        case U'★':
        case U'\uFF0A':
            out.push_back('*');
            break;
        case U'\u00B7':
        case U'\uFF0E':
            out.push_back('.');
            break;
        case U'♡':
        case U'♥':
            break;
        case U'\u00D7':
            out.push_back('x');
            break;
        case U'\u00F7':
            out.push_back('/');
            break;
        case U'\u00B1':
            out += "+/-";
            break;
        case U'\u00B0':
            append_degree_unit(out, "deg", text, idx, /*space_before_alpha=*/true);
            break;
        case U'\u2103':
            append_degree_unit(out, "deg C", text, idx, /*space_before_alpha=*/false);
            break;
        case U'\u2109':
            append_degree_unit(out, "deg F", text, idx, /*space_before_alpha=*/false);
            break;
        default:
            if (is_foldable_fullwidth_ascii(cp)) {
                out.push_back(static_cast<char>(cp - kFullwidthAsciiOffset));
            } else {
                out.append(text, start, idx - start);
            }
            break;
        }
    }
    return out;
}

void accumulate_usage(vn::llm::LlmTokenUsage& total,
                      const gemini::Usage& delta) noexcept {
    total.prompt_tokens += delta.input_tokens;
    total.cached_tokens += delta.cache_read_input_tokens;
    total.thought_tokens += delta.thought_tokens;
    const std::int64_t candidate_delta =
        delta.output_tokens > delta.thought_tokens
            ? (delta.output_tokens - delta.thought_tokens)
            : 0;
    total.candidate_tokens += candidate_delta;
}

void add_gemini_usage(gemini::Usage& dst, const gemini::Usage& src) noexcept {
    dst.input_tokens += src.input_tokens;
    dst.output_tokens += src.output_tokens;
    dst.thought_tokens += src.thought_tokens;
    dst.cache_read_input_tokens += src.cache_read_input_tokens;
    dst.cache_creation_input_tokens += src.cache_creation_input_tokens;
}

std::string replace_all_str(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    std::string out;
    out.reserve(s.size());
    std::size_t pos = 0;
    for (;;) {
        const std::size_t hit = s.find(from, pos);
        if (hit == std::string::npos) {
            out.append(s, pos, std::string::npos);
            return out;
        }
        out.append(s, pos, hit - pos);
        out += to;
        pos = hit + from.size();
    }
}

std::string flatten_single_prompt_line(const std::string& s) {
    std::string out = replace_all_str(s, "\r\n", " ");
    out = replace_all_str(std::move(out), "\r", " ");
    out = replace_all_str(std::move(out), "\n", " ");
    return out;
}

vn::llm::PreCacheVerdict validate_pre_cache_translation(std::string_view jp,
                                                        std::string_view cleaned_en) {
    if (cleaned_en.empty()) {
        return vn::llm::PreCacheVerdict::reject(
            vn::llm::PreCacheRejectReason::EmptyTranslation,
            "empty translation after speaker-tag/ASCII normalization");
    }
    if (!is_ascii_clean(cleaned_en)) {
        return vn::llm::PreCacheVerdict::reject(
            vn::llm::PreCacheRejectReason::LeakedJapanese,
            "non-ASCII or NUL byte in FVP English translation");
    }
    return vn::llm::check_pre_cache_line(jp, cleaned_en, sakura_pre_cache_guard_options());
}

std::int64_t select_batch_max_output_tokens(std::size_t target_count,
                                            std::string_view thinking_level) {
    const std::string norm = vn::llm::normalize_thinking_level(thinking_level);
    if (norm == "MEDIUM" || norm == "HIGH") {
        return vn::llm::kMaxOutputTokensCeiling;
    }
    return vn::llm::compute_batch_max_output_tokens(target_count);
}

}  // namespace

std::optional<std::string> validate_options(int batch_size, int test_n, int max_batches,
                                            double max_budget_eur) {
    if (batch_size < kMinValidBatchSize)
        return "--batch must be at least 1 (got " + std::to_string(batch_size) + ")";
    if (test_n < kMinNonNegativeOptionValue)
        return "--test cannot be negative (got " + std::to_string(test_n) + ")";
    // A negative cap produces budget < 0, which reads as "no limit" and starts
    // an unbounded run -- the opposite of what the flag is for.
    if (max_batches < kMinNonNegativeOptionValue)
        return "--max-batches cannot be negative (got " + std::to_string(max_batches) +
               "); use 0 for no limit";
    if (!std::isfinite(max_budget_eur))
        return "--max-budget-eur must be finite; use 0 for no limit";
    if (max_budget_eur < kMinNonNegativeBudgetEur)
        return "--max-budget-eur cannot be negative (got " + std::to_string(max_budget_eur) +
               "); use 0 for no limit";
    return std::nullopt;
}

bool needs_translation(const std::string& text) {
    const std::string t = trim(text);
    if (t.empty() || t.front() == '_' || t.find('/') != std::string::npos) return false;
    return is_jp(t);
}

std::string strip(const std::string& s) { return trim(s); }

std::string sanitize_ascii(const std::string& text) {
    std::string s = fold_utf8_to_ascii_pass(text);
    static const boost::regex ruby_re(R"(\[([^|\]\r\n]+)\|([^\]\r\n]+)\])");
    s = boost::regex_replace(s, ruby_re, "$2");
    static const boost::regex angle_ruby_re(R"(<([^|>\r\n]+)\|([^>\r\n]+)>)");
    s = boost::regex_replace(s, angle_ruby_re, "$1");
    return s;
}

bool is_ascii_clean(std::string_view text) noexcept {
    return std::all_of(text.begin(), text.end(), [](char ch) noexcept {
        const auto b = static_cast<unsigned char>(ch);
        return b != kNullByte && b < kNonAsciiByteMin;
    });
}

std::string strip_speaker_tags(const std::string& text) {
    static const boost::regex kLeadingBracketTagRe(
        R"(^\[([^|\]\r\n]{1,40})\]\s*)");
    std::string cur = strip(sanitize_ascii(text));
    for (;;) {
        boost::smatch match;
        if (!boost::regex_search(cur, match, kLeadingBracketTagRe)) {
            break;
        }
        if (!is_known_speaker_label(match[1].str())) {
            break;
        }
        cur = strip(cur.substr(static_cast<std::size_t>(match[0].length())));
    }
    return cur;
}

Cache load_cache(const std::string& cache_file) {
    Cache cache;
    if (!fs::exists(fs::u8path(cache_file))) return cache;
    bj::value root = json_parse_file(cache_file);
    if (!root.is_object())
        throw std::runtime_error("cannot parse " + cache_file +
                                 ": a translation cache must be a JSON object");
    for (const auto& kv : root.get_object())
        if (kv.value().is_string())
            cache.set(std::string(kv.key()), std::string(kv.value().get_string()));
    return cache;
}

std::size_t cache_entry_count(const std::string& cache_file) {
    return load_cache(cache_file).size();
}

std::optional<std::string> refuse_cache_discard(std::size_t cache_entries,
                                                const std::string& flag,
                                                bool discard_cache) {
    if (discard_cache || cache_entries <= CACHE_DISCARD_THRESHOLD)
        return std::nullopt;
    return flag + " deletes the translation cache, which holds " +
           std::to_string(cache_entries) +
           " lines that were paid for. Nothing in this pipeline can rebuild "
           "them.\n"
           "        To cap a run and keep them, use --max-batches N instead.\n"
           "        To delete them anyway, add --discard-cache.";
}

void save_cache(const Cache& cache, const std::string& cache_file) {
    bj::object o;
    for (const auto& [jp, en] : cache.items())
        o[jp] = en;
    write_file_atomic_text(cache_file,
                           json_pretty(bj::value(std::move(o)), kDefaultPrettyIndent));
}

bool is_failed_entry(const std::string& jp, const std::string& en) {
    const std::string t = trim(jp);
    if (!t.empty() && (t.front() == '_' || t.find('/') != std::string::npos)) {
        return true;
    }
    if (t.empty()) {
        return !is_ascii_clean(en);
    }
    if (trim(en).empty()) {
        return true;
    }
    if (jp == en) {
        return std::any_of(jp.begin(), jp.end(), [](char c) noexcept {
            return static_cast<unsigned char>(c) >= kNonAsciiByteMin;
        });
    }
    if (!is_ascii_clean(en) || jp_char_count(en) > 0) {
        return true;
    }
    const std::string cleaned = strip_speaker_tags(en);
    return !validate_pre_cache_translation(jp, cleaned).accepted;
}

std::size_t purge_failed_entries(Cache& cache) {
    std::size_t removed = 0;
    Cache kept;
    for (const auto& [jp, en] : cache.items()) {
        if (is_failed_entry(jp, en)) {
            ++removed;
            continue;
        }
        kept.set(jp, en);
    }
    if (removed) cache = std::move(kept);
    return removed;
}

void apply_line_result(Cache& cache, std::vector<std::string>& previous_context,
                       const std::string& jp, const std::string& en) {
    if (en.find('\0') != std::string::npos) {
        previous_context.push_back(jp);
        return;
    }
    const std::string cleaned = strip_speaker_tags(en);
    if (!validate_pre_cache_translation(jp, cleaned).accepted) {
        previous_context.push_back(jp);
        return;
    }
    cache.set(jp, cleaned);
    previous_context.push_back(cleaned);
}

std::string format_context_turn(std::string_view speaker,
                                std::string_view raw_jp,
                                std::string_view en) {
    const std::string flat_jp = flatten_single_prompt_line(std::string(raw_jp));
    std::string out;
    if (!speaker.empty() && speaker != "???") {
        out += "[";
        out.append(speaker.data(), speaker.size());
        out += "] ";
    }
    out += "JP: ";
    out += flat_jp;
    if (!en.empty()) {
        out += " | EN: ";
        out.append(en.data(), en.size());
    }
    return out;
}

std::string build_window_user_prompt(
    const std::vector<PromptWindowTurn>& window_turns,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after) {
    std::string user_prompt;
    if (!previous_context.empty()) {
        user_prompt += "<previous_context>\n";
        const std::size_t start =
            previous_context.size() > static_cast<std::size_t>(CONTEXT_WINDOW)
                ? previous_context.size() - static_cast<std::size_t>(CONTEXT_WINDOW)
                : 0u;
        for (std::size_t i = start; i < previous_context.size(); ++i) {
            user_prompt += previous_context[i] + "\n";
        }
        user_prompt += "</previous_context>\n\n";
    }

    user_prompt += "<lines_to_translate>\n";
    std::size_t target_count = 0u;
    bool has_readonly = false;
    for (const PromptWindowTurn& turn : window_turns) {
        if (turn.is_target) {
            ++target_count;
            user_prompt += std::to_string(target_count) + ". " + turn.text + "\n";
        } else {
            has_readonly = true;
            user_prompt += "[READ-ONLY CONTEXT] " + turn.text + "\n";
        }
    }
    user_prompt += "</lines_to_translate>\n\n";

    if (!context_after.empty()) {
        user_prompt += "<context_after>\n";
        const std::size_t take = std::min<std::size_t>(
            context_after.size(), static_cast<std::size_t>(CONTEXT_AFTER));
        for (std::size_t i = 0; i < take; ++i) {
            user_prompt += context_after[i] + "\n";
        }
        user_prompt += "</context_after>\n\n";
    }

    if (has_readonly) {
        user_prompt +=
            "Translate ONLY the " + std::to_string(target_count) +
            " numbered lines (1.." + std::to_string(target_count) +
            ") inside <lines_to_translate> to English. "
            "Lines prefixed with [READ-ONLY CONTEXT] are already translated in-place "
            "for scene continuity -- do NOT translate or number them. "
            "Use <previous_context> (if present) for scene continuity, and <context_after> "
            "(if present) for lookahead context (preserving literal imagery when an upcoming "
            "line pays off a metaphor, idiom, or wordplay), but do NOT translate them. "
            "Never include [Speaker] tags in your output. "
            "Output EXACTLY " + std::to_string(target_count) +
            " numbered translations, one per line.";
    } else {
        user_prompt +=
            "Translate the " + std::to_string(target_count) +
            " lines inside <lines_to_translate> to English. "
            "Use <previous_context> (if present) for scene continuity, and <context_after> "
            "(if present) for lookahead context (preserving literal imagery when an upcoming "
            "line pays off a metaphor, idiom, or wordplay), but do NOT translate them. "
            "Never include [Speaker] tags in your output. "
            "Output EXACTLY " + std::to_string(target_count) +
            " numbered translations, one per line.";
    }
    return user_prompt;
}

std::string build_user_prompt(const std::vector<std::string>& batch_lines,
                              const std::vector<std::string>& previous_context,
                              const std::vector<std::string>& context_after) {
    std::vector<PromptWindowTurn> turns;
    turns.reserve(batch_lines.size());
    for (const std::string& line : batch_lines) {
        turns.push_back(PromptWindowTurn{true, line});
    }
    return build_window_user_prompt(turns, previous_context, context_after);
}

std::map<int, std::string> parse_numbered_response(const std::string& response_text) {
    std::map<int, std::string> translations;
    if (response_text.empty()) {
        return translations;
    }

    const std::string_view unwrapped = vn::llm::unwrap_markdown_code_fence(response_text);
    int current_num = -1;
    std::vector<std::string> current_parts;

    auto flush = [&] {
        if (current_num < 1) return;
        std::string joined;
        for (std::size_t i = 0; i < current_parts.size(); ++i) {
            if (i) joined += ' ';
            joined += current_parts[i];
        }
        translations[current_num] = strip_speaker_tags(strip(joined));
    };

    std::size_t pos = 0;
    while (pos < unwrapped.size()) {
        const std::size_t nl = unwrapped.find('\n', pos);
        const bool has_nl = (nl != std::string_view::npos);
        std::string line(
            has_nl ? unwrapped.substr(pos, nl - pos) : unwrapped.substr(pos));
        pos = has_nl ? (nl + 1u) : unwrapped.size();

        line = strip(line);
        if (line.empty()) continue;

        const std::string de_tagged = strip_speaker_tags(line);
        const vn::llm::ParsedNumberedOpener parsed =
            vn::llm::parse_numbered_line_opener(de_tagged.empty() ? line : de_tagged);
        if (parsed.kind == vn::llm::NumberedOpenerKind::ValidItem && parsed.number >= 1) {
            flush();
            current_num = parsed.number;
            const std::string cleaned_body = strip_speaker_tags(parsed.body);
            current_parts.clear();
            if (!cleaned_body.empty()) current_parts.push_back(cleaned_body);
        } else if (parsed.kind == vn::llm::NumberedOpenerKind::Continuation && current_num >= 1) {
            const std::string cleaned_cont = strip_speaker_tags(line);
            if (!cleaned_cont.empty()) current_parts.push_back(cleaned_cont);
        }
    }
    flush();
    return translations;
}

std::map<int, std::string> extract_usable_batch_translations(
    const std::string& response_text,
    std::string_view stop_reason,
    std::size_t expected_count) {
    if (expected_count == 0u || stop_reason == "refusal" || response_text.empty()) {
        return {};
    }

    const std::string_view unwrapped = vn::llm::unwrap_markdown_code_fence(response_text);
    struct PhysicalLine {
        std::string trimmed;
        bool has_trailing_nl = false;
    };
    std::vector<PhysicalLine> lines;
    std::size_t pos = 0;
    while (pos < unwrapped.size()) {
        const std::size_t nl = unwrapped.find('\n', pos);
        const bool has_nl = (nl != std::string_view::npos);
        const std::string raw(
            has_nl ? unwrapped.substr(pos, nl - pos) : unwrapped.substr(pos));
        pos = has_nl ? (nl + 1u) : unwrapped.size();
        std::string t = strip(raw);
        if (!t.empty()) {
            lines.push_back(PhysicalLine{std::move(t), has_nl});
        }
    }
    if (lines.empty()) {
        return {};
    }

    constexpr auto kMaxIntAsSize =
        static_cast<std::size_t>(std::numeric_limits<int>::max());
    const int max_expected = static_cast<int>(std::min(expected_count, kMaxIntAsSize));

    std::map<int, std::string> entries;
    bool has_dangling_opener = false;
    int expected_next = 1;

    for (std::size_t i = 0; i < lines.size(); ++i) {
        const bool is_last_unterminated =
            (i + 1u == lines.size() && !lines[i].has_trailing_nl);
        const std::string de_tagged = strip_speaker_tags(lines[i].trimmed);
        const vn::llm::ParsedNumberedOpener parsed = vn::llm::parse_numbered_line_opener(
            de_tagged.empty() ? lines[i].trimmed : de_tagged);

        if (parsed.kind == vn::llm::NumberedOpenerKind::BareOpenerOnly) {
            if (stop_reason == "max_tokens" &&
                is_last_unterminated &&
                !entries.empty() &&
                parsed.number == expected_next &&
                parsed.number <= max_expected) {
                has_dangling_opener = true;
                continue;
            }
            return {};
        }

        if (parsed.kind == vn::llm::NumberedOpenerKind::MalformedOpener) {
            return {};
        }

        if (parsed.kind == vn::llm::NumberedOpenerKind::Continuation) {
            if (entries.empty()) {
                return {};
            }
            const std::string cont = strip_speaker_tags(lines[i].trimmed);
            if (!cont.empty()) {
                entries.rbegin()->second += " " + cont;
            }
            continue;
        }

        if (parsed.number < 1 ||
            parsed.number > max_expected ||
            parsed.number != expected_next ||
            entries.find(parsed.number) != entries.end()) {
            return {};
        }

        std::string cleaned_body = strip_speaker_tags(parsed.body);
        if (cleaned_body.empty()) {
            return {};
        }
        entries.emplace(parsed.number, std::move(cleaned_body));
        ++expected_next;
    }

    if (stop_reason == "max_tokens") {
        if (entries.empty()) {
            return {};
        }
        if (!has_dangling_opener) {
            entries.erase(std::prev(entries.end()));
        }
        return entries;
    }

    if (has_dangling_opener || entries.size() != expected_count) {
        return {};
    }
    return entries;
}

namespace {

BatchResult run_gemini_window_with_guard(
    gemini::Client& client,
    const std::vector<PromptWindowTurn>& window_turns,
    std::size_t expected_target_count,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after,
    const std::string& model,
    const std::string& thinking_level,
    vn::llm::ZeroThoughtCircuitBreaker& guard,
    BatchCallOptions call_opt = {}) {
    const std::string active_model =
        model.empty() ? std::string(vn::llm::kDefaultModel) : model;
    const std::string active_thinking =
        thinking_level.empty() ? std::string(vn::llm::kDefaultThinkingLevel)
                               : thinking_level;

    bj::object body;
    body["model"] = active_model;
    body["max_tokens"] =
        select_batch_max_output_tokens(expected_target_count, active_thinking);
    body["thinking_level"] = active_thinking;
    body["retry_on_zero_thoughts"] = call_opt.retry_on_zero_thoughts;
    bj::object sys_block;
    sys_block["type"] = "text";
    sys_block["text"] =
        call_opt.use_neutral_prompt ? NEUTRAL_SYSTEM_PROMPT : SYSTEM_PROMPT;
    sys_block["cache_control"] = bj::object{{"type", "ephemeral"}};
    body["system"] = bj::array{std::move(sys_block)};
    bj::object msg;
    msg["role"] = "user";
    msg["content"] =
        build_window_user_prompt(window_turns, previous_context, context_after);
    body["messages"] = bj::array{std::move(msg)};

    const bj::value response = client.messages(bj::value(std::move(body)));
    const bj::object& res_obj = response.as_object();

    std::string response_text;
    if (const auto* content = res_obj.if_contains("content");
        content != nullptr && content->is_array()) {
        for (const auto& block : content->get_array()) {
            if (!block.is_object()) {
                continue;
            }
            const auto* t = block.get_object().if_contains("type");
            if (t != nullptr && t->is_string() && t->get_string() == "text") {
                if (const auto* txt = block.get_object().if_contains("text");
                    txt != nullptr && txt->is_string()) {
                    response_text = strip(std::string(txt->get_string()));
                }
                break;
            }
        }
    }

    std::string stop_reason = "end_turn";
    if (const auto* sr = res_obj.if_contains("stop_reason");
        sr != nullptr && sr->is_string()) {
        stop_reason = std::string(sr->get_string());
    }

    const gemini::Usage usage = gemini::extract_usage(response);
    log_info("    Tokens: in=" + std::to_string(usage.input_tokens) +
             " out=" + std::to_string(usage.output_tokens) +
             " thoughts=" + std::to_string(usage.thought_tokens) +
             " cache_read=" + std::to_string(usage.cache_read_input_tokens) +
             " cache_create=" + std::to_string(usage.cache_creation_input_tokens));

    const bool content_blocked = (stop_reason == "refusal");
    try {
        guard.check_response(active_model, active_thinking, call_opt.is_top_level,
                             expected_target_count, content_blocked, usage.thought_tokens);
    } catch (const vn::llm::LlmZeroThoughtError& e) {
        log_info(std::string("[ERROR] ") + e.what());
        throw ZeroThoughtError(e.what());
    }

    BatchResult out;
    out.translations = extract_usable_batch_translations(
        response_text, stop_reason, expected_target_count);
    out.stop_reason = std::move(stop_reason);
    out.usage = usage;
    return out;
}

struct WindowItem {
    bj::object* line_obj = nullptr;
    std::string raw_jp;
    std::string speaker;
    std::string formatted_target;
    bool is_target = false;
    std::string readonly_en;
    std::size_t target_idx = 0u;
};

struct SliceInvokeOutcome {
    BatchResult res;
    bool empty_candidate_err = false;
};

// Cohesive two-track batch recovery session over a single contiguous scene window:
//   - Track A (`!content_blocked` -- `max_tokens` prefix salvage, count mismatch,
//     and `"no non-thought text output"` spirals): NEVER drops `previous_context`,
//     `context_after`, or `SYSTEM_PROMPT`, splitting with sliding `(sub_prev, sub_after)`.
//   - Track B (`content_blocked == true` -- `PROHIBITED_CONTENT` / safety refusal):
//     bisects WITH full `SYSTEM_PROMPT` + sliding `(sub_prev, sub_after)` down to
//     `size == 1` first, then tries narrowed one-sided context + `NEUTRAL_SYSTEM_PROMPT`
//     and last-resort `({}, {}, NEUTRAL_SYSTEM_PROMPT)` ONLY on a refused `size == 1` leaf.
class BatchExecutionSession {
public:
    BatchExecutionSession(gemini::Client& api,
                          const std::vector<WindowItem>& window_items,
                          const std::vector<std::size_t>& target_positions,
                          const std::vector<std::string>& base_prev_context,
                          const std::vector<std::string>& base_context_after,
                          const std::string& active_model,
                          const std::string& active_thinking,
                          vn::llm::ZeroThoughtCircuitBreaker& circuit_breaker,
                          vn::llm::LlmTokenUsage& cumulative_usage,
                          double max_budget_eur,
                          bool& stopped_by_budget)
        : api_(api),
          window_items_(window_items),
          target_positions_(target_positions),
          base_prev_context_(base_prev_context),
          base_context_after_(base_context_after),
          active_model_(active_model),
          active_thinking_(active_thinking),
          circuit_breaker_(circuit_breaker),
          cumulative_usage_(cumulative_usage),
          max_budget_eur_(max_budget_eur),
          stopped_by_budget_(stopped_by_budget),
          has_raw_translation_(target_positions.size(), false),
          raw_translations_(target_positions.size()),
          preview_valid_en_(target_positions.size()),
          leaf_blocked_(target_positions.size(), false) {}

    struct RunSummary {
        std::string stop_reason = "end_turn";
        gemini::Usage total_usage;
        std::int64_t winning_top_thoughts = 0;
        bool refuse_zero_thought_cache = false;
        bool any_parsed = false;
    };

    RunSummary execute() {
        RunSummary summary;
        const std::size_t M = target_positions_.size();
        if (M == 0u) {
            return summary;
        }

        const BatchCallOptions top_opt{
            /*is_top_level=*/true,
            /*use_neutral_prompt=*/false,
            /*retry_on_zero_thoughts=*/M >= kZeroThoughtMinBatchLines,
        };
        const SliceInvokeOutcome top = invoke_span(
            0u, M, base_prev_context_, base_context_after_, top_opt);
        summary.total_usage = batch_usage_;

        if (top.empty_candidate_err) {
            summary.stop_reason = "no_text_output";
            log_info("    Empty non-thought candidate (thought spiral / blank output) "
                     "-- splitting slice (" + std::to_string(M) +
                     " lines) with sliding context (Track A)");
            split_non_refused_span(0u, M);
            summary.total_usage = batch_usage_;
            summary.winning_top_thoughts = batch_usage_.thought_tokens;
            summary.any_parsed = count_resolved_raw() > 0u;
            return summary;
        }

        summary.stop_reason = top.res.stop_reason;
        summary.winning_top_thoughts = top.res.usage.thought_tokens;

        summary.refuse_zero_thought_cache =
            vn::llm::is_guarded_thinking_mode(active_model_, active_thinking_) &&
            top.res.stop_reason != "refusal" &&
            M >= vn::llm::kMinSubsequentBatchSliceForThoughtCheck &&
            summary.winning_top_thoughts <= 0;
        if (summary.refuse_zero_thought_cache) {
            summary.any_parsed = !top.res.translations.empty();
            return summary;
        }

        if (top.res.stop_reason == "refusal") {
            log_info("    Content blocked (PROHIBITED_CONTENT) -- bisecting slice "
                     "with sliding context first (Track B)");
            bisect_refused_span(0u, M, /*already_tried_full_at_span=*/true);
            summary.total_usage = batch_usage_;
            summary.winning_top_thoughts = batch_usage_.thought_tokens;
            summary.any_parsed = count_resolved_raw() > 0u;
            return summary;
        }

        const std::size_t salvaged = commit_span_translations(0u, M, top.res.translations);
        if (salvaged < M && !stopped_by_budget_) {
            log_info("    Incomplete batch (" + std::to_string(salvaged) + "/" +
                     std::to_string(M) + " usable lines, stop=" + top.res.stop_reason +
                     ") -- recovering remaining line(s) with sliding context (Track A)");
            if (salvaged > 0u) {
                recover_non_refused_span(salvaged, M);
            } else {
                split_non_refused_span(0u, M);
            }
        }
        summary.total_usage = batch_usage_;
        summary.any_parsed = count_resolved_raw() > 0u;
        return summary;
    }

    const std::vector<bool>& has_raw_translation() const noexcept {
        return has_raw_translation_;
    }
    const std::vector<std::string>& raw_translations() const noexcept {
        return raw_translations_;
    }
    const std::vector<BlockedLeaf>& blocked_leaves() const noexcept {
        return blocked_leaves_;
    }

private:
    bool budget_reached() {
        if (stopped_by_budget_) {
            return true;
        }
        if (max_budget_eur_ > kMinNonNegativeBudgetEur &&
            vn::llm::estimate_cost_eur(cumulative_usage_, active_model_) >= max_budget_eur_) {
            stopped_by_budget_ = true;
            return true;
        }
        return false;
    }

    std::size_t count_resolved_raw() const noexcept {
        return static_cast<std::size_t>(
            std::count(has_raw_translation_.begin(), has_raw_translation_.end(), true));
    }

    std::vector<PromptWindowTurn> build_span_turns(std::size_t L,
                                                   std::size_t R,
                                                   bool include_readonly) const {
        const std::size_t win_L = target_positions_[L];
        const std::size_t win_R_incl = target_positions_[R - 1u];
        std::vector<PromptWindowTurn> turns;
        turns.reserve(win_R_incl - win_L + 1u);
        for (std::size_t w = win_L; w <= win_R_incl; ++w) {
            const WindowItem& item = window_items_[w];
            if (item.is_target) {
                turns.push_back(PromptWindowTurn{true, item.formatted_target});
            } else if (include_readonly) {
                turns.push_back(PromptWindowTurn{
                    false,
                    format_context_turn(item.speaker, item.raw_jp, item.readonly_en),
                });
            }
        }
        return turns;
    }

    // `sub_prev(L)` = `tail(base_prev_context + turns[0..win_L), CONTEXT_WINDOW)`,
    // clipped forward after the last `t < L` where `leaf_blocked_[t] == true`.
    std::vector<std::string> build_sub_prev(std::size_t L) const {
        const std::size_t win_L = target_positions_[L];
        std::optional<std::size_t> clip_after_win;
        for (std::size_t t = 0u; t < L; ++t) {
            if (leaf_blocked_[t]) {
                clip_after_win = target_positions_[t];
            }
        }

        std::vector<std::string> prev;
        if (!clip_after_win.has_value()) {
            prev = base_prev_context_;
        }
        const std::size_t start_w =
            clip_after_win.has_value() ? (*clip_after_win + 1u) : 0u;
        for (std::size_t w = start_w; w < win_L; ++w) {
            const WindowItem& item = window_items_[w];
            const std::string& en =
                item.is_target ? preview_valid_en_[item.target_idx] : item.readonly_en;
            prev.push_back(format_context_turn(item.speaker, item.raw_jp, en));
        }

        if (prev.size() > static_cast<std::size_t>(CONTEXT_WINDOW)) {
            prev.erase(
                prev.begin(),
                prev.end() - static_cast<std::ptrdiff_t>(CONTEXT_WINDOW));
        }
        return prev;
    }

    // `sub_after(R)` = `head(turns(win_R_incl..end) + base_context_after, CONTEXT_AFTER)`,
    // clipped backward before the first `t >= R` where `leaf_blocked_[t] == true`.
    std::vector<std::string> build_sub_after(std::size_t R) const {
        const std::size_t win_R_incl = target_positions_[R - 1u];
        std::vector<std::string> after;
        after.reserve(static_cast<std::size_t>(CONTEXT_AFTER));
        const std::size_t cap = static_cast<std::size_t>(CONTEXT_AFTER);

        for (std::size_t w = win_R_incl + 1u;
             w < window_items_.size() && after.size() < cap;
             ++w) {
            const WindowItem& item = window_items_[w];
            if (item.is_target && leaf_blocked_[item.target_idx]) {
                return after;
            }
            after.push_back(item.formatted_target);
        }
        for (std::size_t k = 0u;
             k < base_context_after_.size() && after.size() < cap;
             ++k) {
            after.push_back(base_context_after_[k]);
        }
        return after;
    }

    SliceInvokeOutcome invoke_span(std::size_t L,
                                   std::size_t R,
                                   const std::vector<std::string>& prev_ctx,
                                   const std::vector<std::string>& after_ctx,
                                   BatchCallOptions call_opt,
                                   bool include_readonly = true) {
        SliceInvokeOutcome out;
        const std::size_t expected = R - L;
        const std::vector<PromptWindowTurn> turns =
            build_span_turns(L, R, include_readonly);
        try {
            out.res = run_gemini_window_with_guard(
                api_, turns, expected, prev_ctx, after_ctx,
                active_model_, active_thinking_, circuit_breaker_, call_opt);
        } catch (const ZeroThoughtError&) {
            throw;
        } catch (const gemini::RateLimitError&) {
            throw;
        } catch (const gemini::ApiError& e) {
            if (!is_empty_candidate_error_message(e.what())) {
                throw;
            }
            out.empty_candidate_err = true;
            return out;
        }
        add_gemini_usage(batch_usage_, out.res.usage);
        accumulate_usage(cumulative_usage_, out.res.usage);
        return out;
    }

    std::size_t commit_span_translations(std::size_t L,
                                         std::size_t R,
                                         const std::map<int, std::string>& parsed) {
        const std::size_t span_len = R - L;
        std::size_t committed = 0u;
        for (const auto& [one_based, raw_en] : parsed) {
            if (one_based < 1 || static_cast<std::size_t>(one_based) > span_len) {
                continue;
            }
            const std::size_t t = L + static_cast<std::size_t>(one_based - 1);
            has_raw_translation_[t] = true;
            raw_translations_[t] = raw_en;
            ++committed;

            if (raw_en.find('\0') == std::string::npos) {
                const std::string cleaned = strip_speaker_tags(raw_en);
                const std::string& jp = window_items_[target_positions_[t]].raw_jp;
                if (validate_pre_cache_translation(jp, cleaned).accepted) {
                    preview_valid_en_[t] = cleaned;
                }
            }
        }
        return committed;
    }

    void mark_blocked_leaf(std::size_t t, const char* reason) {
        leaf_blocked_[t] = true;
        const std::string& jp = window_items_[target_positions_[t]].raw_jp;
        log_info("    [WARN] Blocked single line (" + std::string(reason) +
                 " even at size 1) -- leaving queued");
        blocked_leaves_.push_back(BlockedLeaf{jp, reason});
    }

    // Track A helper: binary-splits `[L, R)` when `[L, R)` already yielded 0 usable lines.
    void split_non_refused_span(std::size_t L, std::size_t R) {
        if (L >= R || budget_reached()) {
            return;
        }
        if (R - L == 1u) {
            return;
        }
        const std::size_t mid = L + (R - L) / kBinarySplitDivisor;
        recover_non_refused_span(L, mid);
        recover_non_refused_span(mid, R);
    }

    // Track A (`!content_blocked`): preserves `SYSTEM_PROMPT`, `sub_prev(L)`, `sub_after(R)`.
    void recover_non_refused_span(std::size_t L, std::size_t R) {
        if (L >= R || budget_reached()) {
            return;
        }
        const BatchCallOptions sub_opt{
            /*is_top_level=*/false,
            /*use_neutral_prompt=*/false,
            /*retry_on_zero_thoughts=*/false,
        };
        const std::vector<std::string> sub_prev = build_sub_prev(L);
        const std::vector<std::string> sub_after = build_sub_after(R);
        const SliceInvokeOutcome sub = invoke_span(L, R, sub_prev, sub_after, sub_opt);

        if (sub.empty_candidate_err) {
            if (R - L == 1u) {
                mark_blocked_leaf(L, kBlockedReasonNoTextOutput);
                return;
            }
            log_info("    [WARN] Empty non-thought candidate on " +
                     std::to_string(R - L) + "-line slice -- splitting with context (Track A)");
            split_non_refused_span(L, R);
            return;
        }

        if (sub.res.stop_reason == "refusal") {
            bisect_refused_span(L, R, /*already_tried_full_at_span=*/true);
            return;
        }

        const std::size_t salvaged = commit_span_translations(L, R, sub.res.translations);
        if (salvaged == R - L || budget_reached()) {
            return;
        }
        if (salvaged > 0u) {
            recover_non_refused_span(L + salvaged, R);
            return;
        }
        if (R - L > 1u) {
            split_non_refused_span(L, R);
        }
    }

    // Track B (`content_blocked == true` -- Bisect-First, Strip-Last):
    //   Step 1 (`R - L > 1`): binary-split keeping `SYSTEM_PROMPT` + `(sub_prev, sub_after)`.
    //   Step 2 (`R - L == 1`): try full context first (if not yet tried at size 1),
    //     then narrowed one-sided context + `NEUTRAL_SYSTEM_PROMPT`, then last-resort
    //     `({}, {}, NEUTRAL_SYSTEM_PROMPT)` retaining SFW `<name_reference>`.
    void bisect_refused_span(std::size_t L,
                             std::size_t R,
                             bool already_tried_full_at_span) {
        if (L >= R || budget_reached()) {
            return;
        }
        if (R - L > 1u) {
            if (!already_tried_full_at_span) {
                const BatchCallOptions full_opt{
                    /*is_top_level=*/false,
                    /*use_neutral_prompt=*/false,
                    /*retry_on_zero_thoughts=*/false,
                };
                const std::vector<std::string> sub_prev = build_sub_prev(L);
                const std::vector<std::string> sub_after = build_sub_after(R);
                const SliceInvokeOutcome sub =
                    invoke_span(L, R, sub_prev, sub_after, full_opt);
                if (sub.empty_candidate_err) {
                    split_non_refused_span(L, R);
                    return;
                }
                if (sub.res.stop_reason != "refusal") {
                    const std::size_t salvaged =
                        commit_span_translations(L, R, sub.res.translations);
                    if (salvaged == R - L || budget_reached()) {
                        return;
                    }
                    if (salvaged > 0u) {
                        recover_non_refused_span(L + salvaged, R);
                        return;
                    }
                    split_non_refused_span(L, R);
                    return;
                }
            }

            const std::size_t mid = L + (R - L) / kBinarySplitDivisor;
            bisect_refused_span(L, mid, /*already_tried_full_at_span=*/false);
            bisect_refused_span(mid, R, /*already_tried_full_at_span=*/false);
            return;
        }

        // Leaf `R - L == 1u`:
        const std::vector<std::string> sub_prev = build_sub_prev(L);
        const std::vector<std::string> sub_after = build_sub_after(R);

        if (!already_tried_full_at_span) {
            const BatchCallOptions full_leaf_opt{
                /*is_top_level=*/false,
                /*use_neutral_prompt=*/false,
                /*retry_on_zero_thoughts=*/false,
            };
            const SliceInvokeOutcome full_leaf = invoke_span(
                L, R, sub_prev, sub_after, full_leaf_opt, /*include_readonly=*/false);
            if (full_leaf.empty_candidate_err) {
                mark_blocked_leaf(L, kBlockedReasonNoTextOutput);
                return;
            }
            if (full_leaf.res.stop_reason != "refusal") {
                commit_span_translations(L, R, full_leaf.res.translations);
                return;
            }
        }

        const BatchCallOptions neutral_leaf_opt{
            /*is_top_level=*/false,
            /*use_neutral_prompt=*/true,
            /*retry_on_zero_thoughts=*/false,
        };

        // Step 2.1: Narrowed context (`sub_prev` without `sub_after`) +
        // `NEUTRAL_SYSTEM_PROMPT` (applies even on scene-final leaves where
        // `sub_after` is already empty so `sub_prev` is tried under neutral prompt
        // before dropping `sub_prev` completely).
        if (!sub_prev.empty() && !budget_reached()) {
            const SliceInvokeOutcome narrowed = invoke_span(
                L, R, sub_prev, {}, neutral_leaf_opt, /*include_readonly=*/false);
            if (narrowed.empty_candidate_err) {
                mark_blocked_leaf(L, kBlockedReasonNoTextOutput);
                return;
            }
            if (narrowed.res.stop_reason != "refusal") {
                commit_span_translations(L, R, narrowed.res.translations);
                return;
            }
        }

        // Step 2.2: Last-resort `{}` leaf isolation + `NEUTRAL_SYSTEM_PROMPT`
        // (which retains SFW `<name_reference>` + `<terminology>`).
        if (budget_reached()) {
            return;
        }
        const SliceInvokeOutcome isolated = invoke_span(
            L, R, {}, {}, neutral_leaf_opt, /*include_readonly=*/false);
        if (isolated.empty_candidate_err) {
            mark_blocked_leaf(L, kBlockedReasonNoTextOutput);
            return;
        }
        if (isolated.res.stop_reason != "refusal") {
            commit_span_translations(L, R, isolated.res.translations);
            return;
        }

        mark_blocked_leaf(L, kBlockedReasonProhibited);
    }

    gemini::Client& api_;
    const std::vector<WindowItem>& window_items_;
    const std::vector<std::size_t>& target_positions_;
    const std::vector<std::string>& base_prev_context_;
    const std::vector<std::string>& base_context_after_;
    const std::string& active_model_;
    const std::string& active_thinking_;
    vn::llm::ZeroThoughtCircuitBreaker& circuit_breaker_;
    vn::llm::LlmTokenUsage& cumulative_usage_;
    double max_budget_eur_ = 0.0;
    bool& stopped_by_budget_;

    gemini::Usage batch_usage_;
    std::vector<bool> has_raw_translation_;
    std::vector<std::string> raw_translations_;
    std::vector<std::string> preview_valid_en_;
    std::vector<bool> leaf_blocked_;
    std::vector<BlockedLeaf> blocked_leaves_;
};

class BatchLogger {
public:
    BatchLogger(std::string dir, int num_batches)
        : dir_(std::move(dir)), num_batches_(num_batches) {}

    void append(bj::object entry) {
        entries_.push_back(std::move(entry));
        write_file_atomic_text(path(), json_pretty(bj::value(entries_), kDefaultPrettyIndent));
    }

    void next_batch() {
        ++batch_num_;
        entries_.clear();
    }

    std::string path() const {
        return num_batches_ > kMinBatchNumberForNumberedLog
                   ? dir_ + "\\last_translation" +
                         std::to_string(batch_num_ + kBatchNumberDisplayOffset) + ".json"
                   : dir_ + "\\last_translation.json";
    }

private:
    std::string dir_;
    int num_batches_;
    int batch_num_ = 0;
    bj::array entries_;
};

std::string model_short(const std::string& m) {
    std::size_t p = m.find("-20");
    return p == std::string::npos ? m : m.substr(0, p);
}

std::optional<std::uint32_t> extract_json_u32_field(const bj::object& ln,
                                                    const char* key) noexcept {
    const auto* v = ln.if_contains(key);
    if (v == nullptr) {
        return std::nullopt;
    }
    if (v->is_int64()) {
        const std::int64_t raw = v->get_int64();
        if (raw >= 0 &&
            raw <= static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
            return static_cast<std::uint32_t>(raw);
        }
        return std::nullopt;
    }
    if (v->is_uint64()) {
        const std::uint64_t raw = v->get_uint64();
        if (raw <= static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) {
            return static_cast<std::uint32_t>(raw);
        }
    }
    return std::nullopt;
}

}  // namespace

bool is_empty_candidate_error_message(std::string_view message) noexcept {
    if (message.size() < kEmptyCandidateErrorNeedle.size()) {
        return false;
    }
    const auto it = std::search(
        message.begin(), message.end(),
        kEmptyCandidateErrorNeedle.begin(), kEmptyCandidateErrorNeedle.end(),
        [](char lhs, char rhs) noexcept {
            return ascii_tolower(lhs) == ascii_tolower(rhs);
        });
    return it != message.end();
}

bool is_zero_thought_violation(std::string_view model,
                               std::string_view thinking_level,
                               std::string_view stop_reason,
                               std::size_t batch_line_count,
                               std::int64_t thought_tokens) noexcept {
    try {
        vn::llm::ZeroThoughtCircuitBreaker guard;
        guard.check_response(model, thinking_level, true, batch_line_count,
                             stop_reason == "refusal", thought_tokens);
        return false;
    } catch (const vn::llm::LlmZeroThoughtError&) {
        return true;
    } catch (...) {
        return false;
    }
}

BatchResult call_gemini_batch(
    gemini::Client& client, const std::vector<std::string>& batch_lines,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after,
    const std::string& model,
    const std::string& thinking_level) {
    std::vector<PromptWindowTurn> turns;
    turns.reserve(batch_lines.size());
    for (const std::string& line : batch_lines) {
        turns.push_back(PromptWindowTurn{true, line});
    }
    vn::llm::ZeroThoughtCircuitBreaker guard;
    return run_gemini_window_with_guard(
        client, turns, batch_lines.size(), previous_context, context_after,
        model, thinking_level, guard);
}

std::map<int, std::string> call_gemini(
    gemini::Client& client, const std::vector<std::string>& batch_lines,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after) {
    return call_gemini_batch(client, batch_lines, previous_context, context_after)
        .translations;
}

int translate_all(const TranslateOptions& opt) {
    if (const auto bad_opt = validate_options(
            opt.batch_size,
            opt.test_mode ? opt.num_batches : kMinNonNegativeOptionValue,
            kMinNonNegativeOptionValue,
            opt.max_budget_eur)) {
        log_info("[ERROR] invalid translation options: " + *bad_opt);
        return kGateFailureExitCode;
    }

    const std::string active_model = opt.model.empty() ? MODEL : opt.model;
    const std::string active_thinking =
        opt.thinking_level.empty() ? std::string(gemini::kDefaultThinkingLevel)
                                   : opt.thinking_level;
    log_info("Model: " + active_model);
    log_info("Thinking level: " + active_thinking);
    log_info("Batch size: " + std::to_string(opt.batch_size) + " lines per request");
    log_info("Context window: " + std::to_string(CONTEXT_WINDOW) + " previous lines");

    log_info("\n--- Cast-roster gate (no tokens spent) ---");
    Bytes hcb;
    try {
        hcb = read_file(opt.hcb_file);
    } catch (const std::exception& e) {
        log_info(std::string("\n[ERROR] the gate cannot read ") + opt.hcb_file + ": " + e.what());
        log_info("        Nothing was translated and nothing was written.");
        return kGateFailureExitCode;
    }
    const SpeakerCheckReport gate = run_speaker_checks(hcb);
    if (!gate.passed) {
        log_info("\n[ERROR] cast check " + std::to_string(gate.failed_check) +
                 " failed: " + gate.reason);
        log_info("        Nothing was translated and nothing was written.");
        return kGateFailureExitCode;
    }
    const HcbMetadata hcb_meta = analyze_hcb_metadata(hcb);

    if (opt.fresh_run && opt.endpoint == nullptr && gemini::load_api_key().empty()) {
        log_info("[ERROR] GEMINI_API_KEY not set -- refusing to discard the "
                 "cache for a run that cannot translate.");
        return kRuntimeFailureExitCode;
    }

    if (opt.fresh_run) {
        for (const std::string& p : {opt.cache_file, opt.output_file}) {
            const fs::path path = fs::u8path(p);
            std::error_code ec;
            const bool present = fs::exists(path, ec);
            if (!ec && !present) continue;
            const bool removed = !ec && fs::remove(path, ec);
            if (ec) {
                log_info("[ERROR] cannot delete " + p + ": " + ec.message() +
                         " -- close whatever has it open, then retry.");
                return kRuntimeFailureExitCode;
            }
            log_info(removed ? "Fresh run: removed " + p
                             : "Fresh run: " + p + " was already gone");
        }
    }

    gemini::LazyClient client(opt.endpoint);

    log_info("\nLoading extracted text...");
    bj::value all_scripts_v = json_parse_file(opt.input_file);
    bj::object& all_scripts = all_scripts_v.get_object();

    log_info("Loading translation cache...");
    Cache cache;
    if (opt.retranslate) {
        log_info("  --retranslate: starting fresh cache");
    } else {
        cache = load_cache(opt.cache_file);
        log_info("  Cache has " + std::to_string(cache.size()) + " entries");
        const std::size_t purged = purge_failed_entries(cache);
        log_info("  Failed entries purged: " + std::to_string(purged) +
                 (purged ? "  (those lines re-queue)" : ""));
    }

    // Table 3 ONLY: never seed speaker nameplates or character names into dialogue cache.
    for (const auto& [jp, en] : exact_ui_overrides()) {
        cache.set_default(jp, en);
    }

    // Preserve valid per-line translations from an existing `translated_text.json`
    // across resume runs so homograph disambiguations and spot-check edits survive.
    std::unordered_map<std::uint32_t, std::pair<std::string, std::string>> prior_offset_translations;
    std::unordered_map<std::uint32_t, std::pair<std::string, std::string>> prior_idx_translations;
    if (!opt.fresh_run && !opt.retranslate &&
        !opt.output_file.empty() && fs::exists(fs::u8path(opt.output_file))) {
        try {
            const bj::value prev_doc = json_parse_file(opt.output_file);
            if (prev_doc.is_object()) {
                if (const auto* s = prev_doc.get_object().if_contains("Sakura.hcb");
                    s != nullptr && s->is_object()) {
                    if (const auto* lns = s->get_object().if_contains("lines");
                        lns != nullptr && lns->is_array()) {
                        for (const auto& lv : lns->get_array()) {
                            if (!lv.is_object()) continue;
                            const bj::object& lo = lv.get_object();
                            const auto off = extract_json_u32_field(lo, "offset");
                            const auto idx_f = extract_json_u32_field(lo, "idx");
                            const auto* cv = lo.if_contains("content");
                            const auto* tv = lo.if_contains("translated");
                            if (cv == nullptr || !cv->is_string() ||
                                tv == nullptr || !tv->is_string()) {
                                continue;
                            }
                            const std::string c_str(cv->get_string());
                            const std::string t_str = strip_speaker_tags(std::string(tv->get_string()));
                            if (!t_str.empty() && t_str != c_str &&
                                !is_failed_entry(trim(c_str), t_str)) {
                                if (off.has_value()) {
                                    prior_offset_translations.emplace(
                                        *off, std::make_pair(c_str, t_str));
                                } else if (idx_f.has_value()) {
                                    prior_idx_translations.emplace(
                                        *idx_f, std::make_pair(c_str, t_str));
                                }
                            }
                        }
                    }
                }
            }
        } catch (...) {
        }
    }

    const std::string log_dir =
        opt.test_mode ? opt.last_translate_dir + "\\" + model_short(active_model)
                      : opt.last_translate_dir;
    fs::create_directories(fs::u8path(log_dir));
    const fs::path telemetry_path = fs::u8path(log_dir + "\\last_batch_telemetry.json");
    if (fs::exists(telemetry_path)) {
        fs::remove(telemetry_path);
    }
    if (opt.num_batches > 1) {
        for (int bi = 1; bi <= opt.num_batches; ++bi) {
            fs::path p = fs::u8path(log_dir + "\\last_translation" + std::to_string(bi) + ".json");
            if (fs::exists(p)) fs::remove(p);
        }
    } else {
        fs::path p = fs::u8path(log_dir + "\\last_translation.json");
        if (fs::exists(p)) fs::remove(p);
    }
    BatchLogger batch_log(log_dir, opt.num_batches);

    bj::object& script = all_scripts.at("Sakura.hcb").get_object();
    bj::array& all_lines = script.at("lines").get_array();

    auto is_speaker_plate_line = [&](const bj::object& ln) -> bool {
        const auto off = extract_json_u32_field(ln, "offset");
        return off.has_value() &&
               hcb_meta.speaker_plate_offsets.find(*off) !=
                   hcb_meta.speaker_plate_offsets.end();
    };

    auto speaker_of_line = [&](const bj::object& ln) -> std::string {
        if (const auto off = extract_json_u32_field(ln, "offset")) {
            const auto it = hcb_meta.line_speakers.find(*off);
            if (it != hcb_meta.line_speakers.end() &&
                !it->second.empty() && it->second != "???") {
                return it->second;
            }
        }
        return {};
    };

    auto scene_of_line = [&](const bj::object& ln) -> std::uint32_t {
        if (const auto off = extract_json_u32_field(ln, "offset")) {
            const auto it = hcb_meta.line_scenes.find(*off);
            if (it != hcb_meta.line_scenes.end()) {
                return it->second;
            }
        }
        return 0u;
    };

    auto format_with_speaker = [&](const bj::object& ln) -> std::string {
        const std::string c =
            flatten_single_prompt_line(std::string(ln.at("content").get_string()));
        const std::string spk = speaker_of_line(ln);
        return spk.empty() ? c : ("[" + spk + "] " + c);
    };

    std::vector<bj::object*> work;
    std::unordered_map<std::string, std::size_t> corpus_norm_freq;
    for (auto& lv : all_lines) {
        auto& line = lv.get_object();
        const auto* type = line.if_contains("type");
        if (!type || !type->is_string() || type->get_string() != "STRING") continue;
        if (is_speaker_plate_line(line)) continue;
        const std::string c(line.at("content").get_string());
        if (!needs_translation(c)) continue;
        work.push_back(&line);
        ++corpus_norm_freq[build_tsv::normalize_lookup_key(c)];
    }
    log_info("\nTotal translatable lines: " + comma(static_cast<long long>(work.size())));

    auto is_repeated_short_homograph = [&](const std::string& jp) -> bool {
        const std::string norm = build_tsv::normalize_lookup_key(jp);
        if (norm.empty()) {
            return false;
        }
        const auto it = corpus_norm_freq.find(norm);
        return it != corpus_norm_freq.end() &&
               it->second > 1u &&
               utf8_codepoint_count(norm) < kShortHomographMaxCodepoints;
    };

    auto lookup_cached = [&](const std::string& s) -> const std::string* {
        if (const std::string* en = cache.get(s)) return en;
        const std::string t = trim(s);
        if (t != s) return cache.get(t);
        return nullptr;
    };

    std::unordered_map<const bj::object*, std::string> run_line_translations;
    std::unordered_map<std::string, bool> blocked_this_run;

    auto resolve_known_line_en = [&](const bj::object* ln,
                                     const std::string& jp) -> std::string {
        if (const auto it = run_line_translations.find(ln);
            it != run_line_translations.end()) {
            return it->second;
        }
        if (const auto off = extract_json_u32_field(*ln, "offset")) {
            if (const auto pit = prior_offset_translations.find(*off);
                pit != prior_offset_translations.end() && pit->second.first == jp) {
                return pit->second.second;
            }
        } else if (const auto idx_f = extract_json_u32_field(*ln, "idx")) {
            if (const auto pit = prior_idx_translations.find(*idx_f);
                pit != prior_idx_translations.end() && pit->second.first == jp) {
                return pit->second.second;
            }
        }
        if (!is_repeated_short_homograph(jp)) {
            if (const std::string* cached = lookup_cached(jp)) {
                return *cached;
            }
        }
        return {};
    };

    auto write_translated_document = [&]() {
        if (opt.output_file.empty()) {
            return;
        }
        for (auto& lv : all_lines) {
            auto& line = lv.get_object();
            const std::string c(line.at("content").get_string());
            if (is_speaker_plate_line(line)) {
                if (const auto plate_en = resolve_speaker_nameplate(trim(c))) {
                    line["translated"] = *plate_en;
                    continue;
                }
            }
            const std::string known_en = resolve_known_line_en(&line, c);
            line["translated"] = (!known_en.empty() && known_en != c)
                                     ? strip_speaker_tags(known_en)
                                     : c;
        }
        const fs::path out_parent = fs::u8path(opt.output_file).parent_path();
        if (!out_parent.empty()) {
            fs::create_directories(out_parent);
        }
        write_file_atomic(opt.output_file, json_dump(all_scripts_v));
    };

    auto needs_fresh_translation_in_run = [&](const bj::object* ln) -> bool {
        const std::string jp(ln->at("content").get_string());
        if (blocked_this_run.find(jp) != blocked_this_run.end()) {
            return false;
        }
        return resolve_known_line_en(ln, jp).empty();
    };

    std::size_t uncached = 0u;
    for (const bj::object* ln : work) {
        if (needs_fresh_translation_in_run(ln)) {
            ++uncached;
        }
    }
    log_info("  uncached: " + comma(static_cast<long long>(uncached)));

    if (opt.test_mode) {
        const std::size_t target_lines =
            static_cast<std::size_t>(opt.num_batches) * static_cast<std::size_t>(opt.batch_size);
        log_info("  --test " + std::to_string(opt.num_batches) + ": targeting up to " +
                 std::to_string(std::min(uncached, target_lines)) + " uncached lines across " +
                 std::to_string(opt.num_batches) + " batch(es)");
    }

    if (uncached == 0u) {
        save_cache(cache, opt.cache_file);
        log_info("\n  Everything is cached -- skipping API calls.");
    } else {
        std::vector<std::string> previous_context;
        std::optional<std::uint32_t> active_scene;
        bj::array blocked_manifest;
        const fs::path blocked_manifest_path =
            fs::u8path(log_dir + "\\blocked_lines.json");
        if (fs::exists(blocked_manifest_path)) {
            fs::remove(blocked_manifest_path);
        }
        vn::llm::ZeroThoughtCircuitBreaker circuit_breaker;
        vn::llm::LlmTokenUsage cumulative_usage;
        bool stopped_by_budget = false;
        int batches_remaining = opt.num_batches;
        int batch_index = 0;
        int consecutive_api_errors = 0;
        std::size_t last_rate_limited_start = static_cast<std::size_t>(-1);
        int rate_limit_cooldowns_for_batch = 0;
        const std::size_t batch_sz = static_cast<std::size_t>(opt.batch_size);
        const std::size_t est_total_batches = (uncached + batch_sz - 1u) / batch_sz;
        auto start = std::chrono::steady_clock::now();
        long long done = 0;

        auto record_blocked_jps = [&](const std::vector<BlockedLeaf>& leaves) {
            if (leaves.empty()) {
                return;
            }
            bool added = false;
            for (const BlockedLeaf& leaf : leaves) {
                if (blocked_this_run.emplace(leaf.jp, true).second) {
                    bj::object item;
                    item["jp"] = leaf.jp;
                    item["reason"] = leaf.reason;
                    blocked_manifest.push_back(std::move(item));
                    added = true;
                }
            }
            if (added) {
                write_file_atomic_text(
                    blocked_manifest_path.u8string(),
                    json_pretty(bj::value(blocked_manifest), kDefaultPrettyIndent));
            }
        };

        std::size_t i = 0;
        while (i < work.size()) {
            while (i < work.size()) {
                const std::uint32_t ln_scene = scene_of_line(*work[i]);
                if (!active_scene.has_value() || *active_scene != ln_scene) {
                    active_scene = ln_scene;
                    previous_context.clear();
                }
                if (!needs_fresh_translation_in_run(work[i])) {
                    const std::string c(work[i]->at("content").get_string());
                    const std::string known_en = resolve_known_line_en(work[i], c);
                    previous_context.push_back(
                        format_context_turn(speaker_of_line(*work[i]), c, known_en));
                    ++i;
                    continue;
                }
                break;
            }
            if (previous_context.size() > CONTEXT_WINDOW * kContextRetentionMultiplier) {
                previous_context.erase(
                    previous_context.begin(),
                    previous_context.end() - CONTEXT_WINDOW * kContextRetentionMultiplier);
            }
            if (i >= work.size()) break;

            if (opt.max_budget_eur > kMinNonNegativeBudgetEur &&
                vn::llm::estimate_cost_eur(cumulative_usage, active_model) >=
                    opt.max_budget_eur) {
                stopped_by_budget = true;
                log_info("[BUDGET] Reached --max-budget-eur cap -- stopping cleanly "
                         "with cache saved.");
                break;
            }

            const std::size_t batch_start = i;
            const std::uint32_t batch_scene = *active_scene;
            if (batch_start != last_rate_limited_start) {
                last_rate_limited_start = batch_start;
                rate_limit_cooldowns_for_batch = 0;
            }

            std::vector<WindowItem> window_items;
            std::vector<std::size_t> target_positions;
            window_items.reserve(batch_sz + kMaxInlineReadOnlyBridgeLines);
            target_positions.reserve(batch_sz);

            std::vector<WindowItem> pending_readonly;
            while (i < work.size() &&
                   scene_of_line(*work[i]) == batch_scene &&
                   target_positions.size() < batch_sz) {
                bj::object* ln = work[i];
                const std::string jp(ln->at("content").get_string());
                WindowItem item;
                item.line_obj = ln;
                item.raw_jp = jp;
                item.speaker = speaker_of_line(*ln);
                item.formatted_target = format_with_speaker(*ln);

                if (needs_fresh_translation_in_run(ln)) {
                    for (WindowItem& ro : pending_readonly) {
                        window_items.push_back(std::move(ro));
                    }
                    pending_readonly.clear();

                    item.is_target = true;
                    item.target_idx = target_positions.size();
                    target_positions.push_back(window_items.size());
                    window_items.push_back(std::move(item));
                    ++i;
                } else {
                    item.is_target = false;
                    item.readonly_en = resolve_known_line_en(ln, jp);
                    pending_readonly.push_back(std::move(item));
                    ++i;
                    if (pending_readonly.size() > kMaxInlineReadOnlyBridgeLines) {
                        // Rewind trailing cached run so it rolls through `<context_after>`
                        // and next batch's `<previous_context>` without bloating prompt.
                        i -= pending_readonly.size();
                        pending_readonly.clear();
                        break;
                    }
                }
            }
            // Rewind any trailing non-target lines after the final target in this batch
            // so `<context_after>` starts immediately after the last target turn.
            if (!pending_readonly.empty()) {
                i -= pending_readonly.size();
                pending_readonly.clear();
            }

            const std::size_t batch_end = i;
            if (target_positions.empty()) break;

            std::vector<std::string> context_after;
            context_after.reserve(static_cast<std::size_t>(CONTEXT_AFTER));
            for (std::size_t k = batch_end;
                 k < work.size() &&
                 scene_of_line(*work[k]) == batch_scene &&
                 context_after.size() < static_cast<std::size_t>(CONTEXT_AFTER);
                 ++k) {
                context_after.push_back(format_with_speaker(*work[k]));
            }

            gemini::Client& api = client.get();
            ++batch_index;

            long long translated_now = 0;
            std::int64_t batch_thoughts = 0;
            try {
                BatchExecutionSession session(
                    api, window_items, target_positions, previous_context,
                    context_after, active_model, active_thinking, circuit_breaker,
                    cumulative_usage, opt.max_budget_eur, stopped_by_budget);
                const BatchExecutionSession::RunSummary summary = session.execute();

                record_blocked_jps(session.blocked_leaves());

                if (summary.any_parsed ||
                    summary.stop_reason == "refusal" ||
                    !session.blocked_leaves().empty()) {
                    circuit_breaker.record_top_level_batch_completed();
                }
                batch_thoughts = summary.total_usage.thought_tokens;

                const double spend_usd =
                    vn::llm::estimate_cost_usd(cumulative_usage, active_model);
                const double spend_eur =
                    vn::llm::estimate_cost_eur(cumulative_usage, active_model);

                bj::object telemetry;
                telemetry["model"] = active_model;
                telemetry["thinking_level"] = active_thinking;
                telemetry["batch_index"] = batch_index;
                telemetry["estimated_total_batches"] =
                    static_cast<std::int64_t>(est_total_batches);
                telemetry["batch_lines"] =
                    static_cast<std::int64_t>(target_positions.size());
                telemetry["stop_reason"] = summary.stop_reason;
                telemetry["input_tokens"] = summary.total_usage.input_tokens;
                telemetry["output_tokens"] = summary.total_usage.output_tokens;
                telemetry["thought_tokens"] = summary.total_usage.thought_tokens;
                telemetry["cache_read_input_tokens"] =
                    summary.total_usage.cache_read_input_tokens;
                telemetry["cumulative_thought_tokens"] = cumulative_usage.thought_tokens;
                telemetry["cumulative_cost_usd"] = spend_usd;
                telemetry["cumulative_cost_eur"] = spend_eur;
                write_file_atomic_text(telemetry_path.u8string(),
                                       json_pretty(bj::value(std::move(telemetry)),
                                                   kDefaultPrettyIndent));

                if (summary.refuse_zero_thought_cache) {
                    log_info("    [WARN] Top-level batch returned 0 thought tokens "
                             "(strike 1/2) -- refusing to cache; lines stay queued "
                             "for resume");
                    for (const WindowItem& item : window_items) {
                        const std::string known_en =
                            item.is_target ? std::string{} : item.readonly_en;
                        previous_context.push_back(
                            format_context_turn(item.speaker, item.raw_jp, known_en));
                    }
                } else {
                    const auto& has_raw = session.has_raw_translation();
                    const auto& raw_vec = session.raw_translations();
                    const std::size_t raw_count = static_cast<std::size_t>(
                        std::count(has_raw.begin(), has_raw.end(), true));
                    if (raw_count < target_positions.size()) {
                        log_info("    WARNING: got " + std::to_string(raw_count) +
                                 "/" + std::to_string(target_positions.size()) +
                                 " translations");
                    }

                    std::vector<std::string> validated_en(target_positions.size());
                    for (std::size_t t = 0u; t < target_positions.size(); ++t) {
                        if (!has_raw[t]) {
                            log_info("    Missing translation for line " +
                                     std::to_string(t + 1u) + " -- leaving it queued");
                            continue;
                        }
                        const std::string& raw_en = raw_vec[t];
                        if (raw_en.find('\0') != std::string::npos) {
                            log_info("    [WARN] Embedded NUL byte in line " +
                                     std::to_string(t + 1u) + " -- leaving it queued");
                            continue;
                        }
                        const std::string cleaned = strip_speaker_tags(raw_en);
                        const std::string& jp = window_items[target_positions[t]].raw_jp;
                        const vn::llm::PreCacheVerdict verdict =
                            validate_pre_cache_translation(jp, cleaned);
                        if (!verdict.accepted) {
                            log_info("    [WARN] Pre-cache guard rejected line " +
                                     std::to_string(t + 1u) + " (" +
                                     std::string(vn::llm::reject_reason_name(verdict.reason)) +
                                     ": " + verdict.detail + ") -- leaving it queued");
                            continue;
                        }
                        validated_en[t] = cleaned;
                        cache.set(jp, cleaned);
                    }

                    std::size_t previewed = 0u;
                    for (const WindowItem& item : window_items) {
                        if (!item.is_target) {
                            previous_context.push_back(
                                format_context_turn(item.speaker, item.raw_jp, item.readonly_en));
                            continue;
                        }
                        const std::string& en = validated_en[item.target_idx];
                        if (en.empty()) {
                            previous_context.push_back(
                                format_context_turn(item.speaker, item.raw_jp, {}));
                            continue;
                        }
                        run_line_translations[item.line_obj] = en;
                        previous_context.push_back(
                            format_context_turn(item.speaker, item.raw_jp, en));
                        ++translated_now;
                        if (previewed < kMaxSamplePreviewLines) {
                            std::string snippet = en;
                            if (snippet.size() > kMaxSamplePreviewChars) {
                                snippet.resize(kMaxSamplePreviewChars);
                                snippet += "...";
                            }
                            log_info("    [sample " + std::to_string(previewed + 1u) +
                                     "] " + snippet);
                            ++previewed;
                        }
                        bj::object entry;
                        entry["line_idx"] = item.line_obj->at("idx");
                        entry["offset"] = item.line_obj->at("offset");
                        entry["japanese"] = item.raw_jp;
                        entry["translated"] = en;
                        batch_log.append(std::move(entry));
                    }
                }
                if (translated_now > 0 || !session.blocked_leaves().empty()) {
                    consecutive_api_errors = 0;
                }
            } catch (const ZeroThoughtError&) {
                if (done > 0) {
                    if (!opt.cache_file.empty()) {
                        save_cache(cache, opt.cache_file);
                    }
                    write_translated_document();
                }
                return kRuntimeFailureExitCode;
            } catch (const gemini::RateLimitError&) {
                if (rate_limit_cooldowns_for_batch < kMaxOuterRateLimitCooldowns) {
                    ++rate_limit_cooldowns_for_batch;
                    --batch_index;
                    i = batch_start;
                    log_info("    Rate limited, waiting 60s before retrying batch (" +
                             std::to_string(rate_limit_cooldowns_for_batch) + "/" +
                             std::to_string(kMaxOuterRateLimitCooldowns) + ")...");
                    if (opt.endpoint == nullptr) {
                        std::this_thread::sleep_for(
                            std::chrono::seconds(kRateLimitSleepSeconds));
                    }
                    continue;
                }
                log_info("    [WARN] Rate limit persisted after " +
                         std::to_string(kMaxOuterRateLimitCooldowns) +
                         " cooldowns -- leaving batch queued for resume");
                for (std::size_t k = batch_start; k < batch_end; ++k) {
                    const std::string jp(work[k]->at("content").get_string());
                    const std::string known_en = resolve_known_line_en(work[k], jp);
                    previous_context.push_back(
                        format_context_turn(speaker_of_line(*work[k]), jp, known_en));
                }
                continue;
            } catch (const std::exception& e) {
                log_info(std::string("    Batch error: ") + e.what());
                ++consecutive_api_errors;
                if (consecutive_api_errors >= kMaxConsecutiveApiErrorBatches) {
                    log_info("[ERROR] Aborting after " +
                             std::to_string(consecutive_api_errors) +
                             " consecutive batch API errors with zero progress -- "
                             "preserving cache.");
                    if (done > 0) {
                        if (!opt.cache_file.empty()) {
                            save_cache(cache, opt.cache_file);
                        }
                        write_translated_document();
                    }
                    return kRuntimeFailureExitCode;
                }
            }

            if (previous_context.size() > CONTEXT_WINDOW * kContextRetentionMultiplier) {
                previous_context.erase(
                    previous_context.begin(),
                    previous_context.end() - CONTEXT_WINDOW * kContextRetentionMultiplier);
            }
            save_cache(cache, opt.cache_file);
            done += translated_now;
            batch_log.next_batch();

            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            const double rate = elapsed > 0.0 ? static_cast<double>(done) / elapsed : 0.0;
            const double total_usd =
                vn::llm::estimate_cost_usd(cumulative_usage, active_model);
            const double total_eur =
                vn::llm::estimate_cost_eur(cumulative_usage, active_model);
            char buf[kProgressBufferBytes];
            std::snprintf(
                buf, sizeof(buf),
                "  [Batch %d/%zu] +%lld lines (%lld/%zu, cache=%zu) | %.0fs | "
                "thoughts=%lld (cum=%lld) | spend=$%.3f (EUR %.3f) | %.1f l/s",
                batch_index, est_total_batches, translated_now, done, uncached,
                cache.size(), elapsed, static_cast<long long>(batch_thoughts),
                static_cast<long long>(cumulative_usage.thought_tokens),
                total_usd, total_eur, rate);
            log_info(buf);

            if (stopped_by_budget) {
                log_info("[BUDGET] Reached --max-budget-eur cap -- stopping cleanly "
                         "with cache saved.");
                break;
            }

            if (opt.test_mode) {
                --batches_remaining;
                if (batches_remaining <= 0) {
                    log_info("\n  --test mode: stopping after " +
                             std::to_string(opt.num_batches) + " batch(es)");
                    break;
                }
            }
        }

        save_cache(cache, opt.cache_file);
        log_info("\nTranslation done. Cache: " + std::to_string(cache.size()) + " entries");
    }

    log_info("\nBuilding translated_text.json...");
    write_translated_document();
    char sz[kSizeBufferBytes];
    std::snprintf(sz, sizeof(sz), "%.1f MB",
                  static_cast<double>(fs::file_size(fs::u8path(opt.output_file))) /
                      kBytesPerKilobyte / kBytesPerKilobyte);
    log_info("Saved " + opt.output_file + " (" + sz + ")");

    print_line("");
    log_info("Building the runtime translation table...");
    return build_tsv::run_build(opt.output_file, opt.cache_file, opt.tsv_file);
}

}  // namespace fav::translate
