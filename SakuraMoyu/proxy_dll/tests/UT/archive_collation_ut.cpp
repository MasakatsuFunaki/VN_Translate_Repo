// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests for CP932 ja-JP archive collation (CompareCp932JaJp)
// and strict UTF-8 -> CP932 conversion (Utf8ToCp932Strict).
#include "translator_logic.h"

#include <cstddef>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

namespace {

using translator_logic::CompareCp932JaJp;
using translator_logic::FormatUnsupportedCodePageMessage;
using translator_logic::IsSupportedHostCodePage;
using translator_logic::kRequiredJapaneseCodePage;
using translator_logic::Utf8ToCp932Strict;

constexpr int kEqual = 0;
constexpr int kNullLess = -1;
constexpr int kNullGreater = 1;
constexpr unsigned int kCpZero = 0u;
constexpr unsigned int kCpJustBelowJapanese = 931u;
constexpr unsigned int kCpJustAboveJapanese = 933u;
constexpr unsigned int kCpGbk = 936u;
constexpr unsigned int kCpKorean = 949u;
constexpr unsigned int kCpWesternLatin = 1252u;
constexpr unsigned int kCpUtf8 = 65001u;
constexpr std::size_t kStackBufferThresholdMinusOne = 255u;
constexpr std::size_t kStackBufferThresholdExact = 256u;
constexpr std::size_t kStackBufferThresholdPlusOne = 257u;
constexpr std::size_t kHeapFallbackPrefixLen = 320u;

// Pinned CP932 byte vectors verified against retail FVP archive TOCs and JIS X 0208.
// CHR_クロ_基_私服ネコU (graph_bs.bin entry #106)
constexpr char kKuroCasualCatUpper[] =
    "\x43\x48\x52\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x8E\x84\x95\x9E\x83\x6C\x83\x52\x55";
// chr_クロ_基_私服ネコu (lowercase ASCII variant for case-folding checks)
constexpr char kKuroCasualCatLower[] =
    "\x63\x68\x72\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x8E\x84\x95\x9E\x83\x6C\x83\x52\x75";
// CHR_クロ_基_制服_ネコ_表情 (graph_bs.bin entry #110; en-US/en-DE inverts 私 vs 制)
constexpr char kKuroUniformCatExpr[] =
    "\x43\x48\x52\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x90\xA7\x95\x9E\x5F\x83\x6C\x83\x52"
    "\x5F\x95\x5C\x8F\xEE";
// CHR_姫織_基_魔法少女U_表情 (contains 0x40 trail byte in 法 and 0x5C trail byte in 表)
constexpr char kHioriMagicalGirlExpr[] =
    "\x43\x48\x52\x5F\x95\x50\x90\x44\x5F\x8A\xEE\x5F\x96\x82\x96\x40\x8F\xAD\x8F\x97\x55"
    "\x5F\x95\x5C\x8F\xEE";
// CHR_姫織_基_巫女 (en-US/en-DE inverts 魔 U+9B54 vs 巫 U+5DEB)
constexpr char kHioriShrineMaiden[] =
    "\x43\x48\x52\x5F\x95\x50\x90\x44\x5F\x8A\xEE\x5F\x9B\xDE\x8F\x97";
// Single kanji CP932 bytes: 私 (8E 84) < 制 (90 A7) in ja-JP JIS order.
constexpr char kKanjiShi[] = "\x8E\x84";
constexpr char kKanjiSei[] = "\x90\xA7";

struct CollationOrderCase {
    const char* name;
    const char* lesser;
    const char* greater;
};

struct StrictEncodeSuccessCase {
    const char* name;
    std::string_view utf8;
    std::string_view expected_cp932;
};

struct StrictEncodeFailureCase {
    const char* name;
    std::string_view input;
};

}  // namespace

TEST(ArchiveCollation, CompareCp932JaJpOrdersArchiveInversionsAndAsciiWordSort) {
    constexpr CollationOrderCase kCases[] = {
        {"kuro_casual_before_uniform", kKuroCasualCatUpper, kKuroUniformCatExpr},
        {"hiori_magical_girl_before_shrine_maiden", kHioriMagicalGirlExpr, kHioriShrineMaiden},
        {"ascii_word_sort_line_underscore_before_digit", "line_c", "line2_a"},
        {"ascii_word_sort_staff_underscore_before_digit", "staff_frame2", "staff1"},
        {"empty_before_ascii", "", "a"},
        {"empty_before_cp932_kanji", "", kKanjiShi},
    };

    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        EXPECT_LT(CompareCp932JaJp(c.lesser, c.greater, true), kEqual);
        EXPECT_GT(CompareCp932JaJp(c.greater, c.lesser, true), kEqual);
        EXPECT_LT(CompareCp932JaJp(c.lesser, c.greater, false), kEqual);
        EXPECT_GT(CompareCp932JaJp(c.greater, c.lesser, false), kEqual);
    }
}

