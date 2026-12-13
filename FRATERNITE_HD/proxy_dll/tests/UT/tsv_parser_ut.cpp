// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests covering 100% of public symbols in translator_logic.h.
// Menu auto-patch unit tests live exclusively in menu_autopatch_ut.cpp.

#include "translator_logic.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using translator_logic::BuildRenderPlan;
using translator_logic::ComputeAutoFitCharsPerSlot;
using translator_logic::ComputeOverlayBoxMetrics;
using translator_logic::ComputePackPlan;
using translator_logic::CountCp932Glyphs;
using translator_logic::Cp932ToWideString;
using translator_logic::DetectOverflows;
using translator_logic::EnglishLine;
using translator_logic::FlattenEnToAscii;
using translator_logic::GlyphDecision;
using translator_logic::IsCp932EntryStart;
using translator_logic::IsCp932LeadByte;
using translator_logic::IsCp932Terminator;
using translator_logic::LoadTsvFile;
using translator_logic::OverlayBoxMetrics;
using translator_logic::OverlayFontBank;
using translator_logic::ParseTsvBuffer;
using translator_logic::ReconstructEnglish;
using translator_logic::ReconstructJpFromBuffers;
using translator_logic::ResplitSpeakerQuote;
using translator_logic::Segment;
using translator_logic::SegmentMessage;
using translator_logic::SpreadEnAcrossSlots;
using translator_logic::SplitSpeakerQuote;
using translator_logic::TranslationMap;
using translator_logic::TranslationSession;
using translator_logic::UnescapeInPlace;

constexpr UINT kCp932CodePage = 932u;

