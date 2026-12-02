// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests for TSV builder escaping, flattening, conflict
// resolution, cache backfill, and asset/sprite filtering (build_tsv.h).
#include "build_tsv/build_tsv.h"
#include "common/util.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
namespace bt = fav::build_tsv;
namespace bj = boost::json;
using namespace fav;

namespace {

constexpr int kSuccessExitCode = 0;

class ScopedTempDir {
public:
    explicit ScopedTempDir(const char* name)
        : path_(fs::temp_directory_path() / fs::u8path(name)) {
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

std::string write_translated(const std::string& path, bj::array lines) {
    bj::object script;
    script["lines"] = std::move(lines);
    bj::object root;
    root["Sakura.hcb"] = std::move(script);
    write_file(path, bj::serialize(bj::value(std::move(root))));
    return path;
}

bj::object make_line(const char* jp, const char* en,
                     std::int64_t idx = -1, std::int64_t offset = -1) {
    bj::object o;
    if (idx >= 0) {
        o["idx"] = idx;
    }
    if (offset >= 0) {
        o["offset"] = offset;
    }
    o["content"] = jp;
    if (en != nullptr) {
        o["translated"] = en;
    }
    return o;
}

std::vector<std::string> read_lines(const std::string& p) {
    std::ifstream f(fs::u8path(p), std::ios::binary);
    std::vector<std::string> out;
    std::string l;
    while (std::getline(f, l)) {
        if (!l.empty() && l.back() == '\r') {
            l.pop_back();
        }
        if (!l.empty()) {
            out.push_back(l);
        }
    }
    return out;
}

bool has_tmp_files(const fs::path& dir) {
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() == ".tmp") {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST(BuildTsv, EscapeForTsvHandlesTabsBackslashesAndUtf8Boundaries) {
    struct EscapeCase {
        const char* name;
        std::string_view input;
        std::string_view expected;
    };

    static constexpr EscapeCase kCases[] = {
        {"empty", "", ""},
        {"plain_ascii", "plain text", "plain text"},
        {"single_tab", "a\tb", "a\\tb"},
        {"single_backslash", "a\\b", "a\\\\b"},
        {"backslash_before_tab_not_double_escaped", "a\\b\tc", "a\\\\b\\tc"},
        {"consecutive_backslashes_and_tabs", "\\\\\t\t", "\\\\\\\\" "\\t\\t"},
        {"utf8_japanese_with_tab", "噂の\tクロ", "噂の\\tクロ"},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        const std::string out = bt::escape_for_tsv(std::string(tc.input));
        EXPECT_EQ(out.find('\t'), std::string::npos);
        EXPECT_EQ(out, tc.expected);
    }
}

TEST(BuildTsv, FlattenCollapsesAllNewlineFormsAndUnicodePadding) {
    struct FlattenCase {
        const char* name;
        std::string_view input;
        std::string_view expected;
    };

    static constexpr FlattenCase kCases[] = {
        {"empty", "", ""},
        {"crlf_becomes_space", "a\r\nb", "a b"},
        {"cr_and_lf_become_spaces", "a\rb\nc", "a b c"},
        {"ascii_padding_stripped", "  padded  ", "padded"},
        {"ideographic_space_padding_stripped", "　Kuro　", "Kuro"},
        {"mixed_ideographic_and_ascii_padding", "　 ？？？ 　", "？？？"},
        {"only_newlines_becomes_empty", "\r\n\n\r", ""},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        EXPECT_EQ(bt::flatten(std::string(tc.input)), tc.expected);
    }
}

TEST(BuildTsv, NormalizeLookupKeyUnwrapsOuterCornerQuotesAndWhitespace) {
    struct NormCase {
        const char* name;
        std::string_view input;
        std::string_view expected;
    };

    static constexpr NormCase kCases[] = {
        {"empty", "", ""},
        {"padded_narration", "　静かな夜だった。　", "静かな夜だった。"},
        {"kagi_brackets", "　「　どういうこと？　」　", "どういうこと？"},
        {"nijuu_brackets", "『お兄ちゃん、起きて！』", "お兄ちゃん、起きて！"},
        {"nested_unwraps_once", "「「クロ」」", "「クロ」"},
        {"mismatched_untouched", "「クロ』", "「クロ』"},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        EXPECT_EQ(bt::normalize_lookup_key(std::string(tc.input)), tc.expected);
    }
}

TEST(BuildTsv, RunBuildEmitsMostFrequentFallbackAndPredecessorQualifiedHomographs) {
    const ScopedTempDir temp("fav_ut_build_tsv_rows");
    const std::string in = (temp.path() / "translated.json").u8string();
    const std::string cache = (temp.path() / "cache.json").u8string();
    const std::string out = (temp.path() / "table.tsv").u8string();

    // "どういうこと？" appears 3 times:
    //   1) after "彼は黙った。" -> "\"What did he mean?\"" (non-default, count=1)
    //   2) after "彼女は笑った。" -> "\"What do you mean?\"" (most-frequent, count=2)
    //   3) after "ハルは首を傾げた。" -> "\"What do you mean?\"" (most-frequent, count=2)
    // Assets, sprite tags, pure-ASCII voice IDs, and speaker nameplates (idx 0..115)
    // must NOT advance `prev_jp_norm`!
    write_translated(in, bj::array{
        make_line("　クロ　", "　クロ　", 0, 80),
        make_line("　　ぼく　　", "boku", 114, 6500),
        make_line("　サブ５　", "　サブ５　", 62, 3200),
        make_line("KURO_0001", "KURO_0001", 120, 7000),
        make_line("　彼は黙った。", "He fell silent.", 4000, 50000),
        make_line("_私服ネコ", "_私服ネコ", 4001, 50020),
        make_line("KURO_0002", "KURO_0002", 4002, 50040),
        make_line("どういうこと？", "\"What did he mean?\"", 4003, 50060),
        make_line("彼女は笑った。", "\"She smiled.\"", 4004, 50100),
        make_line("graph_bs/CHR_クロ_基_私服ネコU", "graph_bs/CHR_クロ_基_私服ネコU", 4005, 50120),
        make_line("どういうこと？", "\"What do you mean?\"", 4006, 50140),
        make_line("ハルは首を傾げた。", "Haru tilted her head.", 4007, 50180),
        make_line("どういうこと？", "\"What do you mean?\"", 4008, 50200),
        make_line("い", "い", 4009, 50220),                    // stale untranslated -> backfilled by cache
        make_line("う", nullptr, 4010, 50240),                 // missing & absent from cache -> skipped
        make_line("え\tpadded", "with\ttab\\x", 4011, 50260),  // tabs & backslashes escaped
        make_line("お", "line1\r\nline2", 4012, 50280),        // newlines flattened
    });
    bj::object c;
    c["い"] = "Ii";
    write_file(cache, bj::serialize(bj::value(std::move(c))));

    ASSERT_EQ(bt::run_build(in, cache, out), kSuccessExitCode);
    EXPECT_FALSE(has_tmp_files(temp.path()));

    const auto rows = read_lines(out);
    for (const auto& row : rows) {
        EXPECT_EQ(std::count(row.begin(), row.end(), '\t'), 1) << row;
    }

    const auto has_row = [&](const std::string& expected_row) {
        return std::find(rows.begin(), rows.end(), expected_row) != rows.end();
    };

    // Most-frequent EN ("\"What do you mean?\"", count 2 > 1) wins fallback row:
    EXPECT_TRUE(has_row("どういうこと？\t\"What do you mean?\""));
    // Non-default occurrence preceded by "彼は黙った。" (ignoring _私服ネコ and KURO_0002!)
    // emits composite `<prev>\x1F<cur>\t<en>`:
    EXPECT_TRUE(has_row(std::string("彼は黙った。") + bt::kContextSeparator +
                        "どういうこと？\t\"What did he mean?\""));
    // Speaker nameplates emit clean badges ("ぼく" -> "Me", NEVER "boku"!; "サブ５" -> "Sub 5"):
    EXPECT_TRUE(has_row("クロ\tKuro"));
    EXPECT_TRUE(has_row("ぼく\tMe"));
    EXPECT_FALSE(has_row("ぼく\tboku"));
    EXPECT_TRUE(has_row("サブ５\tSub 5"));
    // Cache backfill, escaping, and newline flattening preserved:
    EXPECT_TRUE(has_row("い\tIi"));
    EXPECT_TRUE(has_row("え\\tpadded\twith\\ttab\\\\x"));
    EXPECT_TRUE(has_row("お\tline1 line2"));
}

TEST(BuildTsv, CollidingSpeakerBadgeUsesPaddedKeyWithoutOverwritingProseLine) {
    const ScopedTempDir temp("fav_ut_build_tsv_badge_collision");
    const std::string in = (temp.path() / "translated.json").u8string();
    const std::string cache = (temp.path() / "cache.json").u8string();
    const std::string out = (temp.path() / "table.tsv").u8string();

    write_translated(in, bj::array{
        make_line("　　ぼく　　", "boku", 114, 6500),
        make_line("　猫　", "　猫　", 80, 4800),
        make_line("ぼく", "\"Me?\"", 5000, 60000),
        make_line("　猫", "A stray cat.", 5001, 60040),
    });

    ASSERT_EQ(bt::run_build(in, cache, out), kSuccessExitCode);
    const auto rows = read_lines(out);
    const auto has_row = [&](const std::string& expected_row) {
        return std::find(rows.begin(), rows.end(), expected_row) != rows.end();
    };

    // Prose lines keep their prose translations (never "boku" or Title-Case "Cat"):
    EXPECT_TRUE(has_row("ぼく\t\"Me?\""));
    EXPECT_TRUE(has_row("猫\tA stray cat."));
    // Colliding speaker badges emit their exact padded bytecode key for TextBuff 8:
    EXPECT_TRUE(has_row("　　ぼく　　\tMe"));
    EXPECT_TRUE(has_row("　猫　\tCat"));
}

TEST(BuildTsv, ResolvesTrimmedNameplatesAndExcludesSpriteTagsAndAssetPaths) {
    const ScopedTempDir temp("fav_ut_build_tsv_filters");
    const std::string in = (temp.path() / "translated.json").u8string();
    const std::string cache = (temp.path() / "cache.json").u8string();
    const std::string out = (temp.path() / "table.tsv").u8string();

    write_translated(in, bj::array{
        make_line("　 ？？？ 　", "　 ？？？ 　"),
        make_line("_私服めがね_吹出R", "_Casual glasses_Bubble R"),
        make_line("_私服ネコ", "_Casual cat"),
        make_line("graph_bs/CHR_クロ_基_私服ネコU", "graph_bs/CHR_Kuro_Base_CatU"),
        make_line("graph_bs/CHR_ましろ", "graph_bs/CHR_Mashiro"),
    });
    bj::object c;
    c["？？？"] = "???";
    c["graph_bs/CHR_クロ_基_私服ネコU"] = "ShouldNotLeak";
    c["_私服ネコ"] = "ShouldNotLeakEither";
    write_file(cache, bj::serialize(bj::value(std::move(c))));

    ASSERT_EQ(bt::run_build(in, cache, out), kSuccessExitCode);
    const auto rows = read_lines(out);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0], "？？？\t???");
}

TEST(BuildTsv, FiltersFailedNonAsciiAndLeakedJpRowsWithCleanCacheFallback) {
    const ScopedTempDir temp("fav_ut_build_tsv_failed_filter");
    const std::string in = (temp.path() / "translated.json").u8string();
    const std::string cache = (temp.path() / "cache.json").u8string();
    const std::string out = (temp.path() / "table.tsv").u8string();

    write_translated(in, bj::array{
        make_line("朝が来た。", "Morning came."),
        make_line("十夜", "Tōya"),             // non-ASCII in JSON -> clean cache fallback
        make_line("姫織", "Himeōri"),          // non-ASCII in JSON & cache -> dropped
        make_line("桜の夜", "Cherry 桜 night"), // leaked JP in JSON -> dropped
        make_line("風の音", "風の音"),          // stale JP + non-ASCII cache -> dropped
    });
    bj::object c;
    c["十夜"] = "Toya";
    c["姫織"] = "Himeōri";
    c["風の音"] = "Wind\xC3\xA9sound";  // UTF-8 'é' (>= 0x80)
    write_file(cache, bj::serialize(bj::value(std::move(c))));

    ASSERT_EQ(bt::run_build(in, cache, out), kSuccessExitCode);
    EXPECT_FALSE(has_tmp_files(temp.path()));

    const auto rows = read_lines(out);
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0], "朝が来た。\tMorning came.");
    EXPECT_EQ(rows[1], "十夜\tToya");
}

TEST(BuildTsv, MissingTranslatedDocumentFailsWithoutWritingTsv) {
    const ScopedTempDir temp("fav_ut_build_tsv_missing");
    const fs::path missing_in = temp.path() / "does_not_exist.json";
    const fs::path cache = temp.path() / "cache.json";
    const fs::path out = temp.path() / "table.tsv";

    bool failed = false;
    try {
        failed = (bt::run_build(missing_in.u8string(), cache.u8string(), out.u8string()) !=
                  kSuccessExitCode);
    } catch (const std::exception&) {
        failed = true;
    }
    EXPECT_TRUE(failed);
    EXPECT_FALSE(fs::exists(out));
}
