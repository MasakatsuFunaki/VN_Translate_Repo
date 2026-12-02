// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once

#include "common/status.h"
#include "domain/spot_check_types.h"
#include "domain/tone_glossary.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spot_checker {

class ILlmTransport;
class IFileStore;
class ILogSink;
class IClock;

inline constexpr std::size_t kDefaultIntervalContextLines = 8;
inline constexpr std::size_t kDefaultIntervalMaxRetries = 1;
inline constexpr std::size_t kDefaultIntervalMaxTransportRetries = 3;
inline constexpr std::int64_t kDefaultIntervalTransportRetryDelayMs = 1000;
inline constexpr std::string_view kTranslatedIntervalsSubdir =
    "translated_intervals";

struct IntervalLine {
    std::size_t global_index = 0;
    std::size_t entry_index = 0;
    std::string speaker;
    std::string cue_tier;
    std::string jp;
    std::string en;
};

struct IntervalChunkRange {
    std::size_t offset = 0;
    std::size_t count = 0;
};

enum class LocalLineValidationError {
    None = 0,
    EmptyOutput,
    LeakedJapanese,
    NonAsciiCharacter,
    ControlTokenMismatch,
};

// Returns stable snake_case identifier for `code`:
// "none", "empty_output", "leaked_japanese", "non_ascii_character",
// "control_token_mismatch".
std::string_view to_string(LocalLineValidationError code) noexcept;

struct LocalLineValidationResult {
    bool ok = false;
    LocalLineValidationError error = LocalLineValidationError::None;
    std::string sanitized_en;
    std::string reason;
};

struct IntervalTranslateOptions {
    std::string local_model;
    std::size_t chunk_size = kDefaultLocalTranslateBatchLines;
    std::size_t max_chunk_retries = kDefaultIntervalMaxRetries;
    std::size_t max_transport_retries = kDefaultIntervalMaxTransportRetries;
    std::int64_t transport_retry_delay_ms =
        kDefaultIntervalTransportRetryDelayMs;
    std::size_t rolling_context_lines = kDefaultIntervalContextLines;
    bool auto_load_tone_guide = true;
};

struct IntervalTranslatorDependencies {
    ILlmTransport* transport = nullptr;       // required (non-null)
    IFileStore* file_store = nullptr;         // optional (defaults to DiskFileStore)
    ILogSink* log_sink = nullptr;             // optional (defaults to NullLogSink)
    const ToneGlossary* glossary = nullptr;   // optional (overrides auto_load_tone_guide)
    IClock* clock = nullptr;                  // optional (defaults to SystemClock)
};

// Returns true iff `status` represents a transient transport failure eligible
// for retry: `NetworkError`, `RateLimited`, `CorruptJson`, or `HttpError` with
// `http_status == 0 || http_status == 408 || http_status == 429 ||
// http_status >= 500`. All other `ErrorCode` values and other HTTP statuses
// (including 4xx client errors such as 400, 401, 403, 404) return false.
bool is_retryable_interval_transport_error(const Status& status) noexcept;

// Partitions `total_lines` into contiguous non-overlapping chunks of at most
// `chunk_size` lines (clamping `chunk_size == 0` to
// `kDefaultLocalTranslateBatchLines`). Returns `{}` when `total_lines == 0`.
std::vector<IntervalChunkRange> plan_interval_chunks(
    std::size_t total_lines,
    std::size_t chunk_size = kDefaultLocalTranslateBatchLines);

// Splits a chunk with `count > 1` into `{offset, count / 2}` and
// `{offset + count / 2, count - count / 2}`. When `count <= 1`, returns
// `{chunk, {chunk.offset + chunk.count, 0}}`.
std::pair<IntervalChunkRange, IntervalChunkRange> bisect_interval_chunk(
    IntervalChunkRange chunk) noexcept;

// Filters `glossary.entries()` to entries whose `jp_term` appears as a
// substring in any line's `jp` or `speaker` across `context_before`, `lines`,
// or `context_after` (preserving original order and deduplicating by `jp_term`).
// Also appends exact JP speaker matches from `glossary.speaker_map()` not
// already covered by `entries()`.
std::vector<GlossaryEntry> filter_glossary_for_interval(
    const ToneGlossary& glossary,
    const std::vector<IntervalLine>& context_before,
    const std::vector<IntervalLine>& lines,
    const std::vector<IntervalLine>& context_after);

// Builds the literary JP->EN adult-scene localization system prompt for local
// LLMs, embedding `<glossary>` when `active_glossary` is non-empty.
std::string build_local_interval_system_prompt(
    const std::vector<GlossaryEntry>& active_glossary);

// Formats an interval chunk prompt containing optional
// `<context_before>...</context_before>`, required
// `<translate_lines>...</translate_lines>` (`1.` .. `K.`, omitting `[NARRATION]`
// and prefixing `[Speaker]` for named speakers), and optional
// `<context_after>...</context_after>`.
std::string build_local_interval_user_prompt(
    const std::vector<IntervalLine>& context_before,
    const std::vector<IntervalLine>& chunk_lines,
    const std::vector<IntervalLine>& context_after);

// Parses a contiguous `1..expected_count` numbered translation response:
// - Returns `ErrorCode::InvalidArgument` when `expected_count == 0`.
// - Strips optional outer Markdown code fences (` ``` `).
// - Recognizes `1.`, `1)`, `1:`, `[1]`, `*1.*`, `**1.**`, and fullwidth digits
//   followed by `．` / `）` / `：` with overflow-safe sequential matching.
// - Joins wrapped continuation lines that do not start with the next sequential
//   number using a single ASCII space.
// - Rejects missing lines, extra `expected_count + 1` numbered items, or empty
//   lines after trimming/speaker stripping with `ErrorCode::CorruptJson`.
// - Strips echoed `[Speaker]`, `[Speaker]:`, `Speaker:` matching
//   `expected_speakers[i]` (ASCII case-insensitive) as well as `[NARRATION]` /
//   `NARRATION:`.
Result<std::vector<std::string>> parse_numbered_translation_lines(
    std::string_view raw_response,
    std::size_t expected_count,
    const std::vector<std::string>& expected_speakers = {});