class ScopedTempDir {
public:
    ScopedTempDir() {
        static std::atomic<unsigned> seq{0u};
        path_ = fs::temp_directory_path() /
                fs::u8path("frat_tsv_ut_" + std::to_string(GetCurrentProcessId()) +
                           "_" + std::to_string(++seq));
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

class ScopedMemoryDc {
public:
    ScopedMemoryDc() noexcept : hdc_(CreateCompatibleDC(nullptr)) {}
    ~ScopedMemoryDc() {
        if (hdc_ != nullptr) {
            DeleteDC(hdc_);
        }
    }
    ScopedMemoryDc(const ScopedMemoryDc&) = delete;
    ScopedMemoryDc& operator=(const ScopedMemoryDc&) = delete;

    HDC get() const noexcept { return hdc_; }

private:
    HDC hdc_ = nullptr;
};

std::string WideToCp932(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    BOOL used_default = FALSE;
    const int needed = WideCharToMultiByte(
        kCp932CodePage, WC_NO_BEST_FIT_CHARS, wide.data(),
        static_cast<int>(wide.size()), nullptr, 0, nullptr, &used_default);
    if (needed <= 0 || used_default) {
        throw std::runtime_error("WideCharToMultiByte(932) failed in UT");
    }
    std::string cp932(static_cast<std::size_t>(needed), '\0');
    const int written = WideCharToMultiByte(
        kCp932CodePage, WC_NO_BEST_FIT_CHARS, wide.data(),
        static_cast<int>(wide.size()), cp932.data(), needed, nullptr, &used_default);
    if (written != needed || used_default) {
        throw std::runtime_error("WideCharToMultiByte(932) length mismatch in UT");
    }
    return cp932;
}

void WriteRawFile(const fs::path& p, std::string_view bytes) {
    std::ofstream out(p, std::ios::binary);
    ASSERT_TRUE(static_cast<bool>(out));
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(static_cast<bool>(out));
}

}  // namespace

TEST(Cp932ClassificationUt, LeadByteTerminatorAndEntryStartExactBoundaries) {
    struct LeadCase {
        unsigned char byte;
        bool          expected;
    };
    constexpr LeadCase kLeadCases[] = {
        {0x00u, false}, {0x7Fu, false}, {0x80u, false},
        {0x81u, true},  {0x9Fu, true},  {0xA0u, false},
        {0xDFu, false}, {0xE0u, true},  {0xFCu, true},
        {0xFDu, false}, {0xFFu, false},
    };
    for (const auto& tc : kLeadCases) {
        SCOPED_TRACE(static_cast<unsigned>(tc.byte));
        EXPECT_EQ(IsCp932LeadByte(tc.byte), tc.expected);
    }

    // Terminators: 。(81 42), ？(81 48), ！(81 49), 」(81 76), …(81 63);
    // non-terminators: 、(81 41), ー(81 5B), ～(81 60), 「(81 75).
    EXPECT_TRUE(IsCp932Terminator(0x81u, 0x42u));
    EXPECT_TRUE(IsCp932Terminator(0x81u, 0x48u));
    EXPECT_TRUE(IsCp932Terminator(0x81u, 0x49u));
    EXPECT_TRUE(IsCp932Terminator(0x81u, 0x76u));
    EXPECT_TRUE(IsCp932Terminator(0x81u, 0x63u));
    EXPECT_FALSE(IsCp932Terminator(0x81u, 0x41u));
    EXPECT_FALSE(IsCp932Terminator(0x81u, 0x5Bu));
    EXPECT_FALSE(IsCp932Terminator(0x81u, 0x60u));
    EXPECT_FALSE(IsCp932Terminator(0x81u, 0x75u));
    EXPECT_FALSE(IsCp932Terminator(0x82u, 0x42u));

    // Entry starts: 「(81 75), 　(81 40), or ASCII '\n' in first byte.
    EXPECT_TRUE(IsCp932EntryStart(0x81u, 0x75u));
    EXPECT_TRUE(IsCp932EntryStart(0x81u, 0x40u));
    EXPECT_TRUE(IsCp932EntryStart(static_cast<unsigned char>('\n'), 0x00u));
    EXPECT_FALSE(IsCp932EntryStart(0x81u, 0x76u));
    EXPECT_FALSE(IsCp932EntryStart(static_cast<unsigned char>(' '), 0x00u));
}

TEST(UnescapeUt, TableDrivenEscapesCp932TrailByte5cAndTruncatedLeadSeam) {
    struct Case {
        const char* label;
        std::string input;
        std::string expected;
    };
    const Case cases[] = {
        {"basic_ascii_escapes", "a\\nb\\tc\\\\d\\re", "a\nb\tc\\d\re"},
        {"plain_ascii_untouched", "plain ascii", "plain ascii"},
        {"unknown_escape_preserved", "a\\qb", "a\\qb"},
        {"trailing_backslash_preserved", "trailing\\", "trailing\\"},
        {"emdash_0x815C_before_t",
         std::string("Wait\x81\x5cthat", 10),
         std::string("Wait\x81\x5cthat", 10)},
        {"emdash_0x815C_before_n",
         std::string("\x81\x5cno", 4),
         std::string("\x81\x5cno", 4)},
        {"emdash_0x815C_before_r",
         std::string("\x81\x5cright", 7),
         std::string("\x81\x5cright", 7)},
        {"hyou_0x955C_before_literal_tab",
         std::string("\x95\x5c\t", 3),
         std::string("\x95\x5c\t", 3)},
        {"uwasa_0x895C_before_escaped_newline",
         std::string("\x89\x5c\\n", 4),
         std::string("\x89\x5c\n", 3)},
        {"so_0x835C_before_trailing_backslash",
         std::string("\x83\x5c\\", 3),
         std::string("\x83\x5c\\", 3)},
        {"truncated_trailing_cp932_lead_byte",
         std::string("\x81", 1),
         std::string("\x81", 1)},
    };
    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.label);
        std::string actual = tc.input;
        UnescapeInPlace(actual);
        EXPECT_EQ(actual, tc.expected);
    }
}

