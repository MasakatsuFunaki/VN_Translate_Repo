// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Inline-speaker matcher, strict response parser, postprocess, and cache format.
#include "cache/cache_core.h"
#include "cache/glossary.h"
#include "common/util.h"
#include "test_support.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <map>
#include <string>
#include <vector>

using namespace frat;
using namespace frat::translate;

namespace {

constexpr std::size_t kIdx0 = 0;
constexpr std::size_t kIdx1 = 1;
constexpr std::size_t kIdx2 = 2;
constexpr std::size_t kIdx3 = 3;
constexpr std::size_t kCount1 = 1;
constexpr std::size_t kCount3 = 3;
constexpr std::size_t kCount4 = 4;
constexpr std::size_t kCount5 = 5;
constexpr std::size_t kExpectedCacheFileBytes = 76u;
constexpr std::size_t kPaidCacheEntryCount = 56103u;
constexpr std::size_t kPurgedCount = 2u;
constexpr std::size_t kExpectedGlossarySize = 78u;

}  // namespace

TEST(Translate, NeedsTranslation_Threshold2NotThree) {
    EXPECT_FALSE(needs_translation(""));
    EXPECT_FALSE(needs_translation("   "));
    EXPECT_FALSE(needs_translation("　"));  // U+3000 only
    EXPECT_FALSE(needs_translation("ab"));  // <= 2 codepoints, no JP
    EXPECT_FALSE(needs_translation("abc"));
    EXPECT_FALSE(needs_translation("……"));  // punctuation is not JP
    EXPECT_TRUE(needs_translation("漢字"));
    EXPECT_TRUE(needs_translation("こんにちは"));
    EXPECT_TRUE(needs_translation("カタカナ"));
}

// yst00028.ybn holds a kana table whose 21 cells the CP932 scan reads as text.
// None is a message.  The model romanised 14 of them and echoed the other 7,
// and an echo is never cached, so those 7 re-open the API on every run.
TEST(Translate, NeedsTranslation_RejectsSmallKanaFragments) {
    for (const char* frag : {"ょ", "ゎ", "ャ", "ュ", "ョ", "ヮ", "ヶ"}) {
        EXPECT_FALSE(needs_translation(frag)) << "fragment: " << frag;
    }

    EXPECT_FALSE(needs_translation("ャュョ"));  // a run of them is still a table
    EXPECT_FALSE(needs_translation("  ょ  "));  // padding does not make it text
}

// The rule is whole-string: a small kana INSIDE a word must not disqualify it.
TEST(Translate, NeedsTranslation_KeepsWordsContainingSmallKana) {
    EXPECT_TRUE(needs_translation("一ヶ月"));    // ヶ as a counter
    EXPECT_TRUE(needs_translation("ちょっと"));  // ょ inside a word
    EXPECT_TRUE(needs_translation("がっこう"));  // っ inside a word
    EXPECT_TRUE(needs_translation("シャツ"));    // ャ inside a word
    EXPECT_TRUE(needs_translation("ょう"));      // trailing full kana still counts
}

TEST(Translate, TranslatableIndices_IncludesNameType) {
    boost::json::object fdata;
    boost::json::array strings;
    const char* types[] = {"dialogue", "narrative", "name", "menu", "other"};
    for (const char* t : types) {
        boost::json::object s;
        s["text"] = "漢字";
        s["type"] = t;
        strings.push_back(s);
    }
    fdata["strings"] = strings;
    // "name" IS translatable in this game; anything else is not.
    EXPECT_EQ(translatable_indices(fdata),
              (std::vector<std::size_t>{kIdx0, kIdx1, kIdx2, kIdx3}));
}

