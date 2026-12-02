// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "checker/interval_translator.h"

#include "common/status.h"
#include "domain/spot_check_types.h"
#include "domain/tone_glossary.h"
#include "ports/llm_transport.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spot_checker {
namespace {

constexpr std::size_t kZeroLines = 0U;
constexpr std::size_t kSingleLine = 1U;
constexpr std::size_t kChunkMinusOne = kDefaultLocalTranslateBatchLines - 1U;
constexpr std::size_t kChunkExact = kDefaultLocalTranslateBatchLines;
constexpr std::size_t kChunkPlusOne = kDefaultLocalTranslateBatchLines + 1U;
constexpr std::size_t kTwoChunksExact = kDefaultLocalTranslateBatchLines * 2U;
constexpr std::size_t kTwoChunksPlusOne =
    (kDefaultLocalTranslateBatchLines * 2U) + 1U;
constexpr std::size_t kThreeLines = 3U;
constexpr std::size_t kNineLines = 9U;
constexpr std::size_t kTwoLines = 2U;
constexpr std::size_t kMaxBisectSweepLines = 25U;
constexpr std::size_t kMaxBisectRecursionDepth = 8U;

struct ExpectedRange {
    std::size_t offset = 0U;
    std::size_t count = 0U;
};

static void expect_chunk_ranges(const std::vector<IntervalChunkRange>& actual,
                                const std::vector<ExpectedRange>& expected) {
    ASSERT_EQ(actual.size(), expected.size());
    for (std::size_t i = 0U; i < expected.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(actual[i].offset, expected[i].offset);
        EXPECT_EQ(actual[i].count, expected[i].count);
    }
}

static void collect_bisected_leaves(IntervalChunkRange range,
                                    std::size_t depth,
                                    std::vector<std::size_t>& out_offsets) {
    ASSERT_LE(depth, kMaxBisectRecursionDepth)
        << "Non-terminating bisection at offset=" << range.offset
        << " count=" << range.count;
    if (range.count == 0U) {
        return;
    }
    const auto [left, right] = bisect_interval_chunk(range);
    if (range.count == 1U) {
        EXPECT_EQ(left.offset, range.offset);
        EXPECT_EQ(left.count, 1U);
        EXPECT_EQ(right.count, 0U);
        out_offsets.push_back(left.offset);
        return;
    }
    ASSERT_GT(left.count, 0U);
    ASSERT_LT(left.count, range.count);
    ASSERT_GT(right.count, 0U);
    ASSERT_LT(right.count, range.count);
    EXPECT_EQ(left.offset + left.count, right.offset);
    EXPECT_EQ(left.count + right.count, range.count);
    collect_bisected_leaves(left, depth + 1U, out_offsets);
    collect_bisected_leaves(right, depth + 1U, out_offsets);
}

static IntervalLine make_line(std::size_t idx,
                              std::string_view speaker,
                              std::string_view jp,
                              std::string_view en = {}) {
    IntervalLine line;
    line.global_index = idx;
    line.entry_index = idx;
    line.speaker = std::string(speaker);
    line.cue_tier = "explicit_or_tagged";
    line.jp = std::string(jp);
    line.en = std::string(en);
    return line;
}

TEST(IntervalTranslatorUnit,
     PlansChunkBoundariesAndGuaranteesBisectionTerminationAcrossRanges) {
    struct PlanCase {
        const char* label;
        std::size_t total_lines;
        std::size_t chunk_size;
        std::vector<ExpectedRange> expected;
    };
    const PlanCase kPlanCases[] = {
        {"zero_lines", kZeroLines, kDefaultLocalTranslateBatchLines, {}},
        {"single_line",
         kSingleLine,
         kDefaultLocalTranslateBatchLines,
         {{0U, kSingleLine}}},
        {"chunk_minus_one_11",
         kChunkMinusOne,
         kDefaultLocalTranslateBatchLines,
         {{0U, kChunkMinusOne}}},
        {"chunk_exact_12",
         kChunkExact,
         kDefaultLocalTranslateBatchLines,
         {{0U, kChunkExact}}},
        {"chunk_plus_one_13",
         kChunkPlusOne,
         kDefaultLocalTranslateBatchLines,
         {{0U, kChunkExact}, {kChunkExact, kSingleLine}}},
        {"two_chunks_exact_24",
         kTwoChunksExact,
         kDefaultLocalTranslateBatchLines,
         {{0U, kChunkExact}, {kChunkExact, kChunkExact}}},
        {"two_chunks_plus_one_25",
         kTwoChunksPlusOne,
         kDefaultLocalTranslateBatchLines,
         {{0U, kChunkExact},
          {kChunkExact, kChunkExact},
          {kTwoChunksExact, kSingleLine}}},
        {"zero_chunk_size_clamped_to_default",
         kChunkPlusOne,
         kZeroLines,
         {{0U, kChunkExact}, {kChunkExact, kSingleLine}}},
        {"unit_chunk_size_1",
         kThreeLines,
         kSingleLine,
         {{0U, 1U}, {1U, 1U}, {2U, 1U}}},
    };

    for (const auto& tc : kPlanCases) {
        SCOPED_TRACE(tc.label);
        expect_chunk_ranges(plan_interval_chunks(tc.total_lines, tc.chunk_size),
                            tc.expected);
    }

    struct BisectCase {
        const char* label;
        IntervalChunkRange input;
        ExpectedRange left;
        ExpectedRange right;
    };
    constexpr BisectCase kBisectCases[] = {
        {"even_count_12", {10U, 12U}, {10U, 6U}, {16U, 6U}},
        {"odd_count_7", {5U, 7U}, {5U, 3U}, {8U, 4U}},
        {"minimum_splittable_2", {0U, 2U}, {0U, 1U}, {1U, 1U}},
        {"leaf_count_1", {4U, 1U}, {4U, 1U}, {5U, 0U}},
        {"empty_count_0", {4U, 0U}, {4U, 0U}, {4U, 0U}},
    };

    for (const auto& tc : kBisectCases) {
        SCOPED_TRACE(tc.label);
        const auto [left, right] = bisect_interval_chunk(tc.input);
        EXPECT_EQ(left.offset, tc.left.offset);
        EXPECT_EQ(left.count, tc.left.count);
        EXPECT_EQ(right.offset, tc.right.offset);
        EXPECT_EQ(right.count, tc.right.count);
    }

    // Verify recursive bisection terminates cleanly and covers [0, total) in order.
    for (std::size_t total = 1U; total <= kMaxBisectSweepLines; ++total) {
        SCOPED_TRACE(total);
        std::vector<std::size_t> leaves;
        collect_bisected_leaves({0U, total}, 0U, leaves);
        ASSERT_EQ(leaves.size(), total);
        for (std::size_t i = 0U; i < total; ++i) {
            EXPECT_EQ(leaves[i], i);
        }
    }
}

TEST(IntervalTranslatorUnit,
     FiltersGlossaryWithoutSingleKanjiProseFalsePositivesAndBuildsPrompts) {
    constexpr std::string_view kToneMd =
        "# Tone Guide\n"
        "<terminology>\n"
        "| 星見学園 | Hoshimi Academy |\n"
        "| 未使用用語 | Unused Term |\n"
        "| 天文台 | Observatory |\n"
        "</terminology>\n"
        "<name_reference>\n"
        "| 蒼井 遥 | Haruka Aoi |\n"
        "| 高瀬 蓮 | Ren Takase |\n"
        "</name_reference>\n";

    ToneGlossary glossary = ToneGlossary::parse_markdown(kToneMd);
    // Short 1-kanji speakers live in speaker_map() only (excluded from entries()).
    glossary.merge_speaker_pair("葵", "Aoi");
    glossary.merge_speaker_pair("杏", "Anzu");
    // Already present in entries(); must not be duplicated.
    glossary.merge_speaker_pair("蒼井 遥", "Haruka Aoi");

    const std::vector<IntervalLine> ctx_before{
        make_line(0U, "NARRATION", "星見学園の旧校舎に向日葵と銀杏の葉が揺れた。",
                  "Sunflowers and ginkgo leaves swayed beside Hoshimi Academy."),
    };
    const std::vector<IntervalLine> lines{
        make_line(1U, "蒼井 遥", "「蒼井 遥だよ、ちゃんと聞いてる？」"),
        make_line(2U, "高瀬 蓮", "「ああ、聞こえている」"),
        make_line(3U, "葵", "「静かにして……」"),
        make_line(4U, "葵", "「声が出ちゃう……」"),
    };
    const std::vector<IntervalLine> ctx_after{
        make_line(5U, "NARRATION", "遠くの天文台の鐘が鳴った。"),
    };

    const std::vector<GlossaryEntry> filtered =
        filter_glossary_for_interval(glossary, ctx_before, lines, ctx_after);

    // `葵` appears twice as exact speaker -> appended once.
    // `杏` appears ONLY as a substring inside `銀杏` (narration prose), NEVER as exact speaker -> excluded!
    ASSERT_EQ(filtered.size(), 5U);
    EXPECT_EQ(filtered[0].jp_term, "星見学園");
    EXPECT_EQ(filtered[0].en_term, "Hoshimi Academy");
    EXPECT_EQ(filtered[1].jp_term, "天文台");
    EXPECT_EQ(filtered[1].en_term, "Observatory");
    EXPECT_EQ(filtered[2].jp_term, "蒼井 遥");
    EXPECT_EQ(filtered[2].en_term, "Haruka Aoi");
    EXPECT_EQ(filtered[3].jp_term, "高瀬 蓮");
    EXPECT_EQ(filtered[3].en_term, "Ren Takase");
    EXPECT_EQ(filtered[4].jp_term, "葵");
    EXPECT_EQ(filtered[4].en_term, "Aoi");

    // Empty interval yields empty filtered glossary.
    EXPECT_TRUE(filter_glossary_for_interval(glossary, {}, {}, {}).empty());

    // System prompt embeds <glossary> with active terms and omits inactive terms.
    const std::string sys_with_glossary =
        build_local_interval_system_prompt(filtered);
    EXPECT_NE(sys_with_glossary.find("<glossary>"), std::string::npos);
    EXPECT_NE(sys_with_glossary.find("星見学園"), std::string::npos);
    EXPECT_NE(sys_with_glossary.find("Hoshimi Academy"), std::string::npos);
    EXPECT_NE(sys_with_glossary.find("蒼井 遥"), std::string::npos);
    EXPECT_NE(sys_with_glossary.find("Haruka Aoi"), std::string::npos);
    EXPECT_EQ(sys_with_glossary.find("Unused Term"), std::string::npos);
    EXPECT_EQ(sys_with_glossary.find("Anzu"), std::string::npos);

    const std::string sys_without_glossary =
        build_local_interval_system_prompt({});
    EXPECT_EQ(sys_without_glossary.find("<glossary>"), std::string::npos);

    // User prompt renders optional context tags (including prior EN in context_before),
    // numbers 1..K, prefixes named speakers, and omits [NARRATION] and empty [].
    const std::vector<IntervalLine> chunk{
        make_line(1U, "Haruka", "「おはよう」"),
        make_line(2U, "NARRATION", "風が吹いた。"),
        make_line(3U, "", "　彼は息を呑み、\n「待ってくれ」"),
    };
    const std::string full_user =
        build_local_interval_user_prompt(ctx_before, chunk, ctx_after);
    EXPECT_NE(full_user.find("<context_before>"), std::string::npos);
    EXPECT_NE(full_user.find("Hoshimi Academy"), std::string::npos);
    EXPECT_NE(full_user.find("</context_before>"), std::string::npos);
    EXPECT_NE(full_user.find("<translate_lines>"), std::string::npos);
    EXPECT_NE(full_user.find("1. [Haruka] 「おはよう」"), std::string::npos);
    EXPECT_NE(full_user.find("2. 風が吹いた。"), std::string::npos);
    EXPECT_NE(full_user.find("彼は息を呑み、"), std::string::npos);
    EXPECT_NE(full_user.find("「待ってくれ」"), std::string::npos);
    EXPECT_NE(full_user.find("</translate_lines>"), std::string::npos);
    EXPECT_NE(full_user.find("<context_after>"), std::string::npos);
    EXPECT_NE(full_user.find("</context_after>"), std::string::npos);
    EXPECT_EQ(full_user.find("[NARRATION]"), std::string::npos);
    EXPECT_EQ(full_user.find("[]"), std::string::npos);

    const std::string bare_user =
        build_local_interval_user_prompt({}, chunk, {});
    EXPECT_EQ(bare_user.find("<context_before>"), std::string::npos);
    EXPECT_EQ(bare_user.find("<context_after>"), std::string::npos);
    EXPECT_NE(bare_user.find("<translate_lines>"), std::string::npos);
    EXPECT_NE(bare_user.find("</translate_lines>"), std::string::npos);
}

TEST(IntervalTranslatorUnit,
     ParsesNumberedLinesWithShiftProofNumericWrappingCrlfFencesAndSpeakerStripping) {
    // 1. Preamble before Markdown fence + CRLF + shift-proof wrapped numeric continuations
    //    (`20 minutes`, `3.5`, `10:30`, `2026.`, uint64-overflow digits) + closing ``` fence.
    {
        constexpr std::string_view kShiftProofFenced =
            "Here is the literal translation:\r\n"
            "```markdown\r\n"
            "1. \"Wait a second,\r\n"
            "   20 minutes passed,\r\n"
            "   3.5 seconds later at\r\n"
            "   10:30 PM in\r\n"
            "   2026. Back then and\r\n"
            "   99999999999999999999999999. still line one.\"\r\n"
            "2. Her shoulders trembled\r\n"
            "under the pale moonlight.\r\n"
            "```\r\n";
        const Result<std::vector<std::string>> res =
            parse_numbered_translation_lines(kShiftProofFenced, kTwoLines);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        const std::vector<std::string> expected{
            "\"Wait a second, 20 minutes passed, 3.5 seconds later at 10:30 PM "
            "in 2026. Back then and 99999999999999999999999999. still line one.\"",
            "Her shoulders trembled under the pale moonlight.",
        };
        EXPECT_EQ(res.value(), expected);
    }

    // 2. All documented numbering marker variants across contiguous 1..9.
    {
        constexpr std::string_view kMarkers =
            "1. Line one.\n"
            "2) Line two.\n"
            "3: Line three.\n"
            "[4] Line four.\n"
            "*5.* Line five.\n"
            "**6.** Line six.\n"
            "７．Line seven.\n"
            "８）Line eight.\n"
            "９：Line nine.\n";
        const Result<std::vector<std::string>> res =
            parse_numbered_translation_lines(kMarkers, kNineLines);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        const std::vector<std::string> expected{
            "Line one.",  "Line two.",   "Line three.",
            "Line four.", "Line five.",  "Line six.",
            "Line seven.", "Line eight.", "Line nine.",
        };
        EXPECT_EQ(res.value(), expected);
    }

    // 3. Multi-digit numbering boundary (1..12).
    {
        std::string twelve_raw;
        std::vector<std::string> expected_twelve;
        for (std::size_t i = 1U; i <= kChunkExact; ++i) {
            const std::string body =
                "Translated line #" + std::to_string(i) + ".";
            twelve_raw += std::to_string(i) + ". " + body + "\n";
            expected_twelve.push_back(body);
        }
        const Result<std::vector<std::string>> res =
            parse_numbered_translation_lines(twelve_raw, kChunkExact);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        EXPECT_EQ(res.value(), expected_twelve);
    }

    // 4. Echoed speaker stripping (case-insensitive matching + NARRATION) while
    //    preserving leading engine tags (`[r]`) and non-speaker colon prefixes.
    {
        constexpr std::string_view kEchoed =
            "```\n"
            "1. [Haruka] \"Good morning.\"\n"
            "2. [HARUKA]: \"Hold on!\"\n"
            "3. ren takase: \"Right away.\"\n"
            "4. [NARRATION] The lantern flickered.\n"
            "5. NARRATION: Footsteps faded down the hall.\n"
            "6. [r]\"Do not strip inline engine tags!\"\n"
            "7. Note: keep this colon untouched.\n"
            "```";
        const std::vector<std::string> speakers{
            "Haruka", "Haruka", "Ren Takase", "NARRATION", "", "Haruka", "Haruka"};
        const Result<std::vector<std::string>> res =
            parse_numbered_translation_lines(kEchoed, speakers.size(), speakers);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        const std::vector<std::string> expected{
            "\"Good morning.\"",
            "\"Hold on!\"",
            "\"Right away.\"",
            "The lantern flickered.",
            "Footsteps faded down the hall.",
            "[r]\"Do not strip inline engine tags!\"",
            "Note: keep this colon untouched.",
        };
        EXPECT_EQ(res.value(), expected);
    }

    // 5. Invalid responses and exact error codes.
    struct BadParseCase {
        const char* label;
        std::string_view raw;
        std::size_t expected_count;
        std::vector<std::string> speakers;
        ErrorCode expected_code;
    };
    const BadParseCase kBadCases[] = {
        {"zero_expected_count",
         "1. Hello.",
         kZeroLines,
         {},
         ErrorCode::InvalidArgument},
        {"empty_response", "", kSingleLine, {}, ErrorCode::CorruptJson},
        {"whitespace_only", "  \r\n\t ", kSingleLine, {}, ErrorCode::CorruptJson},
        {"missing_final_line",
         "1. First.\n2. Second.",
         kThreeLines,
         {},
         ErrorCode::CorruptJson},
        {"extra_numbered_item_k_plus_1",
         "1. First.\n2. Second.\n3. Extra.",
         kTwoLines,
         {},
         ErrorCode::CorruptJson},
        {"duplicate_middle_number_not_concatenated",
         "1. First.\n2. Second.\n2. Second revised.\n3. Third.",
         kThreeLines,
         {},
         ErrorCode::CorruptJson},
        {"restarted_number_one_after_completion",
         "1. First.\n2. Second.\n1. Restarted.",
         kTwoLines,
         {},
         ErrorCode::CorruptJson},
        {"skipped_sequence_number",
         "1. First.\n3. Third.",
         kTwoLines,
         {},
         ErrorCode::CorruptJson},
        {"starts_at_two",
         "2. Second.\n3. Third.",
         kTwoLines,
         {},
         ErrorCode::CorruptJson},
        {"zero_indexed_opener_shift_rejected",
         "0. Zero.\n1. First.\n2. Second.",
         kTwoLines,
         {},
         ErrorCode::CorruptJson},
        {"empty_numbered_line",
         "1. \n2. Valid line.",
         kTwoLines,
         {},
         ErrorCode::CorruptJson},
        {"empty_after_speaker_strip",
         "1. [Haruka]\n2. Valid line.",
         kTwoLines,
         {"Haruka", "NARRATION"},
         ErrorCode::CorruptJson},
        {"unnumbered_prose",
         "Just plain prose without numbering.",
         kSingleLine,
         {},
         ErrorCode::CorruptJson},
    };

    for (const auto& tc : kBadCases) {
        SCOPED_TRACE(tc.label);
        const Result<std::vector<std::string>> res =
            parse_numbered_translation_lines(tc.raw, tc.expected_count,
                                             tc.speakers);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), tc.expected_code);
    }
}