TEST(ParseAndLoadTsvUt, HandlesFramingPoisonEmbeddedNullAndShrinkingSetReload) {
    TranslationMap m;
    EXPECT_EQ(ParseTsvBuffer(nullptr, 16u, m), 0);
    EXPECT_EQ(ParseTsvBuffer("", 0u, m), 0);
    EXPECT_TRUE(m.empty());

    // LF + CRLF + escaped \n/\t + malformed rows + "(garbled data)" poison + embedded NUL.
    const std::string raw =
        std::string("k1\tFirst\\nLine\r\n"
                    "no-tab-line\n"
                    "empty-val\t\n"
                    "\tempty-key\n"
                    "poison\t(garbled data)\n"
                    "k1\tOverwritten\n") +
        std::string("nul\0key\tVal\0ue\n", 15);
    ASSERT_EQ(ParseTsvBuffer(raw.data(), raw.size(), m), 3);
    ASSERT_EQ(m.size(), 2u);
    EXPECT_EQ(m.at("k1"), "Overwritten");
    const std::string nul_k("nul\0key", 7);
    const std::string nul_v("Val\0ue", 6);
    ASSERT_EQ(m.count(nul_k), 1u);
    EXPECT_EQ(m.at(nul_k), nul_v);
    EXPECT_EQ(m.count("poison"), 0u);

    // LoadTsvFile: {A, B} -> {A} shrinking-set reload + Valid -> Failing -> Valid rollback.
    const ScopedTempDir sandbox;
    const fs::path tsv_ab = sandbox.path() / "ab.tsv";
    const fs::path tsv_a = sandbox.path() / "a_only.tsv";
    const fs::path tsv_poison = sandbox.path() / "poison_only.tsv";
    WriteRawFile(tsv_ab, "keyA\tAlpha\nkeyB\tBeta\n");
    WriteRawFile(tsv_a, "keyA\tAlphaUpdated\n");
    WriteRawFile(tsv_poison, "bad\t(garbled data)\n");

    TranslationMap loaded;
    ASSERT_TRUE(LoadTsvFile(tsv_ab.u8string(), loaded));
    ASSERT_EQ(loaded.size(), 2u);
    EXPECT_EQ(loaded.at("keyA"), "Alpha");
    EXPECT_EQ(loaded.at("keyB"), "Beta");

    // Shrinking-set reload into the SAME non-empty map must purge keyB.
    ASSERT_TRUE(LoadTsvFile(tsv_a.u8string(), loaded));
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded.at("keyA"), "AlphaUpdated");
    EXPECT_EQ(loaded.count("keyB"), 0u);

    // Failing reload (missing file or poison-only file) leaves existing map intact.
    EXPECT_FALSE(LoadTsvFile((sandbox.path() / "missing.tsv").u8string(), loaded));
    EXPECT_FALSE(LoadTsvFile(tsv_poison.u8string(), loaded));
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded.at("keyA"), "AlphaUpdated");
}

