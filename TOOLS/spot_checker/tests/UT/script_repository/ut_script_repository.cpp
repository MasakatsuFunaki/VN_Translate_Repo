// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "storage/script_repository.h"

#include "common/utf8_text.h"
#include "ports/crypt_sync.h"
#include "ports/file_store.h"
#include "storage/json_format_style.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace spot_checker {
namespace {

std::string normalize_key(const std::filesystem::path& p) {
    std::string s = wide_to_utf8(p.lexically_normal().wstring());
    std::replace(s.begin(), s.end(), '\\', '/');
    while (s.size() > 1U && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

class InMemoryFileStore final : public IFileStore {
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

    void add_dir(const std::filesystem::path& dir) {
        dirs_.insert(normalize_key(dir));
    }

    void fail_on_write_number(std::size_t call_index) noexcept {
        fail_write_call_ = call_index;
        write_calls_ = 0U;
    }

    void fail_on_read_number(std::size_t call_index) noexcept {
        fail_read_call_ = call_index;
        read_calls_ = 0U;
    }

    void clear_faults() noexcept {
        fail_write_call_ = 0U;
        write_calls_ = 0U;
        fail_read_call_ = 0U;
        read_calls_ = 0U;
    }

    std::string raw_file(const std::filesystem::path& path) const {
        const auto it = files_.find(normalize_key(path));
        if (it == files_.end()) {
            return {};
        }
        return it->second;
    }

    bool exists(const std::filesystem::path& path) const override {
        const std::string key = normalize_key(path);
        return files_.find(key) != files_.end() || dirs_.find(key) != dirs_.end();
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
        ++read_calls_;
        if (fail_read_call_ != 0U && read_calls_ == fail_read_call_) {
            return Result<std::string>::failure(ErrorCode::IoError,
                                                "injected read_text fault");
        }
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
            return Status::error(ErrorCode::IoError, "injected atomic write fault");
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
    mutable std::size_t read_calls_ = 0U;
    std::size_t fail_read_call_ = 0U;
};

class ProgrammableCryptSync final : public ICryptSync {
public:
    std::function<Status(const std::filesystem::path&)> on_decrypt;
    bool fail_encrypt = false;
    std::size_t decrypt_calls = 0U;
    std::size_t encrypt_calls = 0U;

    Status decrypt_if_needed(const std::filesystem::path& game_root) override {
        ++decrypt_calls;
        if (on_decrypt) {
            return on_decrypt(game_root);
        }
        return Status::ok();
    }

    Status encrypt_if_tracked(const std::filesystem::path& game_root) override {
        (void)game_root;
        ++encrypt_calls;
        if (fail_encrypt) {
            return Status::error(ErrorCode::CryptSyncFailed,
                                 "injected VNE2 encryption failure");
        }
        return Status::ok();
    }
};

const ScriptEntry* find_entry_by_jp(const std::vector<ScriptEntry>& entries,
                                    std::string_view jp_text) {
    const auto it = std::find_if(
        entries.begin(), entries.end(),
        [jp_text](const ScriptEntry& e) { return e.jp_text == jp_text; });
    if (it == entries.end()) {
        return nullptr;
    }
    return &(*it);
}

TEST(ScriptRepository, ParsesShapesABAndCWithWrappedAndDirectArrays) {
    constexpr std::string_view kShapeAandB = R"({
  "01_shape_a.ks": {
    "strings": [
      {
        "type": "DIALOGUE",
        "speaker": "美咲",
        "speaker_en": "Misaki",
        "text": "「おはよう」",
        "translated": "\"Good morning.\""
      }
    ]
  },
  "02_shape_b.scn": {
    "lines": [
      {
        "content": "風が吹いた。",
        "translation": "The wind blew."
      }
    ]
  },
  "03_shape_c_direct": [
    {
      "jp": "夜が明けた。",
      "en": "Dawn broke."
    }
  ]
}
)";

    const Result<LoadedCorpus> ab_res =
        ScriptRepository::parse_corpus_memory(kShapeAandB);
    ASSERT_TRUE(ab_res.is_ok()) << ab_res.error_message();
    ASSERT_EQ(ab_res.value().entries.size(), 3U);

    const ScriptEntry& e0 = ab_res.value().entries[0];
    EXPECT_EQ(e0.global_index, 0U);
    EXPECT_EQ(e0.script_name, "01_shape_a.ks");
    EXPECT_EQ(e0.array_key, "strings");
    EXPECT_EQ(e0.entry_index, 0U);
    EXPECT_EQ(e0.text_key, "text");
    EXPECT_EQ(e0.speaker, "Misaki");
    EXPECT_EQ(e0.jp_text, "「おはよう」");
    EXPECT_EQ(e0.current_en, "\"Good morning.\"");

    const ScriptEntry& e1 = ab_res.value().entries[1];
    EXPECT_EQ(e1.global_index, 1U);
    EXPECT_EQ(e1.script_name, "02_shape_b.scn");
    EXPECT_EQ(e1.array_key, "lines");
    EXPECT_EQ(e1.text_key, "content");
    EXPECT_EQ(e1.speaker, "NARRATION");
    EXPECT_EQ(e1.jp_text, "風が吹いた。");
    EXPECT_EQ(e1.current_en, "The wind blew.");

    const ScriptEntry& e2 = ab_res.value().entries[2];
    EXPECT_EQ(e2.global_index, 2U);
    EXPECT_EQ(e2.script_name, "03_shape_c_direct");
    EXPECT_EQ(e2.array_key, "");
    EXPECT_EQ(e2.text_key, "jp");
    EXPECT_EQ(e2.speaker, "NARRATION");
    EXPECT_EQ(e2.jp_text, "夜が明けた。");
    EXPECT_EQ(e2.current_en, "Dawn broke.");

    constexpr std::string_view kShapeCWrapped = R"({
  "scripts": {
    "scene_wrapped": [
      {
        "jp": "「行くぞ」",
        "translated": "\"Let's go.\"",
        "translation": "\"Let's go.\""
      }
    ]
  }
})";
    const Result<LoadedCorpus> wrapped_res =
        ScriptRepository::parse_corpus_memory(kShapeCWrapped);
    ASSERT_TRUE(wrapped_res.is_ok()) << wrapped_res.error_message();
    ASSERT_EQ(wrapped_res.value().entries.size(), 1U);
    EXPECT_EQ(wrapped_res.value().entries[0].script_name, "scene_wrapped");
    EXPECT_EQ(wrapped_res.value().entries[0].jp_text, "「行くぞ」");
    EXPECT_EQ(wrapped_res.value().entries[0].current_en, "\"Let's go.\"");

    const Result<LoadedCorpus> bad_json =
        ScriptRepository::parse_corpus_memory("[1, 2, 3]");
    EXPECT_FALSE(bad_json.is_ok());
    EXPECT_EQ(bad_json.error_code(), ErrorCode::CorruptJson);
}