TEST(ArchiveCollation, CompareCp932JaJpEnforcesCaseSensitivityAndNullContract) {
    EXPECT_EQ(CompareCp932JaJp(kKuroCasualCatLower, kKuroCasualCatUpper, true), kEqual);
    EXPECT_EQ(CompareCp932JaJp(kKuroCasualCatUpper, kKuroCasualCatLower, true), kEqual);
    EXPECT_LT(CompareCp932JaJp(kKuroCasualCatLower, kKuroCasualCatUpper, false), kEqual);
    EXPECT_GT(CompareCp932JaJp(kKuroCasualCatUpper, kKuroCasualCatLower, false), kEqual);

    const std::string distinct_copy(kKuroCasualCatUpper);
    EXPECT_EQ(CompareCp932JaJp(kKuroCasualCatUpper, kKuroCasualCatUpper, false), kEqual);
    EXPECT_EQ(CompareCp932JaJp(kKuroCasualCatUpper, distinct_copy.c_str(), false), kEqual);
    EXPECT_EQ(CompareCp932JaJp(kKuroCasualCatUpper, distinct_copy.c_str(), true), kEqual);
    EXPECT_EQ(CompareCp932JaJp("", "", false), kEqual);
    EXPECT_EQ(CompareCp932JaJp("", "", true), kEqual);

    for (const bool ignore_case : {false, true}) {
        SCOPED_TRACE(ignore_case ? "ignore_case=true" : "ignore_case=false");
        EXPECT_EQ(CompareCp932JaJp(nullptr, nullptr, ignore_case), kEqual);
        EXPECT_EQ(CompareCp932JaJp(nullptr, "", ignore_case), kNullLess);
        EXPECT_EQ(CompareCp932JaJp(nullptr, "a", ignore_case), kNullLess);
        EXPECT_EQ(CompareCp932JaJp("", nullptr, ignore_case), kNullGreater);
        EXPECT_EQ(CompareCp932JaJp("a", nullptr, ignore_case), kNullGreater);
    }
}

TEST(ArchiveCollation, CompareCp932JaJpPreservesCollationAcrossStackAndHeapThresholds) {
    constexpr std::size_t kPrefixLengths[] = {
        kStackBufferThresholdMinusOne,
        kStackBufferThresholdExact,
        kStackBufferThresholdPlusOne,
        kHeapFallbackPrefixLen,
    };

    for (const std::size_t prefix_len : kPrefixLengths) {
        SCOPED_TRACE(prefix_len);
        const std::string prefix(prefix_len, 'A');

        const std::string long_shi = prefix + kKanjiShi;
        const std::string long_sei = prefix + kKanjiSei;
        EXPECT_LT(CompareCp932JaJp(long_shi.c_str(), long_sei.c_str(), true), kEqual);
        EXPECT_GT(CompareCp932JaJp(long_sei.c_str(), long_shi.c_str(), true), kEqual);
        EXPECT_LT(CompareCp932JaJp(long_shi.c_str(), long_sei.c_str(), false), kEqual);
        EXPECT_EQ(CompareCp932JaJp(long_shi.c_str(), std::string(long_shi).c_str(), false), kEqual);

        const std::string long_word_under = prefix + "_c";
        const std::string long_word_digit = prefix + "2_a";
        EXPECT_LT(CompareCp932JaJp(long_word_under.c_str(), long_word_digit.c_str(), true),
                  kEqual);

        const std::string long_lower = prefix + "u";
        const std::string long_upper = prefix + "U";
        EXPECT_EQ(CompareCp932JaJp(long_lower.c_str(), long_upper.c_str(), true), kEqual);
        EXPECT_LT(CompareCp932JaJp(long_lower.c_str(), long_upper.c_str(), false), kEqual);
    }
}