TEST(SplitAndResplitUt, PreservesHomographsAndCoversAllResplitBranches) {
    TranslationMap m;
    const std::string ai = WideToCp932(L"愛");
    const std::string ai_quote = WideToCp932(L"「待って！」");
    const std::string daichi = WideToCp932(L"大智");
    const std::string daichi_quote = WideToCp932(L"「行くぞ。」");
    m[ai] = "Love";
    m[ai + ai_quote] = std::string("Ai\x81\x75Wait!\x81\x76", 11);
    m[daichi + daichi_quote] = std::string("Daichi\x81\x75Let's go.\x81\x76", 19);
    m[WideToCp932(L"「括弧のみ」")] = std::string("\x81\x75Quote only\x81\x76", 14);

    // Daichi adds 2 keys (speaker + quote); Ai adds only 1 (quote) because prose "愛" exists!
    EXPECT_EQ(SplitSpeakerQuote(m), 3);
    EXPECT_EQ(m.at(ai), "Love");
    EXPECT_EQ(m.at(ai_quote), std::string("\x81\x75Wait!\x81\x76", 9));
    EXPECT_EQ(m.at(daichi), "Daichi");
    EXPECT_EQ(m.at(daichi_quote), std::string("\x81\x75Let's go.\x81\x76", 13));

    // ResplitSpeakerQuote 5 branches:
    // 1) homograph speaker ("愛" -> "Love" in map must NOT clobber "Ai" in "Ai「Wait!」"),
    // 2) both speaker & quote in map, 3) speaker-only prefix match,
    // 4) quote-delimiter fallback, 5) plain narration.
    TranslationMap partial_map;
    partial_map[ai] = "Love";
    partial_map[ai_quote] = std::string("\x81\x75Wait!\x81\x76", 9);
    partial_map[daichi] = "Daichi";
    partial_map[daichi_quote] = "\"Let's go.\"";
    const std::string mio = WideToCp932(L"美桜");
    const std::string mio_q = WideToCp932(L"「おはよう。」");
    partial_map[mio] = "Mio";
    const std::string unk = WideToCp932(L"謎");
    const std::string unk_q = WideToCp932(L"「誰だ？」");
    const std::string narr = WideToCp932(L"静かな朝。");

    std::vector<Segment> segs = {
        {ai + ai_quote, std::string("Ai\x81\x75Wait!\x81\x76", 11)},
        {daichi + daichi_quote, "Daichi\"Let's go.\""},
        {mio + mio_q, "Mio \"Morning.\""},
        {unk + unk_q, "Mystery\"Who's there?\""},
        {narr, "A quiet morning."},
    };
    ResplitSpeakerQuote(segs, partial_map);
    ASSERT_EQ(segs.size(), 9u);
    EXPECT_EQ(segs[0].en, "Ai");
    EXPECT_EQ(segs[1].en, std::string("\x81\x75Wait!\x81\x76", 9));
    EXPECT_EQ(segs[2].en, "Daichi");
    EXPECT_EQ(segs[3].en, "\"Let's go.\"");
    EXPECT_EQ(segs[4].en, "Mio");
    EXPECT_EQ(segs[5].en, " \"Morning.\"");
    EXPECT_EQ(segs[6].en, "Mystery");
    EXPECT_EQ(segs[7].en, "\"Who's there?\"");
    EXPECT_EQ(segs[8].en, "A quiet morning.");
}

TEST(ReconstructJpAndGlyphCountUt, MixedOpcodesControlSkipsAndTruncationSeams) {
    EXPECT_EQ(CountCp932Glyphs(""), 0);
    EXPECT_EQ(CountCp932Glyphs("ASCII 123"), 0);
    EXPECT_EQ(CountCp932Glyphs(std::string("A\x82\xA0Z\x82\xA2\x81", 7)), 2);

    const std::string raw = std::string("A\x82\xA0\x82\xA2", 5);
    const char opcodes[] = {0x00, 0x31, 0x7F, 0x32, static_cast<char>(0xFF), 0x32};
    EXPECT_EQ(ReconstructJpFromBuffers(raw.data(), raw.size(), opcodes, sizeof(opcodes), 6),
              raw);

    // Invalid pointer / opcount guards:
    EXPECT_TRUE(ReconstructJpFromBuffers(nullptr, 5u, opcodes, 6u, 6).empty());
    EXPECT_TRUE(ReconstructJpFromBuffers(raw.data(), 5u, nullptr, 6u, 6).empty());
    EXPECT_TRUE(ReconstructJpFromBuffers(raw.data(), 5u, opcodes, 6u, 0).empty());
    EXPECT_TRUE(ReconstructJpFromBuffers(raw.data(), 5u, opcodes, 3u, 6).empty());

    // Truncated buf38_cap = 4 stops cleanly before reading the incomplete 2nd CP932 glyph.
    EXPECT_EQ(ReconstructJpFromBuffers(raw.data(), 4u, opcodes, sizeof(opcodes), 6),
              std::string("A\x82\xA0", 3));
}

