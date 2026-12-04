// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// The whole translation step: the cast-roster gate, scene-bounded batched
// translation, translated_text.json, and the runtime table the game loads.
//
// Translates Sakura.hcb strings in stream order within 0x01 scene boundaries,
// supplying rolling <previous_context>, inline [READ-ONLY CONTEXT] mid-window
// anchors, and <context_after> lookahead.  Preserves per-offset translations in
// translated_text.json alongside an insertion-ordered JP resume cache
// (translation_cache_gemini.json), then builds translation_table.tsv from both.
//
// Spoken turns carry [Speaker] prefixes resolved from FVP speaker subroutines
// and character-prefixed voice opcodes (analyze_hcb_metadata) across
// <previous_context>, <lines_to_translate>, and <context_after>, while any
// echoed [Speaker] or [READ-ONLY CONTEXT] tags in model responses are stripped
// via strip_speaker_tags before pre-cache validation.
#pragma once

#include "gemini_client.h"
#include "glossary.h"
#include "vn/llm/zero_thought_guard.h"

#include <boost/json.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fav::translate {

// Insertion-ordered jp -> en cache.  The order is load-bearing: it decides the
// key order of translation_cache_gemini.json, which is diffed run-to-run.
class Cache {
public:
    bool contains(const std::string& jp) const { return index_.count(jp) != 0; }
    const std::string* get(const std::string& jp) const {
        auto it = index_.find(jp);
        return it == index_.end() ? nullptr : &order_[it->second].second;
    }
    void set(const std::string& jp, const std::string& en) {
        auto it = index_.find(jp);
        if (it != index_.end()) order_[it->second].second = en;
        else {
            index_.emplace(jp, order_.size());
            order_.emplace_back(jp, en);
        }
    }
    void set_default(const std::string& jp, const std::string& en) {
        if (!contains(jp)) set(jp, en);
    }
    std::size_t size() const { return order_.size(); }
    const std::vector<std::pair<std::string, std::string>>& items() const { return order_; }

private:
    std::vector<std::pair<std::string, std::string>> order_;
    std::map<std::string, std::size_t> index_;
};

// True when trimmed `text` is non-empty, neither a sprite tag (`_` prefix) nor
// an asset path (contains `/`), and contains hiragana, katakana, or CJK.
bool needs_translation(const std::string& text);

// Remove leading [Speaker] tags (ASCII or glossary Japanese speaker names)
// Gemini sometimes echoes despite the prompt, fold non-ASCII punctuation and
// diacritics via `sanitize_ascii`, and strip surrounding Unicode whitespace.
// Never strips ruby tags (`[reading|base]`) or standalone bracketed lines that
// have no text following the closing `]`.
std::string strip_speaker_tags(const std::string& text);

// Fold non-ASCII typographic punctuation, quotes (`‘’‚‛′＇´‹›『』` -> `'`,
// `“”„‟″＂«»「」` -> `"`), dashes/hyphens (`—–―─━⸺⸻` -> `--`,
// `‐‑‒−－` -> `-`, `〜～♪` -> `~`), ellipses (`…⋯‥` -> `...`), bullets/symbols
// (`•‣∙☆★＊` -> `*`, `·．` -> `.`, `♡♥` -> ``, `×` -> `x`, `÷` -> `/`,
// `±` -> `+/-`), temperature/angle degrees (`°` -> space-aware `deg`,
// `℃` -> `deg C`, `℉` -> `deg F`), fullwidth ASCII alphanumerics/punctuation,
// Unicode spaces (`U+00A0`, `U+1680`, `U+2000..U+200A`, `U+202F`, `U+205F`,
// `U+3000` -> `' '`), zero-width format characters (`U+00AD`, `U+200B..U+200D`,
// `U+2060`, `U+FEFF` -> ``), Latin-1 diacritics/ligatures, and Latin
// Extended-A macrons (`ĀĒĪŌŪ` -> `AEIOU`, `āēīōū` -> `aeiou`) to 7-bit ASCII,
// and unwrap `[reading|base]` -> `base` and `<base|reading>` -> `base` ruby
// tags while leaving Japanese kana/kanji intact for `jp_char_count` detection.
std::string sanitize_ascii(const std::string& text);

// True iff every byte in `text` is NUL-free 7-bit ASCII (`0x01..0x7F`), safe
// for FVP's raw Shift-JIS glyph walker without UTF-8 transcoding.
bool is_ascii_clean(std::string_view text) noexcept;

// Unicode-aware whitespace strip -- U+3000 included (see common/util.h).
std::string strip(const std::string& s);

// Loads an insertion-ordered JSON object cache from `cache_file` (returning an
// empty `Cache` when `cache_file` does not exist; throws `std::runtime_error`
// on malformed JSON or a non-object root). `save_cache` writes pretty-printed
// CRLF JSON atomically via a `.tmp` staging rename.
Cache load_cache(const std::string& cache_file);
void save_cache(const Cache& cache, const std::string& cache_file);

// Entries in the cache file, or 0 when there is no file.
std::size_t cache_entry_count(const std::string& cache_file);