TEST(ScriptRepository, TracksSpeakerStateMachineAndHarvestsSupplementalGlossary) {
    constexpr std::string_view kCorpusJson = R"({
  "01_scene": {
    "strings": [
      {"type": "NAME", "text": "和倉 賢一", "translated": "Kenichi Wakura"},
      {"type": "DIALOGUE", "text": "「おはよう、みんな」", "translated": "\"Good morning, everyone.\""},
      {"type": "COMMAND", "text": "fw 0", "translated": "fw 0"},
      {"type": "DIALOGUE", "text": "静かな教室だった。", "translated": "It was a quiet classroom."},
      {"type": "NAME", "text": "美咲", "translated": "Misaki"},
      {"type": "DIALOGUE", "text": "「今日からよろしく\\@", "translated": "\"Nice to meet you\\@"},
      {"type": "DIALOGUE", "text": "お願いね」", "translated": "starting today.\""},
      {"type": "NAME", "text": "美咲", "translated": "Misaki"},
      {"type": "DIALOGUE", "text": "＊", "translated": "*"},
      {"type": "DIALOGUE", "text": "翌朝になった。", "translated": "The next morning arrived."},
      {"type": "NAME", "text": "美咲", "translated": "Misaki"},
      {"type": "COMMAND", "text": "menu", "translated": "menu"},
      {"type": "DIALOGUE", "text": "選択肢が表示された。", "translated": "Choices appeared."},
      {"type": "DIALOGUE", "text": "／美咲「ここよ！」", "translated": "\"Over here!\""},
      {"type": "DIALOGUE", "text": "和倉 賢一\r\n「待ってくれ」", "translated": "Kenichi Wakura\r\n\"Wait for me.\""},
      {"type": "DIALOGUE", "speaker": "高瀬 瑞希", "speaker_en": "Mizuki Takase", "text": "「行きましょう」", "translated": "\"Let's go.\""},
      {"type": "DIALOGUE", "speaker": null, "text": "扉が閉まった。", "translated": "The door closed."},
      {"type": "DIALOGUE", "speaker": "", "text": "誰もいなかった。", "translated": "No one was there."},
      {"type": "NAME", "text": "美咲", "translated": "Misaki"}
    ]
  },
  "02_next_scene": {
    "strings": [
      {"type": "DIALOGUE", "text": "新しい章が始まった。", "translated": "A new chapter began."}
    ]
  }
})";

    const Result<LoadedCorpus> res =
        ScriptRepository::parse_corpus_memory(kCorpusJson);
    ASSERT_TRUE(res.is_ok()) << res.error_message();
    const LoadedCorpus& corpus = res.value();

    EXPECT_EQ(corpus.glossary.resolve_speaker("和倉 賢一"), "Kenichi Wakura");
    EXPECT_EQ(corpus.glossary.resolve_speaker("美咲"), "Misaki");
    EXPECT_EQ(corpus.glossary.resolve_speaker("高瀬 瑞希"), "Mizuki Takase");

    struct SpeakerProbe {
        std::string_view jp_text;
        std::string_view expected_speaker;
    };
    constexpr SpeakerProbe kProbes[] = {
        {"「おはよう、みんな」", "Kenichi Wakura"},
        {"静かな教室だった。", "NARRATION"},
        {"「今日からよろしく\\@", "Misaki"},
        {"お願いね」", "Misaki"},
        {"翌朝になった。", "NARRATION"},
        {"選択肢が表示された。", "NARRATION"},
        {"／美咲「ここよ！」", "Misaki"},
        {"和倉 賢一\r\n「待ってくれ」", "Kenichi Wakura"},
        {"「行きましょう」", "Mizuki Takase"},
        {"扉が閉まった。", "NARRATION"},
        {"誰もいなかった。", "NARRATION"},
        {"新しい章が始まった。", "NARRATION"},
    };

    for (const auto& probe : kProbes) {
        SCOPED_TRACE(probe.jp_text);
        const ScriptEntry* found = find_entry_by_jp(corpus.entries, probe.jp_text);
        ASSERT_NE(found, nullptr);
        EXPECT_EQ(found->speaker, probe.expected_speaker);
    }
}

