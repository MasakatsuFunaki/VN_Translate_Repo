// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "translate/translate_core.h"

#include "build_tsv/build_tsv.h"
#include "common/util.h"
#include "translate/glossary.h"
#include "vn/llm/batch_text_codec.h"
#include "vn/llm/text_guard.h"
#include "vn/llm/zero_thought_guard.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace adi::translate {

namespace bj = boost::json;
namespace fs = std::filesystem;

namespace {

constexpr char32_t kHiraganaFirst = 0x3040;
constexpr char32_t kHiraganaLast = 0x309F;
constexpr char32_t kKatakanaFirst = 0x30A0;
constexpr char32_t kKatakanaLast = 0x30FF;
constexpr char32_t kCjkUnifiedFirst = 0x4E00;
constexpr char32_t kCjkUnifiedLast = 0x9FFF;
constexpr char32_t kCjkExtAFirst = 0x3400;
constexpr char32_t kCjkExtALast = 0x4DBF;
constexpr std::size_t kShortNonJpCodepointLimit = 2;
constexpr unsigned char kNonAsciiLeadMin = 0x80;
constexpr int kCacheJsonIndent = 2;
constexpr int kOutputJsonIndent = 1;
constexpr std::size_t kContextLineCharLimit = 120;
constexpr std::size_t kBatchPreviewCharLimit = 60;
constexpr std::int64_t kTokensPerBatchLine = 300;
constexpr std::int64_t kMinMaxOutputTokens = 16384;
constexpr int kRateLimitRetrySeconds = 60;
constexpr std::size_t kContextTrimMultiplier = 2;
constexpr std::size_t kPercentScale = 100;
constexpr std::size_t kProgressBufLen = 160;
constexpr std::size_t kSizeBufLen = 64;
constexpr double kBytesPerMegabyte = 1024.0 * 1024.0;
constexpr int kExitError = 1;
constexpr int kMaxConsecutiveApiErrors = 3;
constexpr int kMaxItemNumberDigits = 9;
constexpr long long kDecimalBase = 10;
constexpr char32_t kFullwidthZeroCp = 0xFF10;
constexpr char32_t kFullwidthNineCp = 0xFF19;
constexpr std::string_view kNamaeSurnameMacro = "\xEF\xBC\x8A\xEF\xBC\xA1";  // ＊Ａ
constexpr std::string_view kNamaeGivenMacro = "\xEF\xBC\x8A\xEF\xBC\xA2";    // ＊Ｂ
constexpr std::string_view kCommonNounGirls = "少女達";
constexpr std::string_view kReadOnlyContextTag = "[READ-ONLY CONTEXT]";

struct UniqueBatchItem {
    std::string speaker;
    std::string text;
};

struct WindowEntry {
    std::size_t str_idx = 0;
    std::string type;
    std::string speaker;
    std::string text;
    std::string cached_en;
    bool was_uncached = false;
};

struct BatchCallTelemetry {
    std::string raw_text;
    std::map<int, std::string> translations;
    int rejected_lines = 0;
    std::int64_t input_tokens = 0;
    std::int64_t output_tokens = 0;
    std::int64_t thought_tokens = 0;
    std::int64_t cache_read_tokens = 0;
    std::int64_t cache_creation_tokens = 0;
    std::string stop_reason = "end_turn";
};

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) {
        return s;
    }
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

std::string obj_str(const bj::object& o, const char* key) {
    if (auto* v = o.if_contains(key)) {
        if (v->is_string()) {
            return std::string(v->get_string());
        }
    }
    return {};
}

struct ConsecutiveApiAbortError final : std::runtime_error {
    using std::runtime_error::runtime_error;
};

bool has_non_ascii_byte(std::string_view s) noexcept {
    return std::any_of(s.begin(), s.end(), [](char c) {
        return static_cast<unsigned char>(c) >= kNonAsciiLeadMin;
    });
}

char to_lower_ascii_ch(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool equals_ascii_ci(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (to_lower_ascii_ch(a[i]) != to_lower_ascii_ch(b[i])) {
            return false;
        }
    }
    return true;
}