TEST(IntervalTranslatorUnit,
     SanitizesLocalAsciiAndValidatesSignBitSeamsPrecedenceLeaksAndControlTokens) {
    // 1. Deterministic ASCII folding & intentional preservation of kana/kanji/unsafe fullwidth.
    struct SanitizeCase {
        const char* label;
        std::string input;
        std::string expected;
    };
    const SanitizeCase kSanitizeCases[] = {
        {"smart_and_corner_quotes",
         "“Hello” ‘ok’ 「Wait」 『Quiet』",
         "\"Hello\" 'ok' \"Wait\" \"Quiet\""},
        {"dashes_and_hyphens",
         "A—B―C─D‐E‑F−G",
         "A--B--C--D-E-F-G"},
        {"ellipses_tildes_music_dots_bullets",
         "Wait…‥〜～♪・･•",
         "Wait......~~~..*"},
        {"hearts_and_zero_width_stripped",
         std::string("Ah♡♥\xE2\x80\x8B\xEF\xBB\xBF" "yes"),
         "Ahyes"},
        {"unicode_spaces_and_tabs_folded",
         std::string("A　B\xC2\xA0" "C\tD"),
         "A B C D"},
        {"latin_diacritics_and_upper_lower_macrons",
         "café Tōkyō Ōsaka ĀĒĪŌŪ āēīōū naïve résumé",
         "cafe Tokyo Osaka AEIOU aeiou naive resume"},
        {"safe_fullwidth_ascii_folded",
         "Ａ１！？",
         "A1!?"},
        {"kana_kanji_cjk_punct_and_unsafe_fullwidth_untouched",
         "桜あアｶﾞﾀｯ。、＜＞［＼］｜",
         "桜あアｶﾞﾀｯ。、＜＞［＼］｜"},
    };

    for (const auto& tc : kSanitizeCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(sanitize_local_ascii(tc.input), tc.expected);
    }

    // 2. Validation matrix: success, newline/speaker-header/ruby consistency, printable 7-bit
    //    ASCII & sign-bit/control seams (`0x00`, `0x1B`, `0x20..0x7E`, `0x7F`, `0x80`, `0xFF`),
    //    and strict error precedence.
    const std::string with_nul("hello\0world", 11U);
    const std::string with_esc("bad\x1B" "[31m", 8U);
    const std::string with_bare_cr("line1\rline2", 11U);
    const std::string with_del_7f("bad\x7F" "del", 7U);
    const std::string with_high_80("bad\x80" "tail", 8U);
    const std::string with_high_ff("bad\xFF" "tail", 8U);

    struct ValidateCase {
        const char* label;
        std::string source_jp;
        std::string candidate_en;
        std::string speaker;
        bool expect_ok;
        LocalLineValidationError expected_error;
        std::string expected_sanitized;
    };
    const ValidateCase kValidateCases[] = {
        {"clean_ascii_with_matching_control_tokens_and_tilde_0x7e",
         "「%sさん、$str01が$&鳴ってるよ〜」",
         "  \"%s,\t$str01 is $& ringing~\"  ",
         "",
         true,
         LocalLineValidationError::None,
         "\"%s, $str01 is $& ringing~\""},
        {"auto_sanitized_typographic_unicode_and_macrons_pass",
         "「待って……♡」",
         "“Wait…♡ Ōsaka & Tōkyō！”",
         "NARRATION",
         true,
         LocalLineValidationError::None,
         "\"Wait... Osaka & Tokyo!\""},
        {"strips_spurious_single_outer_quotes_on_unquoted_narration",
         "そして目を閉じると、頭を上下に動かし始めた。",
         "  “Then, she closed her eyes and started moving her head up and down.”  ",
         "NARRATION",
         true,
         LocalLineValidationError::None,
         "Then, she closed her eyes and started moving her head up and down."},
        {"preserves_internal_quotes_on_unquoted_narration_multi_span",
         "彼女は小さく呟いてから、そっと目を伏せた。",
         "\"Wait,\" she whispered, \"do not look yet.\"",
         "NARRATION",
         true,
         LocalLineValidationError::None,
         "\"Wait,\" she whispered, \"do not look yet.\""},
        {"preserves_mid_sentence_internal_quotes_on_unquoted_narration",
         "誰もがそれを奇跡と呼んでいた。",
         "Everyone called it a \"miracle\" back then.",
         "NARRATION",
         true,
         LocalLineValidationError::None,
         "Everyone called it a \"miracle\" back then."},
        {"preserves_outer_quotes_when_named_speaker_has_unbracketed_jp",
         "ちゃんと、気持ちいい……？　わたし、上手にできてる？",
         "\"Does it feel good...? Am I doing this right?\"",
         "Kuro",
         true,
         LocalLineValidationError::None,
         "\"Does it feel good...? Am I doing this right?\""},
        {"unescapes_llm_newline_when_source_has_real_newline",
         "一行目\n二行目",
         "First line\\nSecond line",
         "",
         true,
         LocalLineValidationError::None,
         "First line\nSecond line"},
        {"preserves_literal_backslash_n_when_source_uses_literal_escape",
         "一行目\\n二行目",
         "First line\\nSecond line",
         "",
         true,
         LocalLineValidationError::None,
         "First line\\nSecond line"},
        {"strips_inline_crlf_speaker_dialogue_header_from_jp_tokens",
         "遥\r\n「おはよう、%s」",
         "\"Good morning, %s.\"",
         "NARRATION",
         true,
         LocalLineValidationError::None,
         "\"Good morning, %s.\""},
        {"ignores_non_ascii_japanese_ruby_angle_tags_while_checking_ascii_tokens",
         "「<r=ひめ>姫</r>様、%sをどうぞ」",
         "\"Princess, here is %s.\"",
         "",
         true,
         LocalLineValidationError::None,
         "\"Princess, here is %s.\""},
        {"empty_output_blank",
         "「おはよう」",
         "   \t\r\n ",
         "",
         false,
         LocalLineValidationError::EmptyOutput,
         ""},
        {"empty_output_after_stripping_spurious_narration_quotes",
         "静かな夜だった。",
         "  \"   \"  ",
         "NARRATION",
         false,
         LocalLineValidationError::EmptyOutput,
         ""},
        {"empty_output_after_stripping_hearts_and_zwsp",
         "「♡」",
         "♡♥\xE2\x80\x8B",
         "",
         false,
         LocalLineValidationError::EmptyOutput,
         ""},
        {"leaked_kanji_precedes_non_ascii_and_control_mismatch",
         "%sを待っている",
         "Waiting for 桜。",
         "",
         false,
         LocalLineValidationError::LeakedJapanese,
         ""},
        {"leaked_hiragana",
         "「おはよう」",
         "\"Good あ morning.\"",
         "",
         false,
         LocalLineValidationError::LeakedJapanese,
         ""},
        {"leaked_fullwidth_katakana",
         "「おはよう」",
         "\"Good カタ morning.\"",
         "",
         false,
         LocalLineValidationError::LeakedJapanese,
         ""},
        {"leaked_halfwidth_katakana",
         "「物音」",
         "\"Sound ｶﾞﾀｯ outside.\"",
         "",
         false,
         LocalLineValidationError::LeakedJapanese,
         ""},
        {"non_ascii_cjk_punct_precedes_control_mismatch",
         "%sを待っている",
         "Waiting here。",
         "",
         false,
         LocalLineValidationError::NonAsciiCharacter,
         ""},
        {"non_ascii_unsafe_fullwidth_brackets",
         "「おはよう」",
         "\"＜tag＞\"",
         "",
         false,
         LocalLineValidationError::NonAsciiCharacter,
         ""},
        {"control_byte_esc_0x1b_rejected_as_non_ascii",
         "「おはよう」",
         with_esc,
         "",
         false,
         LocalLineValidationError::NonAsciiCharacter,
         ""},
        {"bare_carriage_return_without_lf_rejected_as_non_ascii",
         "「おはよう」",
         with_bare_cr,
         "",
         false,
         LocalLineValidationError::NonAsciiCharacter,
         ""},
        {"del_byte_0x7f_rejected_as_non_ascii",
         "「おはよう」",
         with_del_7f,
         "",
         false,
         LocalLineValidationError::NonAsciiCharacter,
         ""},
        {"non_ascii_sign_bit_0x80",
         "「おはよう」",
         with_high_80,
         "",
         false,
         LocalLineValidationError::NonAsciiCharacter,
         ""},
        {"non_ascii_sign_bit_0xff",
         "「おはよう」",
         with_high_ff,
         "",
         false,
         LocalLineValidationError::NonAsciiCharacter,
         ""},
        {"embedded_nul_byte_0x00_rejected_as_non_ascii",
         "「おはよう」",
         with_nul,
         "",
         false,
         LocalLineValidationError::NonAsciiCharacter,
         ""},
        {"real_multiline_prose_without_dialogue_quotes_still_requires_newline",
         "一行目\r\n二行目",
         "First line Second line",
         "",
         false,
         LocalLineValidationError::ControlTokenMismatch,
         ""},
        {"nvl_narration_clause_before_dialogue_not_stripped_as_speaker_header",
         "　彼は息を呑み、\r\n「待ってくれ」",
         "He caught his breath. \"Wait for me.\"",
         "",
         false,
         LocalLineValidationError::ControlTokenMismatch,
         ""},
        {"control_token_missing",
         "「%sと$str10を確認して」",
         "\"Check %s right now.\"",
         "",
         false,
         LocalLineValidationError::ControlTokenMismatch,
         ""},
        {"control_token_reordered",
         "「%d番の%s」",
         "\"%s number %d\"",
         "",
         false,
         LocalLineValidationError::ControlTokenMismatch,
         ""},
        {"control_token_injected",
         "「おはよう」",
         "\"Good morning $&\"",
         "",
         false,
         LocalLineValidationError::ControlTokenMismatch,
         ""},
        {"rejects_speech_tag_narration_merging_adjacent_quoted_dialogue",
         "不安そうに、遥は言う。",
         "Nervously, Haruka asks, \"Am I doing this right?\"",
         "NARRATION",
         false,
         LocalLineValidationError::ControlTokenMismatch,
         ""},
    };

    for (const auto& tc : kValidateCases) {
        SCOPED_TRACE(tc.label);
        const LocalLineValidationResult res = validate_local_translation_line(
            tc.source_jp, tc.candidate_en, tc.speaker);
        EXPECT_EQ(res.ok, tc.expect_ok);
        EXPECT_EQ(res.error, tc.expected_error) << res.reason;
        if (tc.expect_ok) {
            EXPECT_EQ(res.sanitized_en, tc.expected_sanitized);
        }
    }
}