TEST(ScriptRepository, PropagatesUnambiguousLongJpUpdatesOnlyAndIsolatesShortOrAmbiguousLines) {
    // Exact 25-codepoint seam (`kMinUnambiguousDuplicateCodepoints == 25`):
    // "「星見学園の古い図書室にある鍵は机の上にあります」" = 25 UTF-8 codepoints,
    // with 1 distinct non-JP English translation ("\"Old library key.\"") plus
    // 1 untranslated raw-JP row -> propagates across all 3 occurrences.
    constexpr std::string_view kLong25Jp =
        "「星見学園の古い図書室にある鍵は机の上にあります」";
    ASSERT_EQ(utf8_codepoint_count(trim_unicode(kLong25Jp)),
              kMinUnambiguousDuplicateCodepoints);

    // Exact 24-codepoint seam (`kMinUnambiguousDuplicateCodepoints - 1`):
    // "「星見学園の図書室にある鍵は机の上にありますよ」" = 24 UTF-8 codepoints ->
    // short/context-dependent, MUST update ONLY the targeted `(script, index)`!
    constexpr std::string_view kShort24Jp =
        "「星見学園の図書室にある鍵は机の上にありますよ」";
    ASSERT_EQ(utf8_codepoint_count(trim_unicode(kShort24Jp)),
              kMinUnambiguousDuplicateCodepoints - 1U);

    // Short 7-codepoint homograph ("どういうこと？"): improving entry_index 1
    // MUST leave entry_index 0 ("\"What did he mean?\"") untouched!
    constexpr std::string_view kHomographJp = "どういうこと？";

    // 26-codepoint line that already has 2 distinct non-JP translations in
    // `translated_text.json` -> ambiguous in corpus, MUST NOT propagate!
    constexpr std::string_view kAmbiguousLongJp =
        "「放課後の音楽室でピアノの練習を続けていたんだよな」";
    ASSERT_GT(utf8_codepoint_count(trim_unicode(kAmbiguousLongJp)),
              kMinUnambiguousDuplicateCodepoints);

    const std::string raw_crlf_4space =
        "{\r\n"
        "    \"scripts\": {\r\n"
        "        \"s1\": [\r\n"
        "            {\r\n"
        "                \"jp\": \"" + std::string(kLong25Jp) + "\",\r\n"
        "                \"translated\": \"\\\"Old library key.\\\"\",\r\n"
        "                \"translation\": \"\\\"Old library key.\\\"\"\r\n"
        "            },\r\n"
        "            {\r\n"
        "                \"jp\": \"" + std::string(kShort24Jp) + "\",\r\n"
        "                \"translated\": \"\\\"Old 24cp key.\\\"\"\r\n"
        "            },\r\n"
        "            {\r\n"
        "                \"jp\": \"" + std::string(kAmbiguousLongJp) + "\",\r\n"
        "                \"translated\": \"\\\"She kept practicing piano.\\\"\"\r\n"
        "            }\r\n"
        "        ],\r\n"
        "        \"s2\": [\r\n"
        "            {\r\n"
        "                \"jp\": \"" + std::string(kHomographJp) + "\",\r\n"
        "                \"translated\": \"\\\"What did he mean?\\\"\"\r\n"
        "            },\r\n"
        "            {\r\n"
        "                \"jp\": \"" + std::string(kHomographJp) + "\",\r\n"
        "                \"translated\": \"\\\"What did he mean?\\\"\"\r\n"
        "            },\r\n"
        "            {\r\n"
        "                \"jp\": \"" + std::string(kLong25Jp) + "\",\r\n"
        "                \"translated\": \"\\\"Old library key.\\\"\",\r\n"
        "                \"translation\": \"\\\"Old library key.\\\"\"\r\n"
        "            },\r\n"
        "            {\r\n"
        "                \"jp\": \"" + std::string(kLong25Jp) + "\",\r\n"
        "                \"translated\": \"" + std::string(kLong25Jp) + "\"\r\n"
        "            },\r\n"
        "            {\r\n"
        "                \"jp\": \"" + std::string(kShort24Jp) + "\",\r\n"
        "                \"translated\": \"\\\"Old 24cp key.\\\"\"\r\n"
        "            },\r\n"
        "            {\r\n"
        "                \"jp\": \"" + std::string(kAmbiguousLongJp) + "\",\r\n"
        "                \"translated\": \"\\\"She kept practicing piano.\\\"\"\r\n"
        "            },\r\n"
        "            {\r\n"
        "                \"jp\": \"" + std::string(kAmbiguousLongJp) + "\",\r\n"
        "                \"translated\": \"\\\"He kept practicing piano.\\\"\"\r\n"
        "            }\r\n"
        "        ]\r\n"
        "    }\r\n"
        "}";

    Improvement imp_long25;
    imp_long25.script_name = "s1";
    imp_long25.entry_index = 0U;
    imp_long25.jp_text = std::string(kLong25Jp);
    imp_long25.old_en = "\"Old library key.\"";
    imp_long25.improved_en = "\"The old library key is on the desk.\"";

    Improvement imp_short24;
    imp_short24.script_name = "s1";
    imp_short24.entry_index = 1U;
    imp_short24.jp_text = std::string(kShort24Jp);
    imp_short24.old_en = "\"Old 24cp key.\"";
    imp_short24.improved_en = "\"The library key is on the desk.\"";

    Improvement imp_homograph;
    imp_homograph.script_name = "s2";
    imp_homograph.entry_index = 1U;
    imp_homograph.jp_text = std::string(kHomographJp);
    imp_homograph.old_en = "\"What did he mean?\"";
    imp_homograph.improved_en = "\"What is going on?\"";

    Improvement imp_ambig_long;
    imp_ambig_long.script_name = "s1";
    imp_ambig_long.entry_index = 2U;
    imp_ambig_long.jp_text = std::string(kAmbiguousLongJp);
    imp_ambig_long.old_en = "\"She kept practicing piano.\"";
    imp_ambig_long.improved_en =
        "\"You kept practicing piano in the music room after school, right?\"";

    std::size_t updated_count = 0U;
    const Result<std::string> updated =
        ScriptRepository::apply_improvements_memory(
            raw_crlf_4space,
            {imp_long25, imp_short24, imp_homograph, imp_ambig_long},
            &updated_count);
    ASSERT_TRUE(updated.is_ok()) << updated.error_message();
    // 3 updates for kLong25Jp + 1 for kShort24Jp + 1 for kHomographJp + 1 for kAmbiguousLongJp = 6.
    EXPECT_EQ(updated_count, 6U);

    const JsonFormatStyle out_style = detect_json_format_style(updated.value());
    EXPECT_EQ(out_style.indent_spaces, 4);
    EXPECT_TRUE(out_style.use_crlf);
    EXPECT_FALSE(out_style.trailing_newline);
    EXPECT_NE(updated.value().find(
                  "\"translation\": \"\\\"The old library key is on the desk.\\\"\""),
              std::string::npos);

    const Result<LoadedCorpus> reparsed =
        ScriptRepository::parse_corpus_memory(updated.value());
    ASSERT_TRUE(reparsed.is_ok()) << reparsed.error_message();
    const auto& rows = reparsed.value().entries;
    ASSERT_EQ(rows.size(), 10U);
    // s1[0..2]
    EXPECT_EQ(rows[0].current_en, "\"The old library key is on the desk.\"");
    EXPECT_EQ(rows[1].current_en, "\"The library key is on the desk.\"");
    EXPECT_EQ(rows[2].current_en, imp_ambig_long.improved_en);
    // s2[0..1]: entry_index 0 ("What did he mean?") untouched; entry_index 1 updated!
    EXPECT_EQ(rows[3].current_en, "\"What did he mean?\"");
    EXPECT_EQ(rows[4].current_en, "\"What is going on?\"");
    // s2[2..3]: unambiguous 25-codepoint duplicates (including raw-JP row) propagated!
    EXPECT_EQ(rows[5].current_en, "\"The old library key is on the desk.\"");
    EXPECT_EQ(rows[6].current_en, "\"The old library key is on the desk.\"");
    // s2[4]: 24-codepoint duplicate NOT propagated!
    EXPECT_EQ(rows[7].current_en, "\"Old 24cp key.\"");
    // s2[5..6]: long line with >1 pre-existing distinct EN translations NOT propagated!
    EXPECT_EQ(rows[8].current_en, "\"She kept practicing piano.\"");
    EXPECT_EQ(rows[9].current_en, "\"He kept practicing piano.\"");

    // Conflicting improvements on the same >=25-codepoint JP must NOT overwrite a 3rd occurrence.
    const std::string conflict_corpus =
        "{\n  \"a\": [\n"
        "    {\"jp\": \"" + std::string(kLong25Jp) + "\", \"en\": \"\\\"Old.\\\"\"},\n"
        "    {\"jp\": \"" + std::string(kLong25Jp) + "\", \"en\": \"\\\"Old.\\\"\"},\n"
        "    {\"jp\": \"" + std::string(kLong25Jp) + "\", \"en\": \"\\\"Old.\\\"\"}\n"
        "  ]\n}\n";
    Improvement c0 = imp_long25;
    c0.script_name = "a";
    c0.entry_index = 0U;
    c0.old_en = "\"Old.\"";
    c0.improved_en = "\"First contextual translation.\"";
    Improvement c1 = c0;
    c1.entry_index = 1U;
    c1.improved_en = "\"Second contextual translation.\"";
    std::size_t conflict_updated = 0U;
    const Result<std::string> conflict_res =
        ScriptRepository::apply_improvements_memory(
            conflict_corpus, {c0, c1}, &conflict_updated);
    ASSERT_TRUE(conflict_res.is_ok()) << conflict_res.error_message();
    EXPECT_EQ(conflict_updated, 2U);
    const Result<LoadedCorpus> conflict_parsed =
        ScriptRepository::parse_corpus_memory(conflict_res.value());
    ASSERT_TRUE(conflict_parsed.is_ok());
    ASSERT_EQ(conflict_parsed.value().entries.size(), 3U);
    EXPECT_EQ(conflict_parsed.value().entries[0].current_en, c0.improved_en);
    EXPECT_EQ(conflict_parsed.value().entries[1].current_en, c1.improved_en);
    EXPECT_EQ(conflict_parsed.value().entries[2].current_en, "\"Old.\"");

    Improvement bad_index = imp_long25;
    bad_index.entry_index = 99U;
    const Result<std::string> out_of_range =
        ScriptRepository::apply_improvements_memory(raw_crlf_4space, {bad_index});
    EXPECT_FALSE(out_of_range.is_ok());
    EXPECT_EQ(out_of_range.error_code(), ErrorCode::InvalidArgument);
}