std::string escape_prompt_newlines(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r') {
            out += "\\r\\n";
            if (i + 1u < text.size() && text[i + 1u] == '\n') {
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

std::string format_jp_en_context(std::string_view jp, std::string_view en) {
    if (en.empty() || en == jp) {
        return "JP: " + escape_prompt_newlines(jp);
    }
    return "JP: " + escape_prompt_newlines(jp) + " | EN: " + escape_prompt_newlines(en);
}

const vn::llm::PreCacheGuardOptions& adieu_guard_options() {
    static const vn::llm::PreCacheGuardOptions opts = [] {
        vn::llm::PreCacheGuardOptions o;
        o.allowed_romaji_tokens = {
            "onii-chan", "onee-chan", "onii-san",  "onee-san",
            "nii-chan",  "nee-chan",  "nii-san",   "nee-san",
            "onii-sama", "onee-sama", "ojou-sama",
        };
        o.glossary_rules = {
            {"人見", {"Hitomi", "Sensei"}, {"Hitomii"}, {"人見知"}, true},
            {"広介", {"Kousuke", "Kosuke"}, {}, {}, true},
            {"睦月", {"Mutsuki"}, {}, {}, true},
            {"睦　月", {"Mutsuki"}, {}, {}, true},
            {"望美", {"Nozomi"}, {}, {}, true},
            {"望　美", {"Nozomi"}, {}, {}, true},
            {"まひる", {"Mahiru"}, {}, {}, true},
            {"御幸", {"Miyuki"}, {}, {}, true},
            {"御　幸", {"Miyuki"}, {}, {}, true},
            {"こより", {"Koyori"}, {}, {}, true},
            {"となえ", {"Tonae"}, {}, {}, true},
            {"瀬美奈", {"Semina"}, {}, {}, true},
            {"巣鴨", {"Sugamo"}, {}, {}, true},
            {"田町", {"Tamachi"}, {}, {}, true},
            {"目黒", {"Meguro"}, {}, {}, true},
            {"大森", {"Oomori", "Omori"}, {}, {}, true},
            {"高島", {"Takashima"}, {}, {}, true},
        };
        o.known_proper_nouns = {"Angel", "Quote", "Girls", "Tonapyon", "Tona"};
        o.parity.check_siglus_namae = true;
        o.parity.check_newline_parity = true;
        o.parity.check_balanced_ascii_quotes = true;
        o.parity.require_outer_quotes_when_jp_bracketed = true;
        return o;
    }();
    return opts;
}

bool is_strict_adieu_ascii_except_namae(std::string_view jp,
                                        std::string_view en) noexcept {
    const bool allow_a = jp.find(kNamaeSurnameMacro) != std::string_view::npos;
    const bool allow_b = jp.find(kNamaeGivenMacro) != std::string_view::npos;
    for (std::size_t i = 0u; i < en.size(); ++i) {
        const std::string_view tail = en.substr(i);
        if (allow_a && tail.substr(0u, kNamaeSurnameMacro.size()) == kNamaeSurnameMacro) {
            i += kNamaeSurnameMacro.size() - 1u;
            continue;
        }
        if (allow_b && tail.substr(0u, kNamaeGivenMacro.size()) == kNamaeGivenMacro) {
            i += kNamaeGivenMacro.size() - 1u;
            continue;
        }
        const auto b = static_cast<unsigned char>(en[i]);
        if (b >= 0x20u && b <= 0x7Eu) {
            continue;
        }
        if (b == '\n' || b == '\t' || b == '\r') {
            continue;
        }
        return false;
    }
    return true;
}

vn::llm::PreCacheVerdict check_adieu_line(std::string_view jp, std::string_view en) {
    vn::llm::PreCacheVerdict verdict =
        vn::llm::check_pre_cache_line(jp, en, adieu_guard_options());
    if (!verdict.accepted) {
        return verdict;
    }
    if (!is_strict_adieu_ascii_except_namae(jp, en)) {
        return vn::llm::PreCacheVerdict::reject(
            vn::llm::PreCacheRejectReason::LeakedJapanese,
            "non-ASCII character outside Siglus #NAMAE macros in Adieu output");
    }
    return verdict;
}

const std::vector<std::string>& known_adieu_speaker_labels() {
    static const std::vector<std::string> labels = [] {
        std::vector<std::string> out = {"NARRATION", "NAME", "???", "READ-ONLY CONTEXT"};
        for (const auto& [jp, en] : name_translations_ordered()) {
            (void)jp;
            if (!en.empty()) {
                out.push_back(en);
            }
        }
        for (const auto& [jp, en] : default_seed_translations()) {
            (void)jp;
            if (!en.empty()) {
                out.push_back(en);
            }
        }
        return out;
    }();
    return labels;
}

// Strips a leading `[Speaker]` tag ONLY when the label matches a known Adieu
// speaker/meta tag (`NARRATION`, `NAME`, or a glossary speaker), preserving
// legitimate in-prose brackets such as `[April 15]`.
std::string strip_known_speaker_tag(std::string_view line) {
    std::size_t pos = 0u;
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
        ++pos;
    }
    if (pos >= line.size() || line[pos] != '[') {
        return std::string(line);
    }
    const std::size_t close = line.find(']', pos + 1u);
    if (close == std::string_view::npos || close == pos + 1u) {
        return std::string(line);
    }
    std::string_view inner = line.substr(pos + 1u, close - pos - 1u);
    while (!inner.empty() && (inner.front() == ' ' || inner.front() == '\t')) {
        inner.remove_prefix(1u);
    }
    while (!inner.empty() && (inner.back() == ' ' || inner.back() == '\t')) {
        inner.remove_suffix(1u);
    }
    const auto& known = known_adieu_speaker_labels();
    const bool matched = std::any_of(known.begin(), known.end(), [&](const std::string& k) {
        return equals_ascii_ci(inner, k);
    });
    if (!matched) {
        return std::string(line);
    }
    std::size_t rest = close + 1u;
    while (rest < line.size() && (line[rest] == ' ' || line[rest] == '\t')) {
        ++rest;
    }
    return std::string(line.substr(rest));
}

const std::string& sfw_leaf_system_prompt() {
    static const std::string prompt = [] {
        std::string s =
            "You are a Japanese-to-English visual novel translator.\n"
            "<name_reference>\n";
        for (const auto& [jp, en] : name_translations_ordered()) {
            if (jp != kCommonNounGirls) {
                s += "- " + jp + " = " + en + "\n";
            }
        }
        for (const auto& [jp, en] : default_seed_translations()) {
            s += "- " + jp + " = " + en + "\n";
        }
        s +=
            "</name_reference>\n"
            "<formatting_rules>\n"
            "1. Output ONLY the numbered English translation (`1. <English>`).\n"
            "2. Wrap spoken 「...」 dialogue in straight ASCII double quotes \"...\".\n"
            "3. Preserve any literal \\n, \\r\\n, ＊Ａ, or ＊Ｂ tokens.\n"
            "4. Use strictly ASCII characters (-- for dashes, ... for ellipses).\n"
            "5. Do NOT include [SPEAKER] tags or notes.\n"
            "</formatting_rules>";
        return s;
    }();
    return prompt;
}

std::optional<std::string> resolve_entry_en(const bj::object& s,
                                            const std::string& text,
                                            const Cache& cache) {
    if (const std::string* en = cache.get(text)) {
        const std::string clean = postprocess(text, *en);
        if (!is_failed_entry(text, clean)) {
            return clean;
        }
    }
    if (obj_str(s, "type") == "name") {
        const auto& names = name_translations();
        if (const auto it = names.find(text); it != names.end()) {
            return it->second;
        }
    }
    return std::nullopt;
}

std::string build_window_user_prompt(
    const std::vector<WindowEntry>& window,
    std::size_t uncached_count,
    const std::vector<std::pair<std::string, std::string>>& previous_context,
    const std::vector<std::pair<std::string, std::string>>& context_after,
    std::string_view extra_instruction = {}) {
    std::string user_prompt;
    if (!previous_context.empty()) {
        user_prompt += "<previous_context>\n";
        const std::size_t cap = static_cast<std::size_t>(CONTEXT_WINDOW);
        const std::size_t start =
            previous_context.size() > cap ? previous_context.size() - cap : 0u;
        for (std::size_t i = start; i < previous_context.size(); ++i) {
            user_prompt += "[" + previous_context[i].first + "] " +
                           escape_prompt_newlines(previous_context[i].second) + "\n";
        }
        user_prompt += "</previous_context>\n\n";
    }
    user_prompt += "<lines_to_translate>\n";
    std::size_t num = 0u;
    bool has_read_only = false;
    for (const WindowEntry& w : window) {
        if (w.was_uncached) {
            ++num;
            user_prompt += std::to_string(num) + ". [" + w.speaker + "] " +
                           escape_prompt_newlines(w.text) + "\n";
        } else {
            has_read_only = true;
            user_prompt += std::string(kReadOnlyContextTag) + " [" + w.speaker + "] " +
                           format_jp_en_context(w.text, w.cached_en) + "\n";
        }
    }
    user_prompt += "</lines_to_translate>\n\n";
    if (!context_after.empty()) {
        user_prompt += "<context_after>\n";
        const std::size_t limit = std::min<std::size_t>(
            context_after.size(), static_cast<std::size_t>(CONTEXT_AFTER_WINDOW));
        for (std::size_t i = 0u; i < limit; ++i) {
            user_prompt += "[" + context_after[i].first + "] " +
                           escape_prompt_newlines(context_after[i].second) + "\n";
        }
        user_prompt += "</context_after>\n\n";
    }
    user_prompt +=
        "Translate the " + std::to_string(uncached_count) +
        " numbered lines inside <lines_to_translate> to English. "
        "Use the <previous_context> and <context_after> (if present) for scene continuity "
        "and lookahead disambiguation, but do NOT translate them. ";
    if (has_read_only) {
        user_prompt +=
            "Lines marked [READ-ONLY CONTEXT] inside <lines_to_translate> are already "
            "translated in chronological order for continuity -- do NOT output or number "
            "[READ-ONLY CONTEXT] lines. ";
    }
    user_prompt +=
        "Output EXACTLY " + std::to_string(uncached_count) +
        " numbered translations (1.." + std::to_string(uncached_count) +
        "), one per line. Do NOT include [SPEAKER] tags in your output.";
    if (!extra_instruction.empty()) {
        user_prompt += "\n" + std::string(extra_instruction);
    }
    return user_prompt;
}

void print_context_window(
    const std::vector<std::pair<std::string, std::string>>& previous_context) {
    const std::size_t n = std::min<std::size_t>(
        previous_context.size(), static_cast<std::size_t>(CONTEXT_WINDOW));
    log_info("\n=== ROLLING CONTEXT WINDOW (last " + std::to_string(n) + " of " +
             std::to_string(previous_context.size()) + ") ===");
    if (n == 0) {
        log_info("  (empty -- start of scene)");
        log_info("=== END CONTEXT ===\n");
        return;
    }
    for (std::size_t i = previous_context.size() - n; i < previous_context.size(); ++i) {
        log_info("  [" + previous_context[i].first + "] " +
                 flatten_for_log(previous_context[i].second, kContextLineCharLimit));
    }
    log_info("=== END CONTEXT ===\n");
}

BatchCallTelemetry call_gemini_prompt_with_telemetry(
    gemini::IMessageClient& client,
    std::string user_prompt,
    std::string_view sys_prompt,
    std::size_t slice_size,
    bool is_top_level) {
    bj::object body;
    body["model"] = MODEL;
    const std::int64_t requested_max_tokens =
        vn::llm::is_guarded_thinking_mode(MODEL, EFFORT)
            ? vn::llm::kMaxOutputTokensCeiling
            : std::clamp<std::int64_t>(
                  static_cast<std::int64_t>(slice_size) * kTokensPerBatchLine,
                  kMinMaxOutputTokens,
                  vn::llm::kMaxOutputTokensCeiling);
    body["max_tokens"] = requested_max_tokens;
    body["slice_size"] = static_cast<std::int64_t>(slice_size);
    body["is_top_level"] = is_top_level;
    body["system"] = std::string(sys_prompt);
    bj::object msg;
    msg["role"] = "user";
    msg["content"] = std::move(user_prompt);
    body["messages"] = bj::array{std::move(msg)};

    bj::value response = client.messages(bj::value(std::move(body)));
    const auto& resp_obj = response.get_object();

    std::string response_text;
    if (auto* content = resp_obj.if_contains("content")) {
        for (const auto& block : content->get_array()) {
            if (auto* t = block.get_object().if_contains("type")) {
                if (t->is_string() && t->get_string() == "text") {
                    if (auto* txt = block.get_object().if_contains("text")) {
                        if (txt->is_string()) {
                            response_text = trim(std::string(txt->get_string()));
                        }
                    }
                    break;
                }
            }
        }
    }

    log_info("\n--- GEMINI'S RAW ANSWER ---");
    log_info(response_text);
    log_info("---------------------------\n");

    BatchCallTelemetry out;
    out.raw_text = response_text;
    if (auto* sr = resp_obj.if_contains("stop_reason"); sr && sr->is_string()) {
        out.stop_reason = std::string(sr->get_string());
    }
    if (auto* usage = resp_obj.if_contains("usage"); usage && usage->is_object()) {
        const auto& u = usage->get_object();
        auto geti = [&](const char* k) -> std::int64_t {
            if (auto* v = u.if_contains(k)) {
                if (v->is_int64()) {
                    return v->get_int64();
                }
            }
            return 0;
        };
        out.input_tokens = geti("input_tokens");
        out.output_tokens = geti("output_tokens");
        out.thought_tokens = geti("thought_tokens");
        out.cache_read_tokens = geti("cache_read_input_tokens");
        out.cache_creation_tokens = geti("cache_creation_input_tokens");
    }
    log_info("    Tokens: in=" + std::to_string(out.input_tokens) +
             " out=" + std::to_string(out.output_tokens) +
             " thoughts=" + std::to_string(out.thought_tokens) +
             " cache_read=" + std::to_string(out.cache_read_tokens) +
             " cache_create=" + std::to_string(out.cache_creation_tokens));

    out.translations = parse_numbered_response(
        response_text, static_cast<int>(slice_size), &out.rejected_lines);
    return out;
}

BatchCallTelemetry call_gemini_with_telemetry(
    gemini::IMessageClient& client,
    const std::vector<std::pair<std::string, std::string>>& batch_lines,
    const std::vector<std::pair<std::string, std::string>>& previous_context,
    const std::vector<std::pair<std::string, std::string>>& context_after) {
    return call_gemini_prompt_with_telemetry(
        client,
        build_user_prompt(batch_lines, previous_context, context_after),
        SYSTEM_PROMPT,
        batch_lines.size(),
        /*is_top_level=*/true);
}

bool should_refuse_zero_thought_cache(std::size_t slice_size,
                                      const BatchCallTelemetry& batch) noexcept {
    if (batch.stop_reason == "refusal") {
        return false;
    }
    if (!vn::llm::is_guarded_thinking_mode(MODEL, EFFORT)) {
        return false;
    }
    return slice_size >= vn::llm::kMinSubsequentBatchSliceForThoughtCheck &&
           batch.thought_tokens <= 0;
}

bool is_cut_stop_reason(std::string_view stop_reason) noexcept {
    return stop_reason == "max_tokens" ||
           stop_reason == "model_context_window_exceeded";
}

std::size_t contiguous_prefix_count(const std::map<int, std::string>& parsed,
                                    std::size_t max_expected) noexcept {
    std::size_t k = 0u;
    while (k < max_expected) {
        const auto it = parsed.find(static_cast<int>(k + 1u));
        if (it == parsed.end() || it->second.empty()) {
            break;
        }
        ++k;
    }
    return k;
}

void write_last_translation_snapshot(
    const TranslateOptions& opt,
    const std::string& scene_name,
    int api_batches_done,
    const std::vector<UniqueBatchItem>& uncached_items,
    const Cache& cache,
    const BatchCallTelemetry& telemetry) {
    fs::path base_dir = fs::u8path(opt.cache_file).parent_path();
    if (base_dir.empty()) {
        base_dir = fs::u8path(opt.output_file).parent_path();
    }
    if (base_dir.empty()) {
        return;
    }

    const fs::path snap_dir = base_dir / "last_gemini_translate";
    fs::create_directories(snap_dir);
    const fs::path snap_path = snap_dir / "last_translation.json";

    bj::array items_arr;
    for (const auto& u : uncached_items) {
        bj::object row;
        row["jp"] = u.text;
        row["speaker"] = u.speaker;
        const std::string* en = cache.get(u.text);
        row["en"] = en ? *en : u.text;
        items_arr.push_back(std::move(row));
    }

    bj::object snap;
    snap["scene"] = scene_name;
    snap["model"] = MODEL;
    snap["thinking_level"] = EFFORT;
    snap["api_batches_done"] = static_cast<std::int64_t>(api_batches_done);
    snap["line_count"] = static_cast<std::int64_t>(uncached_items.size());
    snap["input_tokens"] = telemetry.input_tokens;
    snap["output_tokens"] = telemetry.output_tokens;
    snap["thought_tokens"] = telemetry.thought_tokens;
    snap["cache_read_input_tokens"] = telemetry.cache_read_tokens;
    snap["stop_reason"] = telemetry.stop_reason;
    snap["items"] = std::move(items_arr);

    write_file_atomic_text(
        snap_path.u8string(),
        json_pretty(bj::value(std::move(snap)), kCacheJsonIndent));
}

bool translate_scene_impl(const std::string& scene_name,
                          const bj::object& scene_data,
                          Cache& cache,
                          const TranslateOptions& opt,
                          gemini::IMessageClient& client,
                          int& api_batches_done,
                          bj::array* log_entries,
                          int* consecutive_api_errors) {
    const std::vector<std::size_t> translatable =
        translatable_indices(scene_data, opt.skip_to_dialogue);
    if (translatable.empty()) {
        return false;
    }

    const auto& strings = scene_data.at("strings").get_array();
    std::vector<std::pair<std::string, std::string>> previous_context;
    const std::size_t max_uncached_per_batch = static_cast<std::size_t>(
        std::max(1, opt.batch_size));

    auto invoke_with_rate_limit_retry = [&](std::string prompt,
                                            std::string_view sys_prompt,
                                            std::size_t slice_size,
                                            bool is_top_level) -> BatchCallTelemetry {
        try {
            return call_gemini_prompt_with_telemetry(
                client, prompt, sys_prompt, slice_size, is_top_level);
        } catch (const gemini::ZeroThoughtError&) {
            if (!opt.cache_file.empty()) {
                save_cache(cache, opt.cache_file);
            }
            throw;
        } catch (const gemini::RateLimitError&) {
            log_info("    Rate limited, waiting 60s...");
            const auto backoff = std::chrono::seconds(kRateLimitRetrySeconds);
            if (opt.sleep_fn) {
                opt.sleep_fn(backoff);
            } else {
                std::this_thread::sleep_for(backoff);
            }
            try {
                return call_gemini_prompt_with_telemetry(
                    client, std::move(prompt), sys_prompt, slice_size, is_top_level);
            } catch (const gemini::ZeroThoughtError&) {
                if (!opt.cache_file.empty()) {
                    save_cache(cache, opt.cache_file);
                }
                throw;
            }
        }
    };

    auto store_guarded_prefix = [&](const std::vector<UniqueBatchItem>& uncached_list,
                                    const std::map<int, std::string>& translations,
                                    std::size_t count_to_store,
                                    bool verbose) {
        for (std::size_t i = 0u; i < count_to_store && i < uncached_list.size(); ++i) {
            const auto& u = uncached_list[i];
            const auto it = translations.find(static_cast<int>(i + 1u));
            if (it == translations.end() || it->second.empty()) {
                if (verbose) {
                    log_info("    Missing translation for line " +
                             std::to_string(i + 1u) + ", keeping original");
                }
                continue;
            }
            const std::string tr = postprocess(u.text, it->second);
            const vn::llm::PreCacheVerdict verdict = check_adieu_line(u.text, tr);
            if (!verdict.accepted) {
                log_info("    REJECTED line " + std::to_string(i + 1u) + " [" +
                         std::string(vn::llm::reject_reason_name(verdict.reason)) +
                         "]: " + verdict.detail);
                continue;
            }
            cache.set(u.text, tr);
            if (verbose) {
                log_info("  JP: " + flatten_for_log(u.text, kBatchPreviewCharLimit));
                log_info("  EN: " + flatten_for_log(tr, kBatchPreviewCharLimit));
            }
        }
    };

    BatchCallTelemetry last_telemetry;
    std::function<void(const std::vector<WindowEntry>&,
                       const std::vector<std::pair<std::string, std::string>>&,
                       const std::vector<std::pair<std::string, std::string>>&,
                       bool)>
        execute_window = [&](const std::vector<WindowEntry>& win,
                             const std::vector<std::pair<std::string, std::string>>& slice_prev,
                             const std::vector<std::pair<std::string, std::string>>& slice_after,
                             bool is_top_level) {
            std::vector<UniqueBatchItem> uncached_list;
            for (const WindowEntry& w : win) {
                if (w.was_uncached) {
                    uncached_list.push_back(UniqueBatchItem{w.speaker, w.text});
                }
            }
            if (uncached_list.empty()) {
                return;
            }

            const std::size_t uncached_n = uncached_list.size();
            BatchCallTelemetry batch = invoke_with_rate_limit_retry(
                build_window_user_prompt(win, uncached_n, slice_prev, slice_after),
                SYSTEM_PROMPT,
                uncached_n,
                is_top_level);
            last_telemetry = batch;

            if (is_top_level && should_refuse_zero_thought_cache(uncached_n, batch)) {
                log_info("    WARNING: 0 thought tokens on guarded top-level batch (" +
                         std::to_string(uncached_n) +
                         " lines) -- refusing to cache unreasoned output");
                return;
            }

            // Track A: `stop_reason == "refusal"` (`content_blocked`) ONLY -> bisect
            // with sliding context down to leaf `size == 1`, then `{}` leaf isolation
            // with SFW `<name_reference>` retained.
            if (batch.stop_reason == "refusal") {
                if (uncached_n == 1u) {
                    log_info("    Content-blocked leaf line -- retrying isolated leaf with SFW <name_reference>");
                    const std::vector<WindowEntry> single_leaf{
                        WindowEntry{0u, {}, uncached_list[0].speaker, uncached_list[0].text, {}, true}};
                    BatchCallTelemetry leaf = invoke_with_rate_limit_retry(
                        build_window_user_prompt(single_leaf, 1u, {}, {}),
                        sfw_leaf_system_prompt(),
                        1u,
                        /*is_top_level=*/false);
                    last_telemetry = leaf;
                    if (leaf.stop_reason != "refusal" && leaf.rejected_lines == 0 &&
                        contiguous_prefix_count(leaf.translations, 1u) == 1u) {
                        store_guarded_prefix(uncached_list, leaf.translations, 1u, false);
                    }
                    return;
                }

                const std::size_t left_target = uncached_n / 2u;
                std::size_t seen_uncached = 0u;
                std::size_t split_idx = 0u;
                for (; split_idx < win.size(); ++split_idx) {
                    if (win[split_idx].was_uncached) {
                        ++seen_uncached;
                        if (seen_uncached == left_target) {
                            ++split_idx;
                            break;
                        }
                    }
                }
                const std::vector<WindowEntry> left_win(
                    win.begin(), win.begin() + static_cast<std::ptrdiff_t>(split_idx));
                const std::vector<WindowEntry> right_win(
                    win.begin() + static_cast<std::ptrdiff_t>(split_idx), win.end());

                std::vector<std::pair<std::string, std::string>> left_after;
                for (const WindowEntry& rw : right_win) {
                    if (left_after.size() >= static_cast<std::size_t>(CONTEXT_AFTER_WINDOW)) {
                        break;
                    }
                    left_after.emplace_back(
                        rw.speaker,
                        rw.was_uncached ? escape_prompt_newlines(rw.text)
                                        : format_jp_en_context(rw.text, rw.cached_en));
                }
                for (const auto& ca : slice_after) {
                    if (left_after.size() >= static_cast<std::size_t>(CONTEXT_AFTER_WINDOW)) {
                        break;
                    }
                    left_after.push_back(ca);
                }

                execute_window(left_win, slice_prev, left_after, /*is_top_level=*/false);

                std::vector<std::pair<std::string, std::string>> right_prev = slice_prev;
                for (const WindowEntry& lw : left_win) {
                    const std::string* en = cache.get(lw.text);
                    const std::string resolved =
                        en ? *en : (!lw.cached_en.empty() ? lw.cached_en : lw.text);
                    right_prev.emplace_back(lw.speaker, format_jp_en_context(lw.text, resolved));
                }
                execute_window(right_win, right_prev, slice_after, /*is_top_level=*/false);
                return;
            }

            // Track B: `!content_blocked` -> NEVER strip SYSTEM_PROMPT, <previous_context>,
            // or <context_after>.
            if (is_cut_stop_reason(batch.stop_reason)) {
                if (!batch.translations.empty()) {
                    batch.translations.erase(std::prev(batch.translations.end()));
                }
                const std::size_t salvaged =
                    (batch.rejected_lines == 0)
                        ? contiguous_prefix_count(batch.translations, uncached_n)
                        : 0u;
                if (salvaged > 0u) {
                    store_guarded_prefix(uncached_list, batch.translations, salvaged, is_top_level);
                    std::size_t seen_u = 0u;
                    std::size_t tail_start = 0u;
                    std::vector<std::pair<std::string, std::string>> tail_prev = slice_prev;
                    for (; tail_start < win.size(); ++tail_start) {
                        const WindowEntry& w = win[tail_start];
                        const std::string* en = cache.get(w.text);
                        const std::string resolved =
                            en ? *en : (!w.cached_en.empty() ? w.cached_en : w.text);
                        tail_prev.emplace_back(w.speaker, format_jp_en_context(w.text, resolved));
                        if (w.was_uncached) {
                            ++seen_u;
                            if (seen_u == salvaged) {
                                ++tail_start;
                                break;
                            }
                        }
                    }
                    if (tail_start < win.size()) {
                        const std::vector<WindowEntry> tail_win(
                            win.begin() + static_cast<std::ptrdiff_t>(tail_start), win.end());
                        execute_window(tail_win, tail_prev, slice_after, /*is_top_level=*/false);
                    }
                    return;
                }
            }

            if (batch.rejected_lines == 0 &&
                batch.translations.size() == uncached_n &&
                contiguous_prefix_count(batch.translations, uncached_n) == uncached_n) {
                store_guarded_prefix(uncached_list, batch.translations, uncached_n, is_top_level);
                return;
            }

            // Malformed or incomplete numbering on `end_turn`: retry ONCE with full
            // SYSTEM_PROMPT, <previous_context>, and <context_after>.
            log_info("    WARNING: malformed/incomplete numbered output (" +
                     std::to_string(batch.translations.size()) + "/" +
                     std::to_string(uncached_n) +
                     ") -- retrying once with full context");
            BatchCallTelemetry retry_batch = invoke_with_rate_limit_retry(
                build_window_user_prompt(
                    win,
                    uncached_n,
                    slice_prev,
                    slice_after,
                    "CRITICAL: Your previous reply did not contain a contiguous 1.." +
                        std::to_string(uncached_n) +
                        " numbered list. Output EXACTLY lines 1.." +
                        std::to_string(uncached_n) + ", one per line."),
                SYSTEM_PROMPT,
                uncached_n,
                /*is_top_level=*/false);
            last_telemetry = retry_batch;
            if (retry_batch.stop_reason != "refusal" &&
                retry_batch.rejected_lines == 0 &&
                retry_batch.translations.size() == uncached_n &&
                contiguous_prefix_count(retry_batch.translations, uncached_n) == uncached_n) {
                store_guarded_prefix(uncached_list, retry_batch.translations, uncached_n, is_top_level);
            }
        };

    std::size_t cursor = 0;
    while (cursor < translatable.size()) {
        // Advance past contiguous already-cached prefix lines into `<previous_context>`.
        while (cursor < translatable.size()) {
            const std::size_t idx = translatable[cursor];
            const auto& s = strings[idx].get_object();
            const std::string text(s.at("text").get_string());
            const auto resolved = resolve_entry_en(s, text, cache);
            if (!resolved.has_value()) {
                break;
            }
            previous_context.emplace_back(
                extract_speaker(s), format_jp_en_context(text, *resolved));
            ++cursor;
        }
        if (cursor >= translatable.size()) {
            break;
        }
        if (opt.max_batches > 0 && api_batches_done >= opt.max_batches) {
            return true;
        }

        // Slice a contiguous scene window up to `max_uncached_per_batch` uncached
        // lines, keeping mid-window cached lines inline as `[READ-ONLY CONTEXT]`
        // and preserving duplicate Japanese utterances in chronological order.
        std::vector<WindowEntry> window_entries;
        std::vector<UniqueBatchItem> uncached_items;
        uncached_items.reserve(max_uncached_per_batch);
        std::size_t consecutive_cached_run = 0u;

        while (cursor < translatable.size() &&
               uncached_items.size() < max_uncached_per_batch) {
            const std::size_t idx = translatable[cursor];
            const auto& s = strings[idx].get_object();
            const std::string text(s.at("text").get_string());
            const std::string speaker = extract_speaker(s);
            const std::string type = obj_str(s, "type");
            const auto resolved = resolve_entry_en(s, text, cache);

            if (resolved.has_value()) {
                if (consecutive_cached_run >= static_cast<std::size_t>(CONTEXT_WINDOW)) {
                    break;
                }
                ++consecutive_cached_run;
                window_entries.push_back(
                    WindowEntry{idx, type, speaker, text, *resolved, false});
                ++cursor;
                continue;
            }
            consecutive_cached_run = 0u;
            uncached_items.push_back(UniqueBatchItem{speaker, text});
            window_entries.push_back(WindowEntry{idx, type, speaker, text, {}, true});
            ++cursor;
        }

        // Trim any trailing already-cached tail from `window_entries` by rewinding
        // `cursor` so trailing cached lines belong to `<context_after>` and roll
        // cleanly into `<previous_context>` on the next batch.
        while (!window_entries.empty() && !window_entries.back().was_uncached) {
            window_entries.pop_back();
            --cursor;
        }

        ++api_batches_done;
        log_info("\n--- " + scene_name + " API batch #" +
                 std::to_string(api_batches_done) + " (" +
                 std::to_string(uncached_items.size()) + " uncached lines) ---");
        print_context_window(previous_context);

        std::vector<std::pair<std::string, std::string>> context_after;
        const std::size_t lookahead_end = std::min<std::size_t>(
            translatable.size(),
            cursor + static_cast<std::size_t>(CONTEXT_AFTER_WINDOW));
        context_after.reserve(lookahead_end - cursor);
        for (std::size_t look = cursor; look < lookahead_end; ++look) {
            const auto& ls = strings[translatable[look]].get_object();
            const std::string ltext(ls.at("text").get_string());
            const auto resolved = resolve_entry_en(ls, ltext, cache);
            context_after.emplace_back(
                extract_speaker(ls),
                resolved.has_value() ? format_jp_en_context(ltext, *resolved)
                                     : escape_prompt_newlines(ltext));
        }

        try {
            execute_window(window_entries, previous_context, context_after, /*is_top_level=*/true);
            if (consecutive_api_errors != nullptr) {
                *consecutive_api_errors = 0;
            }
        } catch (const gemini::ZeroThoughtError&) {
            if (!opt.cache_file.empty()) {
                save_cache(cache, opt.cache_file);
            }
            throw;
        } catch (const ConsecutiveApiAbortError&) {
            throw;
        } catch (const std::exception& e) {
            log_info(std::string("    Batch error: ") + e.what());
            if (consecutive_api_errors != nullptr) {
                ++(*consecutive_api_errors);
                if (*consecutive_api_errors >= kMaxConsecutiveApiErrors) {
                    if (!opt.cache_file.empty()) {
                        save_cache(cache, opt.cache_file);
                    }
                    throw ConsecutiveApiAbortError(
                        "Aborting after " + std::to_string(*consecutive_api_errors) +
                        " consecutive API failures: " + e.what());
                }
            }
        }

        for (const auto& w : window_entries) {
            const std::string* en = cache.get(w.text);
            const std::string resolved =
                en ? *en : (!w.cached_en.empty() ? w.cached_en : w.text);
            previous_context.emplace_back(
                w.speaker, format_jp_en_context(w.text, resolved));
            if (w.was_uncached && en && log_entries) {
                bj::object e;
                e["scene"] = scene_name;
                e["str_idx"] = static_cast<std::int64_t>(w.str_idx);
                e["type"] = w.type;
                e["speaker"] = w.speaker;
                e["japanese"] = w.text;
                e["translated"] = *en;
                log_entries->push_back(std::move(e));
            }
        }

        const std::size_t max_retained_context =
            static_cast<std::size_t>(CONTEXT_WINDOW) * kContextTrimMultiplier;
        if (previous_context.size() > max_retained_context) {
            previous_context.erase(
                previous_context.begin(),
                previous_context.end() -
                    static_cast<std::ptrdiff_t>(max_retained_context));
        }

        if (!opt.cache_file.empty()) {
            save_cache(cache, opt.cache_file);
        }
        write_last_translation_snapshot(
            opt, scene_name, api_batches_done, uncached_items, cache, last_telemetry);

        if (opt.max_batches > 0 && api_batches_done >= opt.max_batches) {
            for (std::size_t rem = cursor; rem < translatable.size(); ++rem) {
                const auto& rs = strings[translatable[rem]].get_object();
                const std::string rtext(rs.at("text").get_string());
                if (!resolve_entry_en(rs, rtext, cache).has_value()) {
                    return true;
                }
            }
            return false;
        }
    }

    return false;
}

}  // namespace

