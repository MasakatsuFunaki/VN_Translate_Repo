// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Contract-driven unit tests for Adieu translation core: translatable filtering,
// cast speaker resolution, chronological story ordering, global max_batches cap,
// forward uncached batch packing + within-batch deduplication, default glossary
// seeding, cache I/O, and live progress snapshots.
#include "translate/translate_core.h"
#include "common/util.h"
#include "translate/gemini_client.h"
#include "translate/glossary.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace bj = boost::json;
namespace fs = std::filesystem;
using namespace adi;
using namespace adi::translate;

namespace {

constexpr const char* kHiraA = "あ";
constexpr const char* kKagiOpen = "「";
constexpr const char* kHitomiSurname = "人見";
constexpr const char* kKousukeGiven = "広介";
constexpr const char* kMutsukiPlate = "睦　月";
constexpr const char* kMahiruPlate = "まひる";

constexpr std::size_t kIdx0 = 0;
constexpr std::size_t kIdx1 = 1;
constexpr std::size_t kIdx2 = 2;
constexpr std::size_t kIdx3 = 3;
constexpr int kLine1 = 1;
constexpr int kLine2 = 2;
constexpr int kLine3 = 3;
constexpr int kLine4 = 4;
constexpr int kLine5 = 5;
constexpr int kLine6 = 6;
constexpr int kLine7 = 7;
constexpr int kLine8 = 8;
constexpr std::size_t kParsedLineCount = 8;
constexpr int kExtraContextLines = 5;
constexpr std::size_t kShortFlatCap = 100;
constexpr int kRepeatedHiraCount = 200;
constexpr std::size_t kContextLineCharCap = 120;
constexpr std::size_t kExpectedCutBytes = 360;
constexpr std::size_t kExpectedCacheEntries = 2;
constexpr int kDefaultBatchSize = vn::llm::kDefaultBatchSize;
constexpr int kMinBatchSize = 1;
constexpr int kNoLimit = 0;
constexpr int kZeroBatchSize = 0;
constexpr int kSmallCap = 3;
constexpr int kNegativeCap = -1;
constexpr std::size_t kEmptyCacheSize = 0;
constexpr std::size_t kThresholdIncrement = 1;
constexpr std::size_t kPaidCacheSize = 56103;
constexpr std::size_t kExpectedPurgedCount = 2;
constexpr std::size_t kRemainingCacheCount = 3;
constexpr std::size_t kZeroPurgedCount = 0;

constexpr int kSingleGlobalBatchCap = 1;
constexpr int kBatchSizeTwo = 2;
constexpr int kBatchSizeThree = 3;
constexpr int kPreCachedPrefixCount = 50;
constexpr int kTranslateExitOk = 0;
constexpr std::size_t kExpectedOneCall = 1;
constexpr std::size_t kExpectedZeroCalls = 0;
constexpr std::size_t kExpectedSnapshotItemsTwo = 2;
constexpr std::size_t kExpectedSnapshotItemsThree = 3;
constexpr std::int64_t kFakeInputTokens = 100;
constexpr std::int64_t kFakeOutputTokens = 350;
constexpr std::int64_t kFakeThoughtTokens = 250;
constexpr std::int64_t kFakeZeroTokens = 0;

class ScopedTempDir {
public:
    ScopedTempDir() {
        static std::atomic<unsigned int> seq{0};
        dir_ = fs::temp_directory_path() /
               fs::u8path("adi_ut_translate_" + std::to_string(++seq));
        std::error_code ec;
        fs::remove_all(dir_, ec);
        fs::create_directories(dir_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const fs::path& path() const { return dir_; }

private:
    fs::path dir_;
};

static_assert(!std::is_copy_constructible_v<gemini::IMessageClient>);
static_assert(!std::is_copy_assignable_v<gemini::IMessageClient>);
static_assert(!std::is_move_constructible_v<gemini::IMessageClient>);
static_assert(!std::is_move_assignable_v<gemini::IMessageClient>);
static_assert(std::is_nothrow_move_constructible_v<gemini::Client>);
static_assert(std::is_nothrow_move_assignable_v<gemini::Client>);
static_assert(std::is_nothrow_move_constructible_v<gemini::LazyClient>);
static_assert(std::is_nothrow_move_assignable_v<gemini::LazyClient>);

// Deterministic fake IMessageClient that inspects the numbered prompt lines in
// `body["messages"][0]["content"]` and synthesizes `"1. EN_1\n2. EN_2\n..."`
// inside the `{"content": [{"type": "text", "text": ...}]}` envelope expected
// by `call_gemini`, recording every request with zero network sockets.
class FakeMessageClient final : public gemini::IMessageClient {
public:
    bj::value messages(const bj::value& body, int /*timeout_sec*/) override {
        requests.push_back(body);
        const std::string prompt(
            body.at("messages").as_array().at(0).at("content").as_string());

        const std::string open_tag = "<lines_to_translate>\n";
        const std::string close_tag = "</lines_to_translate>";
        const std::size_t start = prompt.find(open_tag);
        const std::size_t end = prompt.find(close_tag);
        std::vector<bool> line_needs_quotes;
        if (start != std::string::npos && end != std::string::npos && end > start) {
            const std::string block =
                prompt.substr(start + open_tag.size(), end - (start + open_tag.size()));
            std::size_t p = 0u;
            while (p < block.size()) {
                const std::size_t nl = block.find('\n', p);
                const std::size_t lend = (nl == std::string::npos) ? block.size() : nl;
                const std::string row = trim(block.substr(p, lend - p));
                if (!row.empty() && row.rfind("[READ-ONLY CONTEXT]", 0u) != 0u) {
                    const bool quoted = row.find("「") != std::string::npos &&
                                        row.find("」") != std::string::npos;
                    line_needs_quotes.push_back(quoted);
                }
                if (nl == std::string::npos) {
                    break;
                }
                p = nl + 1u;
            }
        }
        const int line_count = static_cast<int>(line_needs_quotes.size());
        line_counts_per_call.push_back(line_count);
        prompts.push_back(prompt);

        std::string reply;
        for (int i = 1; i <= line_count; ++i) {
            const std::string base =
                "Translated_c" + std::to_string(requests.size()) + "_l" + std::to_string(i);
            const std::string rendered =
                line_needs_quotes[static_cast<std::size_t>(i - 1)] ? ("\"" + base + "\"")
                                                                   : base;
            reply += std::to_string(i) + ". " + rendered + "\n";
        }

        bj::object text_block;
        text_block["type"] = "text";
        text_block["text"] = reply;
        bj::array content_arr;
        content_arr.push_back(std::move(text_block));
        bj::object resp;
        resp["content"] = std::move(content_arr);
        resp["usage"] = bj::object{
            {"input_tokens", kFakeInputTokens},
            {"output_tokens", kFakeOutputTokens},
            {"thought_tokens", kFakeThoughtTokens},
            {"cache_read_input_tokens", kFakeZeroTokens},
            {"cache_creation_input_tokens", kFakeZeroTokens},
        };
        return resp;
    }

    std::vector<bj::value> requests;
    std::vector<std::string> prompts;
    std::vector<int> line_counts_per_call;
};

bj::object entry(const std::string& text, const std::string& type,
                 const std::string& speaker = "") {
    bj::object o;
    o["text"] = text;
    o["type"] = type;
    o["speaker"] = speaker;
    return o;
}

bj::object scene_of(std::initializer_list<bj::object> entries) {
    bj::array arr;
    for (const auto& e : entries) {
        arr.push_back(e);
    }
    bj::object s;
    s["strings"] = std::move(arr);
    return s;
}

TranslateOptions make_sandbox_options(const ScopedTempDir& scratch) {
    fs::create_directories(scratch.path() / "script_output");
    TranslateOptions opt;
    opt.input_file = (scratch.path() / "script_output" / "extracted_text.json").u8string();
    opt.cache_file =
        (scratch.path() / "script_output" / "translation_cache_gemini.json").u8string();
    opt.output_file =
        (scratch.path() / "script_output" / "translated_text.json").u8string();
    opt.tsv_file = (scratch.path() / "translation_table.tsv").u8string();
    opt.test_dir = (scratch.path() / "test").u8string();
    return opt;
}

}  // namespace

TEST(Translate, NeedsTranslationThresholds) {
    EXPECT_FALSE(needs_translation(""));
    EXPECT_FALSE(needs_translation("   "));
    EXPECT_FALSE(needs_translation("　"));
    EXPECT_FALSE(needs_translation("ab"));
    EXPECT_FALSE(needs_translation("a long ascii sentence"));
    EXPECT_FALSE(needs_translation("＊Ａ"));
    EXPECT_FALSE(needs_translation("＊Ｂ"));
    EXPECT_TRUE(needs_translation(kHitomiSurname));
    EXPECT_TRUE(needs_translation(kHiraA));
}

TEST(Translate, TranslatableTypesIncludesNameAndExcludesOther) {
    const bj::object scene = scene_of({
        entry(kMutsukiPlate, "name"),
        entry("「おはよう」", "dialogue", kMutsukiPlate),
        entry("　夢だ。", "narrative"),
        entry("教室", "menu"),
        entry("＊Ａ", "other"),
        entry("plain ascii", "narrative"),
    });
    const auto idx = translatable_indices(scene, false);
    EXPECT_EQ(idx, (std::vector<std::size_t>{kIdx0, kIdx1, kIdx2, kIdx3}));
}

TEST(Translate, SkipToDialogueTrimsAtFirstQuoteBracket) {
    const bj::object scene = scene_of({
        entry(kMutsukiPlate, "name"),
        entry("　夢だ。", "narrative"),
        entry(std::string(kKagiOpen) + kHiraA + kHiraA, "narrative"),
        entry("　朝だ。", "narrative"),
    });
    EXPECT_EQ(translatable_indices(scene, true),
              (std::vector<std::size_t>{kIdx2, kIdx3}));

    const bj::object no_quote =
        scene_of({entry(kMutsukiPlate, "name"), entry("　夢だ。", "narrative")});
    EXPECT_EQ(translatable_indices(no_quote, true),
              (std::vector<std::size_t>{kIdx0, kIdx1}));
}

TEST(Translate, MatchSpeakerNameExactAndLongestSuffixOnAdieuCast) {
    ASSERT_TRUE(match_speaker_name(kHitomiSurname).has_value());
    EXPECT_EQ(*match_speaker_name(kHitomiSurname), "Hitomi");
    ASSERT_TRUE(match_speaker_name(kMutsukiPlate).has_value());
    EXPECT_EQ(*match_speaker_name(kMutsukiPlate), "Mutsuki");
    ASSERT_TRUE(match_speaker_name(kMahiruPlate).has_value());
    EXPECT_EQ(*match_speaker_name(kMahiruPlate), "Mahiru");
    ASSERT_TRUE(match_speaker_name("謎の" + std::string(kMahiruPlate)).has_value());
    EXPECT_EQ(*match_speaker_name("謎の" + std::string(kMahiruPlate)), "Mahiru");
    EXPECT_FALSE(match_speaker_name("Bob").has_value());
}

TEST(Translate, ExtractSpeakerNameVsNarration) {
    EXPECT_EQ(extract_speaker(entry(kMutsukiPlate, "name", "")), "NAME");
    EXPECT_EQ(extract_speaker(entry("x", "dialogue", "")), "NARRATION");
    EXPECT_EQ(extract_speaker(entry("x", "dialogue", kMutsukiPlate)), "Mutsuki");
    EXPECT_EQ(extract_speaker(entry("x", "dialogue", kHitomiSurname)), "Hitomi");
    EXPECT_EQ(extract_speaker(entry("x", "dialogue", "Bob")), "Bob");
}

TEST(Translate, SanitizeAsciiAllReplacements) {
    EXPECT_EQ(sanitize_ascii("a—b"), "a--b");
    EXPECT_EQ(sanitize_ascii("a–b"), "a--b");
    EXPECT_EQ(sanitize_ascii("a―b─c"), "a--b--c");
    EXPECT_EQ(sanitize_ascii("a…"), "a...");
    EXPECT_EQ(sanitize_ascii("a‥"), "a..");
    EXPECT_EQ(sanitize_ascii("a〜b～c"), "a~b~c");
    EXPECT_EQ(sanitize_ascii("‘x’"), "'x'");
    EXPECT_EQ(sanitize_ascii("“x”"), "\"x\"");
    EXPECT_EQ(sanitize_ascii("a　b"), "a b");
    EXPECT_EQ(sanitize_ascii("café, naïve, façade, à bientôt"),
              "cafe, naive, facade, a bientot");
    EXPECT_EQ(sanitize_ascii("Kōsuke & Ōmori ĀĒĪŌŪ"), "Kosuke & Omori AEIOU");
    // SiglusEngine #NAMAE protagonist macros must survive sanitize_ascii intact.
    EXPECT_EQ(sanitize_ascii("Hello, ＊Ａ ＊Ｂ!"), "Hello, ＊Ａ ＊Ｂ!");
}

TEST(Translate, PostprocessDoesNotTouchSpeakerPlate) {
    EXPECT_EQ(postprocess("jp", ""), "");
    EXPECT_EQ(postprocess("same", "same"), "same");
    EXPECT_EQ(postprocess(std::string(kMutsukiPlate) + "\r\n" + kKagiOpen, "Hello\r\n"),
              "Hello\r\n");
    EXPECT_EQ(postprocess("jp\r\n", "Hi"), "Hi");
}

TEST(Translate, ParseNumberedResponseVariants) {
    const std::string resp =
        "Here are the translations:\n"
        "1. one\n"
        "2) two\n"
        "3: three\n"
        "4 four\n"
        "\n"
        "[NARRATION] 5. five\n"
        "[NAME] 6. six\n"
        "7. a\\r\\nb\n"
        "8. c\\nd\n";
    const auto t = parse_numbered_response(resp);
    ASSERT_EQ(t.size(), kParsedLineCount);
    EXPECT_EQ(t.at(kLine1), "one");
    EXPECT_EQ(t.at(kLine2), "two");
    EXPECT_EQ(t.at(kLine3), "three");
    EXPECT_EQ(t.at(kLine4), "four");
    EXPECT_EQ(t.at(kLine5), "five");
    EXPECT_EQ(t.at(kLine6), "six");
    EXPECT_EQ(t.at(kLine7), "a\r\nb");
    EXPECT_EQ(t.at(kLine8), "c\nd");
}

TEST(Translate, ParseNumberedResponseContinuationsFencesOverflowAndBracketSelectivity) {
    const std::string wrapped =
        "```text\n"
        "1. [Hitomi] We waited in the infirmary for\n"
        "20 minutes before she spoke.\n"
        "3.5 meters separated us.\n"
        "10:30 was on the wall clock.\n"
        "12\n"
        "2. [April 15] The rain did not stop.\n"
        "```";
    int rejected = -1;
    const auto parsed = parse_numbered_response(wrapped, 2, &rejected);
    ASSERT_EQ(parsed.size(), 2u);
    EXPECT_EQ(rejected, 0);
    EXPECT_EQ(parsed.at(1),
              "We waited in the infirmary for 20 minutes before she spoke. "
              "3.5 meters separated us. 10:30 was on the wall clock. 12");
    // In-prose non-speaker bracket `[April 15]` must NOT be stripped!
    EXPECT_EQ(parsed.at(2), "[April 15] The rain did not stop.");

    // Unclosed fence on max_tokens + overflow-length number (>10 digits) must never throw.
    const std::string overflow_line =
        "```\n"
        "1. [Mutsuki] \"Good morning.\"\n"
        "99999999999999999999999 yen on the ledger.\n";
    const auto safe = parse_numbered_response(overflow_line, 1, &rejected);
    ASSERT_EQ(safe.size(), 1u);
    EXPECT_EQ(rejected, 0);
    EXPECT_EQ(safe.at(1), "\"Good morning.\" 99999999999999999999999 yen on the ledger.");

    // Out-of-order or duplicate numbering is rejected rather than silently misaligning.
    EXPECT_TRUE(parse_numbered_response("1. A\n3. C\n2. B\n", 3, &rejected).empty());
    EXPECT_GT(rejected, 0);
}

TEST(Translate, BuildUserPromptShape) {
    const std::vector<std::pair<std::string, std::string>> batch = {
        {"NAME", kMutsukiPlate}, {"Hitomi", "line\r\nbreak"}};
    const std::string bare = build_user_prompt(batch, {});
    EXPECT_EQ(bare.rfind("<lines_to_translate>\n", kIdx0), kIdx0);
    EXPECT_EQ(bare.find("</previous_context>"), std::string::npos);
    EXPECT_EQ(bare.find("</context_after>"), std::string::npos);
    EXPECT_NE(bare.find("1. [NAME] " + std::string(kMutsukiPlate) + "\n"), std::string::npos);
    EXPECT_NE(bare.find("2. [Hitomi] line\\r\\nbreak\n"), std::string::npos);
    EXPECT_NE(bare.find("Translate the 2 lines inside <lines_to_translate>"),
              std::string::npos);
    EXPECT_NE(bare.find("Output EXACTLY 2 numbered translations"), std::string::npos);

    std::vector<std::pair<std::string, std::string>> ctx;
    for (int i = 0; i < CONTEXT_WINDOW + kExtraContextLines; ++i) {
        ctx.emplace_back("NARRATION", "ctx" + std::to_string(i));
    }
    std::vector<std::pair<std::string, std::string>> after;
    for (int i = 0; i < CONTEXT_AFTER_WINDOW + kExtraContextLines; ++i) {
        after.emplace_back("NARRATION", "after" + std::to_string(i));
    }
    const std::string with_ctx = build_user_prompt(batch, ctx, after);
    EXPECT_NE(with_ctx.find("<previous_context>\n[NARRATION] ctx5\n"), std::string::npos);
    EXPECT_EQ(with_ctx.find("ctx4\n"), std::string::npos);
    EXPECT_NE(with_ctx.find("<context_after>\n[NARRATION] after0\n"), std::string::npos);
    EXPECT_NE(with_ctx.find("[NARRATION] after14\n"), std::string::npos);
    EXPECT_EQ(with_ctx.find("after15\n"), std::string::npos);

    // Long context lines (>120 codepoints) must NEVER be chopped by flatten_for_log.
    const std::string long_prev(180u, 'P');
    const std::string long_after(180u, 'A');
    const std::string unchopped =
        build_user_prompt(batch, {{"Hitomi", long_prev}}, {{"Mutsuki", long_after}});
    EXPECT_NE(unchopped.find(long_prev), std::string::npos);
    EXPECT_NE(unchopped.find(long_after), std::string::npos);
}

TEST(Translate, FlattenForLogTruncatesCodepointsNotUtf8Bytes) {
    EXPECT_EQ(flatten_for_log("a\r\nb\nc", kShortFlatCap), "a|b|c");
    std::string jp;
    for (int i = 0; i < kRepeatedHiraCount; ++i) {
        jp += kHiraA;
    }
    const std::string cut = flatten_for_log(jp, kContextLineCharCap);
    EXPECT_EQ(char_len(cut), kContextLineCharCap);
    EXPECT_EQ(cut.size(), kExpectedCutBytes);
}

TEST(Translate, CacheSerialisesInsertionOrderIndentTwoCrlf) {
    Cache c;
    c.set("b", "B");
    c.set("a", "A");
    c.set("b", "B2");
    ASSERT_EQ(c.size(), kExpectedCacheEntries);
    EXPECT_EQ(c.items()[kIdx0].first, "b");
    EXPECT_EQ(*c.get("b"), "B2");

    ScopedTempDir scratch;
    const std::string path = (scratch.path() / "cache.json").u8string();
    save_cache(c, path);
    const Bytes raw = read_file(path);
    const std::string s(raw.begin(), raw.end());
    EXPECT_EQ(s, "{\r\n  \"b\": \"B2\",\r\n  \"a\": \"A\"\r\n}");
    EXPECT_FALSE(fs::exists(fs::u8path(path + ".tmp")));

    const Cache back = load_cache(path);
    ASSERT_EQ(back.size(), kExpectedCacheEntries);
    EXPECT_EQ(back.items()[kIdx0].first, "b");
}

// Contract 1: `story_order()` places utility/boot/prologue/opening scenes
// (`_start`, `_menu`, `_manual`, `seen900`, `seen020`) ahead of later routes,
// and `translate_all()` processes unknown tail scenes deterministically.
TEST(Translate, StoryOrderPlacesOpeningScenesAheadOfRoutesAndSortsTailDeterministically) {
    const auto& order = story_order();
    const auto idx_of = [&](const std::string& name) -> std::ptrdiff_t {
        const auto it = std::find(order.begin(), order.end(), name);
        return it == order.end() ? -1 : std::distance(order.begin(), it);
    };

    const auto pos_start = idx_of("_start");
    const auto pos_menu = idx_of("_menu");
    const auto pos_manual = idx_of("_manual");
    const auto pos_seen900 = idx_of("seen900");
    const auto pos_seen020 = idx_of("seen020");
    const auto pos_seen031 = idx_of("seen031");
    const auto pos_seen021 = idx_of("seen021");

    ASSERT_GE(pos_start, 0);
    ASSERT_GT(pos_menu, pos_start);
    ASSERT_GT(pos_manual, pos_menu);
    ASSERT_GT(pos_seen900, pos_manual);
    ASSERT_GT(pos_seen020, pos_seen900);
    ASSERT_GT(pos_seen031, pos_seen020);
    ASSERT_GT(pos_seen021, pos_seen031);
}

// Contract 2: `translate_all()` with `max_batches = 1` across 3 uncached scenes
// executes strictly 1 `messages()` call globally (not 1 per scene!) and writes
// `script_output/last_gemini_translate/last_translation.json`.
TEST(Translate, GlobalMaxBatchesCapStopsAcrossMultipleUncachedScenesAndWritesProgressSnapshot) {
    ScopedTempDir scratch;
    TranslateOptions opt = make_sandbox_options(scratch);
    opt.batch_size = kBatchSizeTwo;
    opt.max_batches = kSingleGlobalBatchCap;

    bj::object extracted;
    // Deliberately insert scenes out of chronological order to prove `story_order()`
    // runs `_start` first and stops immediately after 1 global API request.
    extracted["seen031"] = scene_of({
        entry("　三日目の朝だ。", "narrative"),
        entry("　教室へ向かう。", "narrative"),
    });
    extracted["seen020"] = scene_of({
        entry("　夢だ。", "narrative"),
        entry("　暗い廊下を歩いている。", "narrative"),
    });
    extracted["_start"] = scene_of({
        entry("　起動テスト一行目。", "narrative"),
        entry("　起動テスト二行目。", "narrative"),
    });
    write_file_text(opt.input_file, json_pretty(bj::value(std::move(extracted))));

    FakeMessageClient fake_client;
    ASSERT_EQ(translate_all(opt, fake_client), kTranslateExitOk);

    // Strictly 1 API call across all 3 scenes (the first uncached scene `_start`).
    ASSERT_EQ(fake_client.requests.size(), kExpectedOneCall);
    ASSERT_EQ(fake_client.line_counts_per_call.size(), kExpectedOneCall);
    EXPECT_EQ(fake_client.line_counts_per_call[0], kBatchSizeTwo);

    const Cache persisted = load_cache(opt.cache_file);
    ASSERT_NE(persisted.get("　起動テスト一行目。"), nullptr);
    EXPECT_EQ(*persisted.get("　起動テスト一行目。"), "Translated_c1_l1");
    EXPECT_EQ(persisted.get("　夢だ。"), nullptr);
    EXPECT_EQ(persisted.get("　三日目の朝だ。"), nullptr);

    // Live progress snapshot `last_gemini_translate/last_translation.json` written.
    const fs::path snapshot_path =
        scratch.path() / "script_output" / "last_gemini_translate" / "last_translation.json";
    ASSERT_TRUE(fs::exists(snapshot_path));
    const bj::object snap = json_parse_file(snapshot_path.u8string()).get_object();
    EXPECT_EQ(std::string(snap.at("scene").get_string()), "_start");
    EXPECT_EQ(snap.at("api_batches_done").get_int64(), kSingleGlobalBatchCap);
    const bj::array items = snap.at("items").get_array();
    ASSERT_EQ(items.size(), kExpectedSnapshotItemsTwo);
    EXPECT_EQ(std::string(items[0].get_object().at("jp").get_string()),
              "　起動テスト一行目。");
    EXPECT_EQ(std::string(items[0].get_object().at("en").get_string()),
              "Translated_c1_l1");
}

// Contract 3: Sparse `[Uncached, Cached, Uncached]` scene keeps mid-window cached
// lines visible inline as `[READ-ONLY CONTEXT] [Speaker] JP: ... | EN: ...`,
// preserves repeated uncached utterances in chronological order without
// `seen_in_batch` Swiss-cheese holes, formats `<previous_context>` symmetrically
// as `[Speaker] JP: ... | EN: ...`, and sets `max_tokens = 65536` at `MEDIUM`/`HIGH`.
TEST(Translate, SparseSceneKeepsMidWindowCachedTurnsAsReadOnlyContextAndFormatsJpEnContext) {
    ScopedTempDir scratch;
    TranslateOptions opt = make_sandbox_options(scratch);
    opt.batch_size = 4;
    opt.max_batches = kNoLimit;

    Cache pre_cache;
    seed_default_glossary(pre_cache);
    bj::array scene_entries;
    for (int i = 0; i < kPreCachedPrefixCount; ++i) {
        const std::string jp = "　既訳の文" + std::to_string(i) + "。";
        pre_cache.set(jp, "Cached line " + std::to_string(i) + ".");
        scene_entries.push_back(entry(jp, "narrative"));
    }
    const std::string u1 = "　未訳の一番目。";
    const std::string c_mid_jp = "「おはようございます」";
    const std::string c_mid_en = "\"Good morning.\"";
    const std::string u2_rep = "　僕は真っ白い便器を見つめている。";
    const std::string u3 = "「おはようございます、先生」";
    pre_cache.set(c_mid_jp, c_mid_en);

    scene_entries.push_back(entry(u1, "narrative"));
    scene_entries.push_back(entry(kMutsukiPlate, "name"));
    scene_entries.push_back(entry(c_mid_jp, "dialogue", kMutsukiPlate));
    scene_entries.push_back(entry(u2_rep, "narrative"));
    scene_entries.push_back(entry(u2_rep, "narrative"));
    scene_entries.push_back(entry(u3, "dialogue", kMutsukiPlate));

    save_cache(pre_cache, opt.cache_file);

    bj::object scene_obj;
    scene_obj["strings"] = std::move(scene_entries);
    bj::object extracted;
    extracted["seen020"] = std::move(scene_obj);
    write_file_text(opt.input_file, json_pretty(bj::value(std::move(extracted))));

    FakeMessageClient fake_client;
    ASSERT_EQ(translate_all(opt, fake_client), kTranslateExitOk);

    // 4 uncached positions (u1, u2_rep, u2_rep, u3) + 2 inline [READ-ONLY CONTEXT]
    // cached turns (kMutsukiPlate + c_mid_jp) pack into 1 contiguous window call!
    ASSERT_EQ(fake_client.requests.size(), kExpectedOneCall);
    ASSERT_EQ(fake_client.line_counts_per_call.size(), kExpectedOneCall);
    EXPECT_EQ(fake_client.line_counts_per_call[0], 4);
    EXPECT_EQ(fake_client.requests[0].as_object().at("max_tokens").as_int64(),
              vn::llm::kMaxOutputTokensCeiling);

    const std::string& wire_prompt = fake_client.prompts[0];
    // `<previous_context>` carries `[Speaker] JP: ... | EN: ...` from the 50-line prefix.
    EXPECT_NE(wire_prompt.find("[NARRATION] JP: 　既訳の文49。 | EN: Cached line 49."),
              std::string::npos);

    // Chronological order inside `<lines_to_translate>`: 1 -> [READ-ONLY CONTEXT] -> 2 -> 3 -> 4!
    const std::size_t pos_1 = wire_prompt.find("1. [NARRATION] " + u1);
    const std::size_t pos_ro_name =
        wire_prompt.find("[READ-ONLY CONTEXT] [NAME] JP: 睦　月 | EN: Mutsuki");
    const std::size_t pos_ro_dlg = wire_prompt.find(
        "[READ-ONLY CONTEXT] [Mutsuki] JP: 「おはようございます」 | EN: \"Good morning.\"");
    const std::size_t pos_2 = wire_prompt.find("2. [NARRATION] " + u2_rep);
    const std::size_t pos_3 = wire_prompt.find("3. [NARRATION] " + u2_rep);
    const std::size_t pos_4 = wire_prompt.find("4. [Mutsuki] " + u3);
    ASSERT_NE(pos_1, std::string::npos);
    ASSERT_NE(pos_ro_name, std::string::npos);
    ASSERT_NE(pos_ro_dlg, std::string::npos);
    ASSERT_NE(pos_2, std::string::npos);
    ASSERT_NE(pos_3, std::string::npos);
    ASSERT_NE(pos_4, std::string::npos);
    EXPECT_LT(pos_1, pos_ro_name);
    EXPECT_LT(pos_ro_name, pos_ro_dlg);
    EXPECT_LT(pos_ro_dlg, pos_2);
    EXPECT_LT(pos_2, pos_3);
    EXPECT_LT(pos_3, pos_4);

    const Cache after = load_cache(opt.cache_file);
    ASSERT_NE(after.get(u1), nullptr);
    ASSERT_NE(after.get(u2_rep), nullptr);
    ASSERT_NE(after.get(u3), nullptr);
    EXPECT_EQ(*after.get(u1), "Translated_c1_l1");
    EXPECT_EQ(*after.get(u3), "\"Translated_c1_l4\"");
}

// Contract 4: Default cache seeding populates proper names (`"人見" -> "Hitomi"`,
// `"広介" -> "Kousuke"`, `"睦　月" -> "Mutsuki"`) while NEVER seeding common nouns
// (`"天使"`, `"引用"`, `"少女達"`) into dialogue `Cache` and never translating `＊Ａ`/`＊Ｂ`.
TEST(Translate, DefaultGlossarySeedsProtagonistAndCastWithoutPoisoningCommonNouns) {
    ScopedTempDir scratch;
    TranslateOptions opt = make_sandbox_options(scratch);

    bj::object extracted;
    extracted["_start"] = scene_of({
        entry("＊Ａ", "other"),
        entry(kHitomiSurname, "name"),
        entry("＊Ｂ", "other"),
        entry(kKousukeGiven, "name"),
        entry(kMutsukiPlate, "name"),
        entry("少女達", "name"),
    });
    write_file_text(opt.input_file, json_pretty(bj::value(std::move(extracted))));

    FakeMessageClient fake_client;
    ASSERT_EQ(translate_all(opt, fake_client), kTranslateExitOk);
    EXPECT_EQ(fake_client.requests.size(), kExpectedZeroCalls);

    const Cache persisted = load_cache(opt.cache_file);
    ASSERT_NE(persisted.get(kHitomiSurname), nullptr);
    EXPECT_EQ(*persisted.get(kHitomiSurname), "Hitomi");
    ASSERT_NE(persisted.get(kKousukeGiven), nullptr);
    EXPECT_EQ(*persisted.get(kKousukeGiven), "Kousuke");
    ASSERT_NE(persisted.get(kMutsukiPlate), nullptr);
    EXPECT_EQ(*persisted.get(kMutsukiPlate), "Mutsuki");
    // Common nouns must NEVER be seeded into the dialogue cache!
    EXPECT_EQ(persisted.get("天使"), nullptr);
    EXPECT_EQ(persisted.get("引用"), nullptr);
    EXPECT_EQ(persisted.get("少女達"), nullptr);
    EXPECT_EQ(persisted.get("＊Ａ"), nullptr);
    EXPECT_EQ(persisted.get("＊Ｂ"), nullptr);

    const Bytes tsv_bytes = read_file(opt.tsv_file);
    const std::string tsv(tsv_bytes.begin(), tsv_bytes.end());
    EXPECT_NE(tsv.find("人見\tHitomi\n"), std::string::npos);
    EXPECT_NE(tsv.find("広介\tKousuke\n"), std::string::npos);
    EXPECT_NE(tsv.find("睦　月\tMutsuki\n"), std::string::npos);
    // Speaker nameplate `type == "name"` for "少女達" still resolves via `name_translations()`.
    EXPECT_NE(tsv.find("少女達\tGirls\n"), std::string::npos);
    EXPECT_EQ(tsv.find("＊Ａ"), std::string::npos);
    EXPECT_EQ(tsv.find("＊Ｂ"), std::string::npos);
}

TEST(Translate, ValidateOptionsRejectsUnboundedAndNonsenseCaps) {
    EXPECT_FALSE(validate_options(kDefaultBatchSize, kNoLimit, kNoLimit).has_value());
    EXPECT_FALSE(validate_options(kMinBatchSize, kSmallCap, kNoLimit).has_value());
    EXPECT_FALSE(validate_options(kMinBatchSize, kNoLimit, kSmallCap).has_value());

    EXPECT_TRUE(validate_options(kZeroBatchSize, kNoLimit, kNoLimit).has_value());
    EXPECT_TRUE(validate_options(kDefaultBatchSize, kNoLimit, kNegativeCap).has_value());
    EXPECT_TRUE(validate_options(kDefaultBatchSize, kNegativeCap, kNoLimit).has_value());
}

TEST(Translate, AFlagThatDeletesAPaidCacheIsRefusedUntilItIsMeant) {
    EXPECT_FALSE(refuse_cache_discard(kEmptyCacheSize, "--test", false).has_value());
    EXPECT_FALSE(refuse_cache_discard(CACHE_DISCARD_THRESHOLD, "--test", false).has_value());

    const char* const kDestructiveFlags[] = {"--test", "--retranslate", "--clean"};
    for (const char* flag : kDestructiveFlags) {
        auto why = refuse_cache_discard(
            CACHE_DISCARD_THRESHOLD + kThresholdIncrement, flag, false);
        ASSERT_TRUE(why.has_value()) << flag;
        EXPECT_NE(why->find(flag), std::string::npos) << *why;
        EXPECT_NE(why->find("--max-batches"), std::string::npos) << *why;
        EXPECT_NE(why->find("--discard-cache"), std::string::npos) << *why;
    }

    auto why = refuse_cache_discard(kPaidCacheSize, "--test", false);
    ASSERT_TRUE(why.has_value());
    EXPECT_NE(why->find("56103"), std::string::npos) << *why;

    EXPECT_FALSE(refuse_cache_discard(kPaidCacheSize, "--test", true).has_value());
}

TEST(Translate, FailedEntryAndStoreGuardsRejectLeakedJpRomajiDriftAndDroppedNamae) {
    EXPECT_TRUE(is_failed_entry("こんにちは", "こんにちは"));
    EXPECT_TRUE(is_failed_entry("……", "……"));
    EXPECT_TRUE(is_failed_entry("Eスbg152n", "Eスbg152n"));
    EXPECT_TRUE(is_failed_entry("こんにちは、人見先生。", "Hello, 人見"));
    EXPECT_TRUE(is_failed_entry("……どうして？", "...どうして?"));
    EXPECT_TRUE(is_failed_entry("テスト", "ｱ"));
    EXPECT_TRUE(is_failed_entry("僕は知らない。", "boku does not know."));
    EXPECT_TRUE(is_failed_entry("俺は行かない。", "ore will not go."));
    EXPECT_TRUE(is_failed_entry("人見先生は笑った。", "Hitomii laughed."));
    EXPECT_TRUE(is_failed_entry("「おはよう、＊Ａ先生」", "\"Good morning, Sensei.\""));
    EXPECT_TRUE(is_failed_entry("「おはよう」", "Good morning."));  // missing outer quotes

    EXPECT_FALSE(is_failed_entry("鉄鉱石を運ぶ。", "Carrying iron ore."));
    EXPECT_FALSE(is_failed_entry("彼女は人見知りだ。", "She is shy around strangers."));
    EXPECT_FALSE(is_failed_entry("「お兄ちゃん、待って」", "\"Onii-chan, wait.\""));
    EXPECT_FALSE(is_failed_entry("「おはよう、＊Ａ先生」", "\"Good morning, ＊Ａ-sensei.\""));
    EXPECT_FALSE(is_failed_entry("こんにちは", "Hello"));
    EXPECT_FALSE(is_failed_entry("朝が来た。", "Morning came."));
    EXPECT_FALSE(is_failed_entry("OK", "OK"));
    EXPECT_FALSE(is_failed_entry("bg152n", "bg152n"));
    EXPECT_FALSE(is_failed_entry("", ""));
}

TEST(Translate, PurgeRemovesFailedEntriesAndKeepsTheRest) {
    Cache cache;
    cache.set("朝が来た。", "Morning came.");
    cache.set("こんにちは", "こんにちは");
    cache.set("OK", "OK");
    cache.set("Eスbg152n", "Eスbg152n");
    cache.set("bg152n", "bg152n");

    EXPECT_EQ(purge_failed_entries(cache), kExpectedPurgedCount);
    EXPECT_EQ(cache.size(), kRemainingCacheCount);
    EXPECT_FALSE(cache.contains("こんにちは"));
    EXPECT_FALSE(cache.contains("Eスbg152n"));
    ASSERT_NE(cache.get("朝が来た。"), nullptr);
    EXPECT_EQ(*cache.get("朝が来た。"), "Morning came.");
    EXPECT_TRUE(cache.contains("OK"));
    EXPECT_TRUE(cache.contains("bg152n"));

    const auto& items = cache.items();
    ASSERT_EQ(items.size(), kRemainingCacheCount);
    EXPECT_EQ(items[kIdx0].first, "朝が来た。");
    EXPECT_EQ(items[kIdx1].first, "OK");
    EXPECT_EQ(items[kIdx2].first, "bg152n");

    EXPECT_EQ(purge_failed_entries(cache), kZeroPurgedCount);
    EXPECT_EQ(cache.size(), kRemainingCacheCount);
}

namespace {

constexpr std::size_t kBelowSubsequentGuardSeam = 15u;
constexpr std::size_t kAtSubsequentGuardSeam = 16u;
constexpr std::int64_t kPositiveSingleThoughtToken = 1;
constexpr std::int64_t kExpectedRateLimitBackoffMs = 60000;

enum class ScriptedActionKind {
    SuccessWithThoughts,
    ThrowRateLimit,
    ThrowApiError,
    ThrowZeroThought,
};

struct ScriptedBatchAction {
    ScriptedActionKind kind = ScriptedActionKind::SuccessWithThoughts;
    std::int64_t thought_tokens = kFakeThoughtTokens;
    const char* stop_reason = "end_turn";
};

class ScriptedMessageClient final : public gemini::IMessageClient {
public:
    explicit ScriptedMessageClient(std::vector<ScriptedBatchAction> plan)
        : plan_(std::move(plan)) {}

