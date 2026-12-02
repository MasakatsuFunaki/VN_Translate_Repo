// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "checker/interval_translator.h"

#include "client/ollama_wire_codec.h"
#include "common/status.h"
#include "common/utf8_text.h"
#include "detector/h_scene_dumper.h"
#include "domain/spot_check_types.h"
#include "domain/tone_glossary.h"
#include "domain/vn_line_syntax.h"
#include "ports/file_store.h"
#include "ct_test_fakes.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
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

using test_support::CapturingLogSink;
using test_support::FakeClock;
using test_support::FaultInjectingFileStore;
using test_support::ScriptedLlmTransport;
using test_support::TempSandbox;

constexpr std::size_t kMultiChunkInterval1Lines = 15U;
constexpr std::size_t kMultiChunkInterval2Lines = 4U;
constexpr std::size_t kMultiChunkTotalLines =
    kMultiChunkInterval1Lines + kMultiChunkInterval2Lines;
constexpr std::size_t kExpectedMultiChunkApiCalls = 3U;
constexpr std::size_t kBisectChunkSize = 4U;
constexpr std::size_t kBisectMaxRetries = 1U;
constexpr std::size_t kBisectInterval1Lines = 6U;
constexpr std::size_t kBisectInterval2Lines = 2U;
constexpr std::size_t kExhaustMaxTransportRetries = 2U;
constexpr std::int64_t kRecoveryRetryDelayMs = 250;
constexpr std::int64_t kExhaustRetryDelayMs = 500;
constexpr int kHttpStatusNotFound = 404;
constexpr int kHttpStatusRequestTimeout = 408;
constexpr int kHttpStatusTooManyRequests = 429;
constexpr int kHttpStatusInternalServerError = 500;
constexpr int kHttpStatusBadGateway = 502;
constexpr int kHttpStatusServiceUnavailable = 503;
constexpr std::int64_t kMockPromptTokensPerCall = 320;
constexpr std::int64_t kMockOutputTokensPerCall = 95;
constexpr double kFloatTolerance = 1e-9;
constexpr std::string_view kTmpSuffix = ".tmp";

std::string normalize_key(const std::filesystem::path& path) {
    std::string out = wide_to_utf8(path.lexically_normal().wstring());
    std::replace(out.begin(), out.end(), '\\', '/');
    while (out.size() > 1U && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

class InMemoryFileStore final : public IFileStore {
public:
    void add_dir(const std::filesystem::path& path) {
        std::filesystem::path cur = path.lexically_normal();
        while (!cur.empty() && normalize_key(cur) != ".") {
            const std::string key = normalize_key(cur);
            if (!dirs_.insert(key).second) {
                break;
            }
            const std::filesystem::path parent = cur.parent_path();
            if (parent == cur) {
                break;
            }
            cur = parent;
        }
    }

    void put_file(const std::filesystem::path& path, std::string content) {
        if (path.has_parent_path()) {
            add_dir(path.parent_path());
        }
        files_[normalize_key(path)] = std::move(content);
    }

    void fail_on_write_number(std::size_t one_based_call) noexcept {
        fail_write_call_ = one_based_call;
        write_calls_ = 0U;
    }

    void clear_faults() noexcept {
        fail_write_call_ = 0U;
        write_calls_ = 0U;
    }

    std::size_t write_calls() const noexcept { return write_calls_; }

    std::string raw_file(const std::filesystem::path& path) const {
        const auto it = files_.find(normalize_key(path));
        return (it == files_.end()) ? std::string{} : it->second;
    }

    bool has_any_tmp_files() const {
        return std::any_of(files_.begin(), files_.end(), [](const auto& kv) {
            const std::string& key = kv.first;
            return key.size() >= kTmpSuffix.size() &&
                   key.compare(key.size() - kTmpSuffix.size(),
                               kTmpSuffix.size(), kTmpSuffix) == 0;
        });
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
                                 "injected atomic write fault");
        }
        put_file(path, std::string(content));
        return Status::ok();
    }

    Status remove_file(const std::filesystem::path& path) override {
        if (path.empty()) {
            return Status::error(ErrorCode::InvalidArgument, "empty path");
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
};

struct FixtureLine {
    std::size_t global_index = 0U;
    std::size_t entry_index = 0U;
    std::string speaker;
    std::string cue_tier;
    std::string jp;
    std::string en;
};

struct FixtureInterval {
    std::size_t interval_index = 1U;
    std::string filename;
    std::string input_path;
    std::string script_name;
    std::size_t global_start = 0U;
    std::size_t entry_index_start = 0U;
    std::size_t active_cue_lines = 0U;
    std::size_t anchor_lines = 0U;
    double cue_density = 0.0;
    std::vector<FixtureLine> context_before;
    std::vector<FixtureLine> lines;
    std::vector<FixtureLine> context_after;
};

bj::array serialize_fixture_lines(const std::vector<FixtureLine>& lines) {
    bj::array arr;
    for (const auto& line : lines) {
        bj::object obj;
        obj["global_index"] = line.global_index;
        obj["entry_index"] = line.entry_index;
        obj["speaker"] = line.speaker;
        obj["cue_tier"] = line.cue_tier;
        obj["jp"] = line.jp;
        if (!line.en.empty()) {
            obj["en"] = line.en;
        }
        arr.push_back(std::move(obj));
    }
    return arr;
}

std::string serialize_interval_json(const FixtureInterval& iv) {
    bj::object root;
    root["interval_index"] = iv.interval_index;
    root["filename"] = iv.filename;
    if (!iv.input_path.empty()) {
        root["input_path"] = iv.input_path;
    }
    root["script_name"] = iv.script_name;
    root["global_start"] = iv.global_start;
    root["global_end_exclusive"] = iv.global_start + iv.lines.size();
    root["entry_index_start"] = iv.entry_index_start;
    root["entry_index_end_inclusive"] =
        iv.lines.empty() ? iv.entry_index_start
                         : (iv.entry_index_start + iv.lines.size() - 1U);
    root["line_count"] = iv.lines.size();
    if (iv.active_cue_lines > 0U) {
        root["active_cue_lines"] = iv.active_cue_lines;
        root["anchor_lines"] = iv.anchor_lines;
        root["cue_density"] = iv.cue_density;
    }
    root["context_before"] = serialize_fixture_lines(iv.context_before);
    root["lines"] = serialize_fixture_lines(iv.lines);
    root["context_after"] = serialize_fixture_lines(iv.context_after);
    return bj::serialize(root) + "\n";
}

std::string serialize_source_index_json(
    const std::vector<FixtureInterval>& intervals) {
    bj::object root;
    root["input_path"] = "/virtual/Novel/script_output/extracted_text.json";
    root["total_entries"] = 1000U;
    root["h_scene_interval_count"] = intervals.size();
    std::size_t total_lines = 0U;
    bj::array arr;
    for (const auto& iv : intervals) {
        total_lines += iv.lines.size();
        bj::object item;
        item["interval_index"] = iv.interval_index;
        item["filename"] = iv.filename;
        item["script_name"] = iv.script_name;
        item["global_start"] = iv.global_start;
        item["global_end_exclusive"] = iv.global_start + iv.lines.size();
        item["entry_index_start"] = iv.entry_index_start;
        item["entry_index_end_inclusive"] =
            iv.lines.empty() ? iv.entry_index_start
                             : (iv.entry_index_start + iv.lines.size() - 1U);
        item["line_count"] = iv.lines.size();
        arr.push_back(std::move(item));
    }
    root["h_scene_total_lines"] = total_lines;
    root["context_lines"] = 2U;
    root["intervals"] = std::move(arr);
    return bj::serialize(root) + "\n";
}

// Extracts the requested numbered lines strictly from `<translate_lines>...</translate_lines>`.
std::vector<std::string> extract_requested_lines(std::string_view user_prompt) {
    constexpr std::string_view kOpenTag = "<translate_lines>";
    constexpr std::string_view kCloseTag = "</translate_lines>";

    const std::size_t open_pos = user_prompt.find(kOpenTag);
    if (open_pos == std::string_view::npos) {
        return {};
    }
    const std::size_t body_start = open_pos + kOpenTag.size();
    const std::size_t close_pos = user_prompt.find(kCloseTag, body_start);
    if (close_pos == std::string_view::npos) {
        return {};
    }

    const std::string_view block =
        user_prompt.substr(body_start, close_pos - body_start);
    std::vector<std::string> lines;
    std::size_t pos = 0U;
    while (pos < block.size()) {
        std::size_t nl = block.find('\n', pos);
        if (nl == std::string_view::npos) {
            nl = block.size();
        }
        const std::string trimmed = trim_ascii(block.substr(pos, nl - pos));
        if (!trimmed.empty()) {
            lines.push_back(trimmed);
        }
        pos = nl + 1U;
    }
    return lines;
}

bool has_disk_tmp_files(const std::filesystem::path& root) {
    std::error_code ec;
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(root, ec)) {
        const std::string name = wide_to_utf8(entry.path().filename().wstring());
        if (name.size() >= kTmpSuffix.size() &&
            name.compare(name.size() - kTmpSuffix.size(), kTmpSuffix.size(),
                         kTmpSuffix) == 0) {
            return true;
        }
    }
    return false;
}

TEST(IntervalTranslatorComponent, RejectsInvalidCreationArgsAndMalformedIntervalDirectories) {
    InMemoryFileStore store;
    ScriptedLlmTransport transport;
    CapturingLogSink logs;

    // 1. Preconditions on IntervalTranslator::create.
    {
        IntervalTranslateOptions opts;
        opts.local_model = "shisa-v2:12b";
        IntervalTranslatorDependencies no_transport;
        no_transport.file_store = &store;
        no_transport.log_sink = &logs;
        const auto res = IntervalTranslator::create(opts, no_transport);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::InvalidArgument);
    }
    {
        IntervalTranslateOptions blank_model;
        blank_model.local_model = "  \t ";
        IntervalTranslatorDependencies deps{&transport, &store, &logs, nullptr};
        const auto res = IntervalTranslator::create(blank_model, deps);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::InvalidArgument);
    }
    {
        IntervalTranslateOptions zero_chunk;
        zero_chunk.local_model = "shisa-v2:12b";
        zero_chunk.chunk_size = 0U;
        IntervalTranslatorDependencies deps{&transport, &store, &logs, nullptr};
        const auto res = IntervalTranslator::create(zero_chunk, deps);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::InvalidArgument);
    }
    {
        IntervalTranslateOptions neg_delay;
        neg_delay.local_model = "shisa-v2:12b";
        neg_delay.transport_retry_delay_ms = -1;
        IntervalTranslatorDependencies deps{&transport, &store, &logs, nullptr};
        const auto res = IntervalTranslator::create(neg_delay, deps);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::InvalidArgument);
    }

    IntervalTranslateOptions valid_opts;
    valid_opts.local_model = "shisa-v2:12b";
    IntervalTranslatorDependencies deps{&transport, &store, &logs, nullptr};
    auto created = IntervalTranslator::create(valid_opts, deps);
    ASSERT_TRUE(created.is_ok()) << created.error_message();
    IntervalTranslator translator = std::move(created).value();

    // 2. Empty path -> InvalidArgument.
    {
        const auto res = translator.translate_intervals({});
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::InvalidArgument);
    }

    // 3. Missing directory or regular file passed as directory -> IoError.
    {
        const auto res =
            translator.translate_intervals("/virtual/missing_h_scenes");
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::IoError);

        const std::filesystem::path file_not_dir("/virtual/not_a_dir.json");
        store.put_file(file_not_dir, "{}\n");
        const auto file_res = translator.translate_intervals(file_not_dir);
        ASSERT_FALSE(file_res.is_ok());
        EXPECT_EQ(file_res.error_code(), ErrorCode::IoError);
    }

    // 4. Existing directory with 0 intervals -> InvalidArgument.
    {
        const std::filesystem::path empty_dir("/virtual/empty_h_scenes");
        store.add_dir(empty_dir);
        store.put_file(empty_dir / "unrelated.json", "{\"ignored\":true}\n");
        const auto res = translator.translate_intervals(empty_dir);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::InvalidArgument);
    }

    // 5. Missing interval file referenced by index.json -> IoError.
    {
        const std::filesystem::path missing_ref_dir("/virtual/missing_ref");
        store.put_file(
            missing_ref_dir / "index.json",
            R"({"intervals":[{"filename":"h_scene_001_absent_0-1.json"}]})");
        const auto res = translator.translate_intervals(missing_ref_dir);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::IoError);
    }

    // 6. Corrupt index.json, unsafe/duplicate/self-clobbering filenames, and corrupt
    //    or ill-typed interval JSON -> CorruptJson.
    struct CorruptDirCase {
        const char* label;
        std::string index_body;
        std::string interval_filename;
        std::string interval_body;
    };
    const CorruptDirCase kCorruptCases[] = {
        {"syntax_corrupt_index", "{not valid json", "", ""},
        {"parent_traversal_filename",
         R"({"intervals":[{"filename":"../escape.json"}]})",
         "",
         ""},
        {"windows_drive_relative_colon_filename",
         R"({"intervals":[{"filename":"C:escape.json"}]})",
         "",
         ""},
        {"ntfs_ads_colon_filename",
         R"({"intervals":[{"filename":"h_scene_001_a_0-1.json:stream"}]})",
         "",
         ""},
        {"index_json_self_clobber_filename",
         R"({"intervals":[{"filename":"index.json"}]})",
         "",
         ""},
        {"duplicate_case_insensitive_filenames",
         R"({"intervals":[{"filename":"h_scene_001_a_0-1.json"},{"filename":"H_SCENE_001_A_0-1.JSON"}]})",
         "h_scene_001_a_0-1.json",
         R"({"interval_index":1,"filename":"h_scene_001_a_0-1.json","script_name":"a","lines":[{"jp":"「あ」"}]})"},
        {"corrupt_interval_json",
         R"({"intervals":[{"filename":"h_scene_001_bad_0-1.json"}]})",
         "h_scene_001_bad_0-1.json",
         "{truncated"},
        {"negative_global_start_in_interval_json",
         R"({"intervals":[{"filename":"h_scene_001_neg_0-1.json"}]})",
         "h_scene_001_neg_0-1.json",
         R"({"interval_index":1,"filename":"h_scene_001_neg_0-1.json","script_name":"a","global_start":-1,"lines":[{"jp":"「あ」"}]})"},
        {"non_string_script_name_in_interval_json",
         R"({"intervals":[{"filename":"h_scene_001_type_0-1.json"}]})",
         "h_scene_001_type_0-1.json",
         R"({"interval_index":1,"filename":"h_scene_001_type_0-1.json","script_name":123,"lines":[{"jp":"「あ」"}]})"},
    };

    for (std::size_t idx = 0U; idx < std::size(kCorruptCases); ++idx) {
        const auto& tc = kCorruptCases[idx];
        SCOPED_TRACE(tc.label);
        const std::filesystem::path dir("/virtual/corrupt_case_" +
                                        std::to_string(idx));
        store.put_file(dir / "index.json", tc.index_body);
        if (!tc.interval_filename.empty()) {
            store.put_file(dir / tc.interval_filename, tc.interval_body);
        }
        const auto res = translator.translate_intervals(dir);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::CorruptJson)
            << res.error_message();
    }

    EXPECT_EQ(transport.requests().size(), 0U);
    EXPECT_EQ(store.write_calls(), 0U);
}