std::optional<std::string> validate_options(int batch_size, int test_n, int max_batches) {
    if (batch_size < 1) {
        return "--batch must be at least 1 (got " + std::to_string(batch_size) + ")";
    }
    if (test_n < 0) {
        return "--test cannot be negative (got " + std::to_string(test_n) + ")";
    }
    if (max_batches < 0) {
        return "--max-batches cannot be negative (got " + std::to_string(max_batches) +
               "); use 0 for no limit";
    }
    return std::nullopt;
}

bool has_real_japanese(const std::string& text) {
    std::size_t i = 0;
    while (i < text.size()) {
        const char32_t cp = utf8_next(text, i);
        if ((cp >= kHiraganaFirst && cp <= kHiraganaLast) ||
            (cp >= kKatakanaFirst && cp <= kKatakanaLast) ||
            (cp >= kCjkUnifiedFirst && cp <= kCjkUnifiedLast) ||
            (cp >= kCjkExtAFirst && cp <= kCjkExtALast)) {
            return true;
        }
    }
    return false;
}

bool needs_translation(const std::string& text) {
    if (text.empty() || trim(text).empty()) {
        return false;
    }
    if (char_len(text) <= kShortNonJpCodepointLimit && !has_real_japanese(text)) {
        return false;
    }
    return has_real_japanese(text);
}

