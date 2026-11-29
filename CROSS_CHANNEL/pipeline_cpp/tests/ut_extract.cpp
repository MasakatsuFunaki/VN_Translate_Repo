// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Script extractor unit tests: control-prefix stripping, sliding CP932 chunk
// scan, choice-option preamble recognition, speaker-dialogue pairing, and
// start-offset rotation.
#include "common/util.h"
#include "extract/extractor.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

using namespace crc;
namespace ex = crc::extract;

namespace {

constexpr std::uint8_t kNullByte = 0x00;
constexpr std::uint8_t kChoiceLeadByte = 0xFF;
constexpr std::uint8_t kChoiceLabelLow = 0x12;
constexpr std::uint8_t kChoiceLabelHigh = 0x34;
constexpr std::uint8_t kSpeakerMarker0 = 0x47;
constexpr std::uint8_t kSpeakerMarker1 = 0x0D;
constexpr std::uint8_t kSpeakerMarker2 = 0x00;
constexpr std::uint8_t kInvalidCp932Lead = 0x86;
constexpr std::uint8_t kInvalidCp932Trail = 0x3A;
constexpr std::uint8_t kOperand59 = 0x59;
constexpr std::uint8_t kOperand45 = 0x45;
constexpr std::uint8_t kOperand63 = 0x63;
constexpr std::uint8_t kOperand01 = 0x01;

constexpr std::size_t kShortBufferBytes = 4u;
constexpr std::size_t kChoiceMinOffset = 6u;
constexpr std::size_t kExpectedSpeakerStart = 3u;
constexpr int kMaxSpeakerBytes = 30;
constexpr int kTooLongSpeakerBytes = 31;
constexpr std::size_t kPairedDialogueOffset = 8u;
constexpr std::size_t kExpectedSingleEntry = 1u;
constexpr std::size_t kExpectedSlideOffset = 1u;
constexpr double kFullDensity = 1.0;
constexpr double kZeroDensity = 0.0;
constexpr double kHalfDensity = 0.5;
constexpr std::size_t kSampleEarlyOffset = 10u;
constexpr std::size_t kSampleDeltaOffset = 5u;

struct PrefixCase {
    std::string_view label;
    std::string_view input;
    std::string_view expected;
};

struct RealJapaneseCase {
    std::string_view label;
    char32_t cp;
    bool expected;
};

Bytes cp932_of(const std::string& utf8) {
    return utf8_to_cp932_strict(utf8).value();
}

void put(Bytes& b, const Bytes& chunk) {
    b.insert(b.end(), chunk.begin(), chunk.end());
}

void put(Bytes& b, std::initializer_list<std::uint8_t> l) {
    b.insert(b.end(), l);
}

}  // namespace

TEST(Extract, StripControlPrefixTable) {
    constexpr PrefixCase kCases[] = {
        {"empty", "", ""},
        {"ascii_only_no_jp", "ABCDEF", "ABCDEF"},
        {"starts_with_quote", "「あ」", "「あ」"},
        {"starts_with_ellipsis", "…始まり", "…始まり"},
        {"printable_symbol_prefix", "※男心を鷲掴む…", "※男心を鷲掴む…"},
        {"fullwidth_latin_prefix", "Ａ定食は三時間目", "Ａ定食は三時間目"},
        {"ascii_brand_prefix", "FLOWER'Sのもう片方", "FLOWER'Sのもう片方"},
        {"space_0x20_seam_kept", " 「お」", " 「お」"},
        {"ctrl_0x1f_seam_stripped", "\x1F" "a「お」", "「お」"},
        {"ctrl_plus_ascii_stripped", "\x05" "ABC「あ」", "「あ」"},
        {"multiple_ctrl_bytes_stripped", "\x18\x02" "あいう", "あいう"},
    };
    for (const PrefixCase& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(ex::strip_control_prefix(std::string(tc.input)), tc.expected);
    }
}

TEST(Extract, ExtractStringsSlidesOneByteOnDecodeFailure) {
    Bytes data;
    put(data, {kInvalidCp932Lead, kInvalidCp932Trail, kOperand59, kOperand45,
               kChoiceLeadByte, kChoiceLeadByte, kOperand63, kOperand01});
    put(data, cp932_of("「今日は」"));
    put(data, {kNullByte});

    const auto strings = ex::extract_strings(data, {});
    ASSERT_EQ(strings.size(), kExpectedSingleEntry);
    EXPECT_EQ(strings[0].offset, kExpectedSlideOffset);
    EXPECT_EQ(strings[0].text, "「今日は」");
    EXPECT_FALSE(strings[0].is_speaker);
}