TEST(IntervalTranslatorUnit,
     ClassifiesRetryableTransportErrorsAndValidatesRetryDelay) {
    struct RetryCase {
        const char* label;
        ErrorCode code;
        int http_status;
        bool expected_retryable;
    };
    constexpr RetryCase kRetryCases[] = {
        {"ok_non_retryable", ErrorCode::Ok, 0, false},
        {"invalid_argument_non_retryable", ErrorCode::InvalidArgument, 0, false},
        {"invalid_argument_ignores_500_http_status",
         ErrorCode::InvalidArgument,
         500,
         false},
        {"io_error_non_retryable", ErrorCode::IoError, 0, false},
        {"corrupt_checkpoint_non_retryable",
         ErrorCode::CorruptCheckpoint,
         0,
         false},
        {"crypt_sync_failed_non_retryable",
         ErrorCode::CryptSyncFailed,
         0,
         false},
        {"missing_api_key_non_retryable", ErrorCode::MissingApiKey, 0, false},
        {"budget_exhausted_non_retryable", ErrorCode::BudgetExhausted, 0, false},
        {"network_error_retryable", ErrorCode::NetworkError, 0, true},
        {"rate_limited_retryable", ErrorCode::RateLimited, 429, true},
        {"corrupt_json_retryable_even_with_http_200",
         ErrorCode::CorruptJson,
         200,
         true},
        {"http_negative_below_zero_seam", ErrorCode::HttpError, -1, false},
        {"http_0_unset_retryable", ErrorCode::HttpError, 0, true},
        {"http_1_above_zero_seam", ErrorCode::HttpError, 1, false},
        {"http_400_bad_request", ErrorCode::HttpError, 400, false},
        {"http_401_unauthorized", ErrorCode::HttpError, 401, false},
        {"http_403_forbidden", ErrorCode::HttpError, 403, false},
        {"http_404_not_found", ErrorCode::HttpError, 404, false},
        {"http_407_below_408_seam", ErrorCode::HttpError, 407, false},
        {"http_408_request_timeout", ErrorCode::HttpError, 408, true},
        {"http_409_above_408_seam", ErrorCode::HttpError, 409, false},
        {"http_428_below_429_seam", ErrorCode::HttpError, 428, false},
        {"http_429_too_many_requests", ErrorCode::HttpError, 429, true},
        {"http_430_above_429_seam", ErrorCode::HttpError, 430, false},
        {"http_499_below_500_seam", ErrorCode::HttpError, 499, false},
        {"http_500_internal_server_error", ErrorCode::HttpError, 500, true},
        {"http_502_bad_gateway", ErrorCode::HttpError, 502, true},
        {"http_503_service_unavailable", ErrorCode::HttpError, 503, true},
    };

    for (const auto& tc : kRetryCases) {
        SCOPED_TRACE(tc.label);
        const Status status =
            tc.code == ErrorCode::Ok
                ? Status::ok()
                : Status::error(tc.code, "probe", tc.http_status);
        EXPECT_EQ(is_retryable_interval_transport_error(status),
                  tc.expected_retryable);
    }

    class StubTransport final : public ILlmTransport {
    public:
        Result<LlmResponse> generate(const LlmRequest&) override {
            return Result<LlmResponse>::failure(ErrorCode::NetworkError,
                                                "unused");
        }
    };
    StubTransport stub_transport;

    struct CreateDelayCase {
        const char* label;
        std::int64_t delay_ms;
        std::size_t max_retries;
        bool expect_ok;
    };
    constexpr CreateDelayCase kDelayCases[] = {
        {"min_int64_delay_rejected",
         std::numeric_limits<std::int64_t>::min(),
         3U,
         false},
        {"negative_one_delay_rejected", -1, 3U, false},
        {"zero_delay_accepted", 0, 3U, true},
        {"positive_delay_with_zero_retries_accepted", 1, 0U, true},
    };

    for (const auto& tc : kDelayCases) {
        SCOPED_TRACE(tc.label);
        IntervalTranslateOptions opts;
        opts.local_model = "shisa-v2:12b";
        opts.max_transport_retries = tc.max_retries;
        opts.transport_retry_delay_ms = tc.delay_ms;

        IntervalTranslatorDependencies deps;
        deps.transport = &stub_transport;

        const Result<IntervalTranslator> res =
            IntervalTranslator::create(opts, deps);
        ASSERT_EQ(res.is_ok(), tc.expect_ok);
        if (!tc.expect_ok) {
            EXPECT_EQ(res.error_code(), ErrorCode::InvalidArgument);
        } else {
            EXPECT_EQ(res.value().options().transport_retry_delay_ms,
                      tc.delay_ms);
            EXPECT_EQ(res.value().options().max_transport_retries,
                      tc.max_retries);
        }
    }
}

TEST(IntervalTranslatorUnit,
     SystemPromptExplicitlyFencesBothContextBeforeAndContextAfterAsReadOnly) {
    const std::string sys = build_local_interval_system_prompt({});
    EXPECT_NE(sys.find("<context_before>"), std::string::npos);
    EXPECT_NE(sys.find("<context_after>"), std::string::npos);
}

}  // namespace
}  // namespace spot_checker