// Cache-delete flags require --discard-cache above this line count.
inline constexpr std::size_t CACHE_DISCARD_THRESHOLD = 100;

// Guard against accidental cache deletion. Returns the refusal reason,
// or nullopt when the caller may proceed.
std::optional<std::string> refuse_cache_discard(std::size_t cache_entries,
                                                const std::string& flag,
                                                bool discard_cache);

// True if a cached `(jp, en)` entry is unusable and must be purged on resume:
// sprite/asset keys (`_` prefix or `/` path), non-empty `jp` with empty `en`,
// unchanged non-ASCII Japanese echo (`en == jp`), non-ASCII / embedded NUL
// bytes (`!is_ascii_clean(en)`), speaker-tag-only output, or any violation of
// `vn::llm::check_pre_cache_line` (`sakura_pre_cache_guard_options()`, Guards 1-4).
bool is_failed_entry(const std::string& jp, const std::string& en);

// Remove failed entries so they re-queue. Returns how many were removed.
std::size_t purge_failed_entries(Cache& cache);

// Cache one translated line after stripping echoed speaker tags, folding
// typographic punctuation/ruby, and enforcing `vn::llm::check_pre_cache_line`
// (Guards 1-4). Invalid lines stay uncached so they re-queue, and the Japanese
// carries the context window instead.
void apply_line_result(Cache& cache, std::vector<std::string>& previous_context,
                       const std::string& jp, const std::string& en);

// Formats a single dialogue/narration turn for `<previous_context>` or inline
// `[READ-ONLY CONTEXT]` (`"[Speaker] JP: <jp> | EN: <en>"`, `"JP: <jp> | EN: <en>"`,
// or `"[Speaker] JP: <jp>"` when untranslated).
std::string format_context_turn(std::string_view speaker,
                                std::string_view raw_jp,
                                std::string_view en = {});

struct PromptWindowTurn {
    bool is_target = true;
    std::string text;
};

// Builds a contiguous scene-window prompt where `is_target == true` turns are
// numbered `1..M` and `is_target == false` cached/blocked mid-window turns are
// rendered inline in chronological position as `[READ-ONLY CONTEXT] <text>`.
std::string build_window_user_prompt(
    const std::vector<PromptWindowTurn>& window_turns,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after = {});

// The user prompt sent per batch -- exposed for the gate/tests.
std::string build_user_prompt(const std::vector<std::string>& batch_lines,
                              const std::vector<std::string>& previous_context,
                              const std::vector<std::string>& context_after = {});

// Permissive numbered-response parser: unwraps outer markdown ``` fences,
// accepts `.`, `)`, `:`, `．`, `）`, `：` delimiters with ASCII/fullwidth digits
// and optional `*`/`**` markdown emphasis, joins wrapped continuation lines
// (including lines starting with bare digit+space like `20 minutes` or
// decimals/times like `3.5` / `10:30`) with `' '`, never throws on integer
// overflow, and cleans each entry with `strip_speaker_tags`.
std::map<int, std::string> parse_numbered_response(const std::string& response_text);

// Strict batch-response extractor guarding against line-number shifts and
// `max_tokens` mid-sentence truncation:
//   - Returns empty map when `expected_count == 0` or `stop_reason == "refusal"`.
//   - Rejects (returns empty map) if any non-empty line outside outer ``` fences
//     appears before item 1, has a malformed/negative/overflowed/empty opener,
//     or violates contiguous `1, 2, ..., K` ordering (`K <= expected_count`).
//   - When `stop_reason == "max_tokens"`, drops the last parsed entry (which may
//     be cut off mid-sentence) unless a trailing unterminated bare opener `K+1.`
//     already followed entry `K`, returning the salvaged prefix `1..M`.
//   - For any other `stop_reason`, requires `entries.size() == expected_count`
//     with no trailing bare opener; returns empty map on any count mismatch.
std::map<int, std::string> extract_usable_batch_translations(
    const std::string& response_text,
    std::string_view stop_reason,
    std::size_t expected_count);

// Minimum unblocked batch size at which zero reasoning tokens on a guarded
// Gemini 4 reasoning request (`carbon`, `neon`, `hydrogen` at `MEDIUM`/`HIGH`)
// triggers the fail-fast circuit breaker.
inline constexpr std::size_t kZeroThoughtMinBatchLines =
    vn::llm::kMinInitialBatchSliceForThoughtCheck;

// Maximum consecutive top-level batches that fail with a generic `ApiError`
// making zero progress before `translate_all` flushes the cache and aborts.
inline constexpr int kMaxConsecutiveApiErrorBatches = 5;

// Returns true iff an error message from the Gemini wire parser indicates an
// empty non-thought candidate (e.g., a thought-token spiral exhausting
// maxOutputTokens or an uncategorized blank refusal).
bool is_empty_candidate_error_message(std::string_view message) noexcept;

// Thrown when an unblocked batch (`batch_lines.size() >= 4`) on a guarded
// Gemini 4 model configured with `thinkingLevel` `"MEDIUM"` or `"HIGH"` returns
// `thought_tokens <= 0`.
struct ZeroThoughtError : gemini::ApiError {
    using gemini::ApiError::ApiError;
};

