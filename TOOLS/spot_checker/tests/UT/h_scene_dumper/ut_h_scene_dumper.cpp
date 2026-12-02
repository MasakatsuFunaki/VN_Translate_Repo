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
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spot_checker {
namespace {

namespace bj = boost::json;

std::string normalize_key(const std::filesystem::path& p) {
    std::string s = wide_to_utf8(p.lexically_normal().wstring());
    std::replace(s.begin(), s.end(), '\\', '/');
    while (s.size() > 1U && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

class InMemoryDumpStore final : public IFileStore {
public:
    void put_file(const std::filesystem::path& path, std::string content) {
        std::filesystem::path cur = path.lexically_normal().parent_path();
        while (!cur.empty() && normalize_key(cur) != ".") {
            const std::string dir_key = normalize_key(cur);
            if (!dirs_.insert(dir_key).second) {
                break;
            }
            const std::filesystem::path parent = cur.parent_path();
            if (parent == cur) {
                break;
            }
            cur = parent;
        }
        files_[normalize_key(path)] = std::move(content);
    }

    void fail_on_write_number(std::size_t one_based_call) noexcept {
        fail_write_call_ = one_based_call;
        write_calls_ = 0U;
    }

    void fail_on_remove(bool fail) noexcept { fail_remove_ = fail; }

    void clear_faults() noexcept {
        fail_write_call_ = 0U;
        write_calls_ = 0U;
        fail_remove_ = false;
    }

    std::size_t write_calls() const noexcept { return write_calls_; }

    std::string raw_file(const std::filesystem::path& path) const {
        const auto it = files_.find(normalize_key(path));
        return (it == files_.end()) ? std::string{} : it->second;
    }

    std::vector<std::string> file_names_in(
        const std::filesystem::path& dir) const {
        const auto paths = list_regular_files(dir);
        std::vector<std::string> names;
        names.reserve(paths.size());
        for (const auto& p : paths) {
            names.push_back(wide_to_utf8(p.filename().wstring()));
        }
        return names;
    }

    bool exists(const std::filesystem::path& path) const override {
        const std::string key = normalize_key(path);
        return files_.find(key) != files_.end() ||
               dirs_.find(key) != dirs_.end();
    }

    bool is_directory(const std::filesystem::path& path) const override {
        return dirs_.find(normalize_key(path)) != dirs_.end();
    }

    std::vector<std::filesystem::path> list_regular_files(
        const std::filesystem::path& dir) const override {
        const std::string dir_key = normalize_key(dir);
        std::vector<std::pair<std::string, std::filesystem::path>> matched;
        for (const auto& [file_key, unused_body] : files_) {
            (void)unused_body;
            const std::filesystem::path p(utf8_to_wide(file_key));
            if (normalize_key(p.parent_path()) == dir_key) {
                matched.emplace_back(wide_to_utf8(p.filename().wstring()), p);
            }
        }
        std::sort(matched.begin(), matched.end(),
                  [](const auto& lhs, const auto& rhs) {
                      return lhs.first < rhs.first;
                  });
        std::vector<std::filesystem::path> out;
        out.reserve(matched.size());
        for (auto& item : matched) {
            out.push_back(std::move(item.second));
        }
        return out;
    }

    Result<std::string> read_text(
        const std::filesystem::path& path) const override {
        const auto it = files_.find(normalize_key(path));
        if (it == files_.end()) {
            return Result<std::string>::failure(ErrorCode::IoError,
                                                "file not found");
        }
        return Result<std::string>::success(it->second);
    }

    Status write_text_atomic(const std::filesystem::path& path,
                             std::string_view content) override {
        ++write_calls_;
        if (fail_write_call_ != 0U && write_calls_ == fail_write_call_) {
            return Status::error(ErrorCode::IoError,
                                 "injected atomic write failure");
        }
        put_file(path, std::string(content));
        return Status::ok();
    }

    Status remove_file(const std::filesystem::path& path) override {
        if (path.empty()) {
            return Status::error(ErrorCode::InvalidArgument, "empty path");
        }
        if (fail_remove_) {
            return Status::error(ErrorCode::IoError, "injected remove failure");
        }
        const std::string key = normalize_key(path);
        if (dirs_.find(key) != dirs_.end()) {
            return Status::error(ErrorCode::IoError, "cannot remove directory");
        }
        files_.erase(key);
        return Status::ok();
    }

private:
    std::map<std::string, std::string> files_;
    std::set<std::string> dirs_;
    std::size_t write_calls_ = 0U;
    std::size_t fail_write_call_ = 0U;
    bool fail_remove_ = false;
};

void push_entry(std::vector<ScriptEntry>& entries,
                std::string_view script_name,
                std::size_t entry_index,
                std::string_view speaker,
                std::string_view jp_text,
                std::string_view current_en = {}) {
    ScriptEntry e;
    e.global_index = entries.size();
    e.script_name = std::string(script_name);
    e.entry_index = entry_index;
    e.type = "DIALOGUE";
    e.speaker = std::string(speaker);
    e.jp_text = std::string(jp_text);
    e.current_en = std::string(current_en);
    entries.push_back(std::move(e));
}

TEST(HSceneDumper, SanitizesScriptNamesFormatsFilenamesAndMatchesDumpPattern) {
    const std::string with_embedded_nul("a\0b\x01\x1F\x7F" "c", 7U);
    const std::string ill_formed_high_bytes("s\x80\xFF" "t", 4U);

    struct SanitizeCase {
        const char* label;
        std::string_view input;
        std::string_view expected;
    };
    const SanitizeCase kCases[] = {
        {"extension_dot_to_underscore", "Sakura.hcb", "Sakura_hcb"},
        {"windows_forbidden_chars", R"(a/b\c:d*e?f"g<h>i|j)", "a_b_c_d_e_f_g_h_i_j"},
        {"path_traversal_stripped", "../../evil.txt", "evil_txt"},
        {"dot_only_fallback", "..", "script"},
        {"empty_fallback", "", "script"},
        {"whitespace_only_fallback", "  \t\r\n　 ", "script"},
        {"trailing_dots_and_spaces", "scene_01...   ", "scene_01"},
        {"embedded_nul_and_controls", with_embedded_nul, "a_b_c"},
        {"ill_formed_sign_bit_bytes", ill_formed_high_bytes, "s_t"},
        {"dos_reserved_con", "CON", "script"},
        {"dos_reserved_nul_lower", "nul", "script"},
        {"dos_reserved_com1", "COM1", "script"},
        {"dos_reserved_lpt9", "lpt9", "script"},
        {"utf8_japanese_preserved", "第1章_夜.scn", "第1章_夜_scn"},
    };
    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(sanitize_h_scene_script_name(tc.input), tc.expected);
    }

    // Exact byte cap boundary (64 bytes) and UTF-8 multi-byte codepoint boundary:
    // 22 x 3-byte kanji = 66 bytes -> truncated cleanly to 21 kanji = 63 bytes.
    const std::string exact_cap(kMaxSanitizedScriptNameBytes, 'A');
    const std::string over_cap(kMaxSanitizedScriptNameBytes + 10U, 'B');
    EXPECT_EQ(sanitize_h_scene_script_name(exact_cap), exact_cap);
    EXPECT_EQ(sanitize_h_scene_script_name(over_cap).size(),
              kMaxSanitizedScriptNameBytes);

    std::string twenty_two_kanji;
    std::string twenty_one_kanji;
    for (std::size_t i = 0U; i < 22U; ++i) {
        twenty_two_kanji += "桜";
        if (i < 21U) {
            twenty_one_kanji += "桜";
        }
    }
    const std::string truncated_jp = sanitize_h_scene_script_name(twenty_two_kanji);
    EXPECT_EQ(truncated_jp, twenty_one_kanji);
    EXPECT_LE(truncated_jp.size(), kMaxSanitizedScriptNameBytes);

    EXPECT_EQ(format_h_scene_interval_filename(1U, "Sakura.hcb", 120U, 165U),
              "h_scene_001_Sakura_hcb_120-165.json");
    EXPECT_EQ(format_h_scene_interval_filename(999U, "../../route.ks", 0U, 15U),
              "h_scene_999_route_ks_0-15.json");
    EXPECT_EQ(format_h_scene_interval_filename(1000U, "CON", 5U, 25U),
              "h_scene_1000_script_5-25.json");

    struct MatchCase {
        std::string_view filename;
        bool expected;
    };
    constexpr MatchCase kMatchCases[] = {
        {"h_scene_001_Sakura_hcb_10-30.json", true},
        {"h_scene_old.json", true},
        {"h_scene_.json", false},
        {"index.json", false},
        {"notes.json", false},
        {"h_scene_001_notes.txt", false},
        {"sub/h_scene_001_a_1-2.json", false},
        {"sub\\h_scene_001_a_1-2.json", false},
    };
    for (const auto& mc : kMatchCases) {
        SCOPED_TRACE(mc.filename);
        EXPECT_EQ(is_h_scene_interval_filename(mc.filename), mc.expected);
    }
}

TEST(HSceneDumper, RejectsEmptyOutputDirAndWritesZeroIntervalIndexWhileCleaningStaleDumps) {
    InMemoryDumpStore store;
    std::vector<ScriptEntry> clean_entries;
    for (std::size_t i = 0U; i < 20U; ++i) {
        push_entry(clean_entries, "clean.ks", i, "NARRATION",
                   "放課後の教室で宿題を片付けた。");
    }

    const Result<HSceneDumpReport> empty_dir_res =
        dump_h_scene_intervals(clean_entries, {}, store);
    ASSERT_FALSE(empty_dir_res.is_ok());
    EXPECT_EQ(empty_dir_res.error_code(), ErrorCode::InvalidArgument);
    EXPECT_EQ(store.write_calls(), 0U);

    // Existing regular file at `output_dir` must fail up front with IoError and 0 writes.
    const std::filesystem::path blocking_file("/virtual/Game/not_a_dir.json");
    store.put_file(blocking_file, "{\"existing\":true}\n");
    const Result<HSceneDumpReport> non_dir_res =
        dump_h_scene_intervals(clean_entries, blocking_file, store);
    ASSERT_FALSE(non_dir_res.is_ok());
    EXPECT_EQ(non_dir_res.error_code(), ErrorCode::IoError);
    EXPECT_EQ(store.write_calls(), 0U);
    EXPECT_EQ(store.raw_file(blocking_file), "{\"existing\":true}\n");

    const std::filesystem::path out_dir("/virtual/Game/script_output/h_scenes");
    store.put_file(out_dir / "h_scene_001_stale_10-30.json", "{\"stale\":1}\n");
    store.put_file(out_dir / "h_scene_legacy.json", "{\"stale\":2}\n");
    store.put_file(out_dir / "notes.json", "{\"keep\":true}\n");
    store.put_file(out_dir / "h_scene_notes.txt", "keep me\n");

    HSceneDumpOptions opts;
    opts.input_path = "/virtual/Game/script_output/extracted_text.json";
    opts.context_lines = 5U;

    const Result<HSceneDumpReport> res =
        dump_h_scene_intervals(clean_entries, out_dir, store, opts);
    ASSERT_TRUE(res.is_ok()) << res.error_message();
    const HSceneDumpReport& rep = res.value();
    EXPECT_EQ(rep.input_path, opts.input_path);
    EXPECT_EQ(rep.total_entries, 20U);
    EXPECT_EQ(rep.h_scene_total_lines, 0U);
    EXPECT_EQ(rep.context_lines, 5U);
    EXPECT_EQ(rep.stale_files_removed, 2U);
    EXPECT_EQ(rep.intervals.size(), 0U);

    const std::vector<std::string> remaining = store.file_names_in(out_dir);
    const std::vector<std::string> expected_remaining{
        "h_scene_notes.txt", "index.json", "notes.json"};
    EXPECT_EQ(remaining, expected_remaining);
    EXPECT_EQ(store.raw_file(out_dir / "notes.json"), "{\"keep\":true}\n");
    EXPECT_EQ(store.raw_file(out_dir / "h_scene_notes.txt"), "keep me\n");

    const bj::object idx = bj::parse(store.raw_file(out_dir / "index.json")).as_object();
    EXPECT_EQ(idx.at("input_path").as_string(), opts.input_path);
    EXPECT_EQ(idx.at("total_entries").to_number<std::size_t>(), 20U);
    EXPECT_EQ(idx.at("h_scene_interval_count").to_number<std::size_t>(), 0U);
    EXPECT_EQ(idx.at("h_scene_total_lines").to_number<std::size_t>(), 0U);
    EXPECT_EQ(idx.at("context_lines").to_number<std::size_t>(), 5U);
    EXPECT_EQ(idx.at("intervals").as_array().size(), 0U);
}

TEST(HSceneDumper, DumpsMultiScriptIntervalsWithClampedContextExactTiersAndOptionalEn) {
    // Script A ("01/alpha.ks"):
    // - indices [0..15] (16 lines, entry_index 100..115), untranslated (en == ""):
    //   - 0..5: ExplicitOrTagged (6 lines)
    //   - 6..9: EroticVocalOrSfx (4 lines)
    //   - 10..11: None (2 non-cue bridge lines)
    //   - 12..15: AmbiguousBreath (4 lines)
    //   Hand-calculated: length=16, active=14, anchors=10, density=14/16=0.875.
    // - indices [16..18] (3 normal lines, entry_index 116..118).
    // Script B ("02:beta.ks"):
    // - indices [19..20] (2 normal lines, entry_index 10..11), translated.
    // - indices [21..38] (18 lines, entry_index 12..29), translated ExplicitOrTagged.
    //   Hand-calculated: length=18, active=18, anchors=18, density=1.0.
    // Script C ("03_gamma.ks"):
    // - indices [39..40] (2 normal lines, entry_index 0..1).
    std::vector<ScriptEntry> entries;
    for (std::size_t i = 0U; i < 6U; ++i) {
        push_entry(entries, "01/alpha.ks", 100U + i, "NARRATION",
                   "秘裂から愛液が溢れ、蜜壺が震えた。");
    }
    for (std::size_t i = 0U; i < 4U; ++i) {
        push_entry(entries, "01/alpha.ks", 106U + i, "美咲",
                   "「んちゅ……じゅるっ……♡」");
    }
    for (std::size_t i = 0U; i < 2U; ++i) {
        push_entry(entries, "01/alpha.ks", 110U + i, "NARRATION",
                   "時計の針が静かに時を刻んでいた。");
    }
    for (std::size_t i = 0U; i < 4U; ++i) {
        push_entry(entries, "01/alpha.ks", 112U + i, "美咲",
                   "「はぁ……はぁ……」");
    }
    for (std::size_t i = 0U; i < 3U; ++i) {
        push_entry(entries, "01/alpha.ks", 116U + i, "NARRATION",
                   "窓の外では朝の鳥が鳴いていた。");
    }

    for (std::size_t i = 0U; i < 2U; ++i) {
        push_entry(entries, "02:beta.ks", 10U + i, "NARRATION",
                   "静かな夜が更けていった。",
                   "The quiet night deepened.");
    }
    for (std::size_t i = 0U; i < 18U; ++i) {
        push_entry(entries, "02:beta.ks", 12U + i, "美咲（Ｈ）",
                   "「んっ……そこは……」",
                   "\"Nngh... right there...\"");
    }
    for (std::size_t i = 0U; i < 2U; ++i) {
        push_entry(entries, "03_gamma.ks", i, "NARRATION",
                   "翌朝、校門の前で待ち合わせた。");
    }

    InMemoryDumpStore store;
    const std::filesystem::path out_dir("/virtual/Novel/script_output/h_scenes");
    HSceneDumpOptions opts;
    opts.input_path = "/virtual/Novel/script_output/extracted_text.json";
    opts.context_lines = 5U;

    const Result<HSceneDumpReport> res =
        dump_h_scene_intervals(entries, out_dir, store, opts);
    ASSERT_TRUE(res.is_ok()) << res.error_message();
    const HSceneDumpReport& rep = res.value();
    EXPECT_EQ(rep.total_entries, 41U);
    EXPECT_EQ(rep.h_scene_total_lines, 34U);
    ASSERT_EQ(rep.intervals.size(), 2U);

    // Interval 1 (untranslated Script A)
    const HSceneIntervalSummary& s1 = rep.intervals[0];
    EXPECT_EQ(s1.interval_index, 1U);
    EXPECT_EQ(s1.filename, "h_scene_001_01_alpha_ks_100-115.json");
    EXPECT_EQ(s1.script_name, "01/alpha.ks");
    EXPECT_EQ(s1.global_start, 0U);
    EXPECT_EQ(s1.global_end_exclusive, 16U);
    EXPECT_EQ(s1.entry_index_start, 100U);
    EXPECT_EQ(s1.entry_index_end_inclusive, 115U);
    EXPECT_EQ(s1.line_count, 16U);
    EXPECT_EQ(s1.active_cue_lines, 14U);
    EXPECT_EQ(s1.anchor_lines, 10U);
    EXPECT_NEAR(s1.cue_density, 0.875, 1e-12);
    EXPECT_EQ(s1.first_jp, "秘裂から愛液が溢れ、蜜壺が震えた。");
    EXPECT_EQ(s1.last_jp, "「はぁ……はぁ……」");

    const bj::object f1 =
        bj::parse(store.raw_file(out_dir / s1.filename)).as_object();
    EXPECT_EQ(f1.at("context_before").as_array().size(), 0U);
    // Clamped to 3 lines in Script A (does NOT include Script B!).
    const bj::array& f1_after = f1.at("context_after").as_array();
    ASSERT_EQ(f1_after.size(), 3U);
    EXPECT_EQ(f1_after[0].as_object().at("entry_index").to_number<std::size_t>(), 116U);
    EXPECT_EQ(f1_after[2].as_object().at("entry_index").to_number<std::size_t>(), 118U);
    EXPECT_EQ(f1_after[0].as_object().if_contains("en"), nullptr);

    const bj::array& f1_lines = f1.at("lines").as_array();
    ASSERT_EQ(f1_lines.size(), 16U);
    EXPECT_EQ(f1_lines[0].as_object().at("cue_tier").as_string(), "explicit_or_tagged");
    EXPECT_EQ(f1_lines[6].as_object().at("cue_tier").as_string(), "erotic_vocal_or_sfx");
    EXPECT_EQ(f1_lines[10].as_object().at("cue_tier").as_string(), "none");
    EXPECT_EQ(f1_lines[12].as_object().at("cue_tier").as_string(), "ambiguous_breath");
    EXPECT_EQ(f1_lines[0].as_object().if_contains("en"), nullptr);

    // Interval 2 (translated Script B)
    const HSceneIntervalSummary& s2 = rep.intervals[1];
    EXPECT_EQ(s2.interval_index, 2U);
    EXPECT_EQ(s2.filename, "h_scene_002_02_beta_ks_12-29.json");
    EXPECT_EQ(s2.script_name, "02:beta.ks");
    EXPECT_EQ(s2.global_start, 21U);
    EXPECT_EQ(s2.global_end_exclusive, 39U);
    EXPECT_EQ(s2.entry_index_start, 12U);
    EXPECT_EQ(s2.entry_index_end_inclusive, 29U);
    EXPECT_EQ(s2.line_count, 18U);
    EXPECT_EQ(s2.active_cue_lines, 18U);
    EXPECT_EQ(s2.anchor_lines, 18U);
    EXPECT_NEAR(s2.cue_density, 1.0, 1e-12);

    const bj::object f2 =
        bj::parse(store.raw_file(out_dir / s2.filename)).as_object();
    // Clamped to 2 lines in Script B (does NOT bleed back into Script A!).
    const bj::array& f2_before = f2.at("context_before").as_array();
    ASSERT_EQ(f2_before.size(), 2U);
    EXPECT_EQ(f2_before[0].as_object().at("entry_index").to_number<std::size_t>(), 10U);
    EXPECT_EQ(f2_before[1].as_object().at("entry_index").to_number<std::size_t>(), 11U);
    EXPECT_EQ(f2_before[0].as_object().at("en").as_string(),
              "The quiet night deepened.");
    // Clamped to 0 lines at end of Script B (does NOT bleed into Script C!).
    EXPECT_EQ(f2.at("context_after").as_array().size(), 0U);
    const bj::array& f2_lines = f2.at("lines").as_array();
    ASSERT_EQ(f2_lines.size(), 18U);
    EXPECT_EQ(f2_lines[0].as_object().at("en").as_string(),
              "\"Nngh... right there...\"");

    // Zero context_lines boundary: context arrays must both be empty.
    opts.context_lines = 0U;
    const Result<HSceneDumpReport> zero_ctx =
        dump_h_scene_intervals(entries, out_dir, store, opts);
    ASSERT_TRUE(zero_ctx.is_ok()) << zero_ctx.error_message();
    const bj::object f2_zero =
        bj::parse(store.raw_file(out_dir / s2.filename)).as_object();
    EXPECT_EQ(f2_zero.at("context_before").as_array().size(), 0U);
    EXPECT_EQ(f2_zero.at("context_after").as_array().size(), 0U);
}

TEST(HSceneDumper, RollsBackMidBatchOverwritesAndNewFilesOnWriteFaultAndHandlesCaseAndCollisions) {
    // 1. Mid-batch rollback across BOTH an overwritten same-named interval file
    //    AND a newly created interval file when write #3 (`index.json`) faults.
    std::vector<ScriptEntry> pass1_entries;
    for (std::size_t i = 0U; i < 16U; ++i) {
        push_entry(pass1_entries, "first.ks", i, "美咲",
                   "「んちゅ……じゅるっ……♡」");
    }
    for (std::size_t i = 0U; i < 16U; ++i) {
        push_entry(pass1_entries, "second.ks", i, "美咲",
                   "「んちゅ……じゅるっ……♡」");
    }

    InMemoryDumpStore store;
    const std::filesystem::path out_dir("/virtual/FaultNovel/script_output/h_scenes");
    store.put_file(out_dir / "keep_unrelated.json", "{\"keep\":1}\n");

    const Result<HSceneDumpReport> pass1 =
        dump_h_scene_intervals(pass1_entries, out_dir, store);
    ASSERT_TRUE(pass1.is_ok()) << pass1.error_message();
    ASSERT_EQ(pass1.value().intervals.size(), 2U);
    const std::string pass1_first_raw =
        store.raw_file(out_dir / "h_scene_001_first_ks_0-15.json");
    const std::string pass1_second_raw =
        store.raw_file(out_dir / "h_scene_002_second_ks_0-15.json");
    const std::string pass1_index_raw = store.raw_file(out_dir / "index.json");

    // Pass 2 overwrites `h_scene_001_first_ks_0-15.json` with different lines
    // AND writes a new `h_scene_002_brandnew_ks_50-65.json`, then faults on
    // write #3 (`index.json`). Rollback MUST restore `h_scene_001_first_ks_0-15.json`
    // byte-for-byte, delete the orphaned `h_scene_002_brandnew_ks_50-65.json`,
    // and leave Pass 1's `h_scene_002_second_ks_0-15.json` & `index.json` intact!
    std::vector<ScriptEntry> pass2_entries;
    for (std::size_t i = 0U; i < 16U; ++i) {
        push_entry(pass2_entries, "first.ks", i, "美咲",
                   "秘裂から愛液が溢れ、蜜壺が震えた。");
    }
    for (std::size_t i = 0U; i < 16U; ++i) {
        push_entry(pass2_entries, "brandnew.ks", 50U + i, "美咲",
                   "「んちゅ……じゅるっ……♡」");
    }
    store.fail_on_write_number(3U);
    const Result<HSceneDumpReport> failed_write =
        dump_h_scene_intervals(pass2_entries, out_dir, store);
    ASSERT_FALSE(failed_write.is_ok());
    EXPECT_EQ(failed_write.error_code(), ErrorCode::IoError);
    EXPECT_EQ(store.raw_file(out_dir / "h_scene_001_first_ks_0-15.json"),
              pass1_first_raw);
    EXPECT_EQ(store.raw_file(out_dir / "h_scene_002_second_ks_0-15.json"),
              pass1_second_raw);
    EXPECT_EQ(store.raw_file(out_dir / "index.json"), pass1_index_raw);
    EXPECT_FALSE(store.exists(out_dir / "h_scene_002_brandnew_ks_50-65.json"));

    // 2. Fault during stale-file removal propagates ErrorCode::IoError.
    std::vector<ScriptEntry> one_interval;
    for (std::size_t i = 0U; i < 16U; ++i) {
        push_entry(one_interval, "replacement.ks", 50U + i, "美咲",
                   "「んちゅ……じゅるっ……♡」");
    }
    store.clear_faults();
    store.fail_on_remove(true);
    const Result<HSceneDumpReport> failed_remove =
        dump_h_scene_intervals(one_interval, out_dir, store);
    ASSERT_FALSE(failed_remove.is_ok());
    EXPECT_EQ(failed_remove.error_code(), ErrorCode::IoError);

    // 3. Clean recovery removes stale interval files while keeping unrelated file.
    store.clear_faults();
    const Result<HSceneDumpReport> recovered =
        dump_h_scene_intervals(one_interval, out_dir, store);
    ASSERT_TRUE(recovered.is_ok()) << recovered.error_message();
    EXPECT_EQ(recovered.value().stale_files_removed, 2U);
    const std::vector<std::string> final_files = store.file_names_in(out_dir);
    const std::vector<std::string> expected_final{
        "h_scene_001_replacement_ks_50-65.json",
        "index.json",
        "keep_unrelated.json",
    };
    EXPECT_EQ(final_files, expected_final);
    EXPECT_EQ(store.raw_file(out_dir / "keep_unrelated.json"), "{\"keep\":1}\n");

    // 4. Case-only filename retention (Windows NTFS/FAT hazard): a prior file
    //    differing only in ASCII case from a newly written file must NOT be
    //    deleted by stale cleanup.
    InMemoryDumpStore case_store;
    const std::filesystem::path case_dir("/virtual/CaseNovel/script_output/h_scenes");
    case_store.put_file(case_dir / "h_scene_001_ALPHA_KS_0-15.json",
                        "{\"prior_case\":true}\n");
    std::vector<ScriptEntry> alpha_entries;
    for (std::size_t i = 0U; i < 16U; ++i) {
        push_entry(alpha_entries, "alpha.ks", i, "美咲",
                   "「んちゅ……じゅるっ……♡」");
    }
    const Result<HSceneDumpReport> case_res =
        dump_h_scene_intervals(alpha_entries, case_dir, case_store);
    ASSERT_TRUE(case_res.is_ok()) << case_res.error_message();
    EXPECT_EQ(case_res.value().stale_files_removed, 0U);
    EXPECT_TRUE(case_store.exists(case_dir / "h_scene_001_ALPHA_KS_0-15.json"));
    EXPECT_TRUE(case_store.exists(case_dir / "h_scene_001_alpha_ks_0-15.json"));

    // 5. Sanitized-stem collision uniqueness: distinct scripts `"a/b.ks"` and
    //    `"a:b.ks"` with identical `entry_index` range `0..15` produce distinct
    //    filenames via unique 1-based `interval_index` prefixes.
    std::vector<ScriptEntry> collision_entries;
    for (std::size_t i = 0U; i < 16U; ++i) {
        push_entry(collision_entries, "a/b.ks", i, "美咲",
                   "「んちゅ……じゅるっ……♡」");
    }
    for (std::size_t i = 0U; i < 16U; ++i) {
        push_entry(collision_entries, "a:b.ks", i, "美咲",
                   "「んちゅ……じゅるっ……♡」");
    }
    InMemoryDumpStore coll_store;
    const std::filesystem::path coll_dir("/virtual/CollNovel/script_output/h_scenes");
    const Result<HSceneDumpReport> coll_res =
        dump_h_scene_intervals(collision_entries, coll_dir, coll_store);
    ASSERT_TRUE(coll_res.is_ok()) << coll_res.error_message();
    ASSERT_EQ(coll_res.value().intervals.size(), 2U);
    EXPECT_EQ(coll_res.value().intervals[0].filename, "h_scene_001_a_b_ks_0-15.json");
    EXPECT_EQ(coll_res.value().intervals[1].filename, "h_scene_002_a_b_ks_0-15.json");
    EXPECT_TRUE(coll_store.exists(coll_dir / "h_scene_001_a_b_ks_0-15.json"));
    EXPECT_TRUE(coll_store.exists(coll_dir / "h_scene_002_a_b_ks_0-15.json"));
}

}  // namespace
}  // namespace spot_checker