TEST(Translate, InlineSpeakerMatch_LengthAndCharClass) {
    EXPECT_EQ(inline_speaker_match("大智「x」").value_or(""), "大智");
    // U+FF0F ／ is allowed; U+FF08 （ is not.
    EXPECT_EQ(inline_speaker_match("／美桜「x」").value_or(""), "／美桜");
    EXPECT_FALSE(inline_speaker_match("（あ「x」").has_value());
    // The greedy {1,12} can only succeed at the maximal allowed run, so 13
    // leading allowed codepoints never match.
    EXPECT_TRUE(inline_speaker_match("あいうえおかきくけこさし「x」").has_value());
    EXPECT_FALSE(inline_speaker_match("あいうえおかきくけこさしす「x」").has_value());
    // Excluded characters in the name -- but only the ASCII ones: fullwidth Ａ
    // is outside the negated class, which is why 男Ａ is a valid speaker key.
    EXPECT_TRUE(inline_speaker_match("男Ａ「x」").has_value());
    EXPECT_FALSE(inline_speaker_match("A大智「x」").has_value());
    EXPECT_FALSE(inline_speaker_match("a「x」").has_value());
    EXPECT_FALSE(inline_speaker_match("1「x」").has_value());
    EXPECT_FALSE(inline_speaker_match(" 「x」").has_value());
    EXPECT_FALSE(inline_speaker_match("　「x」").has_value());
    EXPECT_FALSE(inline_speaker_match("(あ「x」").has_value());
    // The matcher is happy with prose fragments; only extract_speaker's
    // glossary gate rejects them.
    EXPECT_TRUE(inline_speaker_match("転校が決まった当初は「x」").has_value());
    EXPECT_EQ(extract_speaker("転校が決まった当初は「x」"), "NARRATION");
}

TEST(Translate, ExtractSpeaker_CrlfBranchFallsBackToRawJapanese) {
    // Unlike the sibling games' pipelines, an unknown CRLF name is returned
    // RAW rather than replaced by NARRATION.
    EXPECT_EQ(extract_speaker("未知\r\nText"), "未知");
    EXPECT_EQ(extract_speaker("大智\r\nText"), "Daichi");
    EXPECT_EQ(extract_speaker("大智「よし」"), "Daichi");
    EXPECT_EQ(extract_speaker("／美桜「あ」"), "Mio");
    EXPECT_EQ(extract_speaker("ふつうの地の文です。"), "NARRATION");
    // Empty first segment -> falls through to the inline probe on the WHOLE
    // text, not to NARRATION directly.
    EXPECT_EQ(extract_speaker("\r\n大智「よし」"), "NARRATION");
}

TEST(Translate, ParseTranslations_StrictAcceptsAndRejects) {
    using M = std::map<int, std::string>;
    EXPECT_EQ(parse_translations("1. First\n2. Second\n3. Third", kCount3),
              (M{{1, "First"}, {2, "Second"}, {3, "Third"}}));
    // 0-indexed responses are shifted, with a WARNING line.
    EXPECT_EQ(parse_translations("0. First\n1. Second\n2. Third", kCount3),
              (M{{1, "First"}, {2, "Second"}, {3, "Third"}}));
    // N-1 outputs for N inputs used to shift every remaining line by one.
    EXPECT_TRUE(parse_translations("1. a\n2. b", kCount3).empty());
    EXPECT_TRUE(parse_translations("1. a\n2. b\n3. c\n4. d", kCount3).empty());
    EXPECT_TRUE(parse_translations("1. a\n2. b\n4. d", kCount4).empty());
    EXPECT_TRUE(parse_translations("1. a\n2. b\n2. b_alt\n3. c", kCount3).empty());
    EXPECT_TRUE(parse_translations("", kCount5).empty());
    EXPECT_TRUE(parse_translations("Just chatter, no numbers", kCount3).empty());
    // Unnumbered chatter around a clean sequence is ignored.
    EXPECT_EQ(parse_translations(
                  "Here are the translations:\n1. one\n\n2. two\n3. three\nNote: done",
                  kCount3),
              (M{{1, "one"}, {2, "two"}, {3, "three"}}));
    // Literal backslash-r-backslash-n decodes to a real CRLF.
    EXPECT_EQ(parse_translations("1. line one\\r\\nline two", kCount1),
              (M{{1, "line one\r\nline two"}}));
}

