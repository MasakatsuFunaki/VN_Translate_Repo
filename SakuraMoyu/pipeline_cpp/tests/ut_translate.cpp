// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests for translation core, cache semantics, glossary
// invariants, prompt construction, response parsing, ASCII sanitization, and
// synthetic cast-roster bytecode gating (translate/{glossary,speaker_gate,translate_core}.h).
#include "common/util.h"
#include "translate/gemini_client.h"
#include "translate/glossary.h"
#include "translate/speaker_gate.h"
#include "translate/translate_core.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace fav;
namespace tr = fav::translate;

namespace {

constexpr std::size_t kPrefixStartOffset = 0u;
constexpr int kContextOverflowCount = 25;
constexpr int kNewestContextOffset = 24;
constexpr std::size_t kExpectedFourLines = 4u;
constexpr std::size_t kExpectedThreeLines = 3u;
constexpr std::size_t kExpectedTwoLines = 2u;
constexpr std::size_t kExpectedSingleLine = 1u;
constexpr std::size_t kExpectedEmptyCount = 0u;
constexpr std::size_t kFirstItemIndex = 0u;
constexpr std::size_t kSecondItemIndex = 1u;
constexpr int kZeroJpChars = 0;
constexpr int kFirstNumberedLine = 1;
constexpr int kSecondNumberedLine = 2;
constexpr int kThirdNumberedLine = 3;
constexpr int kTenthNumberedLine = 10;
constexpr int kValidBatchSize = 150;
constexpr int kMinBatchSize = 1;
constexpr int kSampleBatchCap = 4;
constexpr int kZeroLimit = 0;
constexpr int kNegativeValue = -1;
constexpr int kExpectedCastPlateOccurrences = 2;
constexpr int kFailedRosterCoverageCheck = 1;
constexpr std::size_t kExpectedSpeakerPlateOffsetCount = 5u;
constexpr std::size_t kExpectedPurgedEntryCount = 7u;
constexpr std::size_t kThresholdExceedIncrement = 1u;
constexpr std::size_t kSamplePaidCacheLines = 56103u;
constexpr int kLookaheadOverflowCount = 5;
constexpr int kLastKeptOffset = 1;

constexpr std::uint32_t kByteMask = 0xFFu;
constexpr unsigned int kOneByteShift = 8u;
constexpr unsigned int kTwoBytesShift = 16u;
constexpr unsigned int kThreeBytesShift = 24u;
constexpr std::size_t kScriptHeaderByteCount = 4u;
constexpr std::size_t kNulTerminatorByteCount = 1u;
constexpr std::uint8_t kNulByte = 0x00u;
constexpr std::uint8_t kFuncHeaderOpcode = 0x01u;
constexpr std::uint8_t kCallOpcode = 0x02u;
constexpr std::uint8_t kReturnOpcode = 0x04u;
constexpr std::uint8_t kPushStringOpcode = 0x0Eu;
constexpr std::uint8_t kFaceGraphicOpcode = 0x10u;
constexpr std::uint8_t kSampleByteOperand = 0x01u;

constexpr char kEmbeddedNulAscii[] = "Quiet\0morning";
constexpr char kMinValidByte[] = "\x01";
constexpr char kMaxAsciiByte[] = "ok\x7F";
constexpr char kMinHighByte[] = "bad\x80";
constexpr char kMaxHighByte[] = "bad\xFF";

struct ExpectedLineEntry {
    int number;
    std::string_view text;
};

void append_u32(Bytes& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kOneByteShift) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kTwoBytesShift) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kThreeBytesShift) & kByteMask));
}

void append_push_string(Bytes& out, const std::string& utf8) {
    const Bytes cp932 = utf8_to_cp932_replace(utf8);
    out.push_back(kPushStringOpcode);
    out.push_back(static_cast<std::uint8_t>(cp932.size() + kNulTerminatorByteCount));
    out.insert(out.end(), cp932.begin(), cp932.end());
    out.push_back(kNulByte);
}

Bytes build_synthetic_hcb(const Bytes& body) {
    Bytes hcb;
    append_u32(hcb, static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size()));
    hcb.insert(hcb.end(), body.begin(), body.end());
    return hcb;
}

}  // namespace

TEST(Translate, NeedsTranslationClassifiesJapaneseAsciiAndAssetStrings) {
    struct NeedsCase {
        const char* name;
        std::string_view input;
        bool expected;
    };

    static constexpr NeedsCase kCases[] = {
        {"hiragana", "あ", true},
        {"katakana", "ア", true},
        {"kanji", "日", true},
        {"spoken_dialogue", "「おはよう、大雅」", true},
        {"empty", "", false},
        {"plain_ascii", "plain ascii", false},
        {"ascii_punctuation_only", "!?...", false},
        {"sprite_tag_underscore_prefix", "_私服めがね_吹出R", false},
        {"sprite_tag_uniform", "_制服_吹出L", false},
        {"sprite_tag_padded_spaces", "  _パジャマ  ", false},
        {"asset_path_kuro_sprite", "graph_bs/CHR_クロ_基_私服ネコU", false},
        {"asset_path_mashiro", "graph_bs/CHR_ましろ", false},
        {"asset_path_bg", "graph_bg/BG01_夜", false},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        EXPECT_EQ(tr::needs_translation(std::string(tc.input)), tc.expected);
    }
}

TEST(Translate, StripSpeakerTagsRemovesEchoedTagsAndPreservesMarkup) {
    struct SpeakerStripCase {
        const char* name;
        std::string_view input;
        std::string_view expected;
    };

    static constexpr SpeakerStripCase kCases[] = {
        {"ascii_uppercase_narration_tag",
         "[NARRATION] The night was long.",
         "The night was long."},
        {"ascii_speaker_tag_with_typographic_quotes",
         "[Chiwa] “Good morning…”",
         "\"Good morning...\""},
        {"glossary_japanese_speaker_tag",
         "[クロ] Good evening.",
         "Good evening."},
        {"macron_speaker_tag_folded_and_stripped",
         "[Tōya] Hi.",
         "Hi."},
        {"leading_question_masked_speaker_tag_stripped",
         "[?Kuro] \"Good evening.\"",
         "\"Good evening.\""},
        {"surrounding_unicode_and_ascii_whitespace",
         "\u3000 [Kuro]  Good evening. \t\u3000",
         "Good evening."},
        {"standalone_bracketed_line_preserved",
         "[Chapter 1]",
         "[Chapter 1]"},
        {"non_speaker_date_bracket_preserved",
         "[April 15] Rain fell quietly.",
         "[April 15] Rain fell quietly."},
        {"non_speaker_device_bracket_preserved",
         "[Phone] Ringing in the hallway.",
         "[Phone] Ringing in the hallway."},
        {"bare_speaker_tag_with_empty_body_becomes_empty",
         "[Kuro]",
         ""},
        {"leading_ruby_tag_unwrapped_not_dropped_as_speaker",
         "[yoru|Night] fell quietly.",
         "Night fell quietly."},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        EXPECT_EQ(tr::strip_speaker_tags(std::string(tc.input)), tc.expected);
    }
}

TEST(Translate, StripRemovesUnicodeWhitespaceWhilePreservingFormatChars) {
    struct StripCase {
        const char* name;
        std::string_view input;
        std::string_view expected;
    };

    static constexpr StripCase kCases[] = {
        {"empty", "", ""},
        {"ideographic_space_both_ends", "　Kuro　", "Kuro"},
        {"ascii_whitespace", "  spaced \t\r\n", "spaced"},
        {"nbsp_and_ideographic_space", "\u00A0　クロ　\u00A0", "クロ"},
        {"only_ideographic_space", "　", ""},
        {"interior_space_preserved", "  two  words  ", "two  words"},
        {"zero_width_space_preserved", "\u200B", "\u200B"},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        EXPECT_EQ(tr::strip(std::string(tc.input)), tc.expected);
    }
}