TEST(ScriptRepository,
     SyncsU3000TrimmedCachePurgesToxicPronounsAndProtectsAmbiguousHomographs) {
    InMemoryFileStore store;
    ProgrammableCryptSync crypt;
    const std::filesystem::path game_root("/virtual/HomographVN");
    const std::filesystem::path script_out = game_root / "script_output";
    const std::filesystem::path translated_path =
        script_out / "translated_text.json";
    const std::filesystem::path cache_gemini_path =
        script_out / "translation_cache_gemini.json";

    // Corpus exercises:
    // 1. "　　ぼく　　" -> "Me" (must probe trimmed "ぼく" and purge toxic "ぼく": "boku").
    // 2. "どういうこと？" at index 0 ("What did he mean?") vs index 1 (improved to
    //    "What is going on?"): index 0 AND cache["どういうこと？"] must stay untouched!
    // 3. "俺はお金がない" (unambiguous) with toxic romaji "Ore has no money." ->
    //    overwritten in cache; whereas "金と石と鉄は俺のものだ" (colliding homograph, no 鉱)
    //    with toxic "Ore took the gold, stone, and iron." -> purged!
    // 4. "鉄鉱石を運んだ。" (colliding homograph WITH mineral kanji 鉱) and clean
    //    cache "He hauled the iron ore." -> NOT toxic, survives untouched!
    // 5. Partial JP leak ("Hello, 人見"), punctuation-folded JP echo ("...どうして?"),
    //    and halfwidth katakana ("Sound ｱ!") on colliding homographs -> purged!
    const std::string initial_translated =
        "{\n"
        "  \"scene_01\": {\n"
        "    \"strings\": [\n"
        "      {\"text\": \"どういうこと？\", \"translated\": \"\\\"What did he mean?\\\"\"},\n"
        "      {\"text\": \"どういうこと？\", \"translated\": \"\\\"What did he mean?\\\"\"},\n"
        "      {\"text\": \"　　ぼく　　\", \"translated\": \"boku\"},\n"
        "      {\"text\": \"俺はお金がない\", \"translated\": \"Ore has no money.\"},\n"
        "      {\"text\": \"金と石と鉄は俺のものだ\", \"translated\": \"The gold, stone, and iron are mine.\"},\n"
        "      {\"text\": \"金と石と鉄は俺のものだ\", \"translated\": \"Ore took the gold, stone, and iron.\"},\n"
        "      {\"text\": \"鉄鉱石を運んだ。\", \"translated\": \"He hauled the iron ore.\"},\n"
        "      {\"text\": \"鉄鉱石を運んだ。\", \"translated\": \"They carried the iron ore.\"},\n"
        "      {\"text\": \"こんにちは、人見\", \"translated\": \"Hello, Hitomi.\"},\n"
        "      {\"text\": \"こんにちは、人見\", \"translated\": \"Hello, 人見\"},\n"
        "      {\"text\": \"……どうして？\", \"translated\": \"...Why did she leave?\"},\n"
        "      {\"text\": \"……どうして？\", \"translated\": \"...どうして?\"},\n"
        "      {\"text\": \"物音がした\", \"translated\": \"A sound echoed.\"},\n"
        "      {\"text\": \"物音がした\", \"translated\": \"Sound ｱ!\"}\n"
        "    ]\n"
        "  }\n"
        "}\n";

    const std::string initial_cache_gemini =
        "{\n"
        "  \"keep_head\": \"Head sentinel\",\n"
        "  \"ぼく\": \"boku\",\n"
        "  \"どういうこと？\": \"\\\"What did he mean?\\\"\",\n"
        "  \"俺はお金がない\": \"Ore has no money.\",\n"
        "  \"金と石と鉄は俺のものだ\": \"Ore took the gold, stone, and iron.\",\n"
        "  \"鉄鉱石を運んだ。\": \"He hauled the iron ore.\",\n"
        "  \"こんにちは、人見\": \"Hello, 人見\",\n"
        "  \"……どうして？\": \"...どうして?\",\n"
        "  \"物音がした\": \"Sound ｱ!\",\n"
        "  \"keep_tail\": \"Tail sentinel\"\n"
        "}\n";

    store.put_file(translated_path, initial_translated);
    store.put_file(cache_gemini_path, initial_cache_gemini);

    auto make_imp = [](std::size_t entry_idx,
                       std::string_view jp,
                       std::string_view old_en,
                       std::string_view new_en) {
        Improvement imp;
        imp.script_name = "scene_01";
        imp.entry_index = entry_idx;
        imp.jp_text = std::string(jp);
        imp.old_en = std::string(old_en);
        imp.improved_en = std::string(new_en);
        return imp;
    };

    const std::vector<Improvement> imps{
        make_imp(1U, "どういうこと？", "\"What did he mean?\"", "\"What is going on?\""),
        make_imp(2U, "　　ぼく　　", "boku", "Me"),
        make_imp(3U, "俺はお金がない", "Ore has no money.", "I am flat broke."),
        make_imp(5U, "金と石と鉄は俺のものだ",
                 "Ore took the gold, stone, and iron.",
                 "All the gold, stone, and iron belong to me."),
        make_imp(7U, "鉄鉱石を運んだ。",
                 "They carried the iron ore.",
                 "We transported the iron ore."),
        make_imp(9U, "こんにちは、人見", "Hello, 人見", "Good afternoon, Hitomi."),
        make_imp(11U, "……どうして？", "...どうして?", "...Why would you do that?"),
        make_imp(13U, "物音がした", "Sound ｱ!", "Something rustled nearby."),
    };

    ScriptRepository repo(store, crypt);
    const Result<SyncCounts> sync1 =
        repo.apply_improvements_to_artifacts(game_root, imps);
    ASSERT_TRUE(sync1.is_ok()) << sync1.error_message();
    EXPECT_EQ(sync1.value().script_entries_updated, 8U);
    // 6 toxic entries updated/purged ("ぼく", "俺はお金がない", "金と石と鉄...",
    // "こんにちは、人見", "……どうして？", "物音がした"); 2 clean homographs
    // ("どういうこと？", "鉄鉱石を運んだ。") protected untouched!
    EXPECT_EQ(sync1.value().cache_entries_updated, 6U);

    const Result<LoadedCorpus> updated_corpus =
        ScriptRepository::parse_corpus_memory(store.raw_file(translated_path));
    ASSERT_TRUE(updated_corpus.is_ok()) << updated_corpus.error_message();
    const auto& entries = updated_corpus.value().entries;
    ASSERT_EQ(entries.size(), 14U);
    EXPECT_EQ(entries[0].current_en, "\"What did he mean?\"");
    EXPECT_EQ(entries[1].current_en, "\"What is going on?\"");
    EXPECT_EQ(entries[2].current_en, "Me");
    EXPECT_EQ(entries[3].current_en, "I am flat broke.");

    const Result<OrderedStringMap> cache1 = parse_ordered_json_string_map(
        store.raw_file(cache_gemini_path), "translation_cache_gemini.json");
    ASSERT_TRUE(cache1.is_ok()) << cache1.error_message();
    const OrderedStringMap& cmap = cache1.value();

    // (a) "ぼく": "boku" purged via U+3000-trimmed probe!
    EXPECT_EQ(cmap.find("ぼく"), nullptr);
    EXPECT_EQ(store.raw_file(cache_gemini_path).find("boku"), std::string::npos);

    // (b) Clean homographs preserved untouched in insertion order!
    ASSERT_NE(cmap.find("どういうこと？"), nullptr);
    EXPECT_EQ(*cmap.find("どういうこと？"), "\"What did he mean?\"");
    ASSERT_NE(cmap.find("鉄鉱石を運んだ。"), nullptr);
    EXPECT_EQ(*cmap.find("鉄鉱石を運んだ。"), "He hauled the iron ore.");

    // Unambiguous non-pronoun line updated; toxic colliding homographs purged!
    ASSERT_NE(cmap.find("俺はお金がない"), nullptr);
    EXPECT_EQ(*cmap.find("俺はお金がない"), "I am flat broke.");
    EXPECT_EQ(cmap.find("金と石と鉄は俺のものだ"), nullptr);
    EXPECT_EQ(cmap.find("こんにちは、人見"), nullptr);
    EXPECT_EQ(cmap.find("……どうして？"), nullptr);
    EXPECT_EQ(cmap.find("物音がした"), nullptr);

    const std::vector<std::string> expected_surviving_keys{
        "keep_head",
        "どういうこと？",
        "俺はお金がない",
        "鉄鉱石を運んだ。",
        "keep_tail",
    };
    EXPECT_EQ(cmap.keys(), expected_surviving_keys);

    // Pass 2 replay idempotence: 0 script updates, 0 cache updates, identical bytes.
    const std::string tt_after_pass1 = store.raw_file(translated_path);
    const std::string cache_after_pass1 = store.raw_file(cache_gemini_path);
    const Result<SyncCounts> sync2 =
        repo.apply_improvements_to_artifacts(game_root, imps);
    ASSERT_TRUE(sync2.is_ok()) << sync2.error_message();
    EXPECT_EQ(sync2.value().script_entries_updated, 0U);
    EXPECT_EQ(sync2.value().cache_entries_updated, 0U);
    EXPECT_EQ(store.raw_file(translated_path), tt_after_pass1);
    EXPECT_EQ(store.raw_file(cache_gemini_path), cache_after_pass1);
}