TEST(IntervalTranslatorComponent,
     TranslatesMultiIntervalCorpusAutoLoadsGlossaryAndPreservesMetadataAndSourceBytes) {
    InMemoryFileStore store;
    ScriptedLlmTransport transport;
    CapturingLogSink logs;

    const std::filesystem::path game_root("/virtual/Novel");
    const std::filesystem::path intervals_dir =
        game_root / "script_output" / "h_scenes";
    const std::filesystem::path tone_path = game_root / "TONE_OF_NOVEL.md";
    const std::string tone_md =
        "\xEF\xBB\xBF# Tone Guide\n"
        "<name_reference>\n"
        "| 蒼井 遥 | Haruka Aoi |\n"
        "| 高瀬 蓮 | Ren Takase |\n"
        "</name_reference>\n"
        "<terminology>\n"
        "| 星見学園 | Hoshimi Academy |\n"
        "| 未使用の秘宝 | Unused Relic |\n"
        "</terminology>\n";
    store.put_file(tone_path, tone_md);

    // Interval 1: 15 lines (crosses 12-line chunk boundary -> chunks of 12 + 3),
    // includes control tokens (%s, $str01, $&, [r]), inline CRLF speaker header,
    // Japanese ruby tags (<r=...>), and an upper-tail p99 multi-clause literary line.
    FixtureInterval iv1;
    iv1.interval_index = 1U;
    iv1.filename = "h_scene_001_01_alpha_ks_100-114.json";
    iv1.input_path = "/virtual/Novel/script_output/extracted_text.json";
    iv1.script_name = "01/alpha.ks";
    iv1.global_start = 500U;
    iv1.entry_index_start = 100U;
    iv1.active_cue_lines = 14U;
    iv1.anchor_lines = 10U;
    iv1.cue_density = 14.0 / 15.0;
    iv1.context_before = {
        {498U, 98U, "NARRATION", "none", "星見学園の旧校舎に夜の静寂が降りた。",
         "Night silence settled over the old wing of Hoshimi Academy."},
        {499U, 99U, "蒼井 遥", "none", "「鍵はちゃんと閉めたよ」",
         "\"I locked the door properly.\""},
    };
    iv1.context_after = {
        {515U, 115U, "NARRATION", "none", "窓の向こうで夜風が木々を揺らした。", ""},
        {516U, 116U, "蒼井 遥", "none", "「もう少しだけ、このままで……」", ""},
    };

    std::map<std::string, std::string> raw_llm_by_jp;
    std::map<std::string, std::string> expected_en_by_jp;
    for (std::size_t i = 0U; i < kMultiChunkInterval1Lines; ++i) {
        const std::string tag = std::to_string(i + 1U);
        std::string speaker = (i % 2U == 0U) ? "蒼井 遥" : "NARRATION";
        std::string jp;
        std::string lookup_key;
        std::string raw_en;
        std::string clean_en;
        if (i == 2U) {
            jp = "「%s、$str01のそばで$&もっと[r]<r=ちか>近</r>くに来て……」";
            lookup_key = "$str01のそばで";
            raw_en =
                "[Haruka Aoi] “%s, right beside $str01,\n"
                "   $& come [r]even closer to me across the quiet room in "
                "Tōkyō…♡”";
            clean_en =
                "\"%s, right beside $str01, $& come [r]even closer to me "
                "across the quiet room in Tokyo...\"";
        } else if (i == 4U) {
            jp = "蒼井 遥\r\n「指先まで熱くて、もう息がつけないほど震えているの……」";
            lookup_key = "指先まで熱くて";
            raw_en =
                "[Haruka Aoi]: “Every fingertip is burning so fiercely that I "
                "can barely catch my breath anymore, trembling against your "
                "chest in the dim light of Hoshimi Academy…”";
            clean_en =
                "\"Every fingertip is burning so fiercely that I can barely "
                "catch my breath anymore, trembling against your chest in the "
                "dim light of Hoshimi Academy...\"";
        } else if (i == 1U) {
            // Unquoted narration where local 12B model spuriously wraps the whole line in quotes.
            jp = "吐息が重なり合い、指先が震えた（" + tag + "）。";
            lookup_key = jp;
            raw_en =
                "[NARRATION] “Their breaths mingled and trembling fingers met (" +
                tag + ").”";
            clean_en =
                "Their breaths mingled and trembling fingers met (" + tag + ").";
        } else if (i == 3U) {
            // Unquoted narration containing legitimate multi-span internal quotes (must NOT strip).
            jp = "吐息が重なり合い、指先が震えた（" + tag + "）。";
            lookup_key = jp;
            raw_en =
                "\"Hold still,\" she murmured softly, \"just a little longer (" +
                tag + ").\"";
            clean_en =
                "\"Hold still,\" she murmured softly, \"just a little longer (" +
                tag + ").\"";
        } else if (i % 2U == 0U) {
            jp = "「んっ……そこが熱いよ（" + tag + "）」";
            lookup_key = jp;
            raw_en = "[Haruka Aoi] “Nngh… it feels hot there (" + tag + ").”";
            clean_en = "\"Nngh... it feels hot there (" + tag + ").\"";
        } else {
            jp = "吐息が重なり合い、指先が震えた（" + tag + "）。";
            lookup_key = jp;
            raw_en = "[NARRATION] Their breaths mingled and trembling fingers met (" +
                     tag + ").";
            clean_en = "Their breaths mingled and trembling fingers met (" + tag +
                       ").";
        }
        iv1.lines.push_back(
            {iv1.global_start + i, iv1.entry_index_start + i, speaker,
             "explicit_or_tagged", jp, ""});
        raw_llm_by_jp[lookup_key] = raw_en;
        expected_en_by_jp[jp] = clean_en;
    }

    // Interval 2: 4 lines in a second script with a different speaker (`高瀬 蓮`).
    FixtureInterval iv2;
    iv2.interval_index = 2U;
    iv2.filename = "h_scene_002_02_beta_ks_20-23.json";
    iv2.input_path = "/virtual/Novel/script_output/extracted_text.json";
    iv2.script_name = "02/beta.ks";
    iv2.global_start = 800U;
    iv2.entry_index_start = 20U;
    iv2.active_cue_lines = 4U;
    iv2.anchor_lines = 4U;
    iv2.cue_density = 1.0;
    for (std::size_t i = 0U; i < kMultiChunkInterval2Lines; ++i) {
        const std::string tag = std::to_string(i + 1U);
        const std::string jp = "「離さないで……（" + tag + "）」";
        const std::string raw_en =
            "Ren Takase: “Don’t let go… (" + tag + ")”";
        const std::string clean_en = "\"Don't let go... (" + tag + ")\"";
        iv2.lines.push_back(
            {iv2.global_start + i, iv2.entry_index_start + i, "高瀬 蓮",
             "erotic_vocal_or_sfx", jp, ""});
        raw_llm_by_jp[jp] = raw_en;
        expected_en_by_jp[jp] = clean_en;
    }

    const std::string src_iv1_no_bom = serialize_interval_json(iv1);
    const std::string src_iv1_raw = "\xEF\xBB\xBF" + src_iv1_no_bom;
    const std::string src_iv2_raw = serialize_interval_json(iv2);
    const std::string src_idx_raw =
        "\xEF\xBB\xBF" + serialize_source_index_json({iv1, iv2});

    store.put_file(intervals_dir / iv1.filename, src_iv1_raw);
    store.put_file(intervals_dir / iv2.filename, src_iv2_raw);
    store.put_file(intervals_dir / "index.json", src_idx_raw);

    transport.set_default_handler(
        [&](const LlmRequest& req, std::size_t /*call_idx*/) -> Result<LlmResponse> {
            // Inspect outbound `LlmRequest` + `/api/chat` wire JSON on EVERY call (`verifier-2` Gate 4).
            if (req.json_mode || !req.thinking_level.empty() ||
                req.thinking_budget != 0) {
                return Result<LlmResponse>::failure(
                    ErrorCode::InvalidArgument,
                    "IntervalTranslator must disable json_mode and Gemini thinking fields");
            }
            const bj::object wire_obj =
                bj::parse(build_ollama_chat_request("shisa-v2:12b", req))
                    .as_object();
            if (wire_obj.at("model").as_string() != "shisa-v2:12b" ||
                wire_obj.at("stream").as_bool()) {
                return Result<LlmResponse>::failure(
                    ErrorCode::InvalidArgument,
                    "outbound Ollama wire request had wrong model or stream flag");
            }
            const bj::array& wire_msgs = wire_obj.at("messages").as_array();
            if (wire_msgs.size() != 1U ||
                wire_msgs[0].as_object().at("role").as_string() != "user") {
                return Result<LlmResponse>::failure(
                    ErrorCode::InvalidArgument,
                    "expected folded single user message on Ollama wire request");
            }
            const std::string wire_prompt(
                wire_msgs[0].as_object().at("content").as_string());
            if (wire_prompt.find(req.user_prompt) == std::string::npos ||
                wire_prompt.find(req.system_prompt) == std::string::npos) {
                return Result<LlmResponse>::failure(
                    ErrorCode::InvalidArgument,
                    "outbound Ollama wire content dropped system_prompt or user_prompt");
            }

            const std::vector<std::string> requested =
                extract_requested_lines(req.user_prompt);
            std::string body;
            for (std::size_t i = 0U; i < requested.size(); ++i) {
                std::string matched_en;
                for (const auto& [jp_key, en_val] : raw_llm_by_jp) {
                    if (requested[i].find(jp_key) != std::string::npos) {
                        matched_en = en_val;
                        break;
                    }
                }
                if (matched_en.empty()) {
                    return Result<LlmResponse>::failure(
                        ErrorCode::InvalidArgument,
                        "unmatched prompt line: " + requested[i]);
                }
                body += std::to_string(i + 1U) + ". " + matched_en + "\n";
            }
            LlmResponse resp;
            resp.text = std::move(body);
            resp.finish_reason = "stop";
            resp.prompt_tokens = kMockPromptTokensPerCall;
            resp.output_tokens = kMockOutputTokensPerCall;
            return Result<LlmResponse>::success(resp);
        });

    IntervalTranslateOptions opts;
    opts.local_model = "hf.co/mradermacher/Shisa-v2:Q4_K_M";
    opts.auto_load_tone_guide = true;
    IntervalTranslatorDependencies deps{&transport, &store, &logs, nullptr};
    auto created = IntervalTranslator::create(opts, deps);
    ASSERT_TRUE(created.is_ok()) << created.error_message();
    IntervalTranslator translator = std::move(created).value();

    const Result<IntervalTranslationReport> run_res =
        translator.translate_intervals(intervals_dir);
    ASSERT_TRUE(run_res.is_ok()) << run_res.error_message();
    const IntervalTranslationReport& rep = run_res.value();

    EXPECT_EQ(rep.local_model, opts.local_model);
    EXPECT_EQ(rep.total_intervals, 2U);
    EXPECT_EQ(rep.intervals_translated, 2U);
    EXPECT_EQ(rep.total_lines, kMultiChunkTotalLines);
    EXPECT_EQ(rep.lines_translated, kMultiChunkTotalLines);
    EXPECT_EQ(rep.lines_failed, 0U);
    EXPECT_EQ(rep.token_usage.api_calls, kExpectedMultiChunkApiCalls);
    EXPECT_EQ(rep.token_usage.prompt_tokens,
              kMockPromptTokensPerCall *
                  static_cast<std::int64_t>(kExpectedMultiChunkApiCalls));
    EXPECT_EQ(rep.token_usage.output_tokens,
              kMockOutputTokensPerCall *
                  static_cast<std::int64_t>(kExpectedMultiChunkApiCalls));
    ASSERT_EQ(rep.intervals.size(), 2U);
    EXPECT_EQ(rep.intervals[0].filename, iv1.filename);
    EXPECT_EQ(rep.intervals[0].translated_lines, kMultiChunkInterval1Lines);
    EXPECT_EQ(rep.intervals[0].failed_lines, 0U);
    EXPECT_EQ(rep.intervals[0].api_calls, 2U);
    EXPECT_EQ(rep.intervals[1].filename, iv2.filename);
    EXPECT_EQ(rep.intervals[1].translated_lines, kMultiChunkInterval2Lines);
    EXPECT_EQ(rep.intervals[1].failed_lines, 0U);
    EXPECT_EQ(rep.intervals[1].api_calls, 1U);

    // Verify glossary auto-load & per-interval filtering + rolling EN context across chunks.
    ASSERT_EQ(transport.requests().size(), kExpectedMultiChunkApiCalls);
    EXPECT_NE(transport.requests()[0].system_prompt.find("Haruka Aoi"),
              std::string::npos);
    EXPECT_NE(transport.requests()[0].system_prompt.find("Hoshimi Academy"),
              std::string::npos);
    EXPECT_EQ(transport.requests()[0].system_prompt.find("Unused Relic"),
              std::string::npos);
    EXPECT_NE(transport.requests()[0].user_prompt.find("<context_before>"),
              std::string::npos);
    // Chunk 1 (`[0..12)`) includes `<context_after>` populated from upcoming
    // interval lines (`12..14`) plus `iv1.context_after`; Chunk 2 / final chunk
    // (`[12..15)`) carries rolling EN from Chunk 1 in `<context_before>` AND
    // non-empty `<context_after>` populated from `iv1.context_after`!
    EXPECT_NE(transport.requests()[0].system_prompt.find("<context_after>"),
              std::string::npos);
    EXPECT_NE(transport.requests()[0].user_prompt.find("<context_after>"),
              std::string::npos);
    EXPECT_NE(transport.requests()[0].user_prompt.find("</context_after>"),
              std::string::npos);
    EXPECT_NE(
        transport.requests()[0].user_prompt.find("吐息が重なり合い、指先が震えた（14）"),
        std::string::npos);
    EXPECT_NE(
        transport.requests()[0].user_prompt.find("窓の向こうで夜風が木々を揺らした"),
        std::string::npos);

    EXPECT_NE(transport.requests()[1].user_prompt.find("it feels hot there (11)"),
              std::string::npos);
    EXPECT_NE(transport.requests()[1].user_prompt.find("<context_after>"),
              std::string::npos);
    EXPECT_NE(transport.requests()[1].user_prompt.find("</context_after>"),
              std::string::npos);
    EXPECT_NE(
        transport.requests()[1].user_prompt.find("窓の向こうで夜風が木々を揺らした"),
        std::string::npos);
    EXPECT_NE(
        transport.requests()[1].user_prompt.find("もう少しだけ、このままで"),
        std::string::npos);

    // Interval 2 (`iv2.context_after` is empty and single 4-line chunk covers all
    // target lines) omits empty `<context_after>` cleanly, filters glossary to
    // Ren Takase, and excludes Haruka Aoi / Hoshimi Academy.
    EXPECT_EQ(transport.requests()[2].user_prompt.find("<context_after>"),
              std::string::npos);
    EXPECT_EQ(transport.requests()[2].user_prompt.find("</context_after>"),
              std::string::npos);
    EXPECT_NE(transport.requests()[2].system_prompt.find("Ren Takase"),
              std::string::npos);
    EXPECT_EQ(transport.requests()[2].system_prompt.find("Hoshimi Academy"),
              std::string::npos);

    // Verify exact serialized translated interval JSON schema and content.
    const std::filesystem::path out_dir =
        intervals_dir / std::string(kTranslatedIntervalsSubdir);
    const bj::object out_iv1 =
        bj::parse(store.raw_file(out_dir / iv1.filename)).as_object();
    EXPECT_EQ(out_iv1.at("interval_index").to_number<std::size_t>(), 1U);
    EXPECT_EQ(out_iv1.at("filename").as_string(), iv1.filename);
    EXPECT_EQ(out_iv1.at("input_path").as_string(), iv1.input_path);
    EXPECT_EQ(out_iv1.at("script_name").as_string(), iv1.script_name);
    EXPECT_EQ(out_iv1.at("global_start").to_number<std::size_t>(),
              iv1.global_start);
    EXPECT_EQ(out_iv1.at("global_end_exclusive").to_number<std::size_t>(),
              iv1.global_start + iv1.lines.size());
    EXPECT_EQ(out_iv1.at("entry_index_start").to_number<std::size_t>(),
              iv1.entry_index_start);
    EXPECT_EQ(out_iv1.at("entry_index_end_inclusive").to_number<std::size_t>(),
              iv1.entry_index_start + iv1.lines.size() - 1U);
    EXPECT_EQ(out_iv1.at("line_count").to_number<std::size_t>(),
              kMultiChunkInterval1Lines);
    EXPECT_EQ(out_iv1.at("translated_lines").to_number<std::size_t>(),
              kMultiChunkInterval1Lines);
    EXPECT_EQ(out_iv1.at("failed_lines").to_number<std::size_t>(), 0U);
    EXPECT_EQ(out_iv1.at("active_cue_lines").to_number<std::size_t>(),
              iv1.active_cue_lines);
    EXPECT_EQ(out_iv1.at("anchor_lines").to_number<std::size_t>(),
              iv1.anchor_lines);
    EXPECT_NEAR(out_iv1.at("cue_density").to_number<double>(), iv1.cue_density,
                kFloatTolerance);
    EXPECT_EQ(out_iv1.at("local_model").as_string(), opts.local_model);
    const bj::object src_iv1_doc = bj::parse(src_iv1_no_bom).as_object();
    EXPECT_EQ(out_iv1.at("context_before"), src_iv1_doc.at("context_before"));
    EXPECT_EQ(out_iv1.at("context_after"), src_iv1_doc.at("context_after"));

    const bj::array& out_lines1 = out_iv1.at("lines").as_array();
    ASSERT_EQ(out_lines1.size(), kMultiChunkInterval1Lines);
    for (std::size_t i = 0U; i < kMultiChunkInterval1Lines; ++i) {
        SCOPED_TRACE(i);
        const bj::object& row = out_lines1[i].as_object();
        EXPECT_EQ(row.at("global_index").to_number<std::size_t>(),
                  iv1.lines[i].global_index);
        EXPECT_EQ(row.at("entry_index").to_number<std::size_t>(),
                  iv1.lines[i].entry_index);
        EXPECT_EQ(row.at("speaker").as_string(), iv1.lines[i].speaker);
        EXPECT_EQ(row.at("jp").as_string(), iv1.lines[i].jp);
        const std::string actual_en(row.at("en").as_string());
        EXPECT_EQ(actual_en, expected_en_by_jp.at(iv1.lines[i].jp));
        EXPECT_FALSE(has_real_japanese(actual_en)) << actual_en;
        EXPECT_FALSE(has_cjk_or_fullwidth_punctuation(actual_en)) << actual_en;
        EXPECT_EQ(row.if_contains("translation_failed"), nullptr);
    }

    // Consumer filename parity: every non-index file in translated_intervals/ matches
    // `is_h_scene_interval_filename`.
    const auto emitted_files = store.list_regular_files(out_dir);
    ASSERT_EQ(emitted_files.size(), 3U);
    std::size_t interval_file_count = 0U;
    for (const auto& p : emitted_files) {
        const std::string fname = wide_to_utf8(p.filename().wstring());
        if (fname == "index.json") {
            continue;
        }
        EXPECT_TRUE(is_h_scene_interval_filename(fname)) << fname;
        ++interval_file_count;
    }
    EXPECT_EQ(interval_file_count, 2U);

    // Verify translated_intervals/index.json.
    const bj::object out_idx =
        bj::parse(store.raw_file(out_dir / "index.json")).as_object();
    EXPECT_EQ(out_idx.at("local_model").as_string(), opts.local_model);
    EXPECT_EQ(out_idx.at("total_intervals").to_number<std::size_t>(), 2U);
    EXPECT_EQ(out_idx.at("intervals_translated").to_number<std::size_t>(), 2U);
    EXPECT_EQ(out_idx.at("total_lines").to_number<std::size_t>(),
              kMultiChunkTotalLines);
    EXPECT_EQ(out_idx.at("lines_translated").to_number<std::size_t>(),
              kMultiChunkTotalLines);
    EXPECT_EQ(out_idx.at("lines_failed").to_number<std::size_t>(), 0U);
    EXPECT_EQ(out_idx.at("api_calls").to_number<std::size_t>(),
              kExpectedMultiChunkApiCalls);
    EXPECT_EQ(out_idx.at("prompt_tokens").to_number<std::int64_t>(),
              rep.token_usage.prompt_tokens);
    EXPECT_EQ(out_idx.at("output_tokens").to_number<std::int64_t>(),
              rep.token_usage.output_tokens);
    ASSERT_EQ(out_idx.at("intervals").as_array().size(), 2U);

    // Byte-for-byte source immutability and zero .tmp files.
    EXPECT_EQ(store.raw_file(intervals_dir / iv1.filename), src_iv1_raw);
    EXPECT_EQ(store.raw_file(intervals_dir / iv2.filename), src_iv2_raw);
    EXPECT_EQ(store.raw_file(intervals_dir / "index.json"), src_idx_raw);
    EXPECT_EQ(store.raw_file(tone_path), tone_md);
    EXPECT_FALSE(store.has_any_tmp_files());
}

