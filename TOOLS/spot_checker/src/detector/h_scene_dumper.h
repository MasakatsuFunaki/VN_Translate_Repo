// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once

#include "common/status.h"
#include "domain/spot_check_types.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace spot_checker {

class IFileStore;

inline constexpr std::size_t kMaxSanitizedScriptNameBytes = 64;

struct HSceneDumpOptions {
    std::string input_path;
    std::size_t context_lines = kDefaultHSceneDumpContextLines;
};

// Sanitizes a script identifier into a safe single-segment filename token:
// - Keeps ASCII `[A-Za-z0-9_-]` and valid printable non-ASCII UTF-8 codepoints
//   (excluding U+3000, U+FEFF, C1 controls U+0080..U+009F, and U+FFFD); maps
//   all other characters (`\/:*?"<>|`, dots, whitespace, control bytes, etc.)
//   to `_` with consecutive `_` collapsed.
// - Strips leading and trailing `_`, truncates on a UTF-8 codepoint boundary
//   to at most `kMaxSanitizedScriptNameBytes` bytes, and strips any trailing `_`.
// - Falls back to `"script"` when empty or equal (case-insensitively) to a
//   Windows reserved DOS device name (`CON`, `PRN`, `AUX`, `NUL`, `COM1`..`COM9`,
//   `LPT1`..`LPT9`).
std::string sanitize_h_scene_script_name(std::string_view script_name);

// Formats the canonical per-interval filename:
// `h_scene_<zero-padded-index>_<sanitized_script>_<entry_start>-<entry_end>.json`
// where `<zero-padded-index>` is at least 3 digits (`001`..`999`, `1000`...).
std::string format_h_scene_interval_filename(
    std::size_t one_based_interval_index,
    std::string_view script_name,
    std::size_t entry_index_start,
    std::size_t entry_index_end_inclusive);

// Returns true iff `filename` is a single filename matching `h_scene_<non-empty>.json`
// with no directory separators (used to clean stale prior dump artifacts without
// touching `index.json` or unrelated files).
bool is_h_scene_interval_filename(std::string_view filename) noexcept;

// Detects sustained multi-line H-scene intervals in `entries` via
// `detect_h_scene_spans` and `classify_h_scene_cue` (0 LLM calls), writing
// pretty-printed UTF-8 JSON artifacts atomically into `output_dir` via `store`:
// - One file per interval (`format_h_scene_interval_filename(...)`) containing
//   interval metadata, `context_before` (up to `options.context_lines` preceding
//   entries strictly within the same `script_name`), `lines` (`global_index`,
//   `entry_index`, `speaker`, `cue_tier`, `jp`, plus `en` iff non-empty), and
//   `context_after` (up to `options.context_lines` following entries strictly
//   within the same `script_name`).
// - `index.json` containing `input_path`, `total_entries`,
//   `h_scene_interval_count`, `h_scene_total_lines`, `context_lines`, and
//   `intervals` (always written, including when 0 intervals are detected).
// - After all writes succeed, removes stale prior `h_scene_*.json` files in
//   `output_dir` not produced by this dump (matched ASCII case-insensitively
//   for Windows filesystem safety) without deleting unrelated files.
// - Mid-batch write rollback: captures pre-images for any overwritten files and
//   rolls back already-written files in reverse order on write failure
//   (restoring pre-images or removing newly created files).
// Returns `ErrorCode::InvalidArgument` if `output_dir` is empty or
// `ErrorCode::IoError` if `output_dir` exists and is not a directory or if any
// read/write/stale-file removal fails.
Result<HSceneDumpReport> dump_h_scene_intervals(
    const std::vector<ScriptEntry>& entries,
    const std::filesystem::path& output_dir,
    IFileStore& store,
    const HSceneDumpOptions& options = {});

}  // namespace spot_checker