std::vector<std::size_t> translatable_indices(const bj::object& scene_data,
                                              bool skip_to_dialogue) {
    std::vector<std::size_t> out;
    const auto* strings = scene_data.if_contains("strings");
    if (!strings || !strings->is_array()) {
        return out;
    }
    const auto& arr = strings->get_array();
    for (std::size_t i = 0; i < arr.size(); ++i) {
        const auto& s = arr[i].get_object();
        const std::string text = obj_str(s, "text");
        const std::string type = obj_str(s, "type");
        if (needs_translation(text) &&
            (type == "dialogue" || type == "narrative" || type == "name" || type == "menu")) {
            out.push_back(i);
        }
    }
    if (skip_to_dialogue) {
        for (std::size_t j = 0; j < out.size(); ++j) {
            const std::string text = obj_str(arr[out[j]].get_object(), "text");
            if (text.find("「") != std::string::npos) {
                return std::vector<std::size_t>(
                    out.begin() + static_cast<std::ptrdiff_t>(j), out.end());
            }
        }
    }
    return out;
}

std::optional<std::string> match_speaker_name(const std::string& jp_name) {
    const auto& map = name_translations();
    auto exact = map.find(jp_name);
    if (exact != map.end()) {
        return exact->second;
    }

    const std::string* best_jp = nullptr;
    const std::string* best_en = nullptr;
    for (const auto& [known_jp, known_en] : name_translations_ordered()) {
        if (known_jp.empty()) {
            continue;
        }
        if (jp_name.size() < known_jp.size() ||
            jp_name.compare(jp_name.size() - known_jp.size(), known_jp.size(), known_jp) != 0) {
            continue;
        }
        if (!best_jp || char_len(known_jp) > char_len(*best_jp)) {
            best_jp = &known_jp;
            best_en = &known_en;
        }
    }
    if (best_en) {
        return *best_en;
    }
    return std::nullopt;
}