TEST(Translate, BuildUserPromptFormatsBlocksAndCapsBeforeAndAfterWindows) {
    // Empty context omits <previous_context> and <context_after>.
    const std::string bare = tr::build_user_prompt({"あ"}, {});
    EXPECT_EQ(bare.find("</previous_context>"), std::string::npos);
    EXPECT_EQ(bare.find("</context_after>"), std::string::npos);
    EXPECT_EQ(bare.rfind("<lines_to_translate>", kPrefixStartOffset), kPrefixStartOffset);

    // Populated context before + speaker hint + context after.
    std::vector<std::string> prev;
    for (int i = 0; i < tr::CONTEXT_WINDOW + kContextOverflowCount; ++i) {
        prev.push_back("prev" + std::to_string(i));
    }
    std::vector<std::string> after;
    for (int i = 0; i < tr::CONTEXT_AFTER + kLookaheadOverflowCount; ++i) {
        after.push_back("after" + std::to_string(i));
    }
    const std::string p = tr::build_user_prompt({"[Chiwa] おはよう", "い"}, prev, after);

    EXPECT_NE(p.find("1. [Chiwa] おはよう\n2. い\n"), std::string::npos);
    EXPECT_NE(p.find("Output EXACTLY 2 numbered translations"), std::string::npos);

    // Previous context keeps exact tail [25 .. CONTEXT_WINDOW+24].
    EXPECT_EQ(p.find("prev0\n"), std::string::npos);
    EXPECT_EQ(p.find("prev24\n"), std::string::npos);
    EXPECT_NE(p.find("prev25\n"), std::string::npos);
    EXPECT_NE(p.find("prev" + std::to_string(tr::CONTEXT_WINDOW + kNewestContextOffset) + "\n"),
              std::string::npos);

    // Lookahead context keeps exact head [0 .. CONTEXT_AFTER-1].
    EXPECT_NE(p.find("<context_after>\nafter0\n"), std::string::npos);
    EXPECT_NE(p.find("after" + std::to_string(tr::CONTEXT_AFTER - kLastKeptOffset) + "\n"),
              std::string::npos);
    EXPECT_EQ(p.find("after" + std::to_string(tr::CONTEXT_AFTER) + "\n"), std::string::npos);

    // Bilingual context turn formatter + inline [READ-ONLY CONTEXT] window prompt.
    EXPECT_EQ(tr::format_context_turn("Kuro", "「おはよう」", "\"Good morning.\""),
              "[Kuro] JP: 「おはよう」 | EN: \"Good morning.\"");
    EXPECT_EQ(tr::format_context_turn("", "朝が来た。", "Morning came."),
              "JP: 朝が来た。 | EN: Morning came.");
    EXPECT_EQ(tr::format_context_turn("Haru", "「……え？」", ""),
              "[Haru] JP: 「……え？」");

    const std::vector<tr::PromptWindowTurn> window_turns = {
        {true, "[Kuro] 「大丈夫？」"},
        {false, tr::format_context_turn("Taiga", "「ああ」", "\"Yeah.\"")},
        {true, "[Kuro] 「よかった」"},
    };
    const std::string wp = tr::build_window_user_prompt(window_turns, {}, {});
    EXPECT_NE(wp.find("1. [Kuro] 「大丈夫？」\n"
                      "[READ-ONLY CONTEXT] [Taiga] JP: 「ああ」 | EN: \"Yeah.\"\n"
                      "2. [Kuro] 「よかった」\n"),
              std::string::npos) << wp;
    EXPECT_NE(wp.find("Output EXACTLY 2 numbered translations"), std::string::npos) << wp;
}

TEST(Translate, ParseNumberedResponseHandlesDelimitersFencesContinuationsAndOverflow) {
    struct NumberedParseCase {
        const char* name;
        std::string_view response;
        const ExpectedLineEntry* expected;
        std::size_t expected_size;
    };

    static constexpr ExpectedLineEntry kAsciiDelimitersExpected[] = {
        {kFirstNumberedLine, "First line."},
        {kSecondNumberedLine, "Second line."},
        {kThirdNumberedLine, "Third line."},
    };
    static constexpr ExpectedLineEntry kFencedExpected[] = {
        {kFirstNumberedLine, "Fenced first."},
        {kSecondNumberedLine, "Fenced second."},
    };
    static constexpr ExpectedLineEntry kEmphasisExpected[] = {
        {kFirstNumberedLine, "Italic opener."},
        {kSecondNumberedLine, "Bold opener."},
    };
    static constexpr ExpectedLineEntry kFullwidthExpected[] = {
        {kFirstNumberedLine, "Fullwidth dot."},
        {kSecondNumberedLine, "Fullwidth paren."},
        {kTenthNumberedLine, "Fullwidth colon."},
    };
    static constexpr ExpectedLineEntry kNumericContinuationsExpected[] = {
        {kFirstNumberedLine,
         "Wait here for 20 minutes or 3.5 hours until 10:30 PM when the clock struck 12"},
        {kSecondNumberedLine, "\"Good evening...\""},
    };

    static constexpr NumberedParseCase kCases[] = {
        {"ascii_dot_paren_colon_delimiters",
         "1. First line.\n2) Second line.\n3: Third line.\n",
         kAsciiDelimitersExpected,
         std::size(kAsciiDelimitersExpected)},
        {"outer_markdown_code_fences_unwrapped",
         "```text\n1. Fenced first.\n2. Fenced second.\n```\n",
         kFencedExpected,
         std::size(kFencedExpected)},
        {"markdown_italic_and_bold_emphasis_openers",
         "*1.* Italic opener.\n**2.** Bold opener.\n",
         kEmphasisExpected,
         std::size(kEmphasisExpected)},
        {"fullwidth_digits_and_fullwidth_delimiters",
         "１． Fullwidth dot.\n２） Fullwidth paren.\n１０： Fullwidth colon.\n",
         kFullwidthExpected,
         std::size(kFullwidthExpected)},
        {"wrapped_continuations_bare_number_decimal_time_and_speaker_tag",
         "1. Wait here for\n"
         "20 minutes or\n"
         "3.5 hours until\n"
         "10:30 PM when the clock struck\n"
         "12\n"
         "2. [クロ] “Good evening…”\n",
         kNumericContinuationsExpected,
         std::size(kNumericContinuationsExpected)},
        {"uint64_overflow_opener_returns_empty_without_throwing",
         "99999999999999999999. Overflow\n",
         nullptr,
         kExpectedEmptyCount},
        {"int32_max_plus_one_opener_rejected_without_narrowing",
         "2147483648. PastIntMax\n",
         nullptr,
         kExpectedEmptyCount},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        const auto actual = tr::parse_numbered_response(std::string(tc.response));
        ASSERT_EQ(actual.size(), tc.expected_size);
        for (std::size_t i = 0; i < tc.expected_size; ++i) {
            const auto& exp = tc.expected[i];
            SCOPED_TRACE(exp.number);
            const auto it = actual.find(exp.number);
            ASSERT_NE(it, actual.end());
            EXPECT_EQ(it->second, exp.text);
        }
    }
}

TEST(Translate, ExtractUsableBatchTranslationsEnforcesContiguousOrderAndTruncationSalvage) {
    struct BatchExtractCase {
        const char* name;
        std::string_view response;
        std::string_view stop_reason;
        std::size_t expected_count;
        const ExpectedLineEntry* expected;
        std::size_t expected_size;
    };

    static constexpr ExpectedLineEntry kCompleteThreeExpected[] = {
        {kFirstNumberedLine,
         "Wait 20 minutes or 3.5 hours until 10:30 PM."},
        {kSecondNumberedLine, "\"Ready.\""},
        {kThirdNumberedLine, "Let's go."},
    };
    static constexpr ExpectedLineEntry kSalvagedTwoExpected[] = {
        {kFirstNumberedLine, "First complete."},
        {kSecondNumberedLine, "Second complete."},
    };

    static constexpr BatchExtractCase kCases[] = {
        {"zero_expected_count_returns_empty",
         "1. First.\n",
         "end_turn",
         kExpectedEmptyCount,
         nullptr,
         kExpectedEmptyCount},
        {"refusal_stop_reason_discards_all_entries",
         "1. First.\n2. Second.\n",
         "refusal",
         kExpectedTwoLines,
         nullptr,
         kExpectedEmptyCount},
        {"end_turn_valid_fenced_emphasis_fullwidth_and_continuations",
         "```\n"
         "*1.* Wait 20 minutes or\n"
         "3.5 hours until\n"
         "10:30 PM.\n"
         "**2.** [クロ] “Ready.”\n"
         "３． [Tōya] Let's go.\n"
         "```\n",
         "end_turn",
         kExpectedThreeLines,
         kCompleteThreeExpected,
         std::size(kCompleteThreeExpected)},
        {"end_turn_rejects_under_count",
         "1. First.\n2. Second.\n",
         "end_turn",
         kExpectedThreeLines,
         nullptr,
         kExpectedEmptyCount},
        {"end_turn_rejects_over_count",
         "1. First.\n2. Second.\n3. Extra.\n",
         "end_turn",
         kExpectedTwoLines,
         nullptr,
         kExpectedEmptyCount},
        {"end_turn_rejects_duplicate_number",
         "1. First.\n1. Duplicate.\n2. Second.\n",
         "end_turn",
         kExpectedTwoLines,
         nullptr,
         kExpectedEmptyCount},
        {"end_turn_rejects_out_of_order_numbers",
         "2. Second.\n1. First.\n",
         "end_turn",
         kExpectedTwoLines,
         nullptr,
         kExpectedEmptyCount},
        {"end_turn_rejects_gap_in_numbering",
         "1. First.\n3. Third.\n",
         "end_turn",
         kExpectedTwoLines,
         nullptr,
         kExpectedEmptyCount},
        {"end_turn_rejects_pre_opener_commentary",
         "Here are your translations:\n1. First.\n2. Second.\n",
         "end_turn",
         kExpectedTwoLines,
         nullptr,
         kExpectedEmptyCount},
        {"end_turn_rejects_negative_opener",
         "-1. Negative.\n1. First.\n",
         "end_turn",
         kExpectedSingleLine,
         nullptr,
         kExpectedEmptyCount},
        {"end_turn_rejects_overflowed_opener",
         "99999999999999999999. Overflow\n1. First.\n",
         "end_turn",
         kExpectedSingleLine,
         nullptr,
         kExpectedEmptyCount},
        {"end_turn_rejects_empty_entry_body",
         "1.   \n2. Second.\n",
         "end_turn",
         kExpectedTwoLines,
         nullptr,
         kExpectedEmptyCount},
        {"end_turn_rejects_bare_speaker_tag_only_body",
         "1. [Kuro]\n2. Second.\n",
         "end_turn",
         kExpectedTwoLines,
         nullptr,
         kExpectedEmptyCount},
        {"end_turn_rejects_trailing_bare_opener",
         "1. First.\n2. Second.\n3.",
         "end_turn",
         kExpectedTwoLines,
         nullptr,
         kExpectedEmptyCount},
        {"max_tokens_drops_final_truncated_entry",
         "1. First complete.\n2. Second complete.\n3. Cut off mid-sen",
         "max_tokens",
         kExpectedFourLines,
         kSalvagedTwoExpected,
         std::size(kSalvagedTwoExpected)},
        {"max_tokens_unclosed_markdown_fence_salvages_prefix",
         "```text\n1. First complete.\n2. Second complete.\n3. Cut off mid-sen",
         "max_tokens",
         kExpectedFourLines,
         kSalvagedTwoExpected,
         std::size(kSalvagedTwoExpected)},
        {"max_tokens_drops_final_entry_even_at_expected_count",
         "1. First complete.\n2. Second complete.\n3. Cut off at final item",
         "max_tokens",
         kExpectedThreeLines,
         kSalvagedTwoExpected,
         std::size(kSalvagedTwoExpected)},
        {"max_tokens_single_truncated_entry_salvages_empty",
         "1. Cut off on first item",
         "max_tokens",
         kExpectedThreeLines,
         nullptr,
         kExpectedEmptyCount},
        {"max_tokens_retains_entry_k_when_trailing_bare_opener_follows",
         "1. First complete.\n2. Second complete.\n3.",
         "max_tokens",
         kExpectedFourLines,
         kSalvagedTwoExpected,
         std::size(kSalvagedTwoExpected)},
        {"max_tokens_rejects_pre_opener_commentary",
         "Sure, here you go:\n1. First complete.\n2. Second complete.\n3. Cut",
         "max_tokens",
         kExpectedFourLines,
         nullptr,
         kExpectedEmptyCount},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        const auto actual = tr::extract_usable_batch_translations(
            std::string(tc.response), tc.stop_reason, tc.expected_count);
        ASSERT_EQ(actual.size(), tc.expected_size);
        for (std::size_t i = 0; i < tc.expected_size; ++i) {
            const auto& exp = tc.expected[i];
            SCOPED_TRACE(exp.number);
            const auto it = actual.find(exp.number);
            ASSERT_NE(it, actual.end());
            EXPECT_EQ(it->second, exp.text);
        }
    }
}