TEST(FlattenEnToAsciiUt, MapsAllCp932PunctuationPairsAndDropsNonPunctTrailBytes) {
    struct Case {
        const char* label;
        std::string cp932_in;
        std::string expected_ascii;
    };
    const Case cases[] = {
        {"corner_hollow_and_curly_double_quotes",
         std::string("\x81\x75\x81\x77\x81\x67Hi\x81\x68\x81\x78\x81\x76", 14),
         "\"\"\"Hi\"\"\""},
        {"curly_single_quotes",
         std::string("\x81\x65It\x81\x66s", 7),
         "'It's"},
        {"ellipsis_and_two_dot_leader",
         std::string("Heh\x81\x63Wait\x81\x64", 11),
         "Heh...Wait.."},
        {"horizontal_bar_emdash_and_hyphens",
         std::string("Wait\x81\x5cthat\x81\x7cnow\x81\x5dok", 19),
         "Wait--that-now-ok"},
        {"wave_dash_bang_question_comma_period_space",
         std::string("Ah\x81\x60\x81\x41really\x81\x48\x81\x49\x81\x40Yes\x81\x42", 23),
         "Ah~,really?! Yes."},
        {"unmapped_0x81_becomes_space_and_non81_kanji_with_ascii_trail_dropped",
         // 表 = 0x95 0x5C ('\'), Ａ = 0x82 0x60 ('`') -> dropped cleanly, zero trail leak!
         std::string("X\x81\x99Y\x95\x5c\x82\x60Z", 9),
         "X YZ"},
    };
    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(FlattenEnToAscii(tc.cp932_in), tc.expected_ascii);
    }
}

TEST(SegmentAndRenderPlanUt, BoundaryGateSpreadAutoFitPackAndHiddenSlashInvariants) {
    // Boundary gate: "あい" is in map, followed by mid-word "うえ。" where only "あいうえ。" is valid.
    TranslationMap boundary_map;
    boundary_map[WideToCp932(L"あい")] = "WRONG_PREFIX";
    boundary_map[WideToCp932(L"うえ。")] = "Tail.";
    // Leading unmatched 2-byte glyph "ん" skipped; "あい" rejected because "う" is neither
    // entry-start nor terminator; "うえ。" matches at end-of-message.
    const auto segs = SegmentMessage(WideToCp932(L"んあいうえ。"), boundary_map);
    ASSERT_EQ(segs.size(), 1u);
    EXPECT_EQ(segs[0].en, "Tail.");

    // SpreadEnAcrossSlots guards + exact/padded/truncated seams:
    std::vector<std::string> spread;
    SpreadEnAcrossSlots("abcd", 0, 4, spread);
    SpreadEnAcrossSlots("abcd", 2, 0, spread);
    EXPECT_TRUE(spread.empty());
    SpreadEnAcrossSlots("abcdef", 3, 4, spread);
    ASSERT_EQ(spread.size(), 3u);
    EXPECT_EQ(spread[0], "abcd");
    EXPECT_EQ(spread[1], "ef  ");
    EXPECT_EQ(spread[2], "    ");

    spread.clear();
    SpreadEnAcrossSlots("abcdefghijk", 2, 4, spread);
    ASSERT_EQ(spread.size(), 2u);
    EXPECT_EQ(spread[0], "abcd");
    EXPECT_EQ(spread[1], "efgh");

    // Speaker+quote pack break + hidden "／" segment + auto-fit [4..7] + overflow fallback:
    TranslationMap plan_map;
    const std::string hidden = WideToCp932(L"／制御。");
    const std::string spk = WideToCp932(L"大智");
    const std::string quote = WideToCp932(L"「あ。」");  // 4 slots -> 16 chars at cps=4
    plan_map[hidden] = "SHOULD_BE_HIDDEN";
    plan_map[spk] = "Daichi";
    plan_map[quote] = "\"123456789012345678\"";  // 20 chars -> needs cps=5 on 4 slots!

    EXPECT_TRUE(ComputePackPlan(spk + quote, plan_map, 0).empty());
    const auto packed = ComputePackPlan(spk + quote, plan_map, 5);
    ASSERT_EQ(packed.size(), 2u);
    EXPECT_EQ(packed[0].place_at, 0u);
    EXPECT_EQ(packed[1].place_at, 2u);  // breaks pack onto quote start slot 2!

    EXPECT_FALSE(DetectOverflows(spk + quote, plan_map, 4).empty());
    EXPECT_TRUE(DetectOverflows(spk + quote, plan_map, 5).empty());
    EXPECT_TRUE(DetectOverflows(spk + quote, plan_map, 0).empty());
    EXPECT_EQ(ComputeAutoFitCharsPerSlot(spk + quote, plan_map, 4, 7), 5);
    EXPECT_EQ(ComputeAutoFitCharsPerSlot(spk + quote, plan_map, 7, 4), 7);

    std::vector<std::string> chunks;
    BuildRenderPlan(hidden + spk + quote, plan_map, 0, chunks);
    EXPECT_TRUE(chunks.empty());

    const std::string combined = hidden + spk + quote;
    BuildRenderPlan(combined, plan_map, 5, chunks);
    ASSERT_EQ(chunks.size(), static_cast<std::size_t>(CountCp932Glyphs(combined)));
    // First 4 slots ("／制御。") must remain blank spaces!
    for (std::size_t i = 0; i < 4u; ++i) {
        EXPECT_EQ(chunks[i], "     ");
    }

    // Extreme overflow exceeding cps=7 triggers per-segment fallback while keeping slot count exact.
    plan_map[quote] = "\"This sentence is way over twenty-eight ASCII characters long!\"";
    EXPECT_EQ(ComputeAutoFitCharsPerSlot(spk + quote, plan_map, 4, 7), 7);
    BuildRenderPlan(spk + quote, plan_map, 7, chunks);
    EXPECT_EQ(chunks.size(), static_cast<std::size_t>(CountCp932Glyphs(spk + quote)));
}