TEST(Extract, ClassifyKeepsTwoCharChoiceOptionBehindPreamble) {
    const Bytes kaeru = cp932_of("帰る");

    Bytes with_preamble;
    put(with_preamble, {kChoiceLeadByte, kChoiceLeadByte, kChoiceLabelLow,
                        kChoiceLabelHigh, kNullByte, kNullByte});
    put(with_preamble, kaeru);
    put(with_preamble, {kNullByte});
    const auto entries =
        ex::classify_and_pair(ex::extract_strings(with_preamble, {}), with_preamble);
    ASSERT_EQ(entries.size(), kExpectedSingleEntry);
    EXPECT_EQ(entries[0].type, "narration");
    EXPECT_EQ(entries[0].text, "帰る");

    Bytes bare;
    put(bare, kaeru);
    put(bare, {kNullByte});
    EXPECT_TRUE(ex::classify_and_pair(ex::extract_strings(bare, {}), bare).empty());
}

TEST(Extract, IsChoiceOptionAtValidatesPreambleAndBounds) {
    const Bytes short_buf(kShortBufferBytes, kChoiceLeadByte);
    for (std::size_t off = 0; off < kChoiceMinOffset; ++off) {
        EXPECT_FALSE(ex::is_choice_option_at(off, short_buf));
    }

    const Bytes valid_preamble{kChoiceLeadByte, kChoiceLeadByte, kChoiceLabelLow,
                               kChoiceLabelHigh, kNullByte, kNullByte};
    EXPECT_FALSE(ex::is_choice_option_at(kChoiceMinOffset - 1u, valid_preamble));
    EXPECT_TRUE(ex::is_choice_option_at(kChoiceMinOffset, valid_preamble));
    EXPECT_FALSE(ex::is_choice_option_at(kChoiceMinOffset + 1u, valid_preamble));

    const Bytes bad_lead{0xFE, kChoiceLeadByte, kChoiceLabelLow, kChoiceLabelHigh,
                         kNullByte, kNullByte};
    EXPECT_FALSE(ex::is_choice_option_at(kChoiceMinOffset, bad_lead));

    const Bytes bad_tail{kChoiceLeadByte, kChoiceLeadByte, kChoiceLabelLow, kChoiceLabelHigh,
                         kNullByte, 0x01};
    EXPECT_FALSE(ex::is_choice_option_at(kChoiceMinOffset, bad_tail));
}

TEST(Extract, FindSpeakerOffsetsAdvancesByThreeAndBoundsNameLength) {
    const Bytes taichi = cp932_of("太一");

    Bytes data;
    put(data, {kSpeakerMarker0, kSpeakerMarker1, kSpeakerMarker2});
    put(data, taichi);
    put(data, {kNullByte});
    const auto offs = ex::find_speaker_offsets(data);
    ASSERT_EQ(offs.size(), kExpectedSingleEntry);
    EXPECT_EQ(*offs.begin(), kExpectedSpeakerStart);

    // Exact max-length seam: 30 bytes accepted, 31 bytes rejected.
    Bytes max_valid;
    put(max_valid, {kSpeakerMarker0, kSpeakerMarker1, kSpeakerMarker2});
    max_valid.insert(max_valid.end(), static_cast<std::size_t>(kMaxSpeakerBytes), 'a');
    max_valid.push_back(kNullByte);
    const auto max_offs = ex::find_speaker_offsets(max_valid);
    ASSERT_EQ(max_offs.size(), kExpectedSingleEntry);
    EXPECT_EQ(*max_offs.begin(), kExpectedSpeakerStart);

    Bytes too_long;
    put(too_long, {kSpeakerMarker0, kSpeakerMarker1, kSpeakerMarker2});
    too_long.insert(too_long.end(), static_cast<std::size_t>(kTooLongSpeakerBytes), 'a');
    too_long.push_back(kNullByte);
    EXPECT_TRUE(ex::find_speaker_offsets(too_long).empty());

    const Bytes empty_name{kSpeakerMarker0, kSpeakerMarker1, kSpeakerMarker2, kNullByte};
    EXPECT_TRUE(ex::find_speaker_offsets(empty_name).empty());

    const Bytes unterminated{kSpeakerMarker0, kSpeakerMarker1, kSpeakerMarker2, 'a', 'b'};
    EXPECT_TRUE(ex::find_speaker_offsets(unterminated).empty());
}