std::string extract_speaker(const bj::object& s) {
    if (obj_str(s, "type") == "name") {
        return "NAME";
    }
    const std::string speaker = obj_str(s, "speaker");
    if (!speaker.empty()) {
        const auto en = match_speaker_name(speaker);
        return (en && !en->empty()) ? *en : speaker;
    }
    return "NARRATION";
}

std::string sanitize_ascii(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    std::size_t idx = 0u;
    while (idx < text.size()) {
        const std::size_t start = idx;
        const char32_t cp = utf8_next(text, idx);
        if (cp < kNonAsciiLeadMin) {
            out.push_back(static_cast<char>(cp));
            continue;
        }
        if (vn::llm::append_folded_latin_diacritic(cp, out) ||
            vn::llm::append_folded_common_typography(cp, out)) {
            continue;
        }
        if (cp == U'\u2025') {
            out += "..";
            continue;
        }
        out.append(text, start, idx - start);
    }
    return out;
}

std::string postprocess(const std::string& original, const std::string& translated) {
    if (translated.empty() || translated == original) {
        return translated;
    }
    return sanitize_ascii(strip_known_speaker_tag(translated));
}

std::string flatten_for_log(const std::string& txt, std::size_t limit) {
    std::string flat = replace_all(txt, "\r\n", "|");
    flat = replace_all(flat, "\n", "|");
    std::string out;
    std::size_t i = 0;
    std::size_t n = 0;
    while (i < flat.size() && n < limit) {
        const std::size_t start = i;
        utf8_next(flat, i);
        out.append(flat, start, i - start);
        ++n;
    }
    return out;
}