TEST(Translate, ParseTranslations_StripsSpeakerTagIncludingDigitsHyphensAndAmpersand) {
    using M = std::map<int, std::string>;
    EXPECT_EQ(parse_translations("[NARRATION] 1. text", kCount1), (M{{1, "text"}}));
    EXPECT_EQ(parse_translations("1. [NARRATION] text", kCount1), (M{{1, "text"}}));
    EXPECT_EQ(parse_translations("[Mother (Shizuko)] 1. text", kCount1),
              (M{{1, "text"}}));
    EXPECT_EQ(parse_translations("1. [Middle-aged Man (Sonoda H)] text", kCount1),
              (M{{1, "text"}}));
    // This game's tag class accepts '&', digits, and '-'; both pre-number and
    // post-number echoed speaker tags strip cleanly.
    EXPECT_EQ(parse_translations("[R&B] 1. text", kCount1), (M{{1, "text"}}));
    EXPECT_EQ(parse_translations("[Yuka's Mother] 1. text", kCount1),
              (M{{1, "text"}}));
    EXPECT_EQ(parse_translations("[Man 1] 1. text", kCount1), (M{{1, "text"}}));
    EXPECT_EQ(parse_translations("1. [Man 1] text", kCount1), (M{{1, "text"}}));
    // Empty body after stripping speaker tag is rejected.
    EXPECT_TRUE(parse_translations("1. [Man 1]", kCount1).empty());
}

TEST(Translate, Postprocess_NamePrefixSubstitutionIsLongestFirst) {
    // Longest-first + break: 園田Ｈ must not be seen as 園田 followed by Ｈ.
    EXPECT_EQ(postprocess("日本語", "園田Ｈ「x」"), "Sonoda (H)「x」");
    EXPECT_EQ(postprocess("日本語", "園田「x」"), "Sonoda「x」");
    // Preserves 『...』 double corner brackets on JP speaker prefix romanization.
    EXPECT_EQ(postprocess("美桜『x』", "美桜『Hello』"), "Mio『Hello』");
}

TEST(Translate, Postprocess_ReattachesBracketsWhenModelDroppedThem) {
    EXPECT_EQ(postprocess("大智「よし」", "Alright"), "Daichi「Alright」");
    // Double corner brackets 『...』 in source are preserved, never overwritten with 「...」.
    EXPECT_EQ(postprocess("美桜『こんにちは』", "Hello"), "Mio『Hello』");
    // Already bracketed -> left alone.
    EXPECT_EQ(postprocess("大智「よし」", "Daichi「Alright」"), "Daichi「Alright」");
    EXPECT_EQ(postprocess("美桜『こんにちは』", "Mio『Hello』"), "Mio『Hello』");
    // Trailing CRLF on the original is restored on the translation.
    EXPECT_EQ(postprocess("大智「よし」\r\n", "Alright"), "Daichi「Alright」\r\n");
    // Unchanged / empty translations short-circuit before sanitising.
    EXPECT_EQ(postprocess("日本語", ""), "");
    EXPECT_EQ(postprocess("日本語", "日本語"), "日本語");
}

TEST(Translate, SanitizeAscii_FlattensSmartPunctuation) {
    const std::string out = postprocess("日本語", "“Hello” — nope…");
    EXPECT_NE(out.find("\"Hello\""), std::string::npos);
    EXPECT_NE(out.find("--"), std::string::npos);
    EXPECT_NE(out.find("..."), std::string::npos);
}