TEST(Extract, SpeakerPairsWithNextEntryContainingOpenQuote) {
    const Bytes taichi = cp932_of("太一");

    Bytes data;
    put(data, {kSpeakerMarker0, kSpeakerMarker1, kSpeakerMarker2});
    put(data, taichi);
    put(data, {kNullByte});
    put(data, cp932_of("「今日は」"));
    put(data, {kNullByte});

    const auto speakers = ex::find_speaker_offsets(data);
    const auto entries = ex::classify_and_pair(ex::extract_strings(data, speakers), data);
    ASSERT_EQ(entries.size(), kExpectedSingleEntry);
    EXPECT_EQ(entries[0].type, "dialogue");
    EXPECT_EQ(entries[0].speaker, "太一");
    EXPECT_EQ(entries[0].text, "「今日は」");
    EXPECT_EQ(entries[0].offset, kPairedDialogueOffset);

    Bytes lonely;
    put(lonely, {kSpeakerMarker0, kSpeakerMarker1, kSpeakerMarker2});
    put(lonely, taichi);
    put(lonely, {kNullByte});
    const auto lonely_speakers = ex::find_speaker_offsets(lonely);
    EXPECT_TRUE(
        ex::classify_and_pair(ex::extract_strings(lonely, lonely_speakers), lonely).empty());
}

TEST(Extract, JapaneseDensityAndCodepointClassification) {
    EXPECT_DOUBLE_EQ(ex::japanese_density("…！？"), kFullDensity);
    EXPECT_DOUBLE_EQ(ex::japanese_density(""), kZeroDensity);
    EXPECT_DOUBLE_EQ(ex::japanese_density("あいうabc"), kHalfDensity);

    constexpr RealJapaneseCase kCases[] = {
        {"cjk_comma", U'、', true},
        {"cjk_open_quote", U'「', true},
        {"hiragana", U'あ', true},
        {"cjk_unified", U'一', true},
        {"halfwidth_kana_low", U'ｦ', false},
        {"halfwidth_kana_high", U'ﾝ', false},
        {"fullwidth_latin", U'Ａ', false},
    };
    for (const RealJapaneseCase& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(ex::is_real_japanese(tc.cp), tc.expected);
    }
}

TEST(Extract, RotationPutsFirstEntryAtOrAfterGameStartOffset) {
    std::vector<ex::Entry> entries = {
        {kSampleEarlyOffset, "narration", "", "a"},
        {ex::GAME_START_OFFSET, "narration", "", "b"},
        {ex::GAME_START_OFFSET + kSampleDeltaOffset, "narration", "", "c"},
    };
    EXPECT_EQ(ex::rotate_to_game_start(entries), kExpectedSingleEntry);
    ASSERT_EQ(entries.size(), 3u);
    EXPECT_EQ(entries[0].text, "b");
    EXPECT_EQ(entries[1].text, "c");
    EXPECT_EQ(entries[2].text, "a");

    std::vector<ex::Entry> low = {{1, "narration", "", "a"}, {2, "narration", "", "b"}};
    EXPECT_EQ(ex::rotate_to_game_start(low), 0u);
    EXPECT_EQ(low[0].text, "a");

    std::vector<ex::Entry> empty;
    EXPECT_EQ(ex::rotate_to_game_start(empty), 0u);
}