TEST(ScriptRepository, DiscoversMultipleCachesAndRollsBackPreImagesOnWriteOrCryptFailure) {
    InMemoryFileStore store;
    ProgrammableCryptSync crypt;
    const std::filesystem::path game_root("/virtual/SampleVN");
    const std::filesystem::path script_out = game_root / "script_output";
    const std::filesystem::path translated_path = script_out / "translated_text.json";
    const std::filesystem::path cache_a_path =
        script_out / "translation_cache_dialogue.json";
    const std::filesystem::path cache_b_path =
        script_out / "translation_cache_extra.json";
    const std::filesystem::path unrelated_path = script_out / "notes.json";

    const std::string initial_translated =
        "{\n"
        "  \"01.ks\": {\n"
        "    \"strings\": [\n"
        "      {\n"
        "        \"type\": \"DIALOGUE\",\n"
        "        \"text\": \"<12>\\\\「待って！」\",\n"
        "        \"translated\": \"\\\"Wait up!\\\"\"\n"
        "      }\n"
        "    ]\n"
        "  }\n"
        "}\n";
    const std::string initial_cache_a =
        "{\r\n"
        "    \"ん\": \"N\",\r\n"
        "    \"<12>\\\\「待って！」\": \"\\\"Wait up!\\\"\",\r\n"
        "    \"あ\": \"A\"\r\n"
        "}\r\n";
    const std::string initial_cache_b =
        "{\n"
        "  \"「待って！」\": \"\\\"Wait up!\\\"\",\n"
        "  \"別キー\": \"\\\"Wait up!\\\"\",\n"
        "  \"既存別訳\": \"\\\"Different\\\"\"\n"
        "}\n";
    const std::string initial_unrelated = "{\"keep\": \"untouched\"}\n";

    store.put_file(game_root / "TONE_OF_NOVEL.md",
                   "<name_reference>\n| 美咲 | Misaki |\n</name_reference>\n");
    store.put_file(cache_a_path, initial_cache_a);
    store.put_file(cache_b_path, initial_cache_b);
    store.put_file(unrelated_path, initial_unrelated);

    crypt.on_decrypt = [&](const std::filesystem::path& root) -> Status {
        store.put_file(root / "script_output" / "translated_text.json",
                       initial_translated);
        return Status::ok();
    };

    ScriptRepository repo(store, crypt);
    const Result<LoadedCorpus> loaded = repo.load_from_game_dir(game_root);
    ASSERT_TRUE(loaded.is_ok()) << loaded.error_message();
    EXPECT_EQ(crypt.decrypt_calls, 1U);
    EXPECT_EQ(loaded.value().glossary.resolve_speaker("美咲"), "Misaki");
    ASSERT_EQ(loaded.value().entries.size(), 1U);

    Improvement imp;
    imp.script_name = "01.ks";
    imp.entry_index = 0U;
    imp.jp_text = "<12>\\「待って！」";
    imp.old_en = "\"Wait up!\"";
    imp.improved_en = "\"Hold on!\"";

    // 1. Mid-batch IFileStore write failure on the 3rd atomic write rolls back
    // the already-overwritten earlier files to their exact byte-for-byte pre-image.
    store.fail_on_write_number(3U);
    const Result<SyncCounts> write_fail =
        repo.apply_improvements_to_artifacts(game_root, {imp});
    EXPECT_FALSE(write_fail.is_ok());
    EXPECT_EQ(write_fail.error_code(), ErrorCode::IoError);
    EXPECT_EQ(crypt.encrypt_calls, 0U);
    EXPECT_EQ(store.raw_file(translated_path), initial_translated);
    EXPECT_EQ(store.raw_file(cache_a_path), initial_cache_a);
    EXPECT_EQ(store.raw_file(cache_b_path), initial_cache_b);
    EXPECT_EQ(store.raw_file(unrelated_path), initial_unrelated);

    // 2. Encryption sync failure after all JSON writes also rolls back all plain
    // JSON artifacts so plain files never drift ahead of tracked .json.enc files.
    store.clear_faults();
    crypt.fail_encrypt = true;
    const Result<SyncCounts> crypt_fail =
        repo.apply_improvements_to_artifacts(game_root, {imp});
    EXPECT_FALSE(crypt_fail.is_ok());
    EXPECT_EQ(crypt_fail.error_code(), ErrorCode::CryptSyncFailed);
    EXPECT_EQ(crypt.encrypt_calls, 1U);
    EXPECT_EQ(store.raw_file(translated_path), initial_translated);
    EXPECT_EQ(store.raw_file(cache_a_path), initial_cache_a);
    EXPECT_EQ(store.raw_file(cache_b_path), initial_cache_b);

    // 3. Subsequent clean invocation succeeds and preserves per-file key order & style.
    crypt.fail_encrypt = false;
    const Result<SyncCounts> ok_sync =
        repo.apply_improvements_to_artifacts(game_root, {imp});
    ASSERT_TRUE(ok_sync.is_ok()) << ok_sync.error_message();
    EXPECT_EQ(ok_sync.value().script_entries_updated, 1U);
    EXPECT_EQ(ok_sync.value().cache_entries_updated, 2U);
    EXPECT_EQ(crypt.encrypt_calls, 2U);
    EXPECT_EQ(store.raw_file(unrelated_path), initial_unrelated);

    const std::string updated_cache_a = store.raw_file(cache_a_path);
    const JsonFormatStyle style_a = detect_json_format_style(updated_cache_a);
    EXPECT_EQ(style_a.indent_spaces, 4);
    EXPECT_TRUE(style_a.use_crlf);
    EXPECT_TRUE(style_a.trailing_newline);

    const Result<OrderedStringMap> parsed_a =
        parse_ordered_json_string_map(updated_cache_a, "cache_a");
    ASSERT_TRUE(parsed_a.is_ok()) << parsed_a.error_message();
    const std::vector<std::string> expected_a_keys{
        "ん", "<12>\\「待って！」", "あ"};
    ASSERT_EQ(parsed_a.value().keys().size(), expected_a_keys.size());
    EXPECT_EQ(parsed_a.value().keys(), expected_a_keys);
    ASSERT_NE(parsed_a.value().find("<12>\\「待って！」"), nullptr);
    EXPECT_EQ(*parsed_a.value().find("<12>\\「待って！」"), "\"Hold on!\"");

    const Result<OrderedStringMap> parsed_b =
        parse_ordered_json_string_map(store.raw_file(cache_b_path), "cache_b");
    ASSERT_TRUE(parsed_b.is_ok()) << parsed_b.error_message();
    ASSERT_NE(parsed_b.value().find("「待って！」"), nullptr);
    EXPECT_EQ(*parsed_b.value().find("「待って！」"), "\"Hold on!\"");
    ASSERT_NE(parsed_b.value().find("別キー"), nullptr);
    EXPECT_EQ(*parsed_b.value().find("別キー"), "\"Wait up!\"");
}