TEST(ArchiveCollation, Utf8ToCp932StrictMapsPinnedVectorsAndRejectsCorruptOrUnmappable) {
    constexpr StrictEncodeSuccessCase kValidCases[] = {
        {"empty", "", ""},
        {"ascii_asset_path", "graph_bs/line_c", "graph_bs/line_c"},
        {"cp932_0x5c_trail_bytes", "表能申ソ噂", "\x95\x5C\x94\x5C\x90\x5C\x83\x5C\x89\x5C"},
        {"cp932_0x40_trail_bytes", "法拭院　", "\x96\x40\x90\x40\x89\x40\x81\x40"},
        {"kuro_archive_entry", "CHR_クロ_基_私服ネコU", kKuroCasualCatUpper},
    };

    for (const auto& c : kValidCases) {
        SCOPED_TRACE(c.name);
        std::string out = "stale-value";
        EXPECT_TRUE(Utf8ToCp932Strict(c.utf8, out));
        EXPECT_EQ(out, c.expected_cp932);
    }

    constexpr StrictEncodeFailureCase kInvalidCases[] = {
        {"lone_continuation_byte", std::string_view("\x80", 1u)},
        {"truncated_two_byte_utf8", std::string_view("\xC3", 1u)},
        {"truncated_three_byte_jp", std::string_view("\xE3\x81", 2u)},
        {"overlong_utf8_slash", std::string_view("\xC0\xAF", 2u)},
        {"invalid_0xff_byte", std::string_view("\xFF", 1u)},
        {"best_fit_accented_e_acute", "caf\xC3\xA9"},
        {"best_fit_macron_o", "s\xC5\x8D"},
        {"unmappable_emoji_blossom", "\xF0\x9F\x8C\xB8"},
    };

    for (const auto& c : kInvalidCases) {
        SCOPED_TRACE(c.name);
        std::string out = "must-be-cleared";
        EXPECT_FALSE(Utf8ToCp932Strict(c.input, out));
        EXPECT_TRUE(out.empty());
    }

    // Valid -> Failing -> Valid state seam on a reused output buffer.
    std::string reused;
    ASSERT_TRUE(Utf8ToCp932Strict("表", reused));
    EXPECT_EQ(reused, "\x95\x5C");
    EXPECT_FALSE(Utf8ToCp932Strict("caf\xC3\xA9", reused));
    EXPECT_TRUE(reused.empty());
    ASSERT_TRUE(Utf8ToCp932Strict("クロ", reused));
    EXPECT_EQ(reused, "\x83\x4E\x83\x8D");
}

TEST(ArchiveCollation, HostCodePagePredicateAndUnsupportedMessageEnforceCp932Contract) {
    struct CodePageCase {
        const char* name;
        unsigned int acp;
        bool expected_supported;
    };

    constexpr CodePageCase kCases[] = {
        {"zero_invalid", kCpZero, false},
        {"boundary_below_cp932", kCpJustBelowJapanese, false},
        {"japanese_cp932", kRequiredJapaneseCodePage, true},
        {"boundary_above_cp932", kCpJustAboveJapanese, false},
        {"simplified_chinese_cp936", kCpGbk, false},
        {"korean_cp949", kCpKorean, false},
        {"western_latin_cp1252", kCpWesternLatin, false},
        {"utf8_cp65001", kCpUtf8, false},
    };

    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        EXPECT_EQ(IsSupportedHostCodePage(c.acp), c.expected_supported);
    }

    const std::wstring msg_cp1252 = FormatUnsupportedCodePageMessage(kCpWesternLatin);
    const std::wstring msg_cp65001 = FormatUnsupportedCodePageMessage(kCpUtf8);
    EXPECT_NE(msg_cp1252, msg_cp65001);

    EXPECT_NE(msg_cp1252.find(L"CP1252"), std::wstring::npos);
    EXPECT_EQ(msg_cp1252.find(L"CP65001"), std::wstring::npos);
    EXPECT_NE(msg_cp65001.find(L"CP65001"), std::wstring::npos);

    for (const std::wstring* msg : {&msg_cp1252, &msg_cp65001}) {
        EXPECT_NE(msg->find(L"CP932"), std::wstring::npos);
        EXPECT_NE(msg->find(L"Locale Emulator"), std::wstring::npos);
        EXPECT_NE(msg->find(L"Run in Japanese"), std::wstring::npos);
        EXPECT_NE(msg->find(L"Japanese (Japan)"), std::wstring::npos);
    }
}