TEST(Extract, TextOpcodeExtractionPreservesShortLowDensityAndSymbolPayloads) {
    constexpr std::uint8_t kTextOp = 0x45;
    constexpr std::uint8_t kNarrOp = 0x47;
    constexpr std::uint8_t kMarkerFf = 0xFF;
    constexpr std::uint8_t kLineIdShortSfx = 0x7A;
    constexpr std::uint8_t kLineIdOneChar = 0x01;
    constexpr std::uint8_t kLineIdLowDensity = 0x02;
    constexpr std::uint8_t kLineIdNarrSymbol = 0x03;
    constexpr std::uint8_t kLineIdSpacer = 0x04;
    constexpr std::uint8_t kLineIdEmpty = 0x05;
    constexpr std::uint8_t kLineIdUnterminated = 0x06;
    constexpr std::size_t kExpectedOpcodeCount = 5u;
    constexpr std::size_t kExpectedEntryCount = 4u;

    Bytes data;
    const auto append_opcode_str = [&](std::uint8_t op, std::uint8_t id_lo,
                                       const std::string& utf8) {
        put(data, {op, kMarkerFf, kMarkerFf, id_lo, kNullByte});
        const std::size_t off = data.size();
        put(data, cp932_of(utf8));
        put(data, {kNullByte});
        return off;
    };

    const std::size_t off_short_sfx = append_opcode_str(kTextOp, kLineIdShortSfx, "ごっ");
    const std::size_t off_one_char = append_opcode_str(kTextOp, kLineIdOneChar, "え？");
    const std::size_t off_low_density =
        append_opcode_str(kTextOp, kLineIdLowDensity, "変性意識(Aletered states)だ。");
    const std::size_t off_narr_symbol = append_opcode_str(kNarrOp, kLineIdNarrSymbol, "……。");
    const std::size_t off_spacer = append_opcode_str(kTextOp, kLineIdSpacer, "\u3000%N\u3000%N");

    // Empty opcode payload and bare non-opcode 2-char SFX must be excluded.
    put(data, {kTextOp, kMarkerFf, kMarkerFf, kLineIdEmpty, kNullByte, kNullByte});
    put(data, cp932_of("ごっ"));
    put(data, {kNullByte});
    // Unterminated opcode payload at EOF must not be indexed.
    put(data, {kTextOp, kMarkerFf, kMarkerFf, kLineIdUnterminated, kNullByte, 'X'});

    const auto text_offs = ex::find_text_opcode_offsets(data);
    ASSERT_EQ(text_offs.size(), kExpectedOpcodeCount);
    EXPECT_EQ(text_offs.count(off_short_sfx), 1u);
    EXPECT_EQ(text_offs.count(off_one_char), 1u);
    EXPECT_EQ(text_offs.count(off_low_density), 1u);
    EXPECT_EQ(text_offs.count(off_narr_symbol), 1u);
    EXPECT_EQ(text_offs.count(off_spacer), 1u);

    const auto entries = ex::classify_and_pair(ex::extract_strings(data, {}), data);
    ASSERT_EQ(entries.size(), kExpectedEntryCount);

    EXPECT_EQ(entries[0].offset, off_short_sfx);
    EXPECT_EQ(entries[0].type, "narration");
    EXPECT_EQ(entries[0].speaker, "");
    EXPECT_EQ(entries[0].text, "ごっ");

    EXPECT_EQ(entries[1].offset, off_one_char);
    EXPECT_EQ(entries[1].type, "narration");
    EXPECT_EQ(entries[1].text, "え？");

    EXPECT_EQ(entries[2].offset, off_low_density);
    EXPECT_EQ(entries[2].type, "narration");
    EXPECT_EQ(entries[2].text, "変性意識(Aletered states)だ。");

    EXPECT_EQ(entries[3].offset, off_narr_symbol);
    EXPECT_EQ(entries[3].type, "narration");
    EXPECT_EQ(entries[3].text, "……。");
}

TEST(Extract, SpeakerPairsWithWhiteCornerQuoteDialogue) {
    constexpr std::uint8_t kTextOp = 0x45;
    constexpr std::uint8_t kMarkerFf = 0xFF;
    constexpr std::uint8_t kLineIdQuote = 0x07;

    Bytes data;
    put(data, {kSpeakerMarker0, kSpeakerMarker1, kSpeakerMarker2});
    put(data, cp932_of("腹の虫"));
    put(data, {kNullByte});
    put(data, {kTextOp, kMarkerFf, kMarkerFf, kLineIdQuote, kNullByte});
    const std::size_t off_line = data.size();
    put(data, cp932_of("『殴る！』"));
    put(data, {kNullByte});

    const auto speakers = ex::find_speaker_offsets(data);
    const auto entries = ex::classify_and_pair(ex::extract_strings(data, speakers), data);
    ASSERT_EQ(entries.size(), kExpectedSingleEntry);
    EXPECT_EQ(entries[0].offset, off_line);
    EXPECT_EQ(entries[0].type, "dialogue");
    EXPECT_EQ(entries[0].speaker, "腹の虫");
    EXPECT_EQ(entries[0].text, "『殴る！』");
}