TEST(IntervalTranslatorComponent,
     RecoversMidIntervalMismatchLeakAndBlockViaRetryAndBisectionAndAbortsOnFatalTransportError) {
    InMemoryFileStore store;
    ScriptedLlmTransport transport;
    CapturingLogSink logs;

    const std::filesystem::path intervals_dir("/virtual/BisectNovel/h_scenes");

    constexpr std::string_view kPoisonedJp =
        "秘裂から愛液が溢れ、蜜壺が震えた。";
    FixtureInterval iv1;
    iv1.interval_index = 1U;
    iv1.filename = "h_scene_001_bisect_ks_0-5.json";
    iv1.script_name = "bisect.ks";
    iv1.global_start = 0U;
    iv1.entry_index_start = 0U;
    iv1.lines = {
        {0U, 0U, "美咲", "explicit_or_tagged", "「んっ……そこは……」", ""},
        {1U, 1U, "NARRATION", "explicit_or_tagged", std::string(kPoisonedJp),
         "STALE_PRE_EXISTING_EN_SENTINEL"},
        {2U, 2U, "美咲", "explicit_or_tagged", "「はぁ……もっと……」", ""},
        {3U, 3U, "NARRATION", "explicit_or_tagged", "シーツが深く握りしめられた。", ""},
        {4U, 4U, "美咲", "explicit_or_tagged", "「名前を呼んで……」", ""},
        {5U, 5U, "NARRATION", "explicit_or_tagged", "静かな吐息が夜気に溶けた。", ""},
    };

    FixtureInterval iv2;
    iv2.interval_index = 2U;
    iv2.filename = "h_scene_002_after_ks_10-11.json";
    iv2.script_name = "after.ks";
    iv2.global_start = 50U;
    iv2.entry_index_start = 10U;
    iv2.lines = {
        {50U, 10U, "美咲", "explicit_or_tagged", "「まだドキドキしてる……」", ""},
        {51U, 11U, "NARRATION", "explicit_or_tagged", "穏やかな静寂が戻ってきた。", ""},
    };

    const std::map<std::string, std::string> clean_en_map{
        {"「んっ……そこは……」", "\"Nngh... right there...\""},
        {"「はぁ……もっと……」", "\"Haah... more...\""},
        {"シーツが深く握りしめられた。", "Her fingers clutched tightly at the sheets."},
        {"「名前を呼んで……」", "\"Call my name...\""},
        {"静かな吐息が夜気に溶けた。", "A quiet sigh melted into the night air."},
        {"「まだドキドキしてる……」", "\"My heart is still pounding...\""},
        {"穏やかな静寂が戻ってきた。", "A gentle calm returned to the room."},
    };

    const std::string src_iv1_raw = serialize_interval_json(iv1);
    const std::string src_iv2_raw = serialize_interval_json(iv2);
    const std::string src_idx_raw = serialize_source_index_json({iv1, iv2});
    store.put_file(intervals_dir / iv1.filename, src_iv1_raw);
    store.put_file(intervals_dir / iv2.filename, src_iv2_raw);
    store.put_file(intervals_dir / "index.json", src_idx_raw);

    std::size_t chunk1_size4_attempts = 0U;
    std::size_t chunk2_blocked_attempts = 0U;
    bool observed_size2_bisect = false;
    bool observed_size1_bisect = false;

    transport.set_default_handler(
        [&](const LlmRequest& req, std::size_t /*call_idx*/) -> Result<LlmResponse> {
            // Inspect outbound `LlmRequest` + `/api/chat` wire JSON on EVERY call (`verifier-2` Gate 4).
            if (req.json_mode || !req.thinking_level.empty() ||
                req.thinking_budget != 0) {
                return Result<LlmResponse>::failure(
                    ErrorCode::InvalidArgument,
                    "IntervalTranslator must disable json_mode and Gemini thinking fields");
            }
            const bj::object wire_obj =
                bj::parse(build_ollama_chat_request("shisa-v2:12b", req))
                    .as_object();
            if (wire_obj.at("model").as_string() != "shisa-v2:12b" ||
                wire_obj.at("stream").as_bool()) {
                return Result<LlmResponse>::failure(
                    ErrorCode::InvalidArgument,
                    "outbound Ollama wire request had wrong model or stream flag");
            }
            const bj::array& wire_msgs = wire_obj.at("messages").as_array();
            if (wire_msgs.size() != 1U ||
                wire_msgs[0].as_object().at("role").as_string() != "user") {
                return Result<LlmResponse>::failure(
                    ErrorCode::InvalidArgument,
                    "expected folded single user message on Ollama wire request");
            }
            const std::string wire_prompt(
                wire_msgs[0].as_object().at("content").as_string());
            if (wire_prompt.find(req.user_prompt) == std::string::npos ||
                wire_prompt.find(req.system_prompt) == std::string::npos) {
                return Result<LlmResponse>::failure(
                    ErrorCode::InvalidArgument,
                    "outbound Ollama wire content dropped system_prompt or user_prompt");
            }

            const std::vector<std::string> requested =
                extract_requested_lines(req.user_prompt);
            LlmResponse resp;
            resp.finish_reason = "stop";
            resp.prompt_tokens = kMockPromptTokensPerCall;
            resp.output_tokens = kMockOutputTokensPerCall;

            const bool contains_poisoned = std::any_of(
                requested.begin(), requested.end(), [&](const std::string& line) {
                    return line.find(kPoisonedJp) != std::string::npos;
                });

            if (requested.size() == kBisectChunkSize) {
                ++chunk1_size4_attempts;
                if (chunk1_size4_attempts == 1U) {
                    // Attempt 1: count mismatch (returns 3 lines instead of 4).
                    resp.text = "1. \"Nngh...\"\n2. \"Leaked.\"\n3. \"Short.\"\n";
                    return Result<LlmResponse>::success(resp);
                }
                // Retry 1: leaked kanji on line 2 forces recursive bisection 4 -> 2 + 2.
                resp.text =
                    "1. \"Nngh... right there...\"\n"
                    "2. Fluids spilled from her 蜜壺.\n"
                    "3. \"Haah... more...\"\n"
                    "4. Her fingers clutched tightly at the sheets.\n";
                return Result<LlmResponse>::success(resp);
            }

            if (requested.size() == 2U && contains_poisoned) {
                observed_size2_bisect = true;
                // Left half [0..1] still leaks kanji on line 2 -> bisects 2 -> 1 + 1.
                resp.text =
                    "1. \"Nngh... right there...\"\n"
                    "2. Still leaking 蜜壺.\n";
                return Result<LlmResponse>::success(resp);
            }

            if (requested.size() == 1U) {
                observed_size1_bisect = true;
                if (contains_poisoned) {
                    // Unrecoverable 1-line leaf -> records translation_failed=true.
                    resp.text = "1. Permanent kanji leak 蜜壺.\n";
                    return Result<LlmResponse>::success(resp);
                }
            }

            // Chunk 2 ([4..5]): first call simulates content_blocked -> recovered on retry.
            const bool is_chunk2 = std::any_of(
                requested.begin(), requested.end(), [](const std::string& line) {
                    return line.find("名前を呼んで") != std::string::npos;
                });
            if (is_chunk2 && chunk2_blocked_attempts == 0U) {
                ++chunk2_blocked_attempts;
                resp.text.clear();
                resp.finish_reason = "SAFETY";
                resp.content_blocked = true;
                return Result<LlmResponse>::success(resp);
            }

            std::string body;
            for (std::size_t i = 0U; i < requested.size(); ++i) {
                std::string matched_en;
                for (const auto& [jp_key, en_val] : clean_en_map) {
                    if (requested[i].find(jp_key) != std::string::npos) {
                        matched_en = en_val;
                        break;
                    }
                }
                if (matched_en.empty()) {
                    return Result<LlmResponse>::failure(
                        ErrorCode::InvalidArgument,
                        "unexpected line: " + requested[i]);
                }
                body += std::to_string(i + 1U) + ". " + matched_en + "\n";
            }
            resp.text = std::move(body);
            return Result<LlmResponse>::success(resp);
        });

    IntervalTranslateOptions opts;
    opts.local_model = "shisa-v2:12b";
    opts.chunk_size = kBisectChunkSize;
    opts.max_chunk_retries = kBisectMaxRetries;
    opts.auto_load_tone_guide = false;
    IntervalTranslatorDependencies deps{&transport, &store, &logs, nullptr};
    auto created = IntervalTranslator::create(opts, deps);
    ASSERT_TRUE(created.is_ok()) << created.error_message();
    IntervalTranslator translator = std::move(created).value();

    const Result<IntervalTranslationReport> run_res =
        translator.translate_intervals(intervals_dir);
    ASSERT_TRUE(run_res.is_ok()) << run_res.error_message();
    const IntervalTranslationReport& rep = run_res.value();

    EXPECT_TRUE(observed_size2_bisect);
    EXPECT_TRUE(observed_size1_bisect);
    EXPECT_EQ(rep.total_intervals, 2U);
    EXPECT_EQ(rep.intervals_translated, 2U);
    EXPECT_EQ(rep.total_lines, kBisectInterval1Lines + kBisectInterval2Lines);
    EXPECT_EQ(rep.lines_translated,
              (kBisectInterval1Lines - 1U) + kBisectInterval2Lines);
    EXPECT_EQ(rep.lines_failed, 1U);

    const std::filesystem::path out_dir =
        intervals_dir / std::string(kTranslatedIntervalsSubdir);
    const bj::object out_iv1 =
        bj::parse(store.raw_file(out_dir / iv1.filename)).as_object();
    EXPECT_EQ(out_iv1.at("translated_lines").to_number<std::size_t>(),
              kBisectInterval1Lines - 1U);
    EXPECT_EQ(out_iv1.at("failed_lines").to_number<std::size_t>(), 1U);

    const bj::array& lines1 = out_iv1.at("lines").as_array();
    ASSERT_EQ(lines1.size(), kBisectInterval1Lines);
    EXPECT_EQ(lines1[0].as_object().at("en").as_string(),
              clean_en_map.at(iv1.lines[0].jp));
    EXPECT_EQ(lines1[0].as_object().if_contains("translation_failed"), nullptr);
    EXPECT_EQ(lines1[1].as_object().at("en").as_string(), "");
    ASSERT_NE(lines1[1].as_object().if_contains("translation_failed"), nullptr);
    EXPECT_TRUE(lines1[1].as_object().at("translation_failed").as_bool());
    for (std::size_t i = 2U; i < kBisectInterval1Lines; ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(lines1[i].as_object().at("en").as_string(),
                  clean_en_map.at(iv1.lines[i].jp));
        EXPECT_EQ(lines1[i].as_object().if_contains("translation_failed"),
                  nullptr);
    }

    // Stale pre-existing `en` on failed line #2 must NEVER leak into `<context_before>`
    // OR `<context_after>`, whileChunk 1 and bisected sub-chunks receive upcoming
    // JP lines inside `<context_after>`.
    ASSERT_FALSE(transport.requests().empty());
    EXPECT_NE(transport.requests()[0].user_prompt.find("<context_after>"),
              std::string::npos);
    EXPECT_NE(transport.requests()[0].user_prompt.find("名前を呼んで"),
              std::string::npos);
    for (const auto& sent_req : transport.requests()) {
        EXPECT_FALSE(sent_req.system_prompt.empty());
        EXPECT_EQ(sent_req.user_prompt.find("STALE_PRE_EXISTING_EN_SENTINEL"),
                  std::string::npos)
            << sent_req.user_prompt;
    }

    // Interval 2 succeeded cleanly after Interval 1's bisection + leaf failure.
    const bj::object out_iv2 =
        bj::parse(store.raw_file(out_dir / iv2.filename)).as_object();
    EXPECT_EQ(out_iv2.at("translated_lines").to_number<std::size_t>(),
              kBisectInterval2Lines);
    EXPECT_EQ(out_iv2.at("failed_lines").to_number<std::size_t>(), 0U);
    EXPECT_EQ(store.raw_file(intervals_dir / iv1.filename), src_iv1_raw);
    EXPECT_EQ(store.raw_file(intervals_dir / iv2.filename), src_iv2_raw);
    EXPECT_FALSE(store.has_any_tmp_files());

    // With transport retries disabled, a transport error aborts immediately on
    // attempt 1 without sleeping or silently marking lines failed.
    ScriptedLlmTransport failing_transport;
    FakeClock fail_clock;
    failing_transport.enqueue_error(ErrorCode::NetworkError,
                                    "local ollama socket closed");
    IntervalTranslateOptions fail_opts = opts;
    fail_opts.max_transport_retries = 0U;
    IntervalTranslatorDependencies fail_deps{&failing_transport, &store, &logs,
                                             nullptr, &fail_clock};
    auto fail_created = IntervalTranslator::create(fail_opts, fail_deps);
    ASSERT_TRUE(fail_created.is_ok());
    const Result<IntervalTranslationReport> fatal_res =
        fail_created.value().translate_intervals(intervals_dir);
    ASSERT_FALSE(fatal_res.is_ok());
    EXPECT_EQ(fatal_res.error_code(), ErrorCode::NetworkError);
    EXPECT_EQ(failing_transport.requests().size(), 1U);
    EXPECT_TRUE(fail_clock.sleeps().empty());
}