TEST(ScriptRepository, LoadsUntranslatedEntriesAcrossAllSchemasWhileFilteringNoiseAndAssets) {
    constexpr std::string_view kMultiSchemaUntranslated = R"({
  "01_lines_schema.hcb": {
    "lines": [
      {"idx": 0, "type": "STRING", "content": "KURO_h01a1"},
      {"idx": 1, "type": "STRING", "content": "　　"},
      {"idx": 2, "type": "STRING", "content": "_ev_01_桜"},
      {"idx": 3, "type": "STRING", "content": "bg/教室_朝"},
      {"idx": 4, "type": "STRING", "content": "se@足音_01"},
      {"idx": 5, "type": "STRING", "content": "ﾀ\u0002"},
      {"idx": 6, "type": "STRING", "content": "秘密\uE001文字"},
      {"idx": 7, "type": "COMMAND", "content": "fw 0"},
      {"idx": 8, "type": "INPUT", "content": "入力待ち"},
      {"idx": 9, "type": "NAME", "content": "美咲"},
      {"idx": 10, "type": "MESSAGE", "content": "「おはよう、みんな」"},
      {"idx": 11, "type": "MESSAGE", "content": "「……♡」"},
      {"idx": 12, "type": "MESSAGE", "content": "「<b>あぁっ……♡</b>」"},
      {"idx": 13, "type": "MESSAGE", "content": "「<ruby>秘裂</ruby>」"},
      {"idx": 14, "type": "MESSAGE", "content": "あぁ<br/>っ"},
      {"idx": 15, "type": "MESSAGE", "content": "「1/2の確率だ」"},
      {"idx": 16, "type": "MESSAGE", "content": "「4/12の夜」"}
    ]
  },
  "02_strings_schema.ks": {
    "strings": [
      {"type": "other", "text": "無視される文", "has_jp": true},
      {"type": "label", "text": "ラベル", "has_jp": true},
      {"type": "dialogue", "text": "フラグ偽", "has_jp": false},
      {"type": "name", "text": "直哉", "has_jp": true},
      {"type": "dialogue", "text": "「桜が綺麗だ……」", "has_jp": true},
      {"type": "dialogue", "text": "／美咲「ここよ！」", "has_jp": true},
      {"type": "dialogue", "text": "和倉 賢一\r\n「待ってくれ」", "has_jp": true},
      {"type": "dialogue", "speaker": "高瀬 瑞希", "text": "「行きましょう」", "translated": "\"Let's go.\""}
    ]
  },
  "03_direct_array": [
    {"jp": "夜が明けた。"}
  ]
})";

    constexpr std::string_view kTone =
        "<name_reference>\n| 美咲 | Misaki |\n| 直哉 | Naoya |\n"
        "| 和倉 賢一 | Kenichi Wakura |\n| 高瀬 瑞希 | Mizuki Takase |\n"
        "</name_reference>\n";

    // Default `allow_untranslated == false` must retain ONLY the 1 translated row.
    const Result<LoadedCorpus> translated_only =
        ScriptRepository::parse_corpus_memory(kMultiSchemaUntranslated, kTone, false);
    ASSERT_TRUE(translated_only.is_ok()) << translated_only.error_message();
    ASSERT_EQ(translated_only.value().entries.size(), 1U);
    EXPECT_EQ(translated_only.value().entries[0].jp_text, "「行きましょう」");
    EXPECT_EQ(translated_only.value().entries[0].current_en, "\"Let's go.\"");

    // `allow_untranslated == true` loads untranslated JP rows across every schema
    // while preserving translated EN when present and dropping all noise/assets.
    const Result<LoadedCorpus> allow_raw =
        ScriptRepository::parse_corpus_memory(kMultiSchemaUntranslated, kTone, true);
    ASSERT_TRUE(allow_raw.is_ok()) << allow_raw.error_message();
    const auto& rows = allow_raw.value().entries;
    ASSERT_EQ(rows.size(), 12U);

    EXPECT_EQ(rows[0].script_name, "01_lines_schema.hcb");
    EXPECT_EQ(rows[0].entry_index, 10U);
    EXPECT_EQ(rows[0].speaker, "Misaki");
    EXPECT_EQ(rows[0].jp_text, "「おはよう、みんな」");
    EXPECT_EQ(rows[0].current_en, "");

    EXPECT_EQ(rows[1].script_name, "01_lines_schema.hcb");
    EXPECT_EQ(rows[1].entry_index, 11U);
    EXPECT_EQ(rows[1].jp_text, "「……♡」");

    // Markup closing tags (`</b>`, `</ruby>`, `<br/>`) and dialogue fractions/dates
    // containing `/` must NOT be misclassified as asset paths.
    EXPECT_EQ(rows[2].jp_text, "「<b>あぁっ……♡</b>」");
    EXPECT_EQ(rows[3].jp_text, "「<ruby>秘裂</ruby>」");
    EXPECT_EQ(rows[4].jp_text, "あぁ<br/>っ");
    EXPECT_EQ(rows[5].jp_text, "「1/2の確率だ」");
    EXPECT_EQ(rows[6].jp_text, "「4/12の夜」");

    EXPECT_EQ(rows[7].script_name, "02_strings_schema.ks");
    EXPECT_EQ(rows[7].speaker, "Naoya");
    EXPECT_EQ(rows[7].jp_text, "「桜が綺麗だ……」");

    EXPECT_EQ(rows[8].speaker, "Misaki");
    EXPECT_EQ(rows[8].jp_text, "／美咲「ここよ！」");

    EXPECT_EQ(rows[9].speaker, "Kenichi Wakura");
    EXPECT_EQ(rows[9].jp_text, "和倉 賢一\r\n「待ってくれ」");

    EXPECT_EQ(rows[10].speaker, "Mizuki Takase");
    EXPECT_EQ(rows[10].jp_text, "「行きましょう」");
    EXPECT_EQ(rows[10].current_en, "\"Let's go.\"");

    EXPECT_EQ(rows[11].script_name, "03_direct_array");
    EXPECT_EQ(rows[11].speaker, "NARRATION");
    EXPECT_EQ(rows[11].jp_text, "夜が明けた。");
    EXPECT_EQ(rows[11].current_en, "");

    // Wrapped `{"scripts": {...}}` schema also works untranslated.
    constexpr std::string_view kWrappedUntranslated = R"({
  "scripts": {
    "wrapped_01": [
      {"jp": "「行くぞ」"},
      {"jp": "ASSET_TOKEN_ONLY"}
    ]
  }
})";
    const Result<LoadedCorpus> wrapped =
        ScriptRepository::parse_corpus_memory(kWrappedUntranslated, {}, true);
    ASSERT_TRUE(wrapped.is_ok()) << wrapped.error_message();
    ASSERT_EQ(wrapped.value().entries.size(), 1U);
    EXPECT_EQ(wrapped.value().entries[0].script_name, "wrapped_01");
    EXPECT_EQ(wrapped.value().entries[0].jp_text, "「行くぞ」");
}