    bj::value messages(const bj::value& body, int /*timeout_sec*/) override {
        const std::size_t idx = call_count_++;
        const ScriptedBatchAction action =
            idx < plan_.size() ? plan_[idx] : ScriptedBatchAction{};
        if (action.kind == ScriptedActionKind::ThrowRateLimit) {
            throw gemini::RateLimitError("HTTP 429 quota exceeded");
        }
        if (action.kind == ScriptedActionKind::ThrowApiError) {
            throw gemini::ApiError("HTTP 502 bad gateway");
        }
        if (action.kind == ScriptedActionKind::ThrowZeroThought) {
            throw gemini::ZeroThoughtError("0 thought tokens on guarded batch");
        }

        const std::string prompt(
            body.at("messages").as_array().at(0).at("content").as_string());
        const std::string open_tag = "<lines_to_translate>\n";
        const std::string close_tag = "</lines_to_translate>";
        const std::size_t start = prompt.find(open_tag);
        const std::size_t content_start =
            start == std::string::npos ? std::string::npos : start + open_tag.size();
        const std::size_t end =
            content_start == std::string::npos ? std::string::npos
                                               : prompt.find(close_tag, content_start);
        int line_count = 0;
        if (content_start != std::string::npos && end != std::string::npos) {
            const std::string block = prompt.substr(content_start, end - content_start);
            for (char c : block) {
                if (c == '\n') {
                    ++line_count;
                }
            }
        }

        std::string reply;
        for (int i = 1; i <= line_count; ++i) {
            reply += std::to_string(i) + ". Scripted_c" +
                     std::to_string(call_count_) + "_l" + std::to_string(i) + "\n";
        }

        bj::object resp;
        resp["content"] =
            bj::array{bj::object{{"type", "text"}, {"text", std::move(reply)}}};
        resp["stop_reason"] = action.stop_reason;
        resp["usage"] = bj::object{
            {"input_tokens", kFakeInputTokens},
            {"output_tokens", kFakeOutputTokens},
            {"thought_tokens", action.thought_tokens},
            {"cache_read_input_tokens", kFakeZeroTokens},
            {"cache_creation_input_tokens", kFakeZeroTokens},
        };
        return resp;
    }