TEST(Translate, EnHasJapaneseContent_CoversAllSixJapaneseBlocksAndUntaggedRomaji) {
    struct GuardCase {
        const char* label;
        const char* en;
        bool expected;
    };
    constexpr GuardCase kCases[] = {
        {"plain_english", "plain english", false},
        {"bokeh_english_word", "soft bokeh background", false},
        {"valid_single_bracket_envelope", "Daichi「Alright」", false},
        {"valid_double_bracket_envelope", "Mio『Hello』", false},
        {"hiragana_leak", "ああ", true},
        {"katakana_leak", "ア", true},
        {"halfwidth_katakana_leak", "ｱ", true},
        {"kanji_partial_leak", "Hello, 愛", true},
        {"prolonged_sound_mark_30fc", "Ahh ー", true},
        {"voiced_sound_mark_309b", "ah゛hh", true},
        {"ideographic_iteration_3005", "人々", true},
        {"punctuation_folded_echo", "...どうして?", true},
        {"unclosed_corner_bracket", "Daichi「Alright", true},
        {"unromanized_jp_speaker_prefix", "大智「Alright」", true},
        {"romaji_boku", "I think boku should leave.", true},
        {"romaji_watashi", "watashi cannot agree.", true},
    };
    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(en_has_japanese_content(tc.en), tc.expected);
    }
}

TEST(Translate, SaveCache_Indent2_CRLF_InsertionOrder) {
    frat_test::ScratchDir dir("cache");
    const std::string path = dir / "cache.json";
    Cache cache;
    cache.set("こんにちは", "Hello");
    cache.set("太一", "Taichi");
    cache.set("a\"b", "c\\d");
    save_cache(cache, path);

    const Bytes written = read_file(path);
    // The cache file's exact bytes: indent 2, raw (non-escaped) UTF-8, CRLF
    // line endings, keys in insertion order.
    EXPECT_EQ(written.size(), kExpectedCacheFileBytes);
    EXPECT_EQ(frat_test::sha256_hex(written.data(), written.size()),
              "a794f960f52d07efe55ca6a801a035784d17b4d0581c5c85d35bd8ce468c2fca");

    const Cache back = load_cache(path);
    ASSERT_EQ(back.size(), kCount3);
    EXPECT_EQ(back.items()[kIdx0].first, "こんにちは");
    EXPECT_EQ(back.items()[kIdx2].second, "c\\d");
}

// The guard refuses flags that would delete a paid cache until --discard-cache
// confirms the intent.
TEST(Translate, AFlagThatDeletesAPaidCacheIsRefusedUntilItIsMeant) {
    // An empty or nearly empty cache is what --test was written for.
    EXPECT_FALSE(refuse_cache_discard(0, "--test", false).has_value());
    EXPECT_FALSE(refuse_cache_discard(CACHE_DISCARD_THRESHOLD, "--test", false)
                     .has_value());

    // One entry past the threshold, every flag is refused.
    for (const char* flag : {"--test", "--retranslate", "--clean"}) {
        const auto why =
            refuse_cache_discard(CACHE_DISCARD_THRESHOLD + 1, flag, false);
        ASSERT_TRUE(why.has_value()) << flag;
        EXPECT_NE(why->find(flag), std::string::npos) << *why;
        EXPECT_NE(why->find("--max-batches"), std::string::npos) << *why;
        EXPECT_NE(why->find("--discard-cache"), std::string::npos) << *why;
    }

    // The count is in the message, because "some lines" is not a reason to
    // stop and "56103 lines" is.
    const auto why = refuse_cache_discard(kPaidCacheEntryCount, "--test", false);
    ASSERT_TRUE(why.has_value());
    EXPECT_NE(why->find("56103"), std::string::npos) << *why;

    // --discard-cache is the caller saying they meant it.
    EXPECT_FALSE(refuse_cache_discard(kPaidCacheEntryCount, "--test", true).has_value());
}