TEST(ScriptRepository, ResolvesExtractedPreferredAndTranslatedFallbackInGameDir) {
    const std::filesystem::path game_root("/virtual/MultiSourceGame");
    const std::filesystem::path extracted_path =
        game_root / "script_output" / "extracted_text.json";
    const std::filesystem::path translated_path =
        game_root / "script_output" / "translated_text.json";

    const std::string extracted_json =
        "{\"scene_raw\": {\"lines\": [{\"content\": \"「生テキスト」\"}]}}\n";
    const std::string translated_json =
        "{\"scene_tr\": {\"strings\": [{\"text\": \"「翻訳済み」\", "
        "\"translated\": \"\\\"Translated.\\\"\"}]}}\n";

    // 1. When both exist, `prefer_extracted_json == true` picks `extracted_text.json`
    // directly with 0 `decrypt_if_needed` calls.
    {
        InMemoryFileStore store;
        ProgrammableCryptSync crypt;
        store.put_file(extracted_path, extracted_json);
        store.put_file(translated_path, translated_json);

        ScriptRepository repo(store, crypt);
        CorpusLoadOptions opts;
        opts.allow_untranslated = true;
        opts.prefer_extracted_json = true;

        const Result<LoadedCorpus> res = repo.load_from_game_dir(game_root, opts);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        EXPECT_EQ(crypt.decrypt_calls, 0U);
        EXPECT_EQ(res.value().source_path, wide_to_utf8(extracted_path.wstring()));
        ASSERT_EQ(res.value().entries.size(), 1U);
        EXPECT_EQ(res.value().entries[0].jp_text, "「生テキスト」");
        EXPECT_EQ(res.value().entries[0].current_en, "");
    }

    // 2. When `extracted_text.json` is absent, `prefer_extracted_json == true`
    // decrypts if needed and falls back to `translated_text.json`.
    {
        InMemoryFileStore store;
        ProgrammableCryptSync crypt;
        crypt.on_decrypt = [&](const std::filesystem::path&) -> Status {
            store.put_file(translated_path, translated_json);
            return Status::ok();
        };

        ScriptRepository repo(store, crypt);
        CorpusLoadOptions opts;
        opts.allow_untranslated = true;
        opts.prefer_extracted_json = true;

        const Result<LoadedCorpus> res = repo.load_from_game_dir(game_root, opts);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        EXPECT_EQ(crypt.decrypt_calls, 1U);
        EXPECT_EQ(res.value().source_path, wide_to_utf8(translated_path.wstring()));
        ASSERT_EQ(res.value().entries.size(), 1U);
        EXPECT_EQ(res.value().entries[0].jp_text, "「翻訳済み」");
        EXPECT_EQ(res.value().entries[0].current_en, "\"Translated.\"");
    }

    // 3. When neither exists, returns ErrorCode::IoError.
    {
        InMemoryFileStore store;
        ProgrammableCryptSync crypt;
        ScriptRepository repo(store, crypt);
        CorpusLoadOptions opts;
        opts.allow_untranslated = true;
        opts.prefer_extracted_json = true;

        const Result<LoadedCorpus> res = repo.load_from_game_dir(game_root, opts);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::IoError);
    }

    // 4. Default options (`allow_untranslated == false`, `prefer_extracted_json == false`)
    // never fall back to `extracted_text.json`.
    {
        InMemoryFileStore store;
        ProgrammableCryptSync crypt;
        store.put_file(extracted_path, extracted_json);
        ScriptRepository repo(store, crypt);

        const Result<LoadedCorpus> res = repo.load_from_game_dir(game_root);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::IoError);
    }
}