TEST(IntervalTranslatorComponent,
     OverwriteIdempotenceWithoutIndexAndMidBatchWriteFaultAtomicity) {
    // 1. Discovery without index.json (ignores unrelated files and existing translated_intervals/)
    //    and clean overwrite idempotence across two runs.
    InMemoryFileStore store;
    CapturingLogSink logs;
    const std::filesystem::path intervals_dir("/virtual/IdempotentNovel/h_scenes");

    FixtureInterval iv1;
    iv1.interval_index = 1U;
    iv1.filename = "h_scene_001_first_ks_0-1.json";
    iv1.script_name = "first.ks";
    iv1.global_start = 0U;
    iv1.entry_index_start = 0U;
    iv1.lines = {
        {0U, 0U, "美咲", "explicit_or_tagged", "「あぁっ……！」", ""},
        {1U, 1U, "NARRATION", "explicit_or_tagged", "熱い息が耳元を掠めた。", ""},
    };

    FixtureInterval iv2;
    iv2.interval_index = 2U;
    iv2.filename = "h_scene_002_second_ks_5-6.json";
    iv2.script_name = "second.ks";
    iv2.global_start = 10U;
    iv2.entry_index_start = 5U;
    iv2.lines = {
        {10U, 5U, "美咲", "explicit_or_tagged", "「もう少しだけ……」", ""},
        {11U, 6U, "NARRATION", "explicit_or_tagged", "指先がそっと絡み合った。", ""},
    };

    const std::string src_iv1_raw = serialize_interval_json(iv1);
    const std::string src_iv2_raw = serialize_interval_json(iv2);
    store.put_file(intervals_dir / iv1.filename, src_iv1_raw);
    store.put_file(intervals_dir / iv2.filename, src_iv2_raw);
    store.put_file(intervals_dir / "notes.json", "{\"ignore\":true}\n");
    // Disk TONE_OF_NOVEL.md contains a decoy mapping that explicit `deps.glossary` must override.
    store.put_file("/virtual/IdempotentNovel/TONE_OF_NOVEL.md",
                   "# Tone\n| 美咲 | DiskDecoyMisaki |\n");

    ToneGlossary explicit_glossary;
    explicit_glossary.add_term("美咲", "ExplicitMisaki", true);

    ScriptedLlmTransport last_transport;
    auto run_pass = [&](std::string_view model_name,
                        std::string_view prefix) -> Result<IntervalTranslationReport> {
        last_transport.clear_requests();
        last_transport.set_default_handler(
            [prefix](const LlmRequest& req, std::size_t) -> Result<LlmResponse> {
                const std::vector<std::string> requested =
                    extract_requested_lines(req.user_prompt);
                std::string body;
                for (std::size_t i = 0U; i < requested.size(); ++i) {
                    body += std::to_string(i + 1U) + ". " +
                            std::string(prefix) + " line " +
                            std::to_string(i + 1U) + ".\n";
                }
                LlmResponse resp;
                resp.text = std::move(body);
                resp.finish_reason = "stop";
                return Result<LlmResponse>::success(resp);
            });
        IntervalTranslateOptions opts;
        opts.local_model = std::string(model_name);
        opts.auto_load_tone_guide = true;
        IntervalTranslatorDependencies deps{&last_transport, &store, &logs,
                                            &explicit_glossary};
        auto created = IntervalTranslator::create(opts, deps);
        if (!created.is_ok()) {
            return Result<IntervalTranslationReport>::failure(created.status());
        }
        return created.value().translate_intervals(intervals_dir);
    };

    const Result<IntervalTranslationReport> pass1 = run_pass("model-v1", "Pass1");
    ASSERT_TRUE(pass1.is_ok()) << pass1.error_message();
    EXPECT_EQ(pass1.value().total_intervals, 2U);
    ASSERT_GE(last_transport.requests().size(), 1U);
    EXPECT_NE(last_transport.requests()[0].system_prompt.find("ExplicitMisaki"),
              std::string::npos);
    EXPECT_EQ(last_transport.requests()[0].system_prompt.find("DiskDecoyMisaki"),
              std::string::npos);

    // Pass 2 re-runs while translated_intervals/ already exists: must overwrite cleanly
    // without recursing into translated_intervals/ or modifying source files.
    const Result<IntervalTranslationReport> pass2 = run_pass("model-v2", "Pass2");
    ASSERT_TRUE(pass2.is_ok()) << pass2.error_message();
    EXPECT_EQ(pass2.value().total_intervals, 2U);
    EXPECT_EQ(pass2.value().intervals_translated, 2U);
    EXPECT_EQ(pass2.value().local_model, "model-v2");

    const std::filesystem::path out_dir =
        intervals_dir / std::string(kTranslatedIntervalsSubdir);
    const bj::object p2_iv1 =
        bj::parse(store.raw_file(out_dir / iv1.filename)).as_object();
    EXPECT_EQ(p2_iv1.at("local_model").as_string(), "model-v2");
    ASSERT_EQ(p2_iv1.at("lines").as_array().size(), 2U);
    EXPECT_EQ(p2_iv1.at("lines").as_array()[0].as_object().at("en").as_string(),
              "Pass2 line 1.");
    const bj::object p2_idx =
        bj::parse(store.raw_file(out_dir / "index.json")).as_object();
    EXPECT_EQ(p2_idx.at("local_model").as_string(), "model-v2");
    EXPECT_EQ(p2_idx.at("intervals").as_array().size(), 2U);
    EXPECT_EQ(store.raw_file(intervals_dir / iv1.filename), src_iv1_raw);
    EXPECT_EQ(store.raw_file(intervals_dir / iv2.filename), src_iv2_raw);
    EXPECT_FALSE(store.has_any_tmp_files());

    // 2. Mid-batch write-fault atomicity on real RAII disk sandbox via FaultInjectingFileStore:
    //    write #2 (interval #2) faults -> returns IoError immediately, preserves committed
    //    interval #1 cleanly, does NOT write interval #2 or index.json, leaves 0 .tmp files,
    //    and leaves source files byte-for-byte unmodified.
    TempSandbox sandbox("ct_interval_write_fault");
    const std::filesystem::path disk_dir = sandbox.path() / "h_scenes";
    const std::string src_idx_raw = serialize_source_index_json({iv1, iv2});
    sandbox.write_bytes("h_scenes/" + iv1.filename, src_iv1_raw);
    sandbox.write_bytes("h_scenes/" + iv2.filename, src_iv2_raw);
    sandbox.write_bytes("h_scenes/index.json", src_idx_raw);

    FaultInjectingFileStore disk_store;
    disk_store.fail_on_write_attempt(2U);

    ScriptedLlmTransport disk_transport;
    disk_transport.set_default_handler(
        [](const LlmRequest& req, std::size_t) -> Result<LlmResponse> {
            const std::vector<std::string> requested =
                extract_requested_lines(req.user_prompt);
            std::string body;
            for (std::size_t i = 0U; i < requested.size(); ++i) {
                body += std::to_string(i + 1U) + ". Committed line " +
                        std::to_string(i + 1U) + ".\n";
            }
            LlmResponse resp;
            resp.text = std::move(body);
            resp.finish_reason = "stop";
            return Result<LlmResponse>::success(resp);
        });

    IntervalTranslateOptions fault_opts;
    fault_opts.local_model = "shisa-v2:12b";
    fault_opts.auto_load_tone_guide = false;
    IntervalTranslatorDependencies fault_deps{&disk_transport, &disk_store, &logs,
                                              nullptr};
    auto fault_created = IntervalTranslator::create(fault_opts, fault_deps);
    ASSERT_TRUE(fault_created.is_ok()) << fault_created.error_message();

    const Result<IntervalTranslationReport> fault_res =
        fault_created.value().translate_intervals(disk_dir);
    ASSERT_FALSE(fault_res.is_ok());
    EXPECT_EQ(fault_res.error_code(), ErrorCode::IoError);

    const std::filesystem::path disk_out =
        disk_dir / std::string(kTranslatedIntervalsSubdir);
    ASSERT_TRUE(std::filesystem::exists(disk_out / iv1.filename));
    EXPECT_FALSE(std::filesystem::exists(disk_out / iv2.filename));
    EXPECT_FALSE(std::filesystem::exists(disk_out / "index.json"));

    const bj::object preserved_iv1 =
        bj::parse(TempSandbox::read_bytes(disk_out / iv1.filename)).as_object();
    ASSERT_EQ(preserved_iv1.at("lines").as_array().size(), 2U);
    EXPECT_EQ(
        preserved_iv1.at("lines").as_array()[0].as_object().at("en").as_string(),
        "Committed line 1.");

    EXPECT_EQ(TempSandbox::read_bytes(disk_dir / iv1.filename), src_iv1_raw);
    EXPECT_EQ(TempSandbox::read_bytes(disk_dir / iv2.filename), src_iv2_raw);
    EXPECT_EQ(TempSandbox::read_bytes(disk_dir / "index.json"), src_idx_raw);
    EXPECT_FALSE(has_disk_tmp_files(sandbox.path()));
}