TEST(Translate, CachePreservesInsertionOrderAndSetDefaultIsNonOverwriting) {
    tr::Cache c;
    c.set("b", "B");
    c.set("a", "A");
    c.set("b", "B2");
    ASSERT_EQ(c.size(), kExpectedTwoLines);
    EXPECT_EQ(c.items()[kFirstItemIndex].first, "b");
    EXPECT_EQ(c.items()[kFirstItemIndex].second, "B2");
    EXPECT_EQ(c.items()[kSecondItemIndex].first, "a");
    c.set_default("a", "IGNORED");
    EXPECT_EQ(*c.get("a"), "A");
    EXPECT_EQ(c.get("missing"), nullptr);

    // Ephemeral disk persistence: missing file returns 0/empty, atomic save+load
    // preserves exact insertion order, and non-object JSON root throws.
    const std::filesystem::path temp_dir =
        std::filesystem::temp_directory_path() / "fav_ut_cache_roundtrip";
    struct TempDirCleanup {
        std::filesystem::path dir;
        ~TempDirCleanup() {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{temp_dir};
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
    std::filesystem::create_directories(temp_dir, ec);

    const std::string missing_file = (temp_dir / "missing_cache.json").u8string();
    EXPECT_EQ(tr::cache_entry_count(missing_file), kExpectedEmptyCount);
    EXPECT_EQ(tr::load_cache(missing_file).size(), kExpectedEmptyCount);

    const std::string saved_file = (temp_dir / "cache.json").u8string();
    tr::save_cache(c, saved_file);
    EXPECT_EQ(tr::cache_entry_count(saved_file), kExpectedTwoLines);
    const tr::Cache reloaded = tr::load_cache(saved_file);
    EXPECT_EQ(reloaded.items(), c.items());

    const std::string array_file = (temp_dir / "invalid_array.json").u8string();
    write_file(array_file, std::string("[\"not\", \"an\", \"object\"]"));
    EXPECT_THROW((void)tr::load_cache(array_file), std::runtime_error);
}

TEST(Translate, GlossaryEntriesAreUniqueNonEmptyAndStrictlySevenBitAscii) {
    const auto& ordered = tr::speaker_nameplate_translations_ordered();
    const auto& map = tr::speaker_nameplate_translations();
    ASSERT_FALSE(ordered.empty());
    EXPECT_EQ(ordered.size(), map.size())
        << "duplicate JP key in the speaker nameplate table";
    for (const auto& [jp, en] : ordered) {
        SCOPED_TRACE(jp);
        EXPECT_FALSE(jp.empty());
        EXPECT_FALSE(tr::strip(en).empty());
        EXPECT_TRUE(tr::is_ascii_clean(en)) << "Non-ASCII glossary EN: " << en;
        EXPECT_EQ(jp_char_count(en), kZeroJpChars) << "Leaked JP in glossary EN: " << en;
        EXPECT_NE(en, "boku") << "Romaji pronoun 'boku' must never appear in glossary";
    }
    ASSERT_NE(map.find("ぼく"), map.end());
    EXPECT_EQ(map.at("ぼく"), "Me");
    ASSERT_NE(map.find("サブ５"), map.end());
    EXPECT_EQ(map.at("サブ５"), "Sub 5");
    EXPECT_EQ(map.find("…"), map.end());
    EXPECT_EQ(map.find("！？"), map.end());

    EXPECT_EQ(tr::name_translations_ordered(), ordered);
    EXPECT_EQ(tr::name_translations(), map);

    EXPECT_EQ(tr::resolve_speaker_nameplate(""), std::nullopt);
    EXPECT_EQ(tr::resolve_speaker_nameplate("　  \t　"), std::nullopt);
    EXPECT_EQ(tr::resolve_speaker_nameplate("???"), std::optional<std::string>("???"));
    EXPECT_EQ(tr::resolve_speaker_nameplate("？？？"), std::optional<std::string>("???"));
    EXPECT_EQ(tr::resolve_speaker_nameplate("　？クロ　　"), std::optional<std::string>("?Kuro"));
    EXPECT_EQ(tr::resolve_speaker_nameplate("？サブ５"), std::optional<std::string>("?Sub 5"));
    EXPECT_EQ(tr::resolve_speaker_nameplate("クロ？"), std::optional<std::string>("Kuro?"));
    EXPECT_EQ(tr::resolve_speaker_nameplate("？クロ？"), std::optional<std::string>("?Kuro?"));
    EXPECT_EQ(tr::resolve_speaker_nameplate("？見知らぬ文字列"), std::nullopt);
    EXPECT_EQ(tr::resolve_speaker_nameplate("見知らぬ文字列"), std::nullopt);

    EXPECT_FALSE(tr::is_known_speaker_label(""));
    EXPECT_TRUE(tr::is_known_speaker_label("NARRATION"));
    EXPECT_TRUE(tr::is_known_speaker_label("READ-ONLY CONTEXT"));
    EXPECT_TRUE(tr::is_known_speaker_label("TRANSLATE"));
    EXPECT_TRUE(tr::is_known_speaker_label("?Kuro"));
    EXPECT_TRUE(tr::is_known_speaker_label("Toya"));
    EXPECT_FALSE(tr::is_known_speaker_label("Tōya"));
    EXPECT_TRUE(tr::is_known_speaker_label("クロ"));
    EXPECT_TRUE(tr::is_known_speaker_label("？サブ５"));
    EXPECT_FALSE(tr::is_known_speaker_label("April 15"));
    EXPECT_FALSE(tr::is_known_speaker_label("Chapter 1"));
    EXPECT_FALSE(tr::is_known_speaker_label("Phone"));
    EXPECT_FALSE(tr::is_known_speaker_label("？見知らぬ"));

    // Table 3 (`ExactUiOverrides`) is intentionally empty in SakuraMoyu so zero
    // glossary or UI strings are seeded into the dialogue translation cache.
    const auto& ui_overrides = tr::exact_ui_overrides();
    EXPECT_TRUE(ui_overrides.empty());

    const std::string_view sys_prompt(tr::SYSTEM_PROMPT);
    const std::string_view neutral_prompt(tr::NEUTRAL_SYSTEM_PROMPT);
    EXPECT_NE(sys_prompt.find("[ふりがな|漢字]"), std::string_view::npos);
    EXPECT_NE(sys_prompt.find("[READ-ONLY CONTEXT]"), std::string_view::npos);
    EXPECT_NE(sys_prompt.find("<character_dossier>"), std::string_view::npos);
    EXPECT_NE(sys_prompt.find("<terminology>"), std::string_view::npos);
    EXPECT_NE(neutral_prompt.find("<name_reference>"), std::string_view::npos);
    EXPECT_NE(neutral_prompt.find("<terminology>"), std::string_view::npos);

    // Table 1 (`PromptGlossary` guard rules) whole-table declarative invariants:
    // unique non-empty JP keys, 7-bit ASCII canonical/forbidden spellings with
    // zero overlap, universal presence in both SYSTEM_PROMPT and
    // NEUTRAL_SYSTEM_PROMPT, and cross-table consistency with speaker nameplates.
    const auto& rules = tr::prompt_glossary_rules();
    ASSERT_FALSE(rules.empty());
    std::unordered_set<std::string_view> seen_rule_jps;
    for (const auto& rule : rules) {
        SCOPED_TRACE(std::string(rule.jp));
        EXPECT_FALSE(rule.jp.empty());
        EXPECT_TRUE(seen_rule_jps.insert(rule.jp).second)
            << "Duplicate rule.jp in prompt_glossary_rules(): " << rule.jp;
        EXPECT_FALSE(rule.canonical_en.empty());
        EXPECT_NE(sys_prompt.find(rule.jp), std::string_view::npos)
            << "Missing rule.jp in SYSTEM_PROMPT: " << rule.jp;
        EXPECT_NE(neutral_prompt.find(rule.jp), std::string_view::npos)
            << "Missing rule.jp in NEUTRAL_SYSTEM_PROMPT: " << rule.jp;

        for (const std::string_view canon : rule.canonical_en) {
            EXPECT_FALSE(canon.empty());
            EXPECT_TRUE(tr::is_ascii_clean(canon)) << canon;
            EXPECT_NE(sys_prompt.find(canon), std::string_view::npos)
                << "Missing canonical_en in SYSTEM_PROMPT: " << canon;
            EXPECT_NE(neutral_prompt.find(canon), std::string_view::npos)
                << "Missing canonical_en in NEUTRAL_SYSTEM_PROMPT: " << canon;
            for (const std::string_view drift : rule.forbidden_drifts) {
                EXPECT_NE(canon, drift)
                    << "Glossary rule overlaps canonical and forbidden drift: " << canon;
            }
        }
        for (const std::string_view drift : rule.forbidden_drifts) {
            EXPECT_FALSE(drift.empty());
            EXPECT_TRUE(tr::is_ascii_clean(drift)) << drift;
        }
        for (const std::string_view neg_jp : rule.negative_jp_guards) {
            EXPECT_FALSE(neg_jp.empty());
            EXPECT_NE(neg_jp, rule.jp);
        }

        if (const auto plate_it = map.find(std::string(rule.jp));
            plate_it != map.end()) {
            const std::string& plate_en = plate_it->second;
            const bool consistent = std::any_of(
                rule.canonical_en.begin(), rule.canonical_en.end(),
                [&](std::string_view canon) {
                    return canon == plate_en ||
                           canon.find(plate_en) != std::string_view::npos;
                });
            EXPECT_TRUE(consistent)
                << "Speaker nameplate '" << plate_en
                << "' is inconsistent with canonical_en for " << rule.jp;
        }
    }
    EXPECT_EQ(seen_rule_jps.size(), rules.size());

    // Whole-struct invariants on `sakura_pre_cache_guard_options()`.
    const vn::llm::PreCacheGuardOptions& guard_opts =
        tr::sakura_pre_cache_guard_options();
    EXPECT_TRUE(guard_opts.allowed_romaji_tokens.empty());
    EXPECT_EQ(guard_opts.glossary_rules.size(), rules.size());
    ASSERT_FALSE(guard_opts.known_proper_nouns.empty());
    std::unordered_set<std::string_view> seen_proper_nouns;
    for (const std::string_view noun : guard_opts.known_proper_nouns) {
        SCOPED_TRACE(std::string(noun));
        EXPECT_FALSE(noun.empty());
        EXPECT_TRUE(tr::is_ascii_clean(noun)) << noun;
        EXPECT_EQ(jp_char_count(std::string(noun)), kZeroJpChars) << noun;
        EXPECT_TRUE(seen_proper_nouns.insert(noun).second)
            << "Duplicate entry in known_proper_nouns: " << noun;
    }
    EXPECT_EQ(seen_proper_nouns.size(), guard_opts.known_proper_nouns.size());

    EXPECT_TRUE(guard_opts.parity.check_percent_tokens);
    EXPECT_TRUE(guard_opts.parity.check_dollar_tokens);
    EXPECT_TRUE(guard_opts.parity.check_bracket_tags);
    EXPECT_FALSE(guard_opts.parity.check_newline_parity);
    EXPECT_TRUE(guard_opts.parity.check_backslash_at);
    EXPECT_TRUE(guard_opts.parity.check_siglus_namae);
    EXPECT_TRUE(guard_opts.parity.check_angle_n_token);
    EXPECT_TRUE(guard_opts.parity.check_balanced_ascii_quotes);
    EXPECT_FALSE(guard_opts.parity.require_outer_quotes_when_jp_bracketed);
    EXPECT_FALSE(guard_opts.parity.allow_outer_corner_quotes);
    EXPECT_FALSE(guard_opts.allow_outer_corner_quotes);
    EXPECT_TRUE(guard_opts.reject_fullwidth_ascii);
    EXPECT_FALSE(guard_opts.allow_leading_fullwidth_space);
    EXPECT_FALSE(vn::llm::LeakedJapaneseOptions{}.allow_siglus_namae_macros);
    EXPECT_FALSE(
        vn::llm::check_pre_cache_line("「おはよう」", "\"Good morning, ＊Ａ.\"",
                                      guard_opts)
            .accepted);
}

TEST(Translate, ValidateOptionsRefusesInvalidAndNonFiniteCaps) {
    struct OptionCase {
        const char* name;
        int batch_size;
        int test_n;
        int max_batches;
        double max_budget_eur;
        const char* expected_error_flag;
    };

    constexpr double kZeroBudgetEur = 0.0;
    constexpr double kSmallPositiveBudgetEur = 0.01;
    constexpr double kValidBudgetEur = 50.0;
    constexpr double kNegativeBudgetEur = -0.01;
    const double quiet_nan = std::numeric_limits<double>::quiet_NaN();
    const double sig_nan = std::numeric_limits<double>::signaling_NaN();
    const double pos_inf = std::numeric_limits<double>::infinity();
    const double neg_inf = -std::numeric_limits<double>::infinity();
    const double max_finite = std::numeric_limits<double>::max();

    const OptionCase cases[] = {
        {"default_unlimited_caps", kValidBatchSize, kZeroLimit, kZeroLimit,
         kZeroBudgetEur, nullptr},
        {"min_batch_with_positive_budget", kMinBatchSize, kSampleBatchCap, kZeroLimit,
         kSmallPositiveBudgetEur, nullptr},
        {"max_batches_with_valid_budget", kMinBatchSize, kZeroLimit, kSampleBatchCap,
         kValidBudgetEur, nullptr},
        {"max_finite_budget_is_accepted", kValidBatchSize, kZeroLimit, kZeroLimit,
         max_finite, nullptr},
        {"zero_batch_rejected", kZeroLimit, kZeroLimit, kZeroLimit,
         kZeroBudgetEur, "--batch"},
        {"negative_batch_rejected", kNegativeValue, kZeroLimit, kZeroLimit,
         kZeroBudgetEur, "--batch"},
        {"negative_test_n_rejected", kValidBatchSize, kNegativeValue, kZeroLimit,
         kZeroBudgetEur, "--test"},
        {"negative_max_batches_rejected", kValidBatchSize, kZeroLimit, kNegativeValue,
         kZeroBudgetEur, "--max-batches"},
        {"negative_budget_rejected", kValidBatchSize, kZeroLimit, kZeroLimit,
         kNegativeBudgetEur, "--max-budget-eur"},
        {"quiet_nan_budget_rejected", kValidBatchSize, kZeroLimit, kZeroLimit,
         quiet_nan, "--max-budget-eur"},
        {"signaling_nan_budget_rejected", kValidBatchSize, kZeroLimit, kZeroLimit,
         sig_nan, "--max-budget-eur"},
        {"positive_infinity_budget_rejected", kValidBatchSize, kZeroLimit, kZeroLimit,
         pos_inf, "--max-budget-eur"},
        {"negative_infinity_budget_rejected", kValidBatchSize, kZeroLimit, kZeroLimit,
         neg_inf, "--max-budget-eur"},
    };

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        const auto why = tr::validate_options(
            tc.batch_size, tc.test_n, tc.max_batches, tc.max_budget_eur);
        if (tc.expected_error_flag == nullptr) {
            EXPECT_FALSE(why.has_value()) << (why.has_value() ? *why : "");
            continue;
        }
        ASSERT_TRUE(why.has_value());
        EXPECT_NE(why->find(tc.expected_error_flag), std::string::npos) << *why;
    }
}

TEST(Translate, SpeakerGatePassesValidCastAndFailsEmptyOrUnknownCastBytecode) {
    // Valid cast + sprite tag ignored by cast_registry.
    {
        Bytes body;
        body.push_back(kFaceGraphicOpcode);
        body.push_back(kSampleByteOperand);
        append_push_string(body, "　 ？？？ 　");
        body.push_back(kFaceGraphicOpcode);
        body.push_back(kSampleByteOperand);
        append_push_string(body, "　？クロ　　");
        body.push_back(kFaceGraphicOpcode);
        body.push_back(kSampleByteOperand);
        append_push_string(body, "　クロ？　");
        body.push_back(kFaceGraphicOpcode);
        body.push_back(kSampleByteOperand);
        append_push_string(body, "　 ？ハル 　");
        body.push_back(kFaceGraphicOpcode);
        body.push_back(kSampleByteOperand);
        append_push_string(body, "　ハル　");
        body.push_back(kFaceGraphicOpcode);
        body.push_back(kSampleByteOperand);
        append_push_string(body, "_制服_吹出L");

        const Bytes hcb = build_synthetic_hcb(body);
        const auto cast = tr::cast_registry(hcb);
        ASSERT_EQ(cast.size(), kExpectedTwoLines);
        EXPECT_EQ(cast.at("クロ"), kExpectedCastPlateOccurrences);
        EXPECT_EQ(cast.at("ハル"), kExpectedCastPlateOccurrences);

        const tr::SpeakerCheckReport report = tr::run_speaker_checks(hcb);
        EXPECT_TRUE(report.passed) << report.reason;
        EXPECT_EQ(report.failed_check, kZeroLimit);
        EXPECT_EQ(report.registry_names, kExpectedTwoLines);
        EXPECT_GT(report.glossary_entries, kExpectedEmptyCount);
    }

    // Empty bytecode registers 0 cast names and MUST fail Check 1 rather than vacuously passing.
    {
        const Bytes empty_hcb = build_synthetic_hcb(Bytes{});
        EXPECT_TRUE(tr::cast_registry(empty_hcb).empty());
        const tr::SpeakerCheckReport empty_report = tr::run_speaker_checks(empty_hcb);
        EXPECT_FALSE(empty_report.passed);
        EXPECT_EQ(empty_report.failed_check, kFailedRosterCoverageCheck);
        EXPECT_EQ(empty_report.registry_names, kExpectedEmptyCount);
    }

    // Unrecognized cast name absent from glossary fails Check 1.
    {
        Bytes body;
        body.push_back(kFaceGraphicOpcode);
        body.push_back(kSampleByteOperand);
        append_push_string(body, "　謎の未登録人物　");

        const tr::SpeakerCheckReport unknown_report =
            tr::run_speaker_checks(build_synthetic_hcb(body));
        EXPECT_FALSE(unknown_report.passed);
        EXPECT_EQ(unknown_report.failed_check, kFailedRosterCoverageCheck);
        EXPECT_EQ(unknown_report.registry_names, kExpectedSingleLine);
        EXPECT_FALSE(unknown_report.reason.empty());
    }
}

TEST(Translate, MapLineSpeakersResolvesUnambiguousSubroutinesAndIgnoresNonSpeakerCalls) {
    Bytes body;
    const std::uint32_t kuro_sub_offset =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    body.push_back(kFuncHeaderOpcode);
    body.push_back(kSampleByteOperand);
    body.push_back(kSampleByteOperand);
    append_push_string(body, "　 ？？？ 　");
    append_push_string(body, "　？クロ　　");
    append_push_string(body, "　クロ　");
    body.push_back(kReturnOpcode);

    // Non-speaker helper subroutine pushing a sprite path
    const std::uint32_t sprite_sub_offset =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    body.push_back(kFuncHeaderOpcode);
    body.push_back(kSampleByteOperand);
    body.push_back(kSampleByteOperand);
    append_push_string(body, "graph_bs/CHR_クロ_基_私服ネコU");
    body.push_back(kReturnOpcode);

    body.push_back(kFuncHeaderOpcode);
    body.push_back(kSampleByteOperand);
    body.push_back(kSampleByteOperand);

    body.push_back(kCallOpcode);
    append_u32(body, kuro_sub_offset);
    const std::uint32_t dialogue_offset =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    append_push_string(body, "「さくら、もゆ。」");

    body.push_back(kCallOpcode);
    append_u32(body, sprite_sub_offset);
    const std::uint32_t unattributed_offset =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    append_push_string(body, "「誰の台詞でもない」");

    const auto speakers = tr::map_line_speakers(build_synthetic_hcb(body));
    ASSERT_NE(speakers.find(dialogue_offset), speakers.end());
    EXPECT_EQ(speakers.at(dialogue_offset), "Kuro");
    EXPECT_EQ(speakers.find(unattributed_offset), speakers.end());
}

TEST(Translate, AnalyzeHcbMetadataDisambiguatesSharedVoiceSubroutinesAndTracksScenes) {
    Bytes body;

    // Shared NPC/Usausa subroutine pushing both `サブ５` and `うさうさ`.
    const std::uint32_t sub5_usausa_offset =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    body.push_back(kFuncHeaderOpcode);
    body.push_back(kSampleByteOperand);
    body.push_back(kSampleByteOperand);
    append_push_string(body, "　サブ５　");
    append_push_string(body, "　うさうさ　");
    body.push_back(kReturnOpcode);

    // Shared trio subroutine pushing `ソル`, `一磨`, and `遠矢`.
    const std::uint32_t trio_sub_offset =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    body.push_back(kFuncHeaderOpcode);
    body.push_back(kSampleByteOperand);
    body.push_back(kSampleByteOperand);
    append_push_string(body, "　ソル　");
    append_push_string(body, "　一磨　");
    append_push_string(body, "　遠矢　");
    body.push_back(kReturnOpcode);

    // Non-speaker TextSize helper subroutine.
    const std::uint32_t textsize_helper_offset =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    body.push_back(kFuncHeaderOpcode);
    body.push_back(kSampleByteOperand);
    body.push_back(kSampleByteOperand);
    body.push_back(kReturnOpcode);

    // Scene 1: unvoiced `サブ５` call (must stay unattributed, NEVER mis-tagged as Usausa!)
    // followed by `USAUSA_0001`-voiced call (must resolve to Usausa!).
    const std::uint32_t scene1_offset =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    body.push_back(kFuncHeaderOpcode);
    body.push_back(kSampleByteOperand);
    body.push_back(kSampleByteOperand);

    body.push_back(kCallOpcode);
    append_u32(body, sub5_usausa_offset);
    const std::uint32_t unvoiced_sub5_line =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    append_push_string(body, "「モブの台詞です」");

    append_push_string(body, "USAUSA_0001");
    body.push_back(kCallOpcode);
    append_u32(body, sub5_usausa_offset);
    const std::uint32_t voiced_usausa_line =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    append_push_string(body, "「うさうさだよ！」");
    body.push_back(kReturnOpcode);

    // Scene 2: voiced `SOL_0012` + intervening TextSize helper call (`0x02`) + `TOOYA_0007`.
    const std::uint32_t scene2_offset =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    body.push_back(kFuncHeaderOpcode);
    body.push_back(kSampleByteOperand);
    body.push_back(kSampleByteOperand);

    append_push_string(body, "SOL_0012");
    body.push_back(kCallOpcode);
    append_u32(body, trio_sub_offset);
    body.push_back(kCallOpcode);
    append_u32(body, textsize_helper_offset);
    const std::uint32_t sol_line =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    append_push_string(body, "「太陽の騎士だ！」");

    append_push_string(body, "TOOYA_0007");
    body.push_back(kCallOpcode);
    append_u32(body, trio_sub_offset);
    const std::uint32_t tooya_line =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    append_push_string(body, "「遠矢だ、よろしくな」");
    body.push_back(kReturnOpcode);

    const tr::HcbMetadata meta = tr::analyze_hcb_metadata(build_synthetic_hcb(body));
    EXPECT_EQ(meta.speaker_plate_offsets.size(), kExpectedSpeakerPlateOffsetCount);

    EXPECT_EQ(meta.line_speakers.find(unvoiced_sub5_line), meta.line_speakers.end());
    ASSERT_NE(meta.line_speakers.find(voiced_usausa_line), meta.line_speakers.end());
    EXPECT_EQ(meta.line_speakers.at(voiced_usausa_line), "Usausa");

    ASSERT_NE(meta.line_speakers.find(sol_line), meta.line_speakers.end());
    EXPECT_EQ(meta.line_speakers.at(sol_line), "Sol");
    ASSERT_NE(meta.line_speakers.find(tooya_line), meta.line_speakers.end());
    EXPECT_EQ(meta.line_speakers.at(tooya_line), "Tooya");

    EXPECT_EQ(meta.line_scenes.at(unvoiced_sub5_line), scene1_offset);
    EXPECT_EQ(meta.line_scenes.at(voiced_usausa_line), scene1_offset);
    EXPECT_EQ(meta.line_scenes.at(sol_line), scene2_offset);
    EXPECT_EQ(meta.line_scenes.at(tooya_line), scene2_offset);
    EXPECT_NE(scene1_offset, scene2_offset);
}

TEST(Translate, RefuseCacheDiscardEnforcesThresholdAndExplicitFlagOverride) {
    EXPECT_FALSE(tr::refuse_cache_discard(kExpectedEmptyCount, "--test", false).has_value());
    EXPECT_FALSE(tr::refuse_cache_discard(tr::CACHE_DISCARD_THRESHOLD, "--test",
                                          false).has_value());

    for (const char* flag : {"--test", "--retranslate", "--clean"}) {
        SCOPED_TRACE(flag);
        const auto why = tr::refuse_cache_discard(
            tr::CACHE_DISCARD_THRESHOLD + kThresholdExceedIncrement, flag, false);
        ASSERT_TRUE(why.has_value());
        EXPECT_NE(why->find(flag), std::string::npos) << *why;
        EXPECT_NE(why->find("--max-batches"), std::string::npos) << *why;
        EXPECT_NE(why->find("--discard-cache"), std::string::npos) << *why;
    }

    const auto why = tr::refuse_cache_discard(kSamplePaidCacheLines, "--test", false);
    ASSERT_TRUE(why.has_value());
    EXPECT_NE(why->find("56103"), std::string::npos) << *why;

    EXPECT_FALSE(tr::refuse_cache_discard(kSamplePaidCacheLines, "--test", true).has_value());
}

TEST(Translate, IsFailedEntryFlagsUnusableCachedPairsAcrossByteAndScriptSeams) {
    struct FailedEntryCase {
        const char* name;
        std::string_view jp;
        std::string_view en;
        bool expected_failed;
    };

    static constexpr FailedEntryCase kCases[] = {
        {"non_empty_jp_with_empty_en", "朝が来た。", "", true},
        {"non_empty_jp_with_ascii_whitespace_en", "朝が来た。", "   \t\n", true},
        {"unchanged_japanese_echo", "こんにちは", "こんにちは", true},
        {"unchanged_non_ascii_punctuation_echo", "……", "……", true},
        {"leaked_hiragana_in_en", "こんにちは", "Hello あ", true},
        {"leaked_katakana_in_en", "クロ", "Kuro ア", true},
        {"leaked_kanji_in_en", "夜の声", "Voice of 夜", true},
        {"unfolded_non_ascii_utf8_in_en", "十夜", "Tōya", true},
        {"high_byte_0x80_in_en",
         "朝が来た。",
         std::string_view(kMinHighByte, sizeof(kMinHighByte) - kNulTerminatorByteCount),
         true},
        {"embedded_nul_in_en",
         "静かな朝",
         std::string_view(kEmbeddedNulAscii,
                          sizeof(kEmbeddedNulAscii) - kNulTerminatorByteCount),
         true},
        {"sprite_tag_key_prefix", "_制服_吹出L", "Uniform Bubble L", true},
        {"asset_path_key_kuro_sprite", "graph_bs/CHR_クロ_基_私服ネコU", "CHR Kuro U", true},
        {"asset_path_key_slash", "graph_bs/CHR_ましろ", "CHR Mashiro", true},
        {"romaji_boku_seed_rejected", "ぼく", "boku", true},
        {"nameplate_me_accepted", "ぼく", "Me", false},
        {"romaji_ore_on_pronoun_jp_rejected", "俺はお金がない", "Ore has no money.", true},
        {"english_iron_ore_with_mineral_kanji_accepted", "鉄鉱石を掘る", "Digging iron ore.", false},
        {"surname_drift_togawa_rejected", "兎蛙あず咲", "Togawa Azusaki", true},
        {"surname_drift_towa_rejected", "兎蛙あず咲", "Towa Azusaki", true},
        {"surname_drift_usagawa_rejected", "兎蛙あず咲", "Usagawa Azusaki", true},
        {"surname_drift_usakawa_rejected", "兎蛙あず咲", "Usakawa Azusaki", true},
        {"surname_canonical_toa_accepted", "兎蛙あず咲", "Toa Azusaki", false},
        {"person_pronoun_substitution_accepted", "兎蛙あず咲は微笑んだ。", "She smiled.", false},
        {"tooya_drifted_to_toya_without_juuya_rejected", "遠矢が笑った。", "Toya laughed.", true},
        {"tooya_canonical_accepted", "遠矢が笑った。", "Tooya laughed.", false},
        {"tooya_and_toya_together_accepted", "遠矢と十夜が笑った。", "Tooya and Toya laughed.", false},
        {"place_drift_yotsuki_shrine_rejected", "夜月神社へ行く。", "Going to Yotsuki Shrine.", true},
        {"place_canonical_yozuki_shrine_accepted", "夜月神社へ行く。", "Going to Yozuki Shrine.", false},
        {"partial_jp_leak_in_english_rejected", "こんにちは、人見さん", "Hello, 人見.", true},
        {"punctuation_folded_echo_rejected", "……どうして？", "...どうして?", true},
        {"halfwidth_katakana_leak_rejected", "あ", "ｱ", true},
        {"parenthetical_tl_note_rejected", "おはよう", "Good morning. (TL: ohayou)", true},
        {"percent_n_token_drop_rejected", "一行目%N二行目", "First line only.", true},
        {"unbalanced_ascii_quote_rejected", "「おはよう」", "\"Good morning.", true},
        {"valid_clean_ascii_translation", "朝が来た。", "Morning came.", false},
        {"pure_ascii_identity_allowed", "OK", "OK", false},
        {"both_empty_allowed", "", "", false},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        EXPECT_EQ(tr::is_failed_entry(std::string(tc.jp), std::string(tc.en)),
                  tc.expected_failed);
    }
}

TEST(Translate, PurgeFailedEntriesRemovesAllUnusableCategoriesPreservingOrderAndIdempotency) {
    tr::Cache cache;
    cache.set("朝が来た。", "Morning came.");
    cache.set("こんにちは", "こんにちは");
    cache.set("OK", "OK");
    cache.set("Eスbg152n", "Eスbg152n");
    cache.set("_私服めがね_吹出R", "_Casual glasses_Bubble R");
    cache.set("graph_bs/CHR_クロ_基_私服ネコU", "graph_bs/CHR_Kuro");
    cache.set("十夜だよ", "It is Tōya.");
    cache.set("ぼく", "boku");
    cache.set("兎蛙あず咲", "Togawa Azusaki");
    cache.set("bg152n", "bg152n");
    cache.set("クロ", "Kuro");

    EXPECT_EQ(tr::purge_failed_entries(cache), kExpectedPurgedEntryCount);
    const std::vector<std::pair<std::string, std::string>> expected = {
        {"朝が来た。", "Morning came."},
        {"OK", "OK"},
        {"bg152n", "bg152n"},
        {"クロ", "Kuro"},
    };
    EXPECT_EQ(cache.items(), expected);

    // Second purge is a 0-removal no-op.
    EXPECT_EQ(tr::purge_failed_entries(cache), kExpectedEmptyCount);
    EXPECT_EQ(cache.items(), expected);
}

TEST(Translate, SanitizeAsciiFoldsTypographicPunctuationAndRubySeams) {
    struct SanitizeCase {
        const char* name;
        std::string_view input;
        std::string_view expected;
    };

    static constexpr SanitizeCase kCases[] = {
        {"curly_and_corner_quotes_with_em_dash_and_ellipsis",
         "“Hello”—‘world’… 「Yes」 and 『No』",
         "\"Hello\"--'world'... \"Yes\" and 'No'"},
        {"non_breaking_hyphen_two_em_dash_and_two_dot_leader",
         "non‑breaking⸺wait‥",
         "non-breaking--wait..."},
        {"latin1_diacritics_music_note_and_stripped_heart",
         "café naïve façade déjà vu ♪♥",
         "cafe naive facade deja vu ~"},
        {"latin_extended_a_macrons_upper_and_lower",
         "ĀĒĪŌŪ āēīōū",
         "AEIOU aeiou"},
        {"degree_adjacent_to_unit_letter",
         "38°C",
         "38 deg C"},
        {"degree_after_existing_space",
         "38 °C",
         "38 deg C"},
        {"degree_before_sentence_punctuation",
         "180°.",
         "180 deg."},
        {"precomposed_celsius_symbol",
         "37℃",
         "37 deg C"},
        {"precomposed_fahrenheit_symbol",
         "98℉",
         "98 deg F"},
        {"unicode_spaces_fold_to_ascii_space",
         "one\u00A0two\u202Fthree\u3000four",
         "one two three four"},
        {"zero_width_format_chars_stripped",
         "\uFEFFquiet\u200Bly\u00AD",
         "quietly"},
        {"fullwidth_alphanumerics_and_punctuation_folded",
         "！？ （０９）Ａｚ",
         "!? (09)Az"},
        {"fullwidth_markup_delimiters_remain_unfolded",
         "＜Ａ｜Ｂ＞ ［Ｃ｜Ｄ］ ＼",
         "＜A｜B＞ ［C｜D］ ＼"},
        {"unwraps_bracket_and_angle_ruby_tags_preserving_japanese",
         "<満開|まんかい>の[さくら|桜]とThe <Night|yoru>",
         "満開の桜とThe Night"},
        {"preserves_engine_newline_comparison_angles_and_japanese_scripts",
         "First%NSecond: a < b > c さくらハル輪廻",
         "First%NSecond: a < b > c さくらハル輪廻"},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        EXPECT_EQ(tr::sanitize_ascii(std::string(tc.input)), tc.expected);
    }
}

TEST(Translate, AsciiCleanlinessAndApplyLineResultEnforceByteSeams) {
    struct AsciiSeamCase {
        const char* name;
        std::string_view input;
        bool expected_clean;
    };

    static constexpr AsciiSeamCase kSeamCases[] = {
        {"empty_string_is_vacuously_clean", "", true},
        {"min_non_nul_byte_0x01_accepted",
         std::string_view(kMinValidByte, sizeof(kMinValidByte) - kNulTerminatorByteCount),
         true},
        {"printable_ascii_accepted", "Welcome home, Taiga!", true},
        {"upper_7bit_seam_0x7f_accepted",
         std::string_view(kMaxAsciiByte, sizeof(kMaxAsciiByte) - kNulTerminatorByteCount),
         true},
        {"sign_bit_seam_0x80_rejected",
         std::string_view(kMinHighByte, sizeof(kMinHighByte) - kNulTerminatorByteCount),
         false},
        {"unsigned_max_seam_0xff_rejected",
         std::string_view(kMaxHighByte, sizeof(kMaxHighByte) - kNulTerminatorByteCount),
         false},
        {"embedded_nul_byte_rejected",
         std::string_view(kEmbeddedNulAscii,
                          sizeof(kEmbeddedNulAscii) - kNulTerminatorByteCount),
         false},
        {"latin_extended_macron_utf8_rejected", "Tōya", false},
        {"euro_symbol_utf8_rejected", "100€", false},
        {"emoji_utf8_rejected", "Sakura 🌸", false},
    };

    for (const auto& tc : kSeamCases) {
        SCOPED_TRACE(tc.name);
        EXPECT_EQ(tr::is_ascii_clean(tc.input), tc.expected_clean);
    }

    // Stateful Valid -> Failing (empty / non-ASCII / leaked JP / embedded NUL) -> Valid.
    constexpr std::size_t kExpectedNineContextEntries = 9u;
    tr::Cache cache;
    std::vector<std::string> context;

    tr::apply_line_result(
        cache, context, "「ようこそ」", "[Kuro] “Welcome to the <Café|kafe>…”");
    ASSERT_NE(cache.get("「ようこそ」"), nullptr);
    EXPECT_EQ(*cache.get("「ようこそ」"), "\"Welcome to the Cafe...\"");
    EXPECT_EQ(context.back(), "\"Welcome to the Cafe...\"");

    tr::apply_line_result(cache, context, "「十夜だよ」", "It is Tōya.");
    ASSERT_NE(cache.get("「十夜だよ」"), nullptr);
    EXPECT_EQ(*cache.get("「十夜だよ」"), "It is Toya.");
    EXPECT_EQ(context.back(), "It is Toya.");

    tr::apply_line_result(cache, context, "「無回答」", "");
    EXPECT_FALSE(cache.contains("「無回答」"));
    EXPECT_EQ(context.back(), "「無回答」");

    tr::apply_line_result(cache, context, "「百ユーロだ」", "It costs 100€.");
    EXPECT_FALSE(cache.contains("「百ユーロだ」"));
    EXPECT_EQ(context.back(), "「百ユーロだ」");

    tr::apply_line_result(cache, context, "「桜が咲いた」", "Blossoms bloomed 🌸");
    EXPECT_FALSE(cache.contains("「桜が咲いた」"));
    EXPECT_EQ(context.back(), "「桜が咲いた」");

    tr::apply_line_result(cache, context, "「異国の文字」", "Привет αβγ");
    EXPECT_FALSE(cache.contains("「異国の文字」"));
    EXPECT_EQ(context.back(), "「異国の文字」");

    tr::apply_line_result(cache, context, "「夜の声」", "Voice of 夜");
    EXPECT_FALSE(cache.contains("「夜の声」"));
    EXPECT_EQ(context.back(), "「夜の声」");

    tr::apply_line_result(
        cache,
        context,
        "「静かな朝」",
        std::string(kEmbeddedNulAscii,
                    sizeof(kEmbeddedNulAscii) - kNulTerminatorByteCount));
    EXPECT_FALSE(cache.contains("「静かな朝」"));
    EXPECT_EQ(context.back(), "「静かな朝」");

    tr::apply_line_result(cache, context, "「おはよう」", "Good morning.");
    ASSERT_NE(cache.get("「おはよう」"), nullptr);
    EXPECT_EQ(*cache.get("「おはよう」"), "Good morning.");
    EXPECT_EQ(cache.size(), kExpectedThreeLines);
    ASSERT_EQ(context.size(), kExpectedNineContextEntries);
    EXPECT_EQ(context.back(), "Good morning.");

    // Guards 1-4 reject romaji pronouns, surname drifts, and unbalanced quotes before caching.
    tr::apply_line_result(cache, context, "「ぼくの部屋だ」", "\"It is boku's room.\"");
    EXPECT_FALSE(cache.contains("「ぼくの部屋だ」"));
    tr::apply_line_result(cache, context, "「兎蛙あず咲だ」", "\"I am Togawa Azusaki.\"");
    EXPECT_FALSE(cache.contains("「兎蛙あず咲だ」"));
    tr::apply_line_result(cache, context, "「俺はお金がない」", "\"Ore has no money.\"");
    EXPECT_FALSE(cache.contains("「俺はお金がない」"));
    tr::apply_line_result(cache, context, "「片側引用符」", "\"Missing closing quote.");
    EXPECT_FALSE(cache.contains("「片側引用符」"));
    EXPECT_EQ(cache.size(), kExpectedThreeLines);
}

TEST(Translate, EmptyCandidateErrorMessageMatcherCoversCaseAndUnrelatedErrors) {
    struct MatchCase {
        const char* name;
        std::string_view message;
        bool expected;
    };

    static constexpr MatchCase kCases[] = {
        {"exact_wire_codec_error",
         "response candidate contains no non-thought text output",
         true},
        {"mixed_case_with_prefix_and_suffix",
         "HTTP 200: Response Candidate Contains NO NON-THOUGHT TEXT OUTPUT.",
         true},
        {"empty_string", "", false},
        {"shorter_than_needle", "no non-thought text", false},
        {"unrelated_server_error", "HTTP 500: internal server error", false},
        {"unrelated_prohibited_reason", "PROHIBITED_CONTENT", false},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        EXPECT_EQ(tr::is_empty_candidate_error_message(tc.message), tc.expected);
    }
}

TEST(Translate, CallGeminiSendsDefaultWireEnvelopeAndExtractsSingleMultiAndBatchUsage) {
    namespace bj = boost::json;
    namespace gm = fav::gemini;

    constexpr std::int64_t kZeroTokens = 0;
    constexpr std::int64_t kSinglePromptTokens = 900;
    constexpr std::int64_t kSingleCandidateTokens = 18;
    constexpr std::int64_t kSingleThoughtTokens = 240;
    constexpr std::int64_t kSingleExpectedOutputTokens = 258;
    constexpr std::int64_t kSingleCachedTokens = 600;

    constexpr std::int64_t kMultiPromptTokens = 1400;
    constexpr std::int64_t kMultiCandidateTokens = 52;
    constexpr std::int64_t kMultiThoughtTokens = 380;
    constexpr std::int64_t kMultiExpectedOutputTokens = 432;
    constexpr std::int64_t kMultiCachedTokens = 950;

    constexpr std::int64_t kExpectedTotalInputTokens = 2300;
    constexpr std::int64_t kExpectedTotalOutputTokens = 690;
    constexpr std::int64_t kExpectedTotalThoughtTokens = 620;
    constexpr std::int64_t kExpectedTotalCachedTokens = 1550;

    auto build_wire_reply = [](std::string_view finish_reason,
                               std::int64_t prompt_toks,
                               std::int64_t cand_toks,
                               std::int64_t thought_toks,
                               std::int64_t cached_toks,
                               std::string_view visible_text) {
        bj::object part;
        part["text"] = visible_text;
        bj::object content;
        content["role"] = "model";
        content["parts"] = bj::array{std::move(part)};
        bj::object candidate;
        candidate["content"] = std::move(content);
        candidate["finishReason"] = finish_reason;
        bj::object usage;
        usage["promptTokenCount"] = prompt_toks;
        usage["candidatesTokenCount"] = cand_toks;
        usage["thoughtsTokenCount"] = thought_toks;
        usage["cachedContentTokenCount"] = cached_toks;
        bj::object root;
        root["candidates"] = bj::array{std::move(candidate)};
        root["usageMetadata"] = std::move(usage);
        return root;
    };

    class LocalGeminiEndpoint final : public gm::Endpoint {
    public:
        struct RecordedCall {
            std::string model;
            bj::object wire_request;
            int timeout_sec = 0;
        };

        void enqueue(bj::value response) {
            responses_.push_back(std::move(response));
        }

        bj::value generate_content(std::string_view model,
                                   const bj::object& wire_request,
                                   int timeout_sec) override {
            calls_.push_back(RecordedCall{std::string(model), wire_request, timeout_sec});
            const std::size_t idx = call_idx_++;
            const bj::value& reply =
                idx < responses_.size() ? responses_[idx] : responses_.back();
            const gm::Usage delta =
                gm::extract_usage(gm::parse_generate_content_response(reply));
            accumulated_usage_.input_tokens += delta.input_tokens;
            accumulated_usage_.output_tokens += delta.output_tokens;
            accumulated_usage_.thought_tokens += delta.thought_tokens;
            accumulated_usage_.cache_read_input_tokens += delta.cache_read_input_tokens;
            accumulated_usage_.cache_creation_input_tokens +=
                delta.cache_creation_input_tokens;
            return reply;
        }

        const std::vector<RecordedCall>& calls() const noexcept { return calls_; }
        const gm::Usage& accumulated_usage() const noexcept { return accumulated_usage_; }

    private:
        std::vector<bj::value> responses_;
        std::vector<RecordedCall> calls_;
        std::size_t call_idx_ = 0u;
        gm::Usage accumulated_usage_;
    };

    auto extract_wire_str = [](const bj::value& v) {
        return std::string(v.as_string().data(), v.as_string().size());
    };

    auto assert_default_wire_envelope = [&](const LocalGeminiEndpoint::RecordedCall& call) {
        EXPECT_EQ(call.model, tr::MODEL);
        EXPECT_EQ(call.timeout_sec, gm::kDefaultTimeoutSec);

        ASSERT_NE(call.wire_request.if_contains("systemInstruction"), nullptr);
        const std::string sys_text = extract_wire_str(
            call.wire_request.at("systemInstruction").as_object()
                .at("parts").as_array().at(kFirstItemIndex).as_object()
                .at("text"));
        EXPECT_EQ(sys_text, tr::SYSTEM_PROMPT);

        ASSERT_NE(call.wire_request.if_contains("generationConfig"), nullptr);
        const bj::object& gen_cfg = call.wire_request.at("generationConfig").as_object();
        EXPECT_EQ(gen_cfg.at("maxOutputTokens").to_number<std::int64_t>(),
                  gm::kMaxOutputTokens);
        EXPECT_EQ(gen_cfg.if_contains("thinkingBudget"), nullptr);
        ASSERT_NE(gen_cfg.if_contains("thinkingConfig"), nullptr);
        const bj::object& thinking_cfg = gen_cfg.at("thinkingConfig").as_object();
        EXPECT_EQ(thinking_cfg.if_contains("thinkingBudget"), nullptr);
        ASSERT_EQ(thinking_cfg.size(), kExpectedSingleLine);
        EXPECT_EQ(extract_wire_str(thinking_cfg.at("thinkingLevel")), "MEDIUM");
    };

    LocalGeminiEndpoint endpoint;
    // Call 0: single-line `call_gemini` with echoed speaker tag + curly quotes/ellipsis.
    endpoint.enqueue(build_wire_reply(
        "STOP", kSinglePromptTokens, kSingleCandidateTokens, kSingleThoughtTokens,
        kSingleCachedTokens, "1. [Kuro] “Good morning…”\n"));
    // Call 1: 4-line `call_gemini` with 0 thought tokens -> throws ZeroThoughtError.
    endpoint.enqueue(build_wire_reply(
        "STOP", kZeroTokens, kZeroTokens, kZeroTokens, kZeroTokens,
        "1. \"A\"\n2. \"B\"\n3. \"C\"\n4. \"D\"\n"));
    // Call 2: multi-line `call_gemini` recovery with wrapped continuations + speaker tags.
    endpoint.enqueue(build_wire_reply(
        "STOP", kMultiPromptTokens, kMultiCandidateTokens, kMultiThoughtTokens,
        kMultiCachedTokens,
        "1. \"Wait here for\n20 minutes until\n10:30 PM.\"\n"
        "2. [Taiga] \"Got it.\"\n"
        "3. The night breeze stirred the cherry blossoms.\n"));

    gm::Client client(&endpoint);

    const std::vector<std::string> prev_ctx = {
        "[Taiga] JP: 「起きたか」 | EN: \"Are you awake?\"",
    };
    const std::vector<std::string> after_ctx = {
        "[Kuro] 「朝ごはんにしよう」",
    };

    // 1. Single-line `call_gemini` round trip.
    const std::map<int, std::string> single_map =
        tr::call_gemini(client, {"[Kuro] 「おはよう」"}, prev_ctx, after_ctx);
    ASSERT_EQ(endpoint.calls().size(), kExpectedSingleLine);
    assert_default_wire_envelope(endpoint.calls()[kFirstItemIndex]);
    const std::string user_prompt_0 = extract_wire_str(
        endpoint.calls()[kFirstItemIndex].wire_request
            .at("contents").as_array().at(kFirstItemIndex).as_object()
            .at("parts").as_array().at(kFirstItemIndex).as_object()
            .at("text"));
    EXPECT_NE(user_prompt_0.find("<previous_context>\n"
                                 "[Taiga] JP: 「起きたか」 | EN: \"Are you awake?\"\n"
                                 "</previous_context>"),
              std::string::npos) << user_prompt_0;
    EXPECT_NE(user_prompt_0.find("<lines_to_translate>\n"
                                 "1. [Kuro] 「おはよう」\n"
                                 "</lines_to_translate>"),
              std::string::npos) << user_prompt_0;
    EXPECT_NE(user_prompt_0.find("<context_after>\n"
                                 "[Kuro] 「朝ごはんにしよう」\n"
                                 "</context_after>"),
              std::string::npos) << user_prompt_0;
    EXPECT_NE(user_prompt_0.find("Output EXACTLY 1 numbered translations"),
              std::string::npos) << user_prompt_0;
    ASSERT_EQ(single_map.size(), kExpectedSingleLine);
    EXPECT_EQ(single_map.at(kFirstNumberedLine), "\"Good morning...\"");

    // 2. Valid -> Failing -> Valid seam: 4-line zero-thought batch throws ZeroThoughtError.
    EXPECT_THROW(
        (void)tr::call_gemini(client,
                              {"「一」", "「二」", "「三」", "「四」"},
                              prev_ctx, after_ctx),
        tr::ZeroThoughtError);
    ASSERT_EQ(endpoint.calls().size(), kExpectedTwoLines);

    // 3. Multi-line `call_gemini` recovery on the same `Client` instance.
    const std::vector<std::string> multi_lines = {
        "[Chiwa] 「ここで二十分待って」",
        "[Taiga] 「わかった」",
        "　夜風が桜を揺らした。",
    };
    const std::map<int, std::string> multi_map =
        tr::call_gemini(client, multi_lines, prev_ctx, after_ctx);
    ASSERT_EQ(endpoint.calls().size(), kExpectedThreeLines);
    assert_default_wire_envelope(endpoint.calls()[kExpectedTwoLines]);
    const std::string user_prompt_2 = extract_wire_str(
        endpoint.calls()[kExpectedTwoLines].wire_request
            .at("contents").as_array().at(kFirstItemIndex).as_object()
            .at("parts").as_array().at(kFirstItemIndex).as_object()
            .at("text"));
    EXPECT_NE(user_prompt_2.find("1. [Chiwa] 「ここで二十分待って」\n"
                                 "2. [Taiga] 「わかった」\n"
                                 "3. 　夜風が桜を揺らした。\n"),
              std::string::npos) << user_prompt_2;
    EXPECT_NE(user_prompt_2.find("Output EXACTLY 3 numbered translations"),
              std::string::npos) << user_prompt_2;

    ASSERT_EQ(multi_map.size(), kExpectedThreeLines);
    EXPECT_EQ(multi_map.at(kFirstNumberedLine),
              "\"Wait here for 20 minutes until 10:30 PM.\"");
    EXPECT_EQ(multi_map.at(kSecondNumberedLine), "\"Got it.\"");
    EXPECT_EQ(multi_map.at(kThirdNumberedLine),
              "The night breeze stirred the cherry blossoms.");

    // Verify accumulated `gemini::Usage` across all completed responses
    // (`output_tokens == candidatesTokenCount + thoughtsTokenCount`).
    const gm::Usage& total_usage = endpoint.accumulated_usage();
    EXPECT_EQ(total_usage.input_tokens, kExpectedTotalInputTokens);
    EXPECT_EQ(total_usage.output_tokens, kExpectedTotalOutputTokens);
    EXPECT_EQ(total_usage.thought_tokens, kExpectedTotalThoughtTokens);
    EXPECT_EQ(total_usage.cache_read_input_tokens, kExpectedTotalCachedTokens);
    EXPECT_EQ(total_usage.cache_creation_input_tokens, kZeroTokens);

    // Direct `call_gemini_batch` usage parity check on single + multi responses.
    LocalGeminiEndpoint batch_ep;
    batch_ep.enqueue(build_wire_reply(
        "STOP", kSinglePromptTokens, kSingleCandidateTokens, kSingleThoughtTokens,
        kSingleCachedTokens, "1. \"Good morning.\"\n"));
    batch_ep.enqueue(build_wire_reply(
        "STOP", kMultiPromptTokens, kMultiCandidateTokens, kMultiThoughtTokens,
        kMultiCachedTokens, "1. \"Line one.\"\n2. \"Line two.\"\n"));
    gm::Client batch_client(&batch_ep);
    const tr::BatchResult b1 =
        tr::call_gemini_batch(batch_client, {"[Kuro] 「おはよう」"}, prev_ctx, after_ctx);
    const tr::BatchResult b2 = tr::call_gemini_batch(
        batch_client, {"[Kuro] 「一」", "[Taiga] 「二」"}, prev_ctx, after_ctx);
    EXPECT_EQ(b1.usage.output_tokens, kSingleExpectedOutputTokens);
    EXPECT_EQ(b2.usage.output_tokens, kMultiExpectedOutputTokens);
    EXPECT_EQ(b1.usage.input_tokens + b2.usage.input_tokens, kExpectedTotalInputTokens);
    EXPECT_EQ(b1.usage.output_tokens + b2.usage.output_tokens, kExpectedTotalOutputTokens);
    EXPECT_EQ(b1.usage.thought_tokens + b2.usage.thought_tokens,
              kExpectedTotalThoughtTokens);
    EXPECT_EQ(b1.usage.cache_read_input_tokens + b2.usage.cache_read_input_tokens,
              kExpectedTotalCachedTokens);
}