// An echo -- the model handing back the line it was given -- is a failure only
// when the line is Japanese.  An English string that survives translation
// unchanged is a correct answer, so pure ASCII is never a failure.
TEST(Translate, FailedEntryPredicateRejectsPartialLeaksEchoesAndRomajiWhileAllowingMineralOre) {
    EXPECT_TRUE(is_failed_entry("こんにちは", "こんにちは"));
    EXPECT_TRUE(is_failed_entry("……", "……"));  // non-ASCII, still an echo
    EXPECT_TRUE(is_failed_entry("Eスbg152n", "Eスbg152n"));
    EXPECT_TRUE(is_failed_entry("こんにちは、愛。", "Hello, 愛"));
    EXPECT_TRUE(is_failed_entry("……どうして？", "...どうして?"));
    EXPECT_TRUE(is_failed_entry("テスト", "ｱ"));
    EXPECT_TRUE(is_failed_entry("僕は知らない。", "boku does not know."));
    EXPECT_TRUE(is_failed_entry("私は行かない。", "Watashi will not go."));
    EXPECT_TRUE(is_failed_entry("俺はお金がない。", "ore has no money."));

    EXPECT_FALSE(is_failed_entry("鉄鉱石を運ぶ。", "Carrying iron ore."));
    EXPECT_FALSE(is_failed_entry("大智「よし」", "Daichi「Alright」"));
    EXPECT_FALSE(is_failed_entry("美桜『こんにちは』", "Mio『Hello』"));
    EXPECT_FALSE(is_failed_entry("こんにちは", "Hello"));
    EXPECT_FALSE(is_failed_entry("朝が来た。", "Morning came."));
    EXPECT_FALSE(is_failed_entry("OK", "OK"));          // ASCII identity is right
    EXPECT_FALSE(is_failed_entry("bg152n", "bg152n"));  // ASCII identifier
    EXPECT_FALSE(is_failed_entry("", ""));
}

TEST(Translate, TranslateAllDoesNotSeedGlossaryHomographsIntoProseCacheAndPostprocessesOutput) {
    frat_test::ScratchDir dir("homograph_guard");
    boost::json::array strings;
    for (const auto& [jp, en] : name_translations_ordered()) {
        (void)en;
        boost::json::object sp;
        sp["type"] = "dialogue";
        sp["text"] = jp + "「よし」";
        strings.push_back(std::move(sp));
    }
    // Add a speaker nameplate {"愛", type="name"} AND a narrative prose line {"愛", type="narrative"}
    // plus enough narrative lines to satisfy the 100-entry speaker gate.
    {
        boost::json::object plate;
        plate["type"] = "name";
        plate["text"] = "愛";
        strings.push_back(std::move(plate));
    }
    {
        boost::json::object prose_homograph;
        prose_homograph["type"] = "narrative";
        prose_homograph["text"] = "愛";
        strings.push_back(std::move(prose_homograph));
    }
    while (strings.size() < 105u) {
        boost::json::object narr;
        narr["type"] = "narrative";
        narr["text"] = "静かな夜だった。";
        strings.push_back(std::move(narr));
    }

    Cache pre_cache;
    for (const auto& [jp, en] : name_translations_ordered()) {
        // Store un-postprocessed smart quotes + dropped brackets for Daichi to prove
        // translate_all invokes postprocess(text, *en) when materializing output!
        if (jp == "大智") {
            pre_cache.set(jp + "「よし」", "“Alright”");
        } else {
            pre_cache.set(jp + "「よし」", en + "「Alright」");
        }
    }
    pre_cache.set("静かな夜だった。", "It was a quiet night.");
    // Note: "愛" is NOT in pre_cache! If glossary homographs were seeded into `cache`,
    // the narrative line "愛" would silently become "Ai"; without seeding, offline
    // translate_all must refuse to invent a prose translation for uncached "愛" until
    // prose "愛" is genuinely translated ("Love").
    const std::string input_path = dir / "extracted_text.json";
    const std::string cache_path = dir / "cache.json";
    const std::string output_path = dir / "translated_text.json";
    const std::string tsv_path = dir / "translation_table.tsv";

    boost::json::object root;
    root["bn.ypf"] = boost::json::object{{"strings", std::move(strings)}};
    write_file_text(input_path, json_pretty(boost::json::value(std::move(root))));
    save_cache(pre_cache, cache_path);

    TranslateOptions opt;
    opt.input_file = input_path;
    opt.cache_file = cache_path;
    opt.output_file = output_path;
    opt.tsv_file = tsv_path;

    // Uncached narrative homograph "愛" is NOT masked by glossary speaker {"愛", "Ai"}!
    EXPECT_THROW((void)translate_all(opt), std::runtime_error);

    // Once prose "愛" has its genuine translation ("Love") in cache, `type == "name"`
    // resolves to "Ai", `type == "narrative"` resolves to "Love", cache on disk is NOT
    // polluted with the 78 speaker entries, and `postprocess` formats Daichi's line!
    pre_cache.set("愛", "Love");
    save_cache(pre_cache, cache_path);
    const std::size_t cache_size_before = pre_cache.size();

    ASSERT_EQ(translate_all(opt), 0);
    const Cache reloaded = load_cache(cache_path);
    EXPECT_EQ(reloaded.size(), cache_size_before);
    EXPECT_EQ(*reloaded.get("愛"), "Love");
    EXPECT_FALSE(reloaded.contains("父"));

    const boost::json::object out_doc = json_parse_file(output_path).get_object();
    const auto& out_arr = out_doc.at("bn.ypf").get_object().at("strings").get_array();
    bool saw_name_ai = false;
    bool saw_prose_love = false;
    bool saw_postprocessed_daichi = false;
    for (const auto& sv : out_arr) {
        const auto& so = sv.get_object();
        const std::string txt(so.at("text").get_string());
        const std::string tp(so.at("type").get_string());
        const std::string tr(so.at("translated").get_string());
        if (txt == "愛" && tp == "name") {
            EXPECT_EQ(tr, "Ai");
            saw_name_ai = true;
        } else if (txt == "愛" && tp == "narrative") {
            EXPECT_EQ(tr, "Love");
            saw_prose_love = true;
        } else if (txt == "大智「よし」") {
            EXPECT_EQ(tr, "Daichi「\"Alright\"」");
            saw_postprocessed_daichi = true;
        }
    }
    EXPECT_TRUE(saw_name_ai);
    EXPECT_TRUE(saw_prose_love);
    EXPECT_TRUE(saw_postprocessed_daichi);
}