TEST(ReconstructEnglishUt, SpeakerQuoteStandaloneNarrationWhitespaceCollapseAndUnmatchedKey) {
    TranslationMap map;
    const std::string spk_quote = WideToCp932(L"大智「噂―本当…？」");
    const std::string narr = WideToCp932(L"静かな朝。");
    const std::string slash_variant = WideToCp932(L"／愛");
    const std::string empty_ascii_jp = WideToCp932(L"空文字行。");
    map[spk_quote] = std::string("Daichi\x81\x75Wait\x81\x5c   really\x81\x63?\x81\x76", 28);
    map[narr] = "A   quiet  morning.";
    map[slash_variant] = "Ai";
    // Non-0x81 CP932 bytes flatten to empty ASCII -> postcondition requires valid == false:
    map[empty_ascii_jp] = std::string("\x95\x5c", 2);
    SplitSpeakerQuote(map);

    // 1. Speaker + quote (collapsing repeated spaces and mapping 0x815C/0x8163 punctuation):
    const EnglishLine dialog = ReconstructEnglish(spk_quote, map);
    EXPECT_TRUE(dialog.valid);
    EXPECT_EQ(dialog.speaker, "Daichi");
    EXPECT_EQ(dialog.body, "\"Wait-- really...?\"");
    EXPECT_EQ(dialog.speaker_slots, 2);

    // 2. Standalone speakerless narration (and `／`-prefixed variant from 02_build_tsv):
    const EnglishLine standalone = ReconstructEnglish(narr, map);
    EXPECT_TRUE(standalone.valid);
    EXPECT_TRUE(standalone.speaker.empty());
    EXPECT_EQ(standalone.speaker_slots, 0);
    EXPECT_EQ(standalone.body, "A quiet morning.");

    const EnglishLine slash_line = ReconstructEnglish(slash_variant, map);
    EXPECT_TRUE(slash_line.valid);
    EXPECT_TRUE(slash_line.speaker.empty());
    EXPECT_EQ(slash_line.speaker_slots, 0);
    EXPECT_EQ(slash_line.body, "Ai");

    // 3. Unmatched key and empty-flattened-ASCII value both report valid == false:
    const EnglishLine unmatched = ReconstructEnglish(WideToCp932(L"未登録の行。"), map);
    EXPECT_FALSE(unmatched.valid);
    EXPECT_TRUE(unmatched.speaker.empty());
    EXPECT_TRUE(unmatched.body.empty());
    EXPECT_EQ(unmatched.speaker_slots, 0);

    const EnglishLine empty_flat = ReconstructEnglish(empty_ascii_jp, map);
    EXPECT_FALSE(empty_flat.valid);
    EXPECT_TRUE(empty_flat.speaker.empty());
    EXPECT_TRUE(empty_flat.body.empty());
    EXPECT_EQ(empty_flat.speaker_slots, 0);
}

