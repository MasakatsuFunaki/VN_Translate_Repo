// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "detector/h_scene_dumper.h"

#include "common/utf8_text.h"
#include "domain/vn_line_syntax.h"
#include "ports/file_store.h"

#include <boost/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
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
constexpr std::size_t kIntervalIndexMinWidth = 3;
constexpr std::size_t kEntryRangeReserveBytes = 48;
constexpr char32_t kAsciiLimitCp = 0x80U;
constexpr char32_t kC1ControlLastCp = 0x9FU;
constexpr char32_t kIdeographicSpaceCp = 0x3000U;
constexpr char32_t kBomCp = 0xFEFFU;

constexpr std::string_view kDefaultScriptStem = "script";
constexpr std::string_view kIntervalFilePrefix = "h_scene_";
constexpr std::string_view kIntervalFileSuffix = ".json";
constexpr std::string_view kIndexFilename = "index.json";

constexpr std::array<std::string_view, 22> kReservedDosDeviceNames = {
    "con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4",
    "com5", "com6", "com7", "com8", "com9", "lpt1", "lpt2", "lpt3",
    "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9",
};

bj::string_view to_bj_sv(std::string_view sv) noexcept {
    return bj::string_view(sv.data(), sv.size());
}

bool is_safe_ascii_stem_char(char32_t cp) noexcept {
    return (cp >= U'A' && cp <= U'Z') || (cp >= U'a' && cp <= U'z') ||
           (cp >= U'0' && cp <= U'9') || cp == U'-';
}

bool is_safe_unicode_stem_cp(char32_t cp) noexcept {
    if (cp < kAsciiLimitCp) {
        return is_safe_ascii_stem_char(cp);
    }
    if (cp <= kC1ControlLastCp || cp == 0x00A0U ||
        (cp >= 0x2000U && cp <= 0x200FU) ||
        (cp >= 0x2028U && cp <= 0x202FU) ||
        (cp >= 0x2060U && cp <= 0x206FU) || cp == kIdeographicSpaceCp ||
        cp == kBomCp || cp == kUnicodeReplacementChar) {
        return false;
    }
    return true;
}

bool is_reserved_dos_device_name(std::string_view stem) {
    const std::string lower = to_lower_ascii(stem);
    for (const std::string_view reserved : kReservedDosDeviceNames) {
        if (lower == reserved) {
            return true;
        }
    }
    return false;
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

HSceneCueTier classify_entry_tier(const ScriptEntry& entry) {
    const std::string jp_body = strip_inline_control_wrappers(
        strip_speaker_prefix_body(entry.jp_text));
    const std::string en_body = strip_speaker_prefix_body(entry.current_en);
    return classify_h_scene_cue(entry.speaker, jp_body, en_body);
}

bj::object make_line_json_object(const ScriptEntry& entry, HSceneCueTier tier) {
    bj::object obj;
    obj["global_index"] = static_cast<std::uint64_t>(entry.global_index);
    obj["entry_index"] = static_cast<std::uint64_t>(entry.entry_index);
    obj["speaker"] = to_bj_sv(entry.speaker);
    obj["cue_tier"] = to_bj_sv(to_string(tier));
    obj["jp"] = to_bj_sv(entry.jp_text);
    if (!entry.current_en.empty()) {
        obj["en"] = to_bj_sv(entry.current_en);
    }
    return obj;
}

bj::object make_interval_summary_json(const HSceneIntervalSummary& s) {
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
    obj["active_cue_lines"] = static_cast<std::uint64_t>(s.active_cue_lines);
    obj["anchor_lines"] = static_cast<std::uint64_t>(s.anchor_lines);
    obj["cue_density"] = std::isfinite(s.cue_density) ? s.cue_density : 0.0;
    obj["first_jp"] = to_bj_sv(s.first_jp);
    obj["last_jp"] = to_bj_sv(s.last_jp);
    return obj;
}

struct PendingDumpWrite {
    fs::path path;
    std::optional<std::string> pre_image;
    std::string content;
};

Status stage_pending_write(const IFileStore& store,
                           fs::path target_path,
                           std::string content,
                           std::vector<PendingDumpWrite>& pending) {
    std::optional<std::string> pre_image;
    if (store.exists(target_path)) {
        const Result<std::string> existing = store.read_text(target_path);
        if (!existing.is_ok()) {
            return existing.status();
        }
        pre_image = existing.value();
    }
    pending.push_back(PendingDumpWrite{
        std::move(target_path),
        std::move(pre_image),
        std::move(content),
    });
    return Status::ok();
}

void rollback_dump_writes(IFileStore& store,
                          const std::vector<PendingDumpWrite>& pending,
                          std::size_t written_count) {
    for (std::size_t idx = written_count; idx > 0U; --idx) {
        const PendingDumpWrite& item = pending[idx - 1U];
        if (item.pre_image.has_value()) {
            (void)store.write_text_atomic(item.path, *item.pre_image);
        } else {
            (void)store.remove_file(item.path);
        }
    }
}

}  // namespace