Cache load_cache(const std::string& cache_file) {
    Cache cache;
    if (!fs::exists(fs::u8path(cache_file))) {
        return cache;
    }
    bj::value root = json_parse_file(cache_file);
    if (!root.is_object()) {
        throw std::runtime_error("cannot parse " + cache_file +
                                 ": a translation cache must be a JSON object");
    }
    for (const auto& kv : root.get_object()) {
        if (kv.value().is_string()) {
            cache.set(std::string(kv.key()), std::string(kv.value().get_string()));
        }
    }
    return cache;
}

void save_cache(const Cache& cache, const std::string& cache_file) {
    const fs::path parent = fs::u8path(cache_file).parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent);
    }
    bj::object o;
    for (const auto& [jp, en] : cache.items()) {
        o[jp] = en;
    }
    write_file_atomic_text(cache_file, json_pretty(bj::value(std::move(o)), kCacheJsonIndent));
}

void seed_default_glossary(Cache& cache) {
    for (const auto& [jp, en] : name_translations_ordered()) {
        if (jp == kCommonNounGirls) {
            continue;
        }
        if (!cache.contains(jp)) {
            cache.set(jp, en);
        }
    }
    for (const auto& [jp, en] : default_seed_translations()) {
        if (!cache.contains(jp)) {
            cache.set(jp, en);
        }
    }
}

std::size_t cache_entry_count(const std::string& cache_file) {
    return load_cache(cache_file).size();
}

std::optional<std::string> refuse_cache_discard(std::size_t cache_entries,
                                                const std::string& flag,
                                                bool discard_cache) {
    if (discard_cache || cache_entries <= CACHE_DISCARD_THRESHOLD) {
        return std::nullopt;
    }
    return flag + " deletes the translation cache, which holds " +
           std::to_string(cache_entries) +
           " lines that were paid for. Nothing in this pipeline can rebuild "
           "them.\n"
           "        To cap a run and keep them, use --max-batches N instead.\n"
           "        To delete them anyway, add --discard-cache.";
}

bool is_failed_entry(const std::string& jp, const std::string& en) {
    if (jp.empty() && en.empty()) {
        return false;
    }
    if (jp == en) {
        return has_non_ascii_byte(jp);
    }
    return !check_adieu_line(jp, en).accepted;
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
    if (removed > 0) {
        cache = std::move(kept);
    }
    return removed;
}

