// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests for FAVORITE translator_logic: TSV escape decoding,
// TSV buffer and file parsing, exact lookup, CP932 key normalization with
// pinned byte vectors, and the legacy 1D fixed-column space-padding helper
// (calibrated 2D FVP pixel-box layout is covered in fvp_text_layout_ut.cpp).
#include "translator_logic.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>

#include <gtest/gtest.h>

namespace {

namespace fs = std::filesystem;

using translator_logic::DialogueContextRing;
using translator_logic::FindTranslation;
using translator_logic::FindTranslationContextual;
using translator_logic::kContextKeySeparator;
using translator_logic::kDefaultFvpColumnGridWidth;
using translator_logic::LoadTsvFile;
using translator_logic::MakeCompositeLookupKey;
using translator_logic::NormalizeCp932LookupKey;
using translator_logic::ParseTsvBuffer;
using translator_logic::TranslationMap;
using translator_logic::UnescapeInPlace;
using translator_logic::Utf8ToCp932Strict;
using translator_logic::WrapAsciiToColumnGrid;

constexpr std::size_t kEmptyLen = 0u;
constexpr std::size_t kUtf8BomBytes = 3u;
constexpr int kZeroEntries = 0;
constexpr int kExpectedParsedRows = 4;
constexpr std::size_t kExpectedTotalMapEntries = 5u;
constexpr std::size_t kZeroCols = 0u;
constexpr std::size_t kTenCols = 10u;
constexpr std::size_t kPrefix52 = 52u;
constexpr std::size_t kPadSixSpaces = 6u;
constexpr std::size_t kExpectedInitialFileRows = 2u;
constexpr std::size_t kExpectedAppendedFileRows = 3u;

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() /
                fs::u8path(std::string(prefix) + "_" + std::to_string(stamp));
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

bool WriteFileBytes(const fs::path& file_path, std::string_view bytes) {
    std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

std::string ReadFileBytes(const fs::path& file_path) {
    std::ifstream in(file_path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

struct UnescapeCase {
    const char* name;
    std::string_view input;
    std::string_view expected;
};

struct NormalizeCase {
    const char* name;
    std::string_view input;
    std::string_view expected;
};

struct WrapCase {
    const char* name;
    std::string input;
    std::size_t max_cols;
    std::string expected;
};

}  // namespace

TEST(TsvParser, UnescapeInPlaceHandlesEscapesLiteralBackslashAndUtf8Seams) {
    constexpr UnescapeCase kCases[] = {
        {"empty", "", ""},
        {"plain_ascii", "plain ascii", "plain ascii"},
        {"all_escapes", "a\\nb\\tc\\\\d\\re", "a\nb\tc\\d\re"},
        {"literal_backslash_before_n", "foo\\\\nbar", "foo\\nbar"},
        {"literal_backslash_before_t", "foo\\\\tbar", "foo\\tbar"},
        {"unknown_escape_preserved", "a\\qb", "a\\qb"},
        {"trailing_single_backslash", "trailing\\", "trailing\\"},
        {"trailing_double_backslash", "trailing\\\\", "trailing\\"},
        // UTF-8 'あ' (E3 81 82) ends in 0x82 (a CP932 lead byte); UTF-8 unescaping must
        // not treat UTF-8 continuation bytes as DBCS lead bytes.
        {"utf8_hiragana_before_escape", "あ\\nい", "あ\nい"},
        {"utf8_kanji_with_escapes", "表\\t能\\\\申\\r", "表\t能\\申\r"},
    };

    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        std::string value(c.input);
        UnescapeInPlace(value);
        EXPECT_EQ(value, c.expected);
    }
}

TEST(TsvParser, ParseTsvBufferHandlesBomAppendCrlfMultiTabMalformedAndNoFinalNewline) {
    TranslationMap empty_map;
    EXPECT_EQ(ParseTsvBuffer(nullptr, kEmptyLen, empty_map), kZeroEntries);
    EXPECT_EQ(ParseTsvBuffer("", kEmptyLen, empty_map), kZeroEntries);
    EXPECT_EQ(ParseTsvBuffer("\xEF\xBB\xBF", kUtf8BomBytes, empty_map), kZeroEntries);
    EXPECT_TRUE(empty_map.empty());

    TranslationMap map;
    map.emplace("existing", "Preserved");

    const std::string tsv =
        "\xEF\xBB\xBF"
        "表\\n能\tTable\\nPower\r\n"
        "literal\tkeep\\\\nverbatim\n"
        "multi\tfirst\tsecond\r\n"
        "\n"
        "\r\n"
        "missing_tab_line\n"
        "\tempty_key\n"
        "empty_value\t\n"
        "\t\n"
        "eof_key\teof_value";

    const int parsed = ParseTsvBuffer(tsv.data(), tsv.size(), map);
    EXPECT_EQ(parsed, kExpectedParsedRows);
    ASSERT_EQ(map.size(), kExpectedTotalMapEntries);
    EXPECT_EQ(map.at("existing"), "Preserved");
    EXPECT_EQ(map.at("表\n能"), "Table\nPower");
    EXPECT_EQ(map.at("literal"), "keep\\nverbatim");
    EXPECT_EQ(map.at("multi"), "first\tsecond");
    EXPECT_EQ(map.at("eof_key"), "eof_value");
}

TEST(TsvParser, LoadTsvFileValidatesIoErrorsAndPreservesPriorState) {
    const ScopedTempDir sandbox("fav_ut_load_tsv");
    const fs::path valid_first = sandbox.path() / "first.tsv";
    const fs::path empty_file = sandbox.path() / "empty.tsv";
    const fs::path malformed_file = sandbox.path() / "malformed.tsv";
    const fs::path valid_second = sandbox.path() / "second.tsv";
    const fs::path missing_file = sandbox.path() / "does_not_exist.tsv";

    const std::string first_payload =
        "\xEF\xBB\xBF"
        "クロ\tKuro\r\n"
        "表\tTable";
    ASSERT_TRUE(WriteFileBytes(valid_first, first_payload));
    ASSERT_TRUE(WriteFileBytes(empty_file, ""));
    ASSERT_TRUE(WriteFileBytes(malformed_file, "no_tab\n\tmissing_key\nmissing_val\t\n"));
    ASSERT_TRUE(WriteFileBytes(valid_second, "能\tAbility\n"));

    TranslationMap map;
    ASSERT_TRUE(LoadTsvFile(valid_first.u8string(), map));
    ASSERT_EQ(map.size(), kExpectedInitialFileRows);
    EXPECT_EQ(map.at("クロ"), "Kuro");
    EXPECT_EQ(map.at("表"), "Table");
    EXPECT_EQ(ReadFileBytes(valid_first), first_payload);

    // Failing loads must return false without mutating previously loaded entries.
    EXPECT_FALSE(LoadTsvFile(missing_file.u8string(), map));
    EXPECT_FALSE(LoadTsvFile(empty_file.u8string(), map));
    EXPECT_FALSE(LoadTsvFile(malformed_file.u8string(), map));
    ASSERT_EQ(map.size(), kExpectedInitialFileRows);
    EXPECT_EQ(map.at("クロ"), "Kuro");

    // Subsequent valid load appends cleanly after earlier failures.
    ASSERT_TRUE(LoadTsvFile(valid_second.u8string(), map));
    ASSERT_EQ(map.size(), kExpectedAppendedFileRows);
    EXPECT_EQ(map.at("能"), "Ability");
}

TEST(TsvParser, FindTranslationMatchesExactKeyOnly) {
    const TranslationMap empty_map;
    EXPECT_EQ(FindTranslation(empty_map, "missing"), nullptr);

    const TranslationMap map = {
        {"\x83\x4E\x83\x8D", "Kuro"},
        {"hello", "Hello"},
    };

    const std::string* const kuro = FindTranslation(map, "\x83\x4E\x83\x8D");
    ASSERT_NE(kuro, nullptr);
    EXPECT_EQ(*kuro, "Kuro");

    const std::string* const hello = FindTranslation(map, "hello");
    ASSERT_NE(hello, nullptr);
    EXPECT_EQ(*hello, "Hello");

    EXPECT_EQ(FindTranslation(map, " \x83\x4E\x83\x8D "), nullptr);
    EXPECT_EQ(FindTranslation(map, "Hello"), nullptr);
    EXPECT_EQ(FindTranslation(map, ""), nullptr);
}

TEST(TsvParser, ContextualLookupAndTwoSlotRingDisambiguateHomographsIdempotently) {
    // CP932 pinned strings:
    //   prev_a = "彼は黙った。"   (\x94\xDE\x82\xCD\x96\x黙 -> encode via Utf8ToCp932Strict)
    //   prev_b = "彼女は笑った。"
    //   cur    = "どういうこと？"
    std::string prev_a_cp932;
    std::string prev_b_cp932;
    std::string cur_norm_cp932;
    std::string cur_quoted_cp932;
    ASSERT_TRUE(Utf8ToCp932Strict("彼は黙った。", prev_a_cp932));
    ASSERT_TRUE(Utf8ToCp932Strict("彼女は笑った。", prev_b_cp932));
    ASSERT_TRUE(Utf8ToCp932Strict("どういうこと？", cur_norm_cp932));
    ASSERT_TRUE(Utf8ToCp932Strict("「どういうこと？」", cur_quoted_cp932));

    // Verify ASCII Unit Separator 0x1F survives Utf8ToCp932Strict intact.
    const std::string utf8_comp = std::string("彼女は笑った。") + kContextKeySeparator + "どういうこと？";
    std::string cp932_comp;
    ASSERT_TRUE(Utf8ToCp932Strict(utf8_comp, cp932_comp));
    EXPECT_EQ(cp932_comp, MakeCompositeLookupKey(prev_b_cp932, cur_norm_cp932));
    EXPECT_EQ(MakeCompositeLookupKey("", cur_norm_cp932), "");
    EXPECT_EQ(MakeCompositeLookupKey(prev_b_cp932, ""), "");

    TranslationMap map;
    map.emplace(cur_norm_cp932, "\"What did he mean?\"");
    map.emplace(cp932_comp, "\"What do you mean?\"");

    DialogueContextRing ring;
    EXPECT_EQ(ring.ObserveMainDialogueTurn(""), "");
    EXPECT_EQ(ring.ObserveMainDialogueTurn("_sprite_tag"), "");
    EXPECT_EQ(ring.ObserveMainDialogueTurn("graph_bs/CHR_Kuro"), "");
    EXPECT_EQ(ring.ObserveMainDialogueTurn(cp932_comp), "");

    // Scene 1: prev_a -> cur resolves fallback default "\"What did he mean?\"".
    EXPECT_EQ(ring.ObserveMainDialogueTurn(prev_a_cp932), "");
    const std::string_view prev1 = ring.ObserveMainDialogueTurn(cur_norm_cp932);
    EXPECT_EQ(prev1, prev_a_cp932);
    bool was_ctx = true;
    bool was_norm = false;
    const std::string* hit1 = FindTranslationContextual(
        map, prev1, cur_quoted_cp932, cur_norm_cp932, &was_ctx, &was_norm);
    ASSERT_NE(hit1, nullptr);
    EXPECT_EQ(*hit1, "\"What did he mean?\"");
    EXPECT_FALSE(was_ctx);
    EXPECT_TRUE(was_norm);

    // Scene 2: prev_b -> cur resolves composite "\"What do you mean?\"".
    EXPECT_EQ(ring.ObserveMainDialogueTurn(prev_b_cp932), cur_norm_cp932);
    const std::string_view prev2 = ring.ObserveMainDialogueTurn(cur_norm_cp932);
    EXPECT_EQ(prev2, prev_b_cp932);
    const std::string* hit2 = FindTranslationContextual(
        map, prev2, cur_quoted_cp932, cur_norm_cp932, &was_ctx, &was_norm);
    ASSERT_NE(hit2, nullptr);
    EXPECT_EQ(*hit2, "\"What do you mean?\"");
    EXPECT_TRUE(was_ctx);
    EXPECT_TRUE(was_norm);

    // Repeated per-frame / Alt-Tab redraws of cur MUST keep prev_b_cp932 idempotently!
    for (int redraw = 0; redraw < 3; ++redraw) {
        const std::string_view redraw_prev = ring.ObserveMainDialogueTurn(cur_norm_cp932);
        EXPECT_EQ(redraw_prev, prev_b_cp932);
        const std::string* redraw_hit = FindTranslationContextual(
            map, redraw_prev, cur_quoted_cp932, cur_norm_cp932, &was_ctx, &was_norm);
        ASSERT_NE(redraw_hit, nullptr);
        EXPECT_EQ(*redraw_hit, "\"What do you mean?\"");
        EXPECT_TRUE(was_ctx);
    }

    // Reset clears both ring slots cleanly.
    ring.Reset();
    EXPECT_TRUE(ring.prev_before_cur.empty());
    EXPECT_TRUE(ring.cur.empty());
}

TEST(NormalizeCp932, NormalizesPinnedCp932VectorsAndByteSeams) {
    EXPECT_EQ(NormalizeCp932LookupKey(nullptr, kEmptyLen), "");

    constexpr std::string_view kKuroAssetPath =
        "graph_bs/CHR_\x83\x4E\x83\x8D_\x8A\xEE_\x8E\x84\x95\x9E\x83\x6C\x83\x52U";

    constexpr NormalizeCase kCases[] = {
        {"empty", "", ""},
        {"all_ascii_spaces", "   ", ""},
        {"all_mixed_spaces", "\x81\x40 \x81\x40 ", ""},
        // "　 ？？？ 　" -> "？？？"
        {"mixed_outer_spaces",
         "\x81\x40 \x81\x48\x81\x48\x81\x48 \x81\x40",
         "\x81\x48\x81\x48\x81\x48"},
        // "「………」" -> "………"
        {"kagi_brackets",
         "\x81\x75\x81\x63\x81\x63\x81\x63\x81\x76",
         "\x81\x63\x81\x63\x81\x63"},
        // "　『　クロ　』　" -> "クロ"
        {"double_brackets_with_inner_spaces",
         "\x81\x40\x81\x77\x81\x40\x83\x4E\x83\x8D\x81\x40\x81\x78\x81\x40",
         "\x83\x4E\x83\x8D"},
        // "「「クロ」」" -> unwraps exactly one outer bracket pair -> "「クロ」"
        {"nested_brackets_unwrap_once",
         "\x81\x75\x81\x75\x83\x4E\x83\x8D\x81\x76\x81\x76",
         "\x81\x75\x83\x4E\x83\x8D\x81\x76"},
        // "「クロ』" -> mismatched pair stays untouched
        {"mismatched_brackets",
         "\x81\x75\x83\x4E\x83\x8D\x81\x78",
         "\x81\x75\x83\x4E\x83\x8D\x81\x78"},
        // "「クロ" and "クロ」" -> unmatched single bracket stays untouched
        {"opening_bracket_only",
         "\x81\x75\x83\x4E\x83\x8D",
         "\x81\x75\x83\x4E\x83\x8D"},
        {"closing_bracket_only",
         "\x83\x4E\x83\x8D\x81\x76",
         "\x83\x4E\x83\x8D\x81\x76"},
        // "「　」" -> empty after unwrapping and re-stripping
        {"empty_brackets", "\x81\x75\x81\x40\x81\x76", ""},
        // "　法拭院　" -> 0x40 trail-byte kanji preserved
        {"cp932_0x40_trail_byte_kanji",
         "\x81\x40\x96\x40\x90\x40\x89\x40\x81\x40",
         "\x96\x40\x90\x40\x89\x40"},
        // "「表能申ソ」" -> 0x5C trail-byte chars preserved
        {"cp932_0x5c_trail_byte_chars",
         "\x81\x75\x95\x5C\x94\x5C\x90\x5C\x83\x5C\x81\x76",
         "\x95\x5C\x94\x5C\x90\x5C\x83\x5C"},
        // Truncated CP932 lead bytes at EOF must not read out of bounds.
        {"truncated_lead_0x81_at_eof", "\x81\x40" "A\x81", "A\x81"},
        {"truncated_lead_0xe0_alone", "\xE0", "\xE0"},
        // Sign-bit single-byte seams: 0x7F, 0x80, 0xFF are not CP932 lead bytes.
        {"sign_bit_bytes_0x7f_0x80_0xff", " \x7F\x80\xFF ", "\x7F\x80\xFF"},
        // Non-dialogue asset identifier must pass through unmodified.
        {"asset_identifier_untouched", kKuroAssetPath, kKuroAssetPath},
    };

    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        EXPECT_EQ(NormalizeCp932LookupKey(c.input.data(), c.input.size()), c.expected);
    }
}

// Tests the legacy 1D fixed-column space-padding helper's exact column-pad math
// only (every multi-row fixture remains <= 3 rows so 4+ rows are never asserted
// as fitting FVP's stock 3-row dialogue box; calibrated 2D FVP width/height fit
// is owned by LayoutEnglishForFvpBox and tested in fvp_text_layout_ut.cpp).
TEST(WrapAsciiToColumnGrid, WrapsExactSeamsMultiRowAndBoundaryCases) {
    const std::string prefix52(kPrefix52, 'a');
    const std::string exact58_word(kDefaultFvpColumnGridWidth, 'a');

    const WrapCase kCases[] = {
        {"empty", "", kDefaultFvpColumnGridWidth, ""},
        {"zero_max_cols_returns_input", "hello world", kZeroCols, "hello world"},
        {"short_word_unchanged", "Chiwa", kDefaultFvpColumnGridWidth, "Chiwa"},
        {"screenshot_dialogue_alone",
         "It's okay. I promise, I promise. I won't ever let you be alone.",
         kDefaultFvpColumnGridWidth,
         "It's okay. I promise, I promise. I won't ever let you be  alone."},
        {"screenshot_dialogue_vivid",
         "The world that peeked back at us through the window was vivid and alive.",
         kDefaultFvpColumnGridWidth,
         "The world that peeked back at us through the window was   vivid and alive."},
        {"exact_57_col_seam_fits",
         prefix52 + " bbbb",
         kDefaultFvpColumnGridWidth,
         prefix52 + " bbbb"},
        {"exact_58_col_seam_fits",
         prefix52 + " bbbbb",
         kDefaultFvpColumnGridWidth,
         prefix52 + " bbbbb"},
        {"exact_59_col_seam_wraps",
         prefix52 + " bbbbbb",
         kDefaultFvpColumnGridWidth,
         prefix52 + std::string(kPadSixSpaces, ' ') + "bbbbbb"},
        {"exact_58_char_first_word_then_next",
         exact58_word + " next",
         kDefaultFvpColumnGridWidth,
         exact58_word + "next"},
        {"three_row_wrap",
         "aaaa bbb cccc ddd eeee",
         kTenCols,
         "aaaa bbb  cccc ddd  eeee"},
        {"word_longer_than_max_cols_alone",
         "supercalifragilistic",
         kTenCols,
         "supercalifragilistic"},
        {"repeated_spaces_preserved_within_row_and_dropped_at_break",
         "aaaa   bbb   cccc",
         kTenCols,
         "aaaa   bbbcccc"},
        {"repeated_spaces_padded_to_row_end_before_wrap",
         "aa  bb   cccc",
         kTenCols,
         "aa  bb    cccc"},
    };

    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        EXPECT_EQ(WrapAsciiToColumnGrid(c.input, c.max_cols), c.expected);
    }
}