std::string sanitize_h_scene_script_name(std::string_view script_name) {
    std::string out;
    out.reserve(std::min(script_name.size(), kMaxSanitizedScriptNameBytes));

    bool pending_sep = false;
    std::size_t idx = 0;
    while (idx < script_name.size()) {
        const char32_t cp = utf8_next(script_name, idx);
        if (!is_safe_unicode_stem_cp(cp)) {
            if (!out.empty()) {
                pending_sep = true;
            }
            continue;
        }

        std::string encoded;
        append_utf8(encoded, cp);
        const std::size_t sep_bytes = pending_sep ? 1U : 0U;
        if (out.size() + sep_bytes + encoded.size() >
            kMaxSanitizedScriptNameBytes) {
            break;
        }
        if (pending_sep) {
            out.push_back('_');
            pending_sep = false;
        }
        out.append(encoded);
    }

    while (!out.empty() && out.back() == '_') {
        out.pop_back();
    }
    if (out.empty() || is_reserved_dos_device_name(out)) {
        return std::string(kDefaultScriptStem);
    }
    return out;
}

std::string format_h_scene_interval_filename(
    std::size_t one_based_interval_index,
    std::string_view script_name,
    std::size_t entry_index_start,
    std::size_t entry_index_end_inclusive) {
    std::string index_str = std::to_string(one_based_interval_index);
    if (index_str.size() < kIntervalIndexMinWidth) {
        index_str.insert(0U, kIntervalIndexMinWidth - index_str.size(), '0');
    }
    const std::string stem = sanitize_h_scene_script_name(script_name);
    std::string filename;
    filename.reserve(kIntervalFilePrefix.size() + index_str.size() + 1U +
                     stem.size() + kEntryRangeReserveBytes +
                     kIntervalFileSuffix.size());
    filename.append(kIntervalFilePrefix);
    filename.append(index_str);
    filename.push_back('_');
    filename.append(stem);
    filename.push_back('_');
    filename.append(std::to_string(entry_index_start));
    filename.push_back('-');
    filename.append(std::to_string(entry_index_end_inclusive));
    filename.append(kIntervalFileSuffix);
    return filename;
}

bool is_h_scene_interval_filename(std::string_view filename) noexcept {
    if (filename.find('/') != std::string_view::npos ||
        filename.find('\\') != std::string_view::npos) {
        return false;
    }
    if (filename.size() <=
        kIntervalFilePrefix.size() + kIntervalFileSuffix.size()) {
        return false;
    }
    return filename.compare(0U, kIntervalFilePrefix.size(),
                            kIntervalFilePrefix) == 0 &&
           filename.compare(filename.size() - kIntervalFileSuffix.size(),
                            kIntervalFileSuffix.size(),
                            kIntervalFileSuffix) == 0;
}