    std::size_t call_count() const noexcept { return call_count_; }

private:
    std::vector<ScriptedBatchAction> plan_;
    std::size_t call_count_ = 0u;
};

}  // namespace

// Contract 5: When a rate-limited batch's 60s retry raises `gemini::ZeroThoughtError`,
// `translate_all` MUST propagate `gemini::ZeroThoughtError` (never swallowing it inside
// `catch (const std::exception&)`) after flushing prior paid batches to disk; whereas
// a non-zero-thought `ApiError` on retry keeps originals uncached and continues to
// translate subsequent valid batches cleanly (`Valid -> Failing -> Valid` seam).
TEST(Translate, RateLimitRetryPropagatesZeroThoughtErrorAndFlushesPriorBatchCache) {
    {
        ScopedTempDir scratch;
        TranslateOptions opt = make_sandbox_options(scratch);
        opt.batch_size = kBatchSizeTwo;
        std::vector<std::int64_t> backoff_ms;
        opt.sleep_fn = [&backoff_ms](std::chrono::milliseconds d) {
            backoff_ms.push_back(d.count());
        };

        bj::object extracted;
        extracted["seen020"] = scene_of({
            entry("　第一バッチ一行目。", "narrative"),
            entry("　第一バッチ二行目。", "narrative"),
            entry("　第二バッチ一行目。", "narrative"),
            entry("　第二バッチ二行目。", "narrative"),
        });
        write_file_text(opt.input_file, json_pretty(bj::value(std::move(extracted))));

        ScriptedMessageClient client({
            {ScriptedActionKind::SuccessWithThoughts, kFakeThoughtTokens, "end_turn"},
            {ScriptedActionKind::ThrowRateLimit, kFakeZeroTokens, "end_turn"},
            {ScriptedActionKind::ThrowZeroThought, kFakeZeroTokens, "end_turn"},
        });

        EXPECT_THROW((void)translate_all(opt, client), gemini::ZeroThoughtError);
        EXPECT_EQ(client.call_count(), 3u);
        ASSERT_EQ(backoff_ms.size(), kExpectedOneCall);
        EXPECT_EQ(backoff_ms[kIdx0], kExpectedRateLimitBackoffMs);

        const Cache flushed = load_cache(opt.cache_file);
        ASSERT_NE(flushed.get("　第一バッチ一行目。"), nullptr);
        EXPECT_EQ(*flushed.get("　第一バッチ一行目。"), "Scripted_c1_l1");
        ASSERT_NE(flushed.get("　第一バッチ二行目。"), nullptr);
        EXPECT_EQ(*flushed.get("　第一バッチ二行目。"), "Scripted_c1_l2");
        EXPECT_EQ(flushed.get("　第二バッチ一行目。"), nullptr);
        EXPECT_EQ(flushed.get("　第二バッチ二行目。"), nullptr);
        EXPECT_FALSE(fs::exists(fs::u8path(opt.output_file)));
        EXPECT_FALSE(fs::exists(fs::u8path(opt.tsv_file)));
    }

    // Valid -> Failing (RateLimit + ApiError) -> Valid state seam:
    {
        ScopedTempDir scratch;
        TranslateOptions opt = make_sandbox_options(scratch);
        opt.batch_size = kBatchSizeTwo;
        opt.sleep_fn = [](std::chrono::milliseconds) {};

        bj::object extracted;
        extracted["seen020"] = scene_of({
            entry("　正常開始の一行目。", "narrative"),
            entry("　正常開始の二行目。", "narrative"),
            entry("　失敗中間の一行目。", "narrative"),
            entry("　失敗中間の二行目。", "narrative"),
            entry("　正常回復の一行目。", "narrative"),
            entry("　正常回復の二行目。", "narrative"),
        });
        write_file_text(opt.input_file, json_pretty(bj::value(std::move(extracted))));

        ScriptedMessageClient client({
            {ScriptedActionKind::SuccessWithThoughts, kFakeThoughtTokens, "end_turn"},
            {ScriptedActionKind::ThrowRateLimit, kFakeZeroTokens, "end_turn"},
            {ScriptedActionKind::ThrowApiError, kFakeZeroTokens, "end_turn"},
            {ScriptedActionKind::SuccessWithThoughts, kFakeThoughtTokens, "end_turn"},
        });

        ASSERT_EQ(translate_all(opt, client), kTranslateExitOk);
        EXPECT_EQ(client.call_count(), 4u);

        const Cache persisted = load_cache(opt.cache_file);
        ASSERT_NE(persisted.get("　正常開始の一行目。"), nullptr);
        EXPECT_EQ(*persisted.get("　正常開始の一行目。"), "Scripted_c1_l1");
        EXPECT_EQ(persisted.get("　失敗中間の一行目。"), nullptr);
        EXPECT_EQ(persisted.get("　失敗中間の二行目。"), nullptr);
        ASSERT_NE(persisted.get("　正常回復の一行目。"), nullptr);
        EXPECT_EQ(*persisted.get("　正常回復の一行目。"), "Scripted_c4_l1");
    }
}

// Contract 6: Top-level Strike-1 0-thought batches with `slice_size >= 16`
// (`kMinSubsequentBatchSliceForThoughtCheck`) and non-refusal `stop_reason`
// MUST NOT be cached (both on primary response and on post-429 retry response),
// whereas a 15-line (`16 - 1`) tail batch or a 16-line batch with `thought_tokens >= 1`
// IS cached.
TEST(Translate, ZeroThoughtCachingBoundaryAtFifteenVsSixteenLinesAndRetryPath) {
    struct ZeroThoughtCacheCase {
        const char* label;
        std::size_t line_count;
        bool via_rate_limit_retry;
        std::int64_t thought_tokens;
        const char* stop_reason;
        std::size_t expected_cached_lines;
    };

    constexpr ZeroThoughtCacheCase kCases[] = {
        {"tail_15_lines_zero_thoughts_allowed",
         kBelowSubsequentGuardSeam,
         false,
         kFakeZeroTokens,
         "end_turn",
         kBelowSubsequentGuardSeam},
        {"exact_16_lines_zero_thoughts_refused_direct",
         kAtSubsequentGuardSeam,
         false,
         kFakeZeroTokens,
         "end_turn",
         kEmptyCacheSize},
        {"exact_16_lines_zero_thoughts_refused_after_rate_limit_retry",
         kAtSubsequentGuardSeam,
         true,
         kFakeZeroTokens,
         "end_turn",
         kEmptyCacheSize},
        {"exact_16_lines_one_thought_token_cached",
         kAtSubsequentGuardSeam,
         false,
         kPositiveSingleThoughtToken,
         "end_turn",
         kAtSubsequentGuardSeam},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        ScopedTempDir scratch;
        TranslateOptions opt = make_sandbox_options(scratch);
        opt.batch_size = static_cast<int>(tc.line_count);
        opt.sleep_fn = [](std::chrono::milliseconds) {};

        bj::array arr;
        std::vector<std::string> batch_jps;
        batch_jps.reserve(tc.line_count);
        for (std::size_t i = 0u; i < tc.line_count; ++i) {
            const std::string jp =
                "　境界検証用の未訳文その" + std::to_string(i + 1u) + "。";
            batch_jps.push_back(jp);
            arr.push_back(entry(jp, "narrative"));
        }
        bj::object scene;
        scene["strings"] = std::move(arr);

        std::vector<ScriptedBatchAction> plan;
        if (tc.via_rate_limit_retry) {
            plan.push_back({ScriptedActionKind::ThrowRateLimit, kFakeZeroTokens, "end_turn"});
        }
        plan.push_back({ScriptedActionKind::SuccessWithThoughts,
                        tc.thought_tokens,
                        tc.stop_reason});
        ScriptedMessageClient client(std::move(plan));

        Cache cache;
        int api_batches_done = 0;
        EXPECT_FALSE(translate_scene(
            "seen020", scene, cache, opt, client, api_batches_done));

        std::size_t actual_cached = 0u;
        ASSERT_EQ(batch_jps.size(), tc.line_count);
        for (const std::string& jp : batch_jps) {
            if (cache.contains(jp)) {
                ++actual_cached;
            }
        }
        EXPECT_EQ(actual_cached, tc.expected_cached_lines);

        const Cache disk_cache = load_cache(opt.cache_file);
        std::size_t disk_cached = 0u;
        for (const std::string& jp : batch_jps) {
            if (disk_cache.contains(jp)) {
                ++disk_cached;
            }
        }
        EXPECT_EQ(disk_cached, tc.expected_cached_lines);
    }
}

TEST(Translate, MaxBatchesCapReturnsFalseWhenSceneCompletesAllRemainingLines) {
    ScopedTempDir scratch;
    TranslateOptions opt = make_sandbox_options(scratch);
    opt.batch_size = 2;
    opt.max_batches = 1;

    const bj::object exact_scene = scene_of({
        entry("　一行目だ。", "narrative"),
        entry("　二行目だ。", "narrative"),
    });
    FakeMessageClient client;
    Cache cache;
    int batches_done = 0;
    // Exactly 2 uncached lines fit inside 1 batch -> 0 uncached lines remain -> returns false!
    EXPECT_FALSE(translate_scene("seen020", exact_scene, cache, opt, client, batches_done));
    EXPECT_EQ(batches_done, 1);

    const bj::object leftover_scene = scene_of({
        entry("　三行目だ。", "narrative"),
        entry("　四行目だ。", "narrative"),
        entry("　五行目だ。", "narrative"),
    });
    batches_done = 0;
    // 3 uncached lines with batch_size=2 and max_batches=1 -> 1 uncached line remains -> returns true!
    EXPECT_TRUE(translate_scene("seen020", leftover_scene, cache, opt, client, batches_done));
    EXPECT_EQ(batches_done, 1);
}

TEST(Translate, ConsecutiveApiErrorsTripCircuitBreakerFlushPaidCacheAndReturnNonZero) {
    ScopedTempDir scratch;
    TranslateOptions opt = make_sandbox_options(scratch);
    opt.batch_size = 2;
    opt.sleep_fn = [](std::chrono::milliseconds) {};

    bj::object extracted;
    extracted["seen020"] = scene_of({
        entry("　成功バッチ一行目。", "narrative"),
        entry("　成功バッチ二行目。", "narrative"),
        entry("　連続失敗一回目A。", "narrative"),
        entry("　連続失敗一回目B。", "narrative"),
        entry("　連続失敗二回目A。", "narrative"),
        entry("　連続失敗二回目B。", "narrative"),
        entry("　連続失敗三回目A。", "narrative"),
        entry("　連続失敗三回目B。", "narrative"),
        entry("　到達不能の四回目。", "narrative"),
    });
    write_file_text(opt.input_file, json_pretty(bj::value(std::move(extracted))));

    ScriptedMessageClient client({
        {ScriptedActionKind::SuccessWithThoughts, kFakeThoughtTokens, "end_turn"},
        {ScriptedActionKind::ThrowApiError, kFakeZeroTokens, "end_turn"},
        {ScriptedActionKind::ThrowApiError, kFakeZeroTokens, "end_turn"},
        {ScriptedActionKind::ThrowApiError, kFakeZeroTokens, "end_turn"},
        {ScriptedActionKind::SuccessWithThoughts, kFakeThoughtTokens, "end_turn"},
    });

    EXPECT_NE(translate_all(opt, client), kTranslateExitOk);
    // Stops immediately after Batch 1 + 3 consecutive failing batches (never touches Batch 5)!
    EXPECT_EQ(client.call_count(), 4u);
    const Cache flushed = load_cache(opt.cache_file);
    ASSERT_NE(flushed.get("　成功バッチ一行目。"), nullptr);
    EXPECT_EQ(flushed.get("　到達不能の四回目。"), nullptr);
    EXPECT_FALSE(fs::exists(fs::u8path(opt.output_file)));
    EXPECT_FALSE(fs::exists(fs::u8path(opt.tsv_file)));
}
