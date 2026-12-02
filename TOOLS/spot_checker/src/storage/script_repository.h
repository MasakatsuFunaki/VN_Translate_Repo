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
#include "ports/crypt_sync.h"
#include "ports/file_store.h"
#include "storage/json_format_style.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace spot_checker {

struct LoadedCorpus {
    std::vector<ScriptEntry> entries;
    ToneGlossary glossary;
    JsonFormatStyle translated_json_style;
    std::string source_path;
};

struct CorpusLoadOptions {
    // When true, retains Japanese entries even when no English translation
    // (`translated`/`translation`/`en`) is present, while still filtering
    // non-JP tokens, binary/PUA noise, excluded entry types, blank entries,
    // and untranslated engine asset tokens (`_...`, `a/b`, `@+_`).
    bool allow_untranslated = false;
    // When true, prefers `<game_root>/script_output/extracted_text.json`
    // directly without invoking `.json.enc` decryption, falling back to
    // `translated_text.json` (decrypting if needed) when absent.
    // When false, loads `translated_text.json` first (existing behavior),
    // falling back to `extracted_text.json` only when `allow_untranslated`
    // is also true.
    bool prefer_extracted_json = false;
};

inline constexpr std::size_t kMinUnambiguousDuplicateCodepoints = 25;

struct SyncCounts {
    std::size_t script_entries_updated = 0;
    std::size_t cache_entries_updated = 0;
};

// Game-agnostic repository for `script_output/translated_text.json`,
// `script_output/translation_cache_*.json`, optional `TONE_OF_NOVEL.md` /
// `TONE.md`, and `VNE1`/`VNE2` `.json.enc` synchronization.
//
// Supported `translated_text.json` container shapes across all engines:
// 1. `{ "<script>": { "strings": [ ... ] } }`
// 2. `{ "<script>": { "lines": [ ... ] } }`
// 3. Optional top-level `"scripts": { ... }` wrapper and/or direct array
//    `{ "<script>": [ ... ] }`.
//
// Supported entry keys:
// - Source JP: `"text"` -> `"content"` -> `"jp"`.
// - Target EN: `"translated"` -> `"translation"` -> `"en"`.
// - Speaker attribution: explicit `"speaker"` / `"speaker_en"` (`null`/`""` ->
//   `"NARRATION"`), stateful preceding `type == "NAME"` / `"name"` entries
//   (cleared on `type == "COMMAND"` speaker-reset rows), and inline
//   `Speaker\r\nBody` prefixes.
class ScriptRepository {
public:
    ScriptRepository(IFileStore& store, ICryptSync& crypt) noexcept;

    // Pure in-memory corpus parser for hermetic unit testing and disk loading.
    // When `allow_untranslated == false` (default), requires non-empty English
    // translations (`translated`/`translation`/`en`). When `true`, also loads
    // untranslated Japanese entries (e.g. `extracted_text.json`) while still
    // skipping non-JP tokens, binary/PUA noise, excluded types, whitespace-only
    // entries, and engine asset tokens (`_...`, `a/b`, `@+_`).
    // Returns `ErrorCode::CorruptJson` on invalid JSON or non-object root.
    static Result<LoadedCorpus> parse_corpus_memory(
        std::string_view corpus_json_utf8,
        std::string_view tone_markdown_utf8 = {},
        bool allow_untranslated = false);

    // Pure in-memory updater applying `improvements` to `translated_json_utf8`:
    // - Always updates each exact `(script_name, entry_index)` target row.
    // - Propagates across other matching `jp_text` rows (whose current
    //   translation equals `old_en` or untranslated `jp_text`) ONLY when `jp`
    //   is an unambiguous long line: `utf8_codepoint_count(trim_unicode(jp)) >=
    //   kMinUnambiguousDuplicateCodepoints` (25), all `improvements` touching
    //   `jp` agree on a single `improved_en`, and `translated_text.json` had at
    //   most 1 distinct non-JP English translation for `jp`. Short or
    //   context-dependent lines (`< 25` codepoints, homographs, or conflicting
    //   repairs) update ONLY `imp.script_name[imp.entry_index]`.
    // - Writes `"translated"` and mirrors into `"translation"` / `"en"` whenever
    //   those keys already exist on the entry object.
    // - Preserves `detect_json_format_style(translated_json_utf8)` (indent,
    //   LF/CRLF, trailing newline).
    // Returns `ErrorCode::CorruptJson` or `ErrorCode::InvalidArgument` on
    // malformed JSON or out-of-range target index.
    static Result<std::string> apply_improvements_memory(
        std::string_view translated_json_utf8,
        const std::vector<Improvement>& improvements,
        std::size_t* out_script_entries_updated = nullptr);

    // Resolves and loads the game's script corpus plus optional
    // `TONE_OF_NOVEL.md` / `TONE.md` according to `options`:
    // - Default (`options.allow_untranslated == false`,
    //   `options.prefer_extracted_json == false`): decrypts if needed, loads
    //   `<game_root>/script_output/translated_text.json`, and requires
    //   non-empty English translations.
    // - `options.prefer_extracted_json == true`: loads
    //   `<game_root>/script_output/extracted_text.json` directly when present
    //   (zero decryption calls), falling back to `translated_text.json`
    //   (decrypting if needed) when `extracted_text.json` is absent.
    // Returns `ErrorCode::InvalidArgument`, `ErrorCode::IoError`,
    // `ErrorCode::CryptSyncFailed`, or `ErrorCode::CorruptJson` on failure.
    Result<LoadedCorpus> load_from_game_dir(
        const std::filesystem::path& game_root,
        const CorpusLoadOptions& options = {}) const;

    // Applies `improvements` atomically to `translated_text.json` and every
    // `translation_cache_*.json` discovered in `<game_root>/script_output/`:
    // - Probes exact `imp.jp_text`, `strip_inline_control_wrappers(imp.jp_text)`,
    //   and `trim_unicode(...)` forms (so `U+3000`-padded `"　　ぼく　　"` matches
    //   trimmed `"ぼく"` in flat cache files).
    // - Purges (erases) toxic cache entries (raw echo `cur == key`, leaked
    //   Japanese/CJK punctuation, or untagged romaji pronouns/notes such as
    //   `"ぼく": "boku"`, `"鉱"`-exempt `\bore\b`) when `jp` is a standalone
    //   pronoun or colliding homograph (`> 1` distinct non-JP translations in
    //   updated `translated_text.json`), or overwrites with `imp.improved_en`
    //   when unambiguous.
    // - For non-toxic cache entries, updates `cache_map` ONLY when `jp`
    //   (normalized via `trim_unicode`) is unambiguous across the updated
    //   `translated_text.json` and not a standalone pronoun, preserving
    //   insertion order and formatting style.
    // Then invokes `crypt_.encrypt_if_tracked(game_root)`.
    Result<SyncCounts> apply_improvements_to_artifacts(
        const std::filesystem::path& game_root,
        const std::vector<Improvement>& improvements) const;

private:
    IFileStore& store_;
    ICryptSync& crypt_;
};

}  // namespace spot_checker