std::string build_user_prompt(
    const std::vector<std::pair<std::string, std::string>>& batch_lines,
    const std::vector<std::pair<std::string, std::string>>& previous_context,
    const std::vector<std::pair<std::string, std::string>>& context_after) {
    std::string user_prompt;
    if (!previous_context.empty()) {
        user_prompt += "<previous_context>\n";
        const std::size_t window = static_cast<std::size_t>(CONTEXT_WINDOW);
        const std::size_t start =
            previous_context.size() > window ? previous_context.size() - window : 0;
        for (std::size_t i = start; i < previous_context.size(); ++i) {
            user_prompt += "[" + previous_context[i].first + "] " +
                           escape_prompt_newlines(previous_context[i].second) + "\n";
        }
        user_prompt += "</previous_context>\n\n";
    }
    user_prompt += "<lines_to_translate>\n";
    std::size_t uncached_count = 0u;
    bool has_read_only = false;
    for (std::size_t i = 0; i < batch_lines.size(); ++i) {
        if (batch_lines[i].first == kReadOnlyContextTag ||
            batch_lines[i].first == "READ-ONLY CONTEXT") {
            has_read_only = true;
            user_prompt += std::string(kReadOnlyContextTag) + " " +
                           escape_prompt_newlines(batch_lines[i].second) + "\n";
        } else {
            ++uncached_count;
            user_prompt += std::to_string(uncached_count) + ". [" + batch_lines[i].first +
                           "] " + escape_prompt_newlines(batch_lines[i].second) + "\n";
        }
    }
    user_prompt += "</lines_to_translate>\n\n";
    if (!context_after.empty()) {
        user_prompt += "<context_after>\n";
        const std::size_t limit = std::min<std::size_t>(
            context_after.size(), static_cast<std::size_t>(CONTEXT_AFTER_WINDOW));
        for (std::size_t i = 0; i < limit; ++i) {
            user_prompt += "[" + context_after[i].first + "] " +
                           escape_prompt_newlines(context_after[i].second) + "\n";
        }
        user_prompt += "</context_after>\n\n";
    }
    user_prompt +=
        "Translate the " + std::to_string(uncached_count) +
        " lines inside <lines_to_translate> to English. "
        "Use the <previous_context> and <context_after> (if present) for scene continuity "
        "and lookahead disambiguation, but do NOT translate them. ";
    if (has_read_only) {
        user_prompt +=
            "Lines marked [READ-ONLY CONTEXT] are already translated in chronological "
            "order -- do NOT output or number [READ-ONLY CONTEXT] lines. ";
    }
    user_prompt +=
        "Output EXACTLY " + std::to_string(uncached_count) +
        " numbered translations, one per line. "
        "Do NOT include [SPEAKER] tags in your output.";
    return user_prompt;
}

std::map<int, std::string> parse_numbered_response(const std::string& response_text,
                                                   int expected,
                                                   int* rejected_lines) {
    const std::string_view unwrapped =
        vn::llm::unwrap_markdown_code_fence(response_text);
    std::map<int, std::string> translations;
    int current_num = -1;
    int highest_num = 0;
    int rejected = 0;
    std::string current_head;
    std::vector<std::string> current_tail;

    auto decode_unescaped = [](std::string s) {
        s = replace_all(std::move(s), "\\r\\n", "\r\n");
        s = replace_all(std::move(s), "\\n", "\n");
        return s;
    };

    auto flush = [&] {
        if (current_num < 0) {
            return;
        }
        std::string joined = current_head;
        for (const auto& part : current_tail) {
            if (!joined.empty()) {
                joined.push_back(' ');
            }
            joined += part;
        }
        joined = trim(strip_known_speaker_tag(trim(joined)));
        translations[current_num] = decode_unescaped(std::move(joined));
    };

    auto parse_digit = [](char32_t cp) -> int {
        if (cp >= '0' && cp <= '9') {
            return static_cast<int>(cp - '0');
        }
        if (cp >= kFullwidthZeroCp && cp <= kFullwidthNineCp) {
            return static_cast<int>(cp - kFullwidthZeroCp);
        }
        return -1;
    };

    std::size_t pos = 0u;
    while (pos <= unwrapped.size()) {
        const std::size_t nl = unwrapped.find('\n', pos);
        std::string raw_line(unwrapped.substr(
            pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos));
        pos = (nl == std::string_view::npos) ? unwrapped.size() + 1u : nl + 1u;

        std::string line = trim(raw_line);
        if (line.empty()) {
            continue;
        }
        if (line == "```") {
            continue;
        }

        const std::string stripped_pre = trim(strip_known_speaker_tag(line));
        std::size_t i = 0u;
        int digit_count = 0;
        long long number = 0;
        bool overflow = false;
        while (i < stripped_pre.size()) {
            const std::size_t save_i = i;
            const int d = parse_digit(utf8_next(stripped_pre, i));
            if (d < 0) {
                i = save_i;
                break;
            }
            ++digit_count;
            if (digit_count > kMaxItemNumberDigits) {
                overflow = true;
            } else {
                number = number * kDecimalBase + d;
            }
        }

        bool opened = false;
        std::string opener_body;
        if (digit_count > 0 && !overflow) {
            const std::size_t after_digits = i;
            bool had_punct_sep = false;
            bool had_space_sep = false;
            while (i < stripped_pre.size()) {
                const std::size_t save_i = i;
                const char32_t cp = utf8_next(stripped_pre, i);
                if (cp == '.' || cp == ')' || cp == ':' || cp == 0xFF0E ||
                    cp == 0xFF09 || cp == 0xFF1A || cp == 0x3001 || cp == 0x3002) {
                    had_punct_sep = true;
                    break;
                }
                if (cp == ' ' || cp == '\t' || cp == 0x3000) {
                    had_space_sep = true;
                    continue;
                }
                i = save_i;
                break;
            }

            // If a digit immediately follows `.` or `:` (`3.5`, `10:30`), treat as prose!
            bool next_is_digit = false;
            if (had_punct_sep && i < stripped_pre.size()) {
                std::size_t peek = i;
                next_is_digit = parse_digit(utf8_next(stripped_pre, peek)) >= 0;
            }

            if (had_punct_sep && !next_is_digit) {
                opener_body = trim(stripped_pre.substr(i));
                if (opener_body.empty()) {
                    ++rejected;
                } else if (number <= highest_num ||
                           (expected > 0 && number > expected)) {
                    ++rejected;
                } else {
                    opened = true;
                }
            } else if (!had_punct_sep && had_space_sep && after_digits < i) {
                opener_body = trim(stripped_pre.substr(i));
                // Space-only separator (`4 four` vs `20 minutes later`): open ONLY
                // when `number == highest_num + 1` and within `expected`!
                if (!opener_body.empty() &&
                    number == static_cast<long long>(highest_num) + 1 &&
                    (expected <= 0 || number <= expected)) {
                    opened = true;
                }
            }
        }

        if (opened) {
            flush();
            current_num = static_cast<int>(number);
            highest_num = current_num;
            current_head = trim(strip_known_speaker_tag(opener_body));
            current_tail.clear();
            continue;
        }
        if (current_num >= 0) {
            current_tail.push_back(line);
        }
    }
    flush();

    if (rejected_lines != nullptr) {
        *rejected_lines = rejected;
    }
    if (rejected > 0) {
        return {};
    }
    return translations;
}

std::map<int, std::string> call_gemini(
    gemini::IMessageClient& client,
    const std::vector<std::pair<std::string, std::string>>& batch_lines,
    const std::vector<std::pair<std::string, std::string>>& previous_context,
    const std::vector<std::pair<std::string, std::string>>& context_after) {
    return call_gemini_with_telemetry(
               client, batch_lines, previous_context, context_after)
        .translations;
}

bool translate_scene(const std::string& scene_name,
                     const bj::object& scene_data,
                     Cache& cache,
                     const TranslateOptions& opt,
                     gemini::IMessageClient& client,
                     int& api_batches_done) {
    return translate_scene_impl(
        scene_name, scene_data, cache, opt, client, api_batches_done, nullptr, nullptr);
}

int translate_all(const TranslateOptions& opt) {
    if (opt.fresh_run && gemini::load_api_key().empty()) {
        log_info("[ERROR] GEMINI_API_KEY not set -- refusing to discard the "
                 "cache for a run that cannot translate.");
        return kExitError;
    }
    gemini::LazyClient client;
    return translate_all(opt, client);
}