TEST(DiskFileStoreTest, RemoveFileEnforcesEmptyDirectoryMissingAndRegularFileContracts) {
    struct ScopedTempDir {
        std::filesystem::path root;
        ScopedTempDir() {
            const auto tick = static_cast<unsigned long long>(
                std::chrono::steady_clock::now().time_since_epoch().count());
            root = std::filesystem::temp_directory_path() /
                   ("spot_checker_disk_remove_ut_" + std::to_string(tick));
            std::filesystem::create_directories(root);
        }
        ~ScopedTempDir() noexcept {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }
    };

    ScopedTempDir tmp;
    DiskFileStore store;

    // 1. Empty path -> InvalidArgument.
    const Status empty_st = store.remove_file({});
    EXPECT_FALSE(empty_st.is_ok());
    EXPECT_EQ(empty_st.code, ErrorCode::InvalidArgument);

    // 2. Existing directory -> IoError and directory survives untouched.
    const std::filesystem::path sub_dir = tmp.root / "subdir";
    std::filesystem::create_directories(sub_dir);
    const Status dir_st = store.remove_file(sub_dir);
    EXPECT_FALSE(dir_st.is_ok());
    EXPECT_EQ(dir_st.code, ErrorCode::IoError);
    EXPECT_TRUE(store.is_directory(sub_dir));

    // 3. Missing file -> Status::ok() (idempotent).
    const std::filesystem::path target_file = tmp.root / "sample.json";
    EXPECT_TRUE(store.remove_file(target_file).is_ok());

    // 4. Regular file -> deleted cleanly; repeat call remains Status::ok().
    ASSERT_TRUE(store.write_text_atomic(target_file, "{\"ok\":true}\n").is_ok());
    ASSERT_TRUE(store.exists(target_file));
    EXPECT_TRUE(store.remove_file(target_file).is_ok());
    EXPECT_FALSE(store.exists(target_file));
    EXPECT_TRUE(store.remove_file(target_file).is_ok());
}

TEST(TransactionalFilePlanTest, RollsBackExistingPreImagesAndRemovesNewFilesOnMidBatchOrPostCommitFailure) {
    const std::filesystem::path existing_a = "tx/existing_a.json";
    const std::filesystem::path new_b = "tx/new_b.json";
    const std::filesystem::path existing_c = "tx/existing_c.json";

    // 1. Empty plan invariants, reserve() non-mutation, and stage() read-fault strong guarantee.
    {
        InMemoryFileStore store;
        store.put_file(existing_a, "orig_a");

        TransactionalFilePlan plan;
        EXPECT_TRUE(plan.empty());
        EXPECT_EQ(plan.size(), 0U);
        plan.reserve(4U);
        EXPECT_TRUE(plan.empty());
        EXPECT_EQ(plan.size(), 0U);
        EXPECT_TRUE(plan.commit(store).is_ok());
        plan.rollback(store);
        EXPECT_EQ(store.raw_file(existing_a), "orig_a");

        store.fail_on_read_number(1U);
        const Status read_err = plan.stage(store, existing_a, "never_staged");
        EXPECT_FALSE(read_err.is_ok());
        EXPECT_EQ(read_err.code, ErrorCode::IoError);
        EXPECT_TRUE(plan.empty());
        EXPECT_EQ(plan.size(), 0U);
    }

    // 2. Mid-batch write fault on 3rd file restores existing_a and removes new_b.
    {
        InMemoryFileStore store;
        store.put_file(existing_a, "orig_a");
        store.put_file(existing_c, "orig_c");

        TransactionalFilePlan plan;
        ASSERT_TRUE(plan.stage(store, existing_a, "updated_a").is_ok());
        ASSERT_TRUE(plan.stage(store, new_b, "created_b").is_ok());
        plan.stage_with_pre_image(existing_c, "orig_c", "updated_c");
        EXPECT_FALSE(plan.empty());
        EXPECT_EQ(plan.size(), 3U);

        store.fail_on_write_number(3U);
        const Status st = plan.commit(store);
        EXPECT_FALSE(st.is_ok());
        EXPECT_EQ(st.code, ErrorCode::IoError);

        EXPECT_EQ(store.raw_file(existing_a), "orig_a");
        EXPECT_FALSE(store.exists(new_b));
        EXPECT_EQ(store.raw_file(existing_c), "orig_c");
    }

    // 3. Duplicate-path LIFO rollback + back-to-back rollback() idempotency.
    {
        InMemoryFileStore store;
        store.put_file(existing_a, "orig_a");

        TransactionalFilePlan plan;
        ASSERT_TRUE(plan.stage(store, existing_a, "v1_a").is_ok());
        plan.stage_with_pre_image(existing_a, "v1_a", "v2_a");
        ASSERT_TRUE(plan.stage(store, new_b, "created_b").is_ok());

        ASSERT_TRUE(plan.commit(store).is_ok());
        EXPECT_EQ(store.raw_file(existing_a), "v2_a");
        EXPECT_EQ(store.raw_file(new_b), "created_b");

        // First rollback walks [2 -> 1 -> 0]: removes new_b, writes v1_a, then writes orig_a.
        plan.rollback(store);
        EXPECT_EQ(store.raw_file(existing_a), "orig_a");
        EXPECT_FALSE(store.exists(new_b));

        // Second rollback must be an idempotent no-op (committed_count_ == 0).
        store.put_file(existing_a, "subsequent_external_write");
        store.put_file(new_b, "subsequent_new_b");
        plan.rollback(store);
        EXPECT_EQ(store.raw_file(existing_a), "subsequent_external_write");
        EXPECT_EQ(store.raw_file(new_b), "subsequent_new_b");
    }

    // 4. Valid -> Failing -> Valid reuse seam & stage_with_pre_image(std::nullopt) removal.
    {
        InMemoryFileStore store;
        store.put_file(existing_a, "orig_a");

        TransactionalFilePlan plan;
        ASSERT_TRUE(plan.stage(store, existing_a, "step1_a").is_ok());
        plan.stage_with_pre_image(new_b, std::nullopt, "step1_b");
        ASSERT_TRUE(plan.commit(store).is_ok());
        EXPECT_EQ(store.raw_file(existing_a), "step1_a");
        EXPECT_EQ(store.raw_file(new_b), "step1_b");

        // Roll back removes new_b (staged with std::nullopt pre-image) and restores orig_a.
        plan.rollback(store);
        EXPECT_EQ(store.raw_file(existing_a), "orig_a");
        EXPECT_FALSE(store.exists(new_b));

        // Failing re-commit on 2nd write rolls back 1st write and leaves plan clean.
        store.fail_on_write_number(2U);
        const Status fail_st = plan.commit(store);
        EXPECT_FALSE(fail_st.is_ok());
        EXPECT_EQ(fail_st.code, ErrorCode::IoError);
        EXPECT_EQ(store.raw_file(existing_a), "orig_a");
        EXPECT_FALSE(store.exists(new_b));

        // Subsequent valid commit succeeds cleanly after prior failure.
        store.clear_faults();
        ASSERT_TRUE(plan.commit(store).is_ok());
        EXPECT_EQ(store.raw_file(existing_a), "step1_a");
        EXPECT_EQ(store.raw_file(new_b), "step1_b");
    }
}

}  // namespace
}  // namespace spot_checker