// Pure predicate for the zero-thought fail-fast circuit breaker:
// returns true iff `!vn::llm::is_disallowed_model(model)`, `model` names a
// supported Gemini 4 reasoning family (`carbon`, `neon`, `hydrogen`),
// `thinking_level` normalizes to `"MEDIUM"` or `"HIGH"`,
// `stop_reason != "refusal"` (unblocked),
// `batch_line_count >= kZeroThoughtMinBatchLines` (4), and
// `thought_tokens <= 0`.
bool is_zero_thought_violation(std::string_view model,
                               std::string_view thinking_level,
                               std::string_view stop_reason,
                               std::size_t batch_line_count,
                               std::int64_t thought_tokens) noexcept;

struct BatchResult {
    std::map<int, std::string> translations;
    std::string stop_reason;
    gemini::Usage usage;
};

// Executes one API round trip with explicit `model` and `thinking_level`, logs
// per-batch token usage (`thoughts=<N>`), and enforces the zero-thought
// circuit breaker (logging `[ERROR]` and throwing `ZeroThoughtError` when
// `is_zero_thought_violation` holds).
BatchResult call_gemini_batch(
    gemini::Client& client, const std::vector<std::string>& batch_lines,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after = {},
    const std::string& model = MODEL,
    const std::string& thinking_level = gemini::kDefaultThinkingLevel);

// Executes one synchronous batch translation round trip on `client` using the
// default `MODEL` ("gemini-4-carbon"), `gemini::kDefaultThinkingLevel`
// ("MEDIUM"), `SYSTEM_PROMPT`, and `maxOutputTokens = 65536`.
//   - Preconditions: `batch_lines` holds the target JP lines (optionally
//     `[Speaker]`-prefixed); `previous_context` holds prior turns (capped to
//     the last `CONTEXT_WINDOW` entries); `context_after` holds upcoming JP
//     lookahead lines (capped to the first `CONTEXT_AFTER` entries).
//   - Postconditions: returns the 1-based `1..N` map produced by
//     `extract_usable_batch_translations` (echoed `[Speaker]` tags stripped and
//     typographic punctuation/ruby folded to 7-bit ASCII; empty map when
//     `batch_lines` is empty, `stop_reason == "refusal"`, or `end_turn` line
//     numbering/count is non-contiguous; salvaged complete prefix `1..M` on
//     `stop_reason == "max_tokens"`).
//   - Errors: throws `ZeroThoughtError` when `is_zero_thought_violation` holds
//     (`batch_lines.size() >= kZeroThoughtMinBatchLines` and
//     `thought_tokens <= 0` on an unblocked guarded Gemini 4 call),
//     `gemini::RateLimitError` on HTTP 429, or `gemini::ApiError` on transport,
//     wire, or disallowed-model errors.
std::map<int, std::string> call_gemini(
    gemini::Client& client, const std::vector<std::string>& batch_lines,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after = {});

// Reject option combinations that would spend money unintentionally, before
// anything is loaded or deleted.  Returns the reason, or nullopt when the
// options are usable.  Negative or non-finite caps (`NaN`, `Inf`) are the
// dangerous cases: they read as "no limit" and start an unbounded run.
std::optional<std::string> validate_options(int batch_size, int test_n, int max_batches,
                                            double max_budget_eur = 0.0);

inline constexpr int kDefaultTranslateBatchSize = vn::llm::kDefaultBatchSize;
inline constexpr int kDefaultTranslateNumBatches = 1;

struct TranslateOptions {
    int batch_size = kDefaultTranslateBatchSize;
    bool retranslate = false;
    bool test_mode = false;   // cap the run at num_batches API requests
    bool fresh_run = false;   // drop the cache and the document before starting
    int num_batches = kDefaultTranslateNumBatches;
    double max_budget_eur = 0.0;  // stop cleanly once cumulative EUR >= cap (0 = unlimited)
    std::string model = MODEL;
    std::string thinking_level = gemini::kDefaultThinkingLevel;
    gemini::Endpoint* endpoint = nullptr;  // optional transport seam for offline tests
    std::string hcb_file;        // <game-dir>\Sakura.hcb, the gate's input
    // extracted_text.json: {"Sakura.hcb": {"lines": [{"idx": 0, "offset": 100,
    // "type": "STRING", "content": "<jp>"}, ...]}}
    std::string input_file;
    std::string cache_file;      // translation_cache_gemini.json
    std::string output_file;     // translated_text.json
    std::string tsv_file;        // <game-dir>\translation_table.tsv
    std::string last_translate_dir;  // script_output/last_gemini_translate
};

// The whole translation step: gate, translate, write the document, build the
// table.  Returns a process exit code:
//   - 2 when the cast-roster gate refuses (nothing spent, nothing written).
//   - 1 on fatal runtime errors or when the zero-thought circuit breaker trips
//     (aborts immediately before writing/mutating cache_file, output_file, or
//     tsv_file, and without calling subsequent batches).
//   - 0 on success.
int translate_all(const TranslateOptions& opt);

}  // namespace fav::translate