// The purge takes out exactly the echoes and leaves everything else where it
// was, key order included -- that order is the cache file's key order.
TEST(Translate, PurgeRemovesFailedEntriesAndKeepsTheRest) {
    Cache cache;
    cache.set("朝が来た。", "Morning came.");
    cache.set("こんにちは", "こんにちは");
    cache.set("OK", "OK");
    cache.set("Eスbg152n", "Eスbg152n");
    cache.set("bg152n", "bg152n");

    EXPECT_EQ(purge_failed_entries(cache), kPurgedCount);
    EXPECT_EQ(cache.size(), kCount3);
    EXPECT_FALSE(cache.contains("こんにちは"));
    EXPECT_FALSE(cache.contains("Eスbg152n"));
    ASSERT_TRUE(cache.get("朝が来た。"));
    EXPECT_EQ(*cache.get("朝が来た。"), "Morning came.");
    EXPECT_TRUE(cache.contains("OK"));
    EXPECT_TRUE(cache.contains("bg152n"));

    const auto& items = cache.items();
    ASSERT_EQ(items.size(), kCount3);
    EXPECT_EQ(items[kIdx0].first, "朝が来た。");
    EXPECT_EQ(items[kIdx1].first, "OK");
    EXPECT_EQ(items[kIdx2].first, "bg152n");

    // Nothing left to remove on a second pass.
    EXPECT_EQ(purge_failed_entries(cache), 0u);
    EXPECT_EQ(cache.size(), kCount3);
}

TEST(Translate, Glossary_HasSeventyEightOrderedEntries) {
    EXPECT_EQ(name_translations_ordered().size(), kExpectedGlossarySize);
    EXPECT_EQ(name_translations_ordered().front().first, "大智");
    EXPECT_EQ(name_translations().at("園田Ｈ"), "Sonoda (H)");
    EXPECT_EQ(story_order(), (std::vector<std::string>{"bn.ypf"}));
    // Longest JP key first, ties broken by declaration order.
    EXPECT_GE(char_len(names_by_len_desc().front().first),
              char_len(names_by_len_desc().back().first));
}