TEST(IntervalTranslatorComponent,
     RetriesTransientTransportErrorsAndRecoversAcrossMultiIntervalRun) {
    InMemoryFileStore store;
    ScriptedLlmTransport transport;
    CapturingLogSink logs;
    FakeClock clock;

    const std::filesystem::path intervals_dir("/virtual/RetryRecover/h_scenes");

    FixtureInterval iv1;
    iv1.interval_index = 1U;
    iv1.filename = "h_scene_001_retry_a_ks_0-1.json";
    iv1.script_name = "retry_a.ks";
    iv1.global_start = 10U;
    iv1.entry_index_start = 0U;
    iv1.lines = {
        {10U, 0U, "美咲", "explicit_or_tagged", "「んっ……そこはだめだよ……」", ""},
        {11U, 1U, "NARRATION", "explicit_or_tagged", "熱い吐息が首筋を撫でた。", ""},
    };

    FixtureInterval iv2;
    iv2.interval_index = 2U;
    iv2.filename = "h_scene_002_retry_b_ks_20-21.json";
    iv2.script_name = "retry_b.ks";
    iv2.global_start = 40U;
    iv2.entry_index_start = 20U;
    iv2.lines = {
        {40U, 20U, "美咲", "explicit_or_tagged", "「もう少しだけ、そばにいて……」", ""},
        {41U, 21U, "NARRATION", "explicit_or_tagged", "指先がシーツを強く掴んだ。", ""},
    };

    const std::string src_iv1_raw = serialize_interval_json(iv1);
    const std::string src_iv2_raw = serialize_interval_json(iv2);
    const std::string src_idx_raw = serialize_source_index_json({iv1, iv2});
    store.put_file(intervals_dir / iv1.filename, src_iv1_raw);
    store.put_file(intervals_dir / iv2.filename, src_iv2_raw);
    store.put_file(intervals_dir / "index.json", src_idx_raw);

    auto make_ok_response = [](std::string text,
                               std::string_view expected_jp_snippet) {
        return [body = std::move(text),
                snippet = std::string(expected_jp_snippet)](
                   const LlmRequest& req, std::size_t) {
            if (req.system_prompt.empty() ||
                req.user_prompt.find(snippet) == std::string::npos) {
                return Result<LlmResponse>::failure(
                    ErrorCode::InvalidArgument,
                    "outbound interval request missing system_prompt or expected JP");
            }
            LlmResponse resp;
            resp.text = body;
            resp.finish_reason = "stop";
            resp.prompt_tokens = kMockPromptTokensPerCall;
            resp.output_tokens = kMockOutputTokensPerCall;
            return Result<LlmResponse>::success(resp);
        };
    };

    // Interval 1: fails 3 transient attempts (NetworkError, HttpError 500,
    // CorruptJson) and recovers on attempt 4 (the final retry attempt).
    transport.enqueue_error(ErrorCode::NetworkError,
                            "local ollama socket reset");
    transport.enqueue_error(ErrorCode::HttpError,
                            "ollama runner crashed",
                            kHttpStatusInternalServerError);
    transport.enqueue_error(ErrorCode::CorruptJson,
                            "truncated ollama response json");
    transport.enqueue_handler(make_ok_response(
        "1. \"Nngh... not right there...\"\n"
        "2. Warm breath brushed across her neck.\n",
        "そこはだめだよ"));

    // Interval 2: fails once with RateLimited (HTTP 429) and recovers on attempt 2.
    transport.enqueue_error(ErrorCode::RateLimited,
                            "local queue busy",
                            kHttpStatusTooManyRequests);
    transport.enqueue_handler(make_ok_response(
        "1. \"Stay beside me just a little longer...\"\n"
        "2. Her fingertips gripped the sheets tightly.\n",
        "もう少しだけ、そばにいて"));

    IntervalTranslateOptions opts;
    opts.local_model = "shisa-v2:12b";
    opts.max_transport_retries = kDefaultIntervalMaxTransportRetries;
    opts.transport_retry_delay_ms = kRecoveryRetryDelayMs;
    opts.auto_load_tone_guide = false;
    IntervalTranslatorDependencies deps{&transport, &store, &logs, nullptr,
                                        &clock};
    auto created = IntervalTranslator::create(opts, deps);
    ASSERT_TRUE(created.is_ok()) << created.error_message();

    const Result<IntervalTranslationReport> run_res =
        created.value().translate_intervals(intervals_dir);
    ASSERT_TRUE(run_res.is_ok()) << run_res.error_message();
    const IntervalTranslationReport& rep = run_res.value();

    EXPECT_EQ(rep.total_intervals, 2U);
    EXPECT_EQ(rep.intervals_translated, 2U);
    EXPECT_EQ(rep.total_lines, 4U);
    EXPECT_EQ(rep.lines_translated, 4U);
    EXPECT_EQ(rep.lines_failed, 0U);
    EXPECT_EQ(rep.token_usage.api_calls, 2U);
    EXPECT_EQ(rep.token_usage.prompt_tokens, kMockPromptTokensPerCall * 2);
    EXPECT_EQ(rep.token_usage.output_tokens, kMockOutputTokensPerCall * 2);

    // 4 attempts on interval 1 + 2 attempts on interval 2 = 6 transport calls.
    EXPECT_EQ(transport.requests().size(), 6U);

    // 3 sleeps on interval 1 + 1 sleep on interval 2 = 4 exact sleeps.
    ASSERT_EQ(clock.sleeps().size(), 4U);
    for (std::size_t i = 0U; i < clock.sleeps().size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(clock.sleeps()[i],
                  std::chrono::milliseconds(kRecoveryRetryDelayMs));
    }

    // 4 WARN log messages with filename, attempt counter, error code, HTTP status, and detail.
    ASSERT_EQ(logs.warns().size(), 4U);
    EXPECT_NE(logs.warns()[0].find(iv1.filename), std::string::npos);
    EXPECT_NE(logs.warns()[0].find("1/4"), std::string::npos);
    EXPECT_NE(logs.warns()[0].find("network_error"), std::string::npos);
    EXPECT_NE(logs.warns()[0].find("local ollama socket reset"),
              std::string::npos);

    EXPECT_NE(logs.warns()[1].find(iv1.filename), std::string::npos);
    EXPECT_NE(logs.warns()[1].find("2/4"), std::string::npos);
    EXPECT_NE(logs.warns()[1].find("http_error"), std::string::npos);
    EXPECT_NE(logs.warns()[1].find("500"), std::string::npos);
    EXPECT_NE(logs.warns()[1].find("ollama runner crashed"), std::string::npos);

    EXPECT_NE(logs.warns()[2].find(iv1.filename), std::string::npos);
    EXPECT_NE(logs.warns()[2].find("3/4"), std::string::npos);
    EXPECT_NE(logs.warns()[2].find("corrupt_json"), std::string::npos);
    EXPECT_NE(logs.warns()[2].find("truncated ollama response json"),
              std::string::npos);

    EXPECT_NE(logs.warns()[3].find(iv2.filename), std::string::npos);
    EXPECT_NE(logs.warns()[3].find("1/4"), std::string::npos);
    EXPECT_NE(logs.warns()[3].find("rate_limited"), std::string::npos);
    EXPECT_NE(logs.warns()[3].find("429"), std::string::npos);
    EXPECT_NE(logs.warns()[3].find("local queue busy"), std::string::npos);

    // Verify exact translated interval files + index.json + source immutability.
    const std::filesystem::path out_dir =
        intervals_dir / std::string(kTranslatedIntervalsSubdir);
    ASSERT_TRUE(store.exists(out_dir / iv1.filename));
    ASSERT_TRUE(store.exists(out_dir / iv2.filename));
    ASSERT_TRUE(store.exists(out_dir / "index.json"));

    const bj::object out_iv1 =
        bj::parse(store.raw_file(out_dir / iv1.filename)).as_object();
    const bj::array& lines1 = out_iv1.at("lines").as_array();
    ASSERT_EQ(lines1.size(), 2U);
    EXPECT_EQ(lines1[0].as_object().at("en").as_string(),
              "\"Nngh... not right there...\"");
    EXPECT_EQ(lines1[1].as_object().at("en").as_string(),
              "Warm breath brushed across her neck.");

    const bj::object out_iv2 =
        bj::parse(store.raw_file(out_dir / iv2.filename)).as_object();
    const bj::array& lines2 = out_iv2.at("lines").as_array();
    ASSERT_EQ(lines2.size(), 2U);
    EXPECT_EQ(lines2[0].as_object().at("en").as_string(),
              "\"Stay beside me just a little longer...\"");
    EXPECT_EQ(lines2[1].as_object().at("en").as_string(),
              "Her fingertips gripped the sheets tightly.");

    const bj::object out_idx =
        bj::parse(store.raw_file(out_dir / "index.json")).as_object();
    EXPECT_EQ(out_idx.at("intervals_translated").to_number<std::size_t>(), 2U);
    EXPECT_EQ(out_idx.at("lines_translated").to_number<std::size_t>(), 4U);
    EXPECT_EQ(out_idx.at("lines_failed").to_number<std::size_t>(), 0U);
    EXPECT_EQ(store.raw_file(intervals_dir / iv1.filename), src_iv1_raw);
    EXPECT_EQ(store.raw_file(intervals_dir / iv2.filename), src_iv2_raw);
    EXPECT_EQ(store.raw_file(intervals_dir / "index.json"), src_idx_raw);
    EXPECT_FALSE(store.has_any_tmp_files());

    // Zero-delay retries (`transport_retry_delay_ms = 0`) retry without calling sleep_for.
    ScriptedLlmTransport zero_delay_transport;
    CapturingLogSink zero_delay_logs;
    FakeClock zero_delay_clock;
    zero_delay_transport.enqueue_error(ErrorCode::HttpError,
                                       "request timeout",
                                       kHttpStatusRequestTimeout);
    zero_delay_transport.enqueue_handler(make_ok_response(
        "1. \"Nngh... not right there...\"\n"
        "2. Warm breath brushed across her neck.\n",
        "そこはだめだよ"));
    zero_delay_transport.enqueue_handler(make_ok_response(
        "1. \"Stay beside me just a little longer...\"\n"
        "2. Her fingertips gripped the sheets tightly.\n",
        "もう少しだけ、そばにいて"));

    IntervalTranslateOptions zero_delay_opts = opts;
    zero_delay_opts.max_transport_retries = kExhaustMaxTransportRetries;
    zero_delay_opts.transport_retry_delay_ms = 0;
    IntervalTranslatorDependencies zero_delay_deps{
        &zero_delay_transport, &store, &zero_delay_logs, nullptr,
        &zero_delay_clock};
    auto zero_delay_created =
        IntervalTranslator::create(zero_delay_opts, zero_delay_deps);
    ASSERT_TRUE(zero_delay_created.is_ok()) << zero_delay_created.error_message();
    const Result<IntervalTranslationReport> zero_delay_res =
        zero_delay_created.value().translate_intervals(intervals_dir);
    ASSERT_TRUE(zero_delay_res.is_ok()) << zero_delay_res.error_message();
    EXPECT_EQ(zero_delay_transport.requests().size(), 3U);
    EXPECT_TRUE(zero_delay_clock.sleeps().empty());
    ASSERT_EQ(zero_delay_logs.warns().size(), 1U);
    EXPECT_NE(zero_delay_logs.warns()[0].find("408"), std::string::npos);
}