// Folds smart/corner quotes, dashes (`--`), hyphens (`-`), ellipses (`...`),
// tildes/music notes (`~`), bullets/stars (`*`), middle dots (`.`), hearts and
// zero-width invisibles (stripped), Unicode spaces (`' '`), Latin-1 / Latin
// Extended-A diacritics and macrons, and safe fullwidth ASCII (excluding
// `＜＞［＼］｜`). Leaves kana, kanji, and non-folded CJK punctuation (`。`, `、`)
// untouched so validation rejects them.
std::string sanitize_local_ascii(std::string_view text);

// Validates and normalizes one candidate translation against `source_jp`:
// 1. Unescapes LLM newlines consistent with `source_jp`.
// 2. Applies `sanitize_local_ascii` + `trim_ascii`.
// 3. When `source_jp` has no dialogue quote characters (`「`, `『`, `"`, `“`,
//    `”`, `＂`) and no inline `Speaker\r\n「...」` header, and `speaker` is
//    empty or `"NARRATION"` (ASCII case-insensitive), strips a spurious single
//    outer `"..."` wrapper iff no internal `"` exists (`sanitized.find('"', 1)
//    == sanitized.size() - 1`).
// 4. Enforces in strict order:
//    - `EmptyOutput` (empty string)
//    - `LeakedJapanese` (`has_real_japanese(sanitized)`)
//    - `NonAsciiCharacter` (any non-printable control byte, `0x7F`, or `>= 0x80`)
//    - `ControlTokenMismatch` (ASCII engine control tokens on stripped
//      `source_jp` vs `sanitized`).
LocalLineValidationResult validate_local_translation_line(
    std::string_view source_jp,
    std::string_view raw_candidate_en,
    std::string_view speaker = {});

// PIMPL-insulated local interval translator facade (`L4..L5`).
class IntervalTranslator {
public:
    // Validates `deps.transport != nullptr`, non-empty trimmed
    // `options.local_model`, `options.chunk_size >= 1`, and
    // `options.transport_retry_delay_ms >= 0`. Returns
    // `ErrorCode::InvalidArgument` on contract violations.
    static Result<IntervalTranslator> create(
        IntervalTranslateOptions options,
        IntervalTranslatorDependencies deps);

    ~IntervalTranslator();

    IntervalTranslator(IntervalTranslator&& other) noexcept;
    IntervalTranslator& operator=(IntervalTranslator&& other) noexcept;

    IntervalTranslator(const IntervalTranslator&) = delete;
    IntervalTranslator& operator=(const IntervalTranslator&) = delete;

    // Discovers interval JSON files in `intervals_dir` via `index.json`
    // (rejecting path traversal with `ErrorCode::CorruptJson`) or sorted
    // `is_h_scene_interval_filename()` entries (never recursing into
    // `translated_intervals/`).
    // - Returns `ErrorCode::InvalidArgument` if `intervals_dir` is empty or
    //   contains 0 intervals.
    // - Returns `ErrorCode::IoError` if `intervals_dir` is missing / not a
    //   directory, a referenced interval file is missing, or any atomic write
    //   fails.
    // - Returns `ErrorCode::CorruptJson` on malformed `index.json` or interval
    //   JSON.
    // - Auto-loads sibling/ancestor `TONE_OF_NOVEL.md` or `TONE.md` (up to 2
    //   ancestors) via `store` when `deps.glossary == nullptr` and
    //   `options.auto_load_tone_guide == true`.
    // - Translates each interval in chunks of `options.chunk_size` with rolling
    //   prior `JP -> EN` continuity (`<context_before>`) and upcoming lookahead
    //   continuity (`<context_after>`, populated from up to
    //   `options.rolling_context_lines` upcoming interval lines plus the
    //   interval's trailing `context_after`, without leaking stale pre-existing
    //   `en` on untranslated target lines); retries transient transport errors
    //   (`is_retryable_interval_transport_error`) up to
    //   `options.max_transport_retries` times with
    //   `options.transport_retry_delay_ms` delay between attempts before giving
    //   up and returning the last `Status` (non-retryable transport errors
    //   abort immediately); retries malformed/leaked/blocked chunks up to
    //   `options.max_chunk_retries` then recursively bisects down to 1 line
    //   (irrecoverable 1-line leaves record `en = ""` +
    //   `"translation_failed": true` and increment `failed_lines`).
    // - Persistence & atomicity: commits each
    //   `<intervals_dir>/translated_intervals/<filename>` atomically via
    //   `IFileStore::write_text_atomic` as each interval completes; if interval
    //   `k` fails (transport error after retry exhaustion or atomic write
    //   failure), returns that error `Status` immediately while preserving
    //   intervals `1..(k-1)`, leaving zero `.tmp` files, skipping
    //   `translated_intervals/index.json`, and never modifying source files.
    //   Commits `<intervals_dir>/translated_intervals/index.json` atomically
    //   only after all interval files succeed.
    Result<IntervalTranslationReport> translate_intervals(
        const std::filesystem::path& intervals_dir);

    const IntervalTranslateOptions& options() const noexcept;

private:
    struct Impl;
    explicit IntervalTranslator(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}  // namespace spot_checker
