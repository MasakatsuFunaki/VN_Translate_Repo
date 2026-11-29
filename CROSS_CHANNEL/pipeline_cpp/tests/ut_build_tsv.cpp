// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Runtime TSV builder unit tests: escape order, deduplication rules, glossary
// top-up, LF line endings, and optional game-dir deploy copy.
#include "build_tsv/build_tsv.h"
#include "common/util.h"
#include "translate/glossary.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace bj = boost::json;
namespace fs = std::filesystem;
namespace bt = crc::build_tsv;
using namespace crc;

namespace {

constexpr int kJsonIndent = 1;
constexpr int kBuildSuccessExitCode = 0;
constexpr int kBuildErrorExitCode = 1;

struct EscapeCase {
    std::string_view label;
    std::string_view input;
    std::string_view expected;
};

struct Scratch {
    fs::path dir;
    Scratch() {
        static std::atomic<unsigned int> seq{0};
        dir = fs::temp_directory_path() / fs::u8path("crc_ut_tsv_" + std::to_string(++seq));
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
};

std::string write_translated_doc(const Scratch& s,
                                 const std::vector<std::pair<std::string, std::string>>& rows) {
    bj::array strings;
    for (const auto& [jp, en] : rows) {
        bj::object o;
        o["offset"] = 0;
        o["type"] = "dialogue";
        o["speaker"] = "";
        o["text"] = jp;
        o["translated"] = en;
        strings.push_back(std::move(o));
    }
    bj::object sn;
    sn["strings"] = std::move(strings);
    bj::object root;
    root["sn.bin"] = std::move(sn);

    const std::string in = (s.dir / "translated_text.json").u8string();
    write_file_text(in, json_pretty(bj::value(std::move(root)), kJsonIndent));
    return in;
}

// Writes a minimal translated_text.json and runs the builder; returns the TSV.
std::string build(const Scratch& s, const std::vector<std::pair<std::string, std::string>>& rows) {
    const std::string in = write_translated_doc(s, rows);
    const std::string out = (s.dir / "translations.tsv").u8string();
    // A game dir that does not exist keeps the deploy branch out of the test.
    EXPECT_EQ(bt::run_build(in, out, (s.dir / "no_such_game" / "translations.tsv").u8string()),
              kBuildSuccessExitCode);
    const Bytes raw = read_file(out);
    return std::string(reinterpret_cast<const char*>(raw.data()), raw.size());
}

std::vector<std::string> lines_of(const std::string& tsv) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < tsv.size()) {
        const std::size_t nl = tsv.find('\n', pos);
        if (nl == std::string::npos) {
            break;
        }
        out.push_back(tsv.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return out;
}

std::size_t glossary_rows() {
    std::size_t n = 0;
    for (const auto& [jp, en] : crc::translate::name_translations_ordered()) {
        if (!jp.empty() && !en.empty() && jp != en) {
            ++n;
        }
    }
    return n;
}

}  // namespace

TEST(BuildTsv, EscapeOrderTable) {
    constexpr EscapeCase kCases[] = {
        {"empty", "", ""},
        {"plain", "plain", "plain"},
        {"backslash", "a\\b", "a\\\\b"},
        {"tab", "a\tb", "a\\tb"},
        {"cr", "a\rb", "a\\rb"},
        {"lf", "a\nb", "a\\nb"},
        {"utf8_with_tab", "日本\t語", "日本\\t語"},
        // Backslash is escaped first so subsequent escapes do not get doubled.
        {"backslash_before_controls", "\\\t\r\n", "\\\\\\t\\r\\n"},
    };
    for (const EscapeCase& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(bt::esc(std::string(tc.input)), tc.expected);
    }
}

TEST(BuildTsv, DropsPassthroughAndEmptyTranslations) {
    Scratch s;
    const std::string tsv = build(s, {{"あ", "あ"},
                                      {"い", ""},
                                      {"", "orphan"},
                                      {"う", "u"}});
    const auto rows = lines_of(tsv);
    ASSERT_EQ(rows.size(), 1u + glossary_rows());
    EXPECT_EQ(rows[0], "う\tu");
}

TEST(BuildTsv, DuplicateJpLastWinsFirstPosition) {
    Scratch s;
    const std::string tsv = build(s, {{"あ", "first"},
                                      {"い", "middle"},
                                      {"あ", "last"}});
    const auto rows = lines_of(tsv);
    ASSERT_EQ(rows.size(), 2u + glossary_rows());
    EXPECT_EQ(rows[0], "あ\tlast");
    EXPECT_EQ(rows[1], "い\tmiddle");
}

TEST(BuildTsv, NameTranslationsAppendedOnlyWhenAbsent) {
    Scratch s;
    const auto& glossary = crc::translate::name_translations_ordered();
    ASSERT_GE(glossary.size(), 2u);
    const std::string& first_jp = glossary[0].first;
    const std::string& first_en = glossary[0].second;
    const std::string& second_jp = glossary[1].first;
    const std::string& second_en = glossary[1].second;

    const std::string tsv = build(s, {{first_jp, "Override-from-dialogue"}});
    const auto rows = lines_of(tsv);
    ASSERT_EQ(rows.size(), glossary_rows());
    EXPECT_EQ(rows[0], first_jp + "\tOverride-from-dialogue");
    EXPECT_EQ(rows[1], second_jp + "\t" + second_en);
    const std::string suppressed = first_jp + "\t" + first_en;
    for (const auto& r : rows) {
        EXPECT_NE(r, suppressed);
    }
}

TEST(BuildTsv, TsvUsesLfNotCrlfAndDeploysWhenGameDirExists) {
    Scratch s;
    const std::string in = write_translated_doc(s, {{"あ\r\nい", "a\r\nb"}});
    const fs::path out_path = s.dir / "translations.tsv";
    const fs::path game_dir = s.dir / "game_install";
    fs::create_directories(game_dir);
    const fs::path game_tsv = game_dir / "translations.tsv";

    ASSERT_EQ(bt::run_build(in, out_path.u8string(), game_tsv.u8string()), kBuildSuccessExitCode);
    const Bytes raw = read_file(out_path.u8string());
    EXPECT_EQ(read_file(game_tsv.u8string()), raw);

    const std::string tsv(reinterpret_cast<const char*>(raw.data()), raw.size());
    EXPECT_EQ(tsv.find('\r'), std::string::npos);
    const auto rows = lines_of(tsv);
    ASSERT_EQ(rows.size(), 1u + glossary_rows());
    EXPECT_EQ(rows[0], "あ\\r\\nい\ta\\r\\nb");
}

TEST(BuildTsv, MissingInputIsAnErrorWithoutCreatingOutput) {
    Scratch s;
    const fs::path out_path = s.dir / "o.tsv";
    EXPECT_EQ(bt::run_build((s.dir / "nope.json").u8string(), out_path.u8string(),
                            (s.dir / "no_such_game" / "t.tsv").u8string()),
              kBuildErrorExitCode);
    EXPECT_FALSE(fs::exists(out_path));
}

TEST(BuildTsv, NormalizeSymbolLineToAsciiCoversAllPartitionsAndRejectsInvalidInputs) {
    struct SymbolCase {
        std::string_view label;
        std::string_view input;
        std::optional<std::string_view> expected;
    };
    constexpr SymbolCase kCases[] = {
        {"short_ellipsis_quotes", "「……」", "\"...\""},
        {"medium_ellipsis_quotes", "「…………」", "\"......\""},
        {"long_ellipsis_capped_drops_period", "……………………。", "........."},
        {"single_dash", "―", "--"},
        {"medium_dash_run", "「―――」", "\"---\""},
        {"long_dash_run_capped", "「――――――――――――」", "\"------\""},
        {"fullwidth_ascii_and_comma_space", "「ＹＥＳ、ＢＯＳＳ」", "\"YES, BOSS\""},
        {"fullwidth_space_and_bang", "「ＹＯＵ\u3000ＷＩＮ！」", "\"YOU WIN!\""},
        {"halfwidth_wave_art", "「wwwﾍ√ﾚvvwwﾍ√~~」", "\"www^Vvvvww^V~~\""},
        {"censored_shapes", "「○×▽□」", "\"OxV#\""},
        {"directional_arrow_white_quotes", "『↑』", "'Up'"},
        {"circled_number_and_dash", "③―――", "(3)---"},
        {"dagger_and_period", "†。", "+."},
        {"music_note_tilde", "「～♪」", "\"~~\""},
        {"preserves_engine_newline_token", "「%N……」", "\"%N...\""},
        {"preserves_engine_dollar_amp_token", "「$&！」", "\"$&!\""},
        {"reject_empty", "", std::nullopt},
        {"reject_whitespace_only", "\u3000  ", std::nullopt},
        {"reject_already_ascii", "OK", std::nullopt},
        {"reject_kana_line", "ごっ", std::nullopt},
        {"reject_pua_spacer", "\xEF\xA3\xB3\u3000%N", std::nullopt},
        {"reject_c0_control", "\x07" "！", std::nullopt},
        {"reject_unmapped_symbol", "★", std::nullopt},
    };
    for (const SymbolCase& tc : kCases) {
        SCOPED_TRACE(tc.label);
        const auto actual = bt::normalize_symbol_line_to_ascii(std::string(tc.input));
        if (!tc.expected.has_value()) {
            EXPECT_EQ(actual, std::nullopt);
            continue;
        }
        ASSERT_TRUE(actual.has_value());
        EXPECT_EQ(*actual, *tc.expected);
    }
}

TEST(BuildTsv, NormalizesSymbolPassthroughsWithoutOverwritingRealTranslations) {
    Scratch s;
    const std::string tsv = build(s, {{"「……」", "「……」"},
                                      {"「？」", "Custom?"},
                                      {"「？」", "「？」"},
                                      {"ごっ", "ごっ"},
                                      {"\xEF\xA3\xB3\u3000%N", "\xEF\xA3\xB3\u3000%N"}});
    const auto rows = lines_of(tsv);
    ASSERT_EQ(rows.size(), 2u + glossary_rows());
    EXPECT_EQ(rows[0], "「……」\t\"...\"");
    EXPECT_EQ(rows[1], "「？」\tCustom?");
}