int translate_all(const TranslateOptions& opt, gemini::IMessageClient& client) {
    log_info("Model: " + MODEL);
    if (is_effort_model(MODEL)) {
        log_info("Effort: " + EFFORT);
    }
    log_info("Batch size: " + std::to_string(opt.batch_size) + " lines per request");
    log_info("Context window: " + std::to_string(CONTEXT_WINDOW) + " previous lines");

    if (opt.fresh_run) {
        for (const std::string& p : {opt.cache_file, opt.output_file}) {
            const fs::path path = fs::u8path(p);
            std::error_code ec;
            const bool present = fs::exists(path, ec);
            if (!ec && !present) {
                continue;
            }
            const bool removed = !ec && fs::remove(path, ec);
            if (ec) {
                log_info("[ERROR] cannot delete " + p + ": " + ec.message() +
                         " -- close whatever has it open, then retry.");
                return kExitError;
            }
            log_info(removed ? "Fresh run: removed " + p
                             : "Fresh run: " + p + " was already gone");
        }
    }

    log_info("\nLoading extracted text...");
    bj::value all_data_v = json_parse_file(opt.input_file);
    bj::object& all_data = all_data_v.get_object();

    log_info("Loading translation cache...");
    Cache cache = opt.retranslate ? Cache{} : load_cache(opt.cache_file);
    if (opt.retranslate) {
        log_info("  --retranslate: starting fresh cache");
    }
    if (!opt.retranslate) {
        log_info("  Cache has " + std::to_string(cache.size()) + " entries");
        const std::size_t purged = purge_failed_entries(cache);
        log_info("  Failed entries purged: " + std::to_string(purged) +
                 (purged ? "  (those lines re-queue)" : ""));
    }

    seed_default_glossary(cache);

    std::vector<std::string> scene_order;
    std::set<std::string> placed;
    for (const auto& s : story_order()) {
        if (all_data.if_contains(s) && placed.insert(s).second) {
            scene_order.push_back(s);
        }
    }
    std::vector<std::string> remainder;
    for (const auto& kv : all_data) {
        const std::string name(kv.key());
        if (!placed.count(name)) {
            remainder.push_back(name);
        }
    }
    std::sort(remainder.begin(), remainder.end());
    scene_order.insert(scene_order.end(), remainder.begin(), remainder.end());

    std::vector<std::tuple<std::string, std::size_t, std::size_t>> scene_stats;
    std::size_t total_translatable = 0;
    std::size_t total_uncached = 0;
    for (const auto& sname : scene_order) {
        if (opt.only_scene && sname != *opt.only_scene) {
            continue;
        }
        const auto& sdata = all_data.at(sname).get_object();
        const auto idxs = translatable_indices(sdata, opt.skip_to_dialogue);
        const auto& strings = sdata.at("strings").get_array();
        std::size_t uncached = 0;
        for (std::size_t i : idxs) {
            const auto& entry_obj = strings[i].get_object();
            const std::string text(entry_obj.at("text").get_string());
            if (!resolve_entry_en(entry_obj, text, cache).has_value()) {
                ++uncached;
            }
        }
        scene_stats.emplace_back(sname, idxs.size(), uncached);
        total_translatable += idxs.size();
        total_uncached += uncached;
    }

    log_info("\nTranslation summary:");
    log_info("  Scenes to process: " + std::to_string(scene_stats.size()));
    log_info("  Total translatable lines: " + std::to_string(total_translatable));
    log_info("  Need translating: " + std::to_string(total_uncached) +
             " (cached: " + std::to_string(total_translatable - total_uncached) + ")");

    if (total_uncached == 0) {
        log_info("  Everything is already cached!");
        save_cache(cache, opt.cache_file);
    }
    if (total_uncached > 0) {
        log_info("\n--- Translating in chronological story order ---");
        std::size_t done_lines = 0;
        int api_batches_done = 0;
        int consecutive_api_errors = 0;
        auto start = std::chrono::steady_clock::now();

        try {
            for (const auto& [sname, line_count, uncached_count] : scene_stats) {
                if (uncached_count == 0) {
                    done_lines += line_count;
                    continue;
                }
                if (opt.max_batches > 0 && api_batches_done >= opt.max_batches) {
                    log_info("\n  batch cap reached: stopping after " +
                             std::to_string(api_batches_done) + " batch(es)");
                    break;
                }

                log_info("\n  [" + sname + "] " + std::to_string(uncached_count) +
                         " uncached / " + std::to_string(line_count) + " translatable");

                bj::array log_entries;
                const bool stopped = translate_scene_impl(
                    sname,
                    all_data.at(sname).get_object(),
                    cache,
                    opt,
                    client,
                    api_batches_done,
                    opt.fresh_run ? &log_entries : nullptr,
                    &consecutive_api_errors);
                done_lines += line_count;

                if (opt.fresh_run && !log_entries.empty()) {
                    fs::create_directories(fs::u8path(opt.test_dir));
                    int run_num = 1;
                    while (fs::exists(fs::u8path(opt.test_dir + "\\translation_run_" +
                                                 std::to_string(run_num) + ".json"))) {
                        ++run_num;
                    }
                    const std::string log_path =
                        opt.test_dir + "\\translation_run_" + std::to_string(run_num) + ".json";
                    write_file_atomic_text(
                        log_path, json_pretty(bj::value(log_entries), kCacheJsonIndent));
                    log_info("  Test log: " + log_path + " (" +
                             std::to_string(log_entries.size()) + " entries)");
                }

                const double elapsed =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
                        .count();
                const double rate =
                    elapsed > 0 ? static_cast<double>(done_lines) / elapsed : 0.0;
                char buf[kProgressBufLen];
                std::snprintf(buf, sizeof(buf), "  Progress: %zu/%zu (%zu%%) | %.1f l/s",
                              done_lines, total_translatable,
                              done_lines * kPercentScale /
                                  (total_translatable ? total_translatable : 1),
                              rate);
                log_info(buf);

                if (stopped || (opt.max_batches > 0 && api_batches_done >= opt.max_batches)) {
                    log_info("\n  batch cap reached: stopping after " +
                             std::to_string(api_batches_done) + " batch(es)");
                    break;
                }
            }
        } catch (const ConsecutiveApiAbortError& abort_err) {
            log_info(std::string("\n[ERROR] ") + abort_err.what());
            return kExitError;
        }

        save_cache(cache, opt.cache_file);
        log_info("\nTranslation done! Cache: " + std::to_string(cache.size()) +
                 " entries");
    }

    log_info("\nBuilding translated text...");
    for (auto& kv : all_data) {
        auto* strings = kv.value().get_object().if_contains("strings");
        if (!strings || !strings->is_array()) {
            continue;
        }
        for (auto& sv : strings->get_array()) {
            auto& s = sv.get_object();
            const std::string text = obj_str(s, "text");
            const auto resolved = resolve_entry_en(s, text, cache);
            s["translated"] =
                (resolved.has_value() && *resolved != text) ? *resolved : text;
        }
    }

    const fs::path out_parent = fs::u8path(opt.output_file).parent_path();
    if (!out_parent.empty()) {
        fs::create_directories(out_parent);
    }
    write_file_atomic_text(opt.output_file, json_pretty(all_data_v, kOutputJsonIndent));
    char sz[kSizeBufLen];
    std::snprintf(sz, sizeof(sz), "%.1f MB",
                  static_cast<double>(fs::file_size(fs::u8path(opt.output_file))) /
                      kBytesPerMegabyte);
    log_info("Saved to " + opt.output_file + " (" + sz + ")");

    log_info("\n--- Building the runtime translation table ---");
    return build_tsv::run_build(opt.output_file, opt.tsv_file);
}

}  // namespace adi::translate