TEST(OverlayLayoutAndSessionUt, Calibrated1080pFontShrinkFileReloadAndFourPassSessionLifecycle) {
    EXPECT_EQ(Cp932ToWideString(""), L"");
    EXPECT_EQ(Cp932ToWideString(WideToCp932(L"大智―噂…")), L"大智―噂…");

    // Calibrated 1728x1080 HUD fractions per translator_logic.h contract:
    // X: [int(0.18*1728)=311, int(0.84*1728)=1451],
    // Speaker Y: [int(0.725*1080)=783, int(0.78*1080)=842],
    // Body Y: [842, int(0.97*1080)=1047], base_font_px = int(0.032*1080 + 0.5) = 35.
    const OverlayBoxMetrics m = ComputeOverlayBoxMetrics(1728, 1080);
    EXPECT_EQ(m.speaker_left, 311);
    EXPECT_EQ(m.speaker_right, 1451);
    EXPECT_EQ(m.speaker_top, 783);
    EXPECT_EQ(m.speaker_bottom, 842);
    EXPECT_EQ(m.body_left, 311);
    EXPECT_EQ(m.body_right, 1451);
    EXPECT_EQ(m.body_top, 842);
    EXPECT_EQ(m.body_bottom, 1047);
    EXPECT_EQ(m.base_font_px, 35);
    EXPECT_EQ(m.min_font_px, 12);

    const ScopedMemoryDc mem_dc;
    ASSERT_NE(mem_dc.get(), nullptr);
    OverlayFontBank bank;
    ASSERT_NE(bank.GetFont(35), nullptr);

    int short_h = 0;
    const int short_px = bank.FitBodyFontPx(
        mem_dc.get(), L"\"Alright, let's go.\"", 1728, 1080, &short_h);
    EXPECT_EQ(short_px, 35);
    EXPECT_GT(short_h, 0);
    EXPECT_LE(short_h, m.body_bottom - m.body_top);

    std::wstring dense_paragraph;
    for (int i = 0; i < 14; ++i) {
        dense_paragraph += L"Bright sunlight streams across the brand-new hardwood floor. ";
    }
    int long_h = 0;
    const int shrunk_px = bank.FitBodyFontPx(
        mem_dc.get(), dense_paragraph, 1728, 1080, &long_h);
    EXPECT_LT(shrunk_px, 35);
    EXPECT_GE(shrunk_px, 12);
    EXPECT_LE(long_h, m.body_bottom - m.body_top);

    OverlayFontBank moved_bank(std::move(bank));
    EXPECT_NE(moved_bank.GetFont(24), nullptr);
    OverlayFontBank assigned_bank;
    assigned_bank = std::move(moved_bank);
    EXPECT_NE(assigned_bank.GetFont(20), nullptr);
    assigned_bank.Clear();

    // Direct TranslationSession::LoadTsvFile disk load + missing-file strong rollback:
    const ScopedTempDir sandbox;
    const fs::path disk_tsv = sandbox.path() / "session_ut.tsv";
    const std::string disk_jp = WideToCp932(L"大智「行くぞ。」");
    const std::string disk_en = std::string("Daichi\x81\x75Let's go.\x81\x76", 19);
    WriteRawFile(disk_tsv, disk_jp + "\t" + disk_en + "\n");

    TranslationSession file_session;
    ASSERT_TRUE(file_session.LoadTsvFile(disk_tsv.u8string()));
    EXPECT_TRUE(file_session.IsLoaded());
    EXPECT_EQ(file_session.EntryCount(), 3u);
    const std::vector<char> disk_ops(static_cast<std::size_t>(CountCp932Glyphs(disk_jp)), 0x32);
    const GlyphDecision disk_hit = file_session.OnCp932Glyph(
        disk_jp.data(), disk_jp.size(), disk_ops.data(), disk_ops.size());
    EXPECT_TRUE(disk_hit.has_translation);
    EXPECT_EQ(disk_hit.speaker_en, "Daichi");
    EXPECT_EQ(disk_hit.body_en, "\"Let's go.\"");

    // Missing file path after valid load returns false and preserves loaded entries intact:
    EXPECT_FALSE(file_session.LoadTsvFile((sandbox.path() / "does_not_exist.tsv").u8string()));
    EXPECT_TRUE(file_session.IsLoaded());
    EXPECT_EQ(file_session.EntryCount(), 3u);
    file_session.ResetTurnState();
    const GlyphDecision preserved_hit = file_session.OnCp932Glyph(
        disk_jp.data(), disk_jp.size(), disk_ops.data(), disk_ops.size());
    EXPECT_TRUE(preserved_hit.has_translation);
    EXPECT_EQ(preserved_hit.speaker_en, "Daichi");
    EXPECT_EQ(preserved_hit.body_en, "\"Let's go.\"");

    // TranslationSession 4-pass glyph progression + out-of-range blanking + move ctor/assign + clear:
    TranslationSession session(4, 4, 7);
    EXPECT_FALSE(session.IsLoaded());
    const std::string jp = WideToCp932(L"大智「噂―本当…？」");
    const std::string en = std::string("Daichi\x81\x75Wait\x81\x5creally\x81\x63?\x81\x76", 25);
    const std::string tsv = jp + "\t" + en + "\n";
    ASSERT_TRUE(session.LoadTsvBuffer(tsv.data(), tsv.size()));
    EXPECT_TRUE(session.IsLoaded());
    EXPECT_EQ(session.EntryCount(), 3u);  // combined + split speaker + split quote

    // Failed buffer load leaves session loaded and intact:
    EXPECT_FALSE(session.LoadTsvBuffer("bad\t(garbled data)\n", 19u));
    EXPECT_TRUE(session.IsLoaded());

    const int glyphs = CountCp932Glyphs(jp);
    std::vector<char> ops(static_cast<std::size_t>(glyphs), 0x32);
    for (int pass = 0; pass < glyphs * 4; ++pass) {
        const GlyphDecision d = session.OnCp932Glyph(
            jp.data(), jp.size(), ops.data(), ops.size());
        EXPECT_EQ(d.is_new_message, pass == 0);
        EXPECT_TRUE(d.has_translation);
        EXPECT_EQ(d.slot_index, pass / 4);
        EXPECT_EQ(d.total_slots, glyphs);
        EXPECT_GT(d.blank_width, 0u);
        if (pass == 0) {
            EXPECT_EQ(d.speaker_en, "Daichi");
            EXPECT_EQ(d.body_en, "\"Wait--really...?\"");
        }
    }
    // Extra call past `glyphs * 4` hits out-of-range blanking (width == 2):
    const GlyphDecision oor = session.OnCp932Glyph(
        jp.data(), jp.size(), ops.data(), ops.size());
    EXPECT_EQ(oor.slot_index, glyphs);
    EXPECT_EQ(oor.blank_width, 2u);
    EXPECT_EQ(session.GetStats().out_of_range_glyphs, 1);

    session.ResetTurnState();
    const GlyphDecision replay = session.OnCp932Glyph(
        jp.data(), jp.size(), ops.data(), ops.size());
    EXPECT_TRUE(replay.is_new_message);

    TranslationSession moved_session(std::move(session));
    EXPECT_TRUE(moved_session.IsLoaded());
    TranslationSession assigned_session;
    assigned_session = std::move(moved_session);
    EXPECT_TRUE(assigned_session.IsLoaded());
    EXPECT_EQ(assigned_session.EntryCount(), 3u);
    assigned_session.Clear();
    EXPECT_FALSE(assigned_session.IsLoaded());
    EXPECT_EQ(assigned_session.EntryCount(), 0u);
}