Result<HSceneDumpReport> dump_h_scene_intervals(
    const std::vector<ScriptEntry>& entries,
    const std::filesystem::path& output_dir,
    IFileStore& store,
    const HSceneDumpOptions& options) {
    if (output_dir.empty()) {
        return Result<HSceneDumpReport>::failure(
            ErrorCode::InvalidArgument,
            "H-scene dump output directory must not be empty");
    }
    if (store.exists(output_dir) && !store.is_directory(output_dir)) {
        return Result<HSceneDumpReport>::failure(
            ErrorCode::IoError,
            "H-scene dump output path exists and is not a directory: " +
                wide_to_utf8(output_dir.wstring()));
    }

    const std::vector<std::pair<std::size_t, std::size_t>> spans =
        detect_h_scene_spans(entries);

    HSceneDumpReport report;
    report.input_path = options.input_path;
    report.output_dir = wide_to_utf8(output_dir.wstring());
    report.total_entries = entries.size();
    report.context_lines = options.context_lines;
    report.intervals.reserve(spans.size());

    std::vector<PendingDumpWrite> pending;
    pending.reserve(spans.size() + 1U);
    std::set<std::string> written_filenames_lower;

    for (const auto& [span_offset, span_len] : spans) {
        if (span_offset >= entries.size() || span_len == 0U) {
            continue;
        }
        const std::size_t global_start = span_offset;
        const std::size_t line_count =
            std::min(span_len, entries.size() - global_start);
        const std::size_t global_end = global_start + line_count;
        const std::string& script_name = entries[global_start].script_name;

        const std::size_t before_limit =
            std::min(options.context_lines, global_start);
        std::size_t ctx_before_start = global_start;
        while (ctx_before_start > global_start - before_limit &&
               entries[ctx_before_start - 1U].script_name == script_name) {
            --ctx_before_start;
        }
        bj::array context_before;
        context_before.reserve(global_start - ctx_before_start);
        for (std::size_t i = ctx_before_start; i < global_start; ++i) {
            context_before.push_back(
                make_line_json_object(entries[i], classify_entry_tier(entries[i])));
        }

        std::size_t active_cue_lines = 0;
        std::size_t anchor_lines = 0;
        bj::array interval_lines;
        interval_lines.reserve(line_count);
        for (std::size_t i = global_start; i < global_end; ++i) {
            const HSceneCueTier tier = classify_entry_tier(entries[i]);
            if (tier != HSceneCueTier::None) {
                ++active_cue_lines;
            }
            if (tier == HSceneCueTier::EroticVocalOrSfx ||
                tier == HSceneCueTier::ExplicitOrTagged) {
                ++anchor_lines;
            }
            interval_lines.push_back(make_line_json_object(entries[i], tier));
        }

        const std::size_t after_limit =
            std::min(options.context_lines, entries.size() - global_end);
        std::size_t ctx_after_end = global_end;
        while (ctx_after_end < global_end + after_limit &&
               entries[ctx_after_end].script_name == script_name) {
            ++ctx_after_end;
        }
        bj::array context_after;
        context_after.reserve(ctx_after_end - global_end);
        for (std::size_t i = global_end; i < ctx_after_end; ++i) {
            context_after.push_back(
                make_line_json_object(entries[i], classify_entry_tier(entries[i])));
        }

        HSceneIntervalSummary summary;
        summary.interval_index = report.intervals.size() + 1U;
        summary.script_name = script_name;
        summary.global_start = global_start;
        summary.global_end_exclusive = global_end;
        summary.entry_index_start = entries[global_start].entry_index;
        summary.entry_index_end_inclusive = entries[global_end - 1U].entry_index;
        summary.line_count = line_count;
        summary.active_cue_lines = active_cue_lines;
        summary.anchor_lines = anchor_lines;
        summary.cue_density =
            static_cast<double>(active_cue_lines) /
            static_cast<double>(line_count);
        summary.first_jp = entries[global_start].jp_text;
        summary.last_jp = entries[global_end - 1U].jp_text;
        summary.filename = format_h_scene_interval_filename(
            summary.interval_index,
            summary.script_name,
            summary.entry_index_start,
            summary.entry_index_end_inclusive);

        bj::object interval_doc;
        interval_doc["interval_index"] =
            static_cast<std::uint64_t>(summary.interval_index);
        interval_doc["filename"] = to_bj_sv(summary.filename);
        interval_doc["input_path"] = to_bj_sv(options.input_path);
        interval_doc["script_name"] = to_bj_sv(summary.script_name);
        interval_doc["global_start"] =
            static_cast<std::uint64_t>(summary.global_start);
        interval_doc["global_end_exclusive"] =
            static_cast<std::uint64_t>(summary.global_end_exclusive);
        interval_doc["entry_index_start"] =
            static_cast<std::uint64_t>(summary.entry_index_start);
        interval_doc["entry_index_end_inclusive"] =
            static_cast<std::uint64_t>(summary.entry_index_end_inclusive);
        interval_doc["line_count"] =
            static_cast<std::uint64_t>(summary.line_count);
        interval_doc["active_cue_lines"] =
            static_cast<std::uint64_t>(summary.active_cue_lines);
        interval_doc["anchor_lines"] =
            static_cast<std::uint64_t>(summary.anchor_lines);
        interval_doc["cue_density"] =
            std::isfinite(summary.cue_density) ? summary.cue_density : 0.0;
        interval_doc["context_before"] = std::move(context_before);
        interval_doc["lines"] = std::move(interval_lines);
        interval_doc["context_after"] = std::move(context_after);

        const fs::path interval_path =
            output_dir / fs::path(utf8_to_wide(summary.filename));
        const Status stage_st = stage_pending_write(
            store, interval_path, serialize_pretty_json(interval_doc), pending);
        if (!stage_st.is_ok()) {
            return Result<HSceneDumpReport>::failure(stage_st);
        }

        written_filenames_lower.insert(to_lower_ascii(summary.filename));
        report.h_scene_total_lines += summary.line_count;
        report.intervals.push_back(std::move(summary));
    }

    bj::array intervals_arr;
    intervals_arr.reserve(report.intervals.size());
    for (const HSceneIntervalSummary& s : report.intervals) {
        intervals_arr.push_back(make_interval_summary_json(s));
    }

    bj::object index_doc;
    index_doc["input_path"] = to_bj_sv(report.input_path);
    index_doc["total_entries"] = static_cast<std::uint64_t>(report.total_entries);
    index_doc["h_scene_interval_count"] =
        static_cast<std::uint64_t>(report.intervals.size());
    index_doc["h_scene_total_lines"] =
        static_cast<std::uint64_t>(report.h_scene_total_lines);
    index_doc["context_lines"] =
        static_cast<std::uint64_t>(report.context_lines);
    index_doc["intervals"] = std::move(intervals_arr);

    const fs::path index_path =
        output_dir / fs::path(utf8_to_wide(kIndexFilename));
    const Status index_stage_st = stage_pending_write(
        store, index_path, serialize_pretty_json(index_doc), pending);
    if (!index_stage_st.is_ok()) {
        return Result<HSceneDumpReport>::failure(index_stage_st);
    }

    for (std::size_t i = 0; i < pending.size(); ++i) {
        const Status write_st =
            store.write_text_atomic(pending[i].path, pending[i].content);
        if (!write_st.is_ok()) {
            rollback_dump_writes(store, pending, i);
            return Result<HSceneDumpReport>::failure(write_st);
        }
    }

    // Remove stale prior `h_scene_*.json` artifacts only after all new files
    // and `index.json` have been committed atomically.
    const std::vector<fs::path> existing_files =
        store.list_regular_files(output_dir);
    for (const fs::path& file_path : existing_files) {
        const std::string fname = wide_to_utf8(file_path.filename().wstring());
        if (!is_h_scene_interval_filename(fname) ||
            written_filenames_lower.count(to_lower_ascii(fname)) != 0U) {
            continue;
        }
        const fs::path bounded_target =
            output_dir / fs::path(utf8_to_wide(fname));
        const Status rm_st = store.remove_file(bounded_target);
        if (!rm_st.is_ok()) {
            return Result<HSceneDumpReport>::failure(rm_st);
        }
        ++report.stale_files_removed;
    }

    return Result<HSceneDumpReport>::success(std::move(report));
}

}  // namespace spot_checker