TEST(IntervalTranslatorComponent,
     ExhaustsTransportRetriesPreservesPriorIntervalsAndFailsFastOnNonRetryableOrZeroRetries) {
    FixtureInterval iv1;
    iv1.interval_index = 1U;
    iv1.filename = "h_scene_001_first_ks_0-1.json";
    iv1.script_name = "first.ks";
    iv1.global_start = 0U;
    iv1.entry_index_start = 0U;
    iv1.lines = {
        {0U, 0U, "美咲", "explicit_or_tagged", "「あっ……そのまま動かないで……」", ""},
        {1U, 1U, "NARRATION", "explicit_or_tagged", "柔らかな吐息が静かに重なった。", ""},
    };

    FixtureInterval iv2;
    iv2.interval_index = 2U;
    iv2.filename = "h_scene_002_second_ks_10-11.json";
    iv2.script_name = "second.ks";
    iv2.global_start = 10U;
    iv2.entry_index_start = 10U;
    iv2.lines = {
        {10U, 10U, "美咲", "explicit_or_tagged", "「まだ震えが止まらないよ……」", ""},
        {11U, 11U, "NARRATION", "explicit_or_tagged", "夜の静けさが部屋を満たした。", ""},
    };

    const std::string src_iv1_raw = serialize_interval_json(iv1);
    const std::string src_iv2_raw = serialize_interval_json(iv2);
    const std::string src_idx_raw = serialize_source_index_json({iv1, iv2});

    // 1. Persistent transient failure on interval #2 exhausts `1 + max_transport_retries`
    //    attempts on a real RAII disk sandbox: returns exact last Status, preserves
    //    committed interval #1, skips interval #2 and index.json, and leaves 0 .tmp files.
    {
        TempSandbox sandbox("ct_interval_retry_exhaust");
        const std::filesystem::path disk_dir = sandbox.path() / "h_scenes";
        sandbox.write_bytes("h_scenes/" + iv1.filename, src_iv1_raw);
        sandbox.write_bytes("h_scenes/" + iv2.filename, src_iv2_raw);
        sandbox.write_bytes("h_scenes/index.json", src_idx_raw);

        DiskFileStore disk_store;
        ScriptedLlmTransport transport;
        CapturingLogSink logs;
        FakeClock clock;

        transport.enqueue_handler(
            [](const LlmRequest& req, std::size_t) -> Result<LlmResponse> {
                if (req.system_prompt.empty() ||
                    req.user_prompt.find("そのまま動かないで") ==
                        std::string::npos) {
                    return Result<LlmResponse>::failure(
                        ErrorCode::InvalidArgument,
                        "interval #1 request missing expected prompt content");
                }
                LlmResponse resp;
                resp.text =
                    "1. \"Ah... stay still just like that...\"\n"
                    "2. Soft breaths overlapped in the quiet.\n";
                resp.finish_reason = "stop";
                return Result<LlmResponse>::success(resp);
            });
        transport.enqueue_error(ErrorCode::NetworkError, "socket reset");
        transport.enqueue_error(ErrorCode::HttpError,
                                "bad gateway",
                                kHttpStatusBadGateway);
        transport.enqueue_error(ErrorCode::HttpError,
                                "ollama runner unavailable",
                                kHttpStatusServiceUnavailable);

        IntervalTranslateOptions opts;
        opts.local_model = "shisa-v2:12b";
        opts.max_transport_retries = kExhaustMaxTransportRetries;
        opts.transport_retry_delay_ms = kExhaustRetryDelayMs;
        opts.auto_load_tone_guide = false;
        IntervalTranslatorDependencies deps{&transport, &disk_store, &logs,
                                            nullptr, &clock};
        auto created = IntervalTranslator::create(opts, deps);
        ASSERT_TRUE(created.is_ok()) << created.error_message();

        const Result<IntervalTranslationReport> res =
            created.value().translate_intervals(disk_dir);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::HttpError);
        EXPECT_EQ(res.status().http_status, kHttpStatusServiceUnavailable);
        EXPECT_EQ(res.error_message(), "ollama runner unavailable");

        // 1 call for interval #1 + (1 initial + 2 retries) for interval #2 = 4 calls.
        EXPECT_EQ(transport.requests().size(), 4U);
        ASSERT_EQ(clock.sleeps().size(), kExhaustMaxTransportRetries);
        for (std::size_t i = 0U; i < clock.sleeps().size(); ++i) {
            SCOPED_TRACE(i);
            EXPECT_EQ(clock.sleeps()[i],
                      std::chrono::milliseconds(kExhaustRetryDelayMs));
        }
        EXPECT_EQ(logs.warns().size(), kExhaustMaxTransportRetries);

        const std::filesystem::path disk_out =
            disk_dir / std::string(kTranslatedIntervalsSubdir);
        ASSERT_TRUE(std::filesystem::exists(disk_out / iv1.filename));
        EXPECT_FALSE(std::filesystem::exists(disk_out / iv2.filename));
        EXPECT_FALSE(std::filesystem::exists(disk_out / "index.json"));

        const bj::object preserved_iv1 =
            bj::parse(TempSandbox::read_bytes(disk_out / iv1.filename))
                .as_object();
        const bj::array& preserved_lines = preserved_iv1.at("lines").as_array();
        ASSERT_EQ(preserved_lines.size(), 2U);
        EXPECT_EQ(preserved_lines[0].as_object().at("en").as_string(),
                  "\"Ah... stay still just like that...\"");
        EXPECT_EQ(preserved_lines[1].as_object().at("en").as_string(),
                  "Soft breaths overlapped in the quiet.");

        EXPECT_EQ(TempSandbox::read_bytes(disk_dir / iv1.filename), src_iv1_raw);
        EXPECT_EQ(TempSandbox::read_bytes(disk_dir / iv2.filename), src_iv2_raw);
        EXPECT_EQ(TempSandbox::read_bytes(disk_dir / "index.json"), src_idx_raw);
        EXPECT_FALSE(has_disk_tmp_files(sandbox.path()));
    }

    // 2. Non-retryable errors (`HttpError 404` and `InvalidArgument`) fail fast
    //    on attempt 1 with 0 retries, 0 sleeps, and 0 retry warnings.
    struct FailFastCase {
        const char* label;
        ErrorCode code;
        int http_status;
        const char* message;
    };
    constexpr FailFastCase kNonRetryableCases[] = {
        {"http_404_not_found",
         ErrorCode::HttpError,
         kHttpStatusNotFound,
         "model not found"},
        {"invalid_argument",
         ErrorCode::InvalidArgument,
         0,
         "invalid local chat request"},
    };
    for (const auto& tc : kNonRetryableCases) {
        SCOPED_TRACE(tc.label);
        InMemoryFileStore store;
        const std::filesystem::path dir("/virtual/FailFast/h_scenes");
        store.put_file(dir / iv1.filename, src_iv1_raw);
        store.put_file(dir / iv2.filename, src_iv2_raw);
        store.put_file(dir / "index.json", src_idx_raw);

        ScriptedLlmTransport transport;
        CapturingLogSink logs;
        FakeClock clock;
        transport.enqueue_error(tc.code, tc.message, tc.http_status);

        IntervalTranslateOptions opts;
        opts.local_model = "shisa-v2:12b";
        opts.max_transport_retries = kDefaultIntervalMaxTransportRetries;
        opts.transport_retry_delay_ms = kExhaustRetryDelayMs;
        opts.auto_load_tone_guide = false;
        IntervalTranslatorDependencies deps{&transport, &store, &logs, nullptr,
                                            &clock};
        auto created = IntervalTranslator::create(opts, deps);
        ASSERT_TRUE(created.is_ok()) << created.error_message();

        const Result<IntervalTranslationReport> res =
            created.value().translate_intervals(dir);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), tc.code);
        EXPECT_EQ(res.status().http_status, tc.http_status);
        EXPECT_EQ(res.error_message(), tc.message);
        EXPECT_EQ(transport.requests().size(), 1U);
        EXPECT_TRUE(clock.sleeps().empty());
        EXPECT_TRUE(logs.warns().empty());
        EXPECT_EQ(store.write_calls(), 0U);
        EXPECT_FALSE(store.has_any_tmp_files());
    }

    // 3. `max_transport_retries = 0` executes exactly 1 attempt with 0 sleeps
    //    even on a transient retryable error (`HttpError 503`).
    {
        InMemoryFileStore store;
        const std::filesystem::path dir("/virtual/ZeroRetries/h_scenes");
        store.put_file(dir / iv1.filename, src_iv1_raw);
        store.put_file(dir / iv2.filename, src_iv2_raw);
        store.put_file(dir / "index.json", src_idx_raw);

        ScriptedLlmTransport transport;
        CapturingLogSink logs;
        FakeClock clock;
        transport.enqueue_error(ErrorCode::HttpError,
                                "transient overload",
                                kHttpStatusServiceUnavailable);

        IntervalTranslateOptions opts;
        opts.local_model = "shisa-v2:12b";
        opts.max_transport_retries = 0U;
        opts.transport_retry_delay_ms = kExhaustRetryDelayMs;
        opts.auto_load_tone_guide = false;
        IntervalTranslatorDependencies deps{&transport, &store, &logs, nullptr,
                                            &clock};
        auto created = IntervalTranslator::create(opts, deps);
        ASSERT_TRUE(created.is_ok()) << created.error_message();

        const Result<IntervalTranslationReport> res =
            created.value().translate_intervals(dir);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::HttpError);
        EXPECT_EQ(res.status().http_status, kHttpStatusServiceUnavailable);
        EXPECT_EQ(res.error_message(), "transient overload");
        EXPECT_EQ(transport.requests().size(), 1U);
        EXPECT_TRUE(clock.sleeps().empty());
        EXPECT_TRUE(logs.warns().empty());
        EXPECT_EQ(store.write_calls(), 0U);
        EXPECT_FALSE(store.has_any_tmp_files());
    }
}

}  // namespace
}  // namespace spot_checker
