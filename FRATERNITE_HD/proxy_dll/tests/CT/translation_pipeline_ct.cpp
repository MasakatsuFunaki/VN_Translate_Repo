// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room component tests for FRATERNITE_HD's runtime translation subsystem,
// driven strictly through public facades TranslationSession and OverlayFontBank:
//   1. Sparse [Miss, Hit (0x815C em-dash + 0x8163 ellipsis + mixed 0x31/0x32/control
//      opcodes across 4 passes/glyph), Hit (homograph speaker/quote + multi-segment),
//      Upper-tail long English turn triggering cps auto-fit, Miss].
//   2. {A, B} -> {A} shrinking-set reload + failed reload rollback on the SAME
//      TranslationSession instance.
//   3. 100%-dataset structural + 1728x1080 Win32 GDI physical-fit sweep across
//      all ~61,797 rows of the built GAME_TSV_PATH (translation_table.tsv).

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
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef GAME_TSV_PATH
#define GAME_TSV_PATH ""
#endif

namespace {

namespace fs = std::filesystem;
using translator_logic::GlyphDecision;
using translator_logic::OverlayFontBank;
using translator_logic::SessionStats;
using translator_logic::TranslationSession;

constexpr UINT        kCp932                          = 932u;
constexpr int         kNativeClientW                  = 1728;
constexpr int         kNativeClientH                  = 1080;
constexpr int         kCalibrated1080pBodyBoxHeightPx = 205;
constexpr int         kCalibrated1080pBaseFontPx      = 35;
constexpr std::size_t kMinStagedTableEntries          = 50000u;

class ScopedTempDir {
public:
    ScopedTempDir() {
        static std::atomic<unsigned int> seq{0u};
        dir_ = fs::temp_directory_path() /
               fs::u8path("frat_ct_日本語_" + std::to_string(GetCurrentProcessId()) +
                          "_" + std::to_string(++seq));
        std::error_code ec;
        fs::remove_all(dir_, ec);
        fs::create_directories(dir_, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const fs::path& path() const noexcept { return dir_; }

private:
    fs::path dir_;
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

std::string ToCp932(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    BOOL used_default = FALSE;
    const int n = WideCharToMultiByte(
        kCp932, WC_NO_BEST_FIT_CHARS, wide.data(),
        static_cast<int>(wide.size()), nullptr, 0, nullptr, &used_default);
    if (n <= 0 || used_default) {
        throw std::runtime_error("CP932 encode failed in CT");
    }
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(
        kCp932, WC_NO_BEST_FIT_CHARS, wide.data(),
        static_cast<int>(wide.size()), out.data(), n, nullptr, &used_default);
    return out;
}

std::wstring FromCp932ForOracle(std::string_view cp932) {
    if (cp932.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(
        kCp932, 0, cp932.data(), static_cast<int>(cp932.size()), nullptr, 0);
    if (n <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(
        kCp932, 0, cp932.data(), static_cast<int>(cp932.size()), wide.data(), n);
    return wide;
}

constexpr bool IsOracleCp932LeadByte(unsigned char b) noexcept {
    return (b >= 0x81u && b <= 0x9Fu) || (b >= 0xE0u && b <= 0xFCu);
}

// Independent test-local CP932-aware TSV column unescaper for the CT oracle
// (never calls internal translator_logic::UnescapeInPlace).
std::string UnescapeTsvFieldForOracle(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0u; i < raw.size(); ++i) {
        const auto b = static_cast<unsigned char>(raw[i]);
        if (IsOracleCp932LeadByte(b) && i + 1u < raw.size()) {
            out.push_back(raw[i]);
            out.push_back(raw[i + 1u]);
            ++i;
            continue;
        }
        if (raw[i] == '\\' && i + 1u < raw.size()) {
            switch (raw[i + 1u]) {
                case 'r':  out.push_back('\r'); ++i; continue;
                case 'n':  out.push_back('\n'); ++i; continue;
                case 't':  out.push_back('\t'); ++i; continue;
                case '\\': out.push_back('\\'); ++i; continue;
                default: break;
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

// Encodes an arbitrary raw CP932 string into authentic YU-RIS buf38 + buf3c
// opcode streams (0x31 for 1-byte ASCII, 0x32 for 2-byte CP932), optionally
// interleaving non-text control opcodes (0x07) into buf3c.
void BuildYurisOpcodeStream(std::string_view raw_cp932,
                            bool interleave_controls,
                            std::string& out_buf38,
                            std::vector<char>& out_buf3c,
                            int& out_cp932_glyphs) {
    out_buf38.clear();
    out_buf3c.clear();
    out_cp932_glyphs = 0;
    for (std::size_t i = 0; i < raw_cp932.size();) {
        if (interleave_controls && (i % 4u == 0u)) {
            out_buf3c.push_back(0x07);
        }
        const auto lead = static_cast<unsigned char>(raw_cp932[i]);
        if (IsOracleCp932LeadByte(lead) && i + 1u < raw_cp932.size()) {
            out_buf38.push_back(raw_cp932[i]);
            out_buf38.push_back(raw_cp932[i + 1u]);
            out_buf3c.push_back(0x32);
            ++out_cp932_glyphs;
            i += 2u;
        } else {
            out_buf38.push_back(raw_cp932[i]);
            out_buf3c.push_back(0x31);
            ++i;
        }
    }
}

void WriteFileBinary(const fs::path& p, std::string_view data) {
    std::ofstream out(p, std::ios::binary);
    ASSERT_TRUE(static_cast<bool>(out));
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    ASSERT_TRUE(static_cast<bool>(out));
}

std::string ReadFileBinary(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

}  // namespace

TEST(TranslationPipelineCt, SparseMissHitHomographAndAutoFitTurnsThroughSessionFacade) {
    const ScopedTempDir sandbox;
    const fs::path tsv_path = sandbox.path() / fs::u8path("translation_table.tsv");

    // Realistic CP932 table with 0x5C-trail kanji, 0x815C em-dash before t/n/r,
    // 0x8163 ellipsis, curly quotes, homograph "愛" ("Love" vs speaker "Ai"),
    // poison "(garbled data)" row, and a dense English sentence requiring cps > 4.
    std::string tsv_blob;
    const auto add_row = [&](std::wstring_view jp, std::string_view en_cp932) {
        tsv_blob += ToCp932(jp);
        tsv_blob.push_back('\t');
        tsv_blob.append(en_cp932.data(), en_cp932.size());
        tsv_blob.push_back('\n');
    };
    add_row(L"大智「噂の表―構わない…？」",
            std::string("Daichi\x81\x75Wait\x81\x5cthat\x81\x5cno\x81\x5cright\x81\x63?\x81\x76", 34));
    add_row(L"愛「お兄ちゃん、待って！」",
            std::string("Ai\x81\x75\x81\x67Wait up!\x81\x68\x81\x76", 18));
    add_row(L"愛", "Love");
    add_row(L"静かな朝。", "A quiet morning.");
    // 6-slot JP line ("短い台詞だ。") with 34-char English -> overflows cps=4 (24) and cps=5 (30), fits cps=6 (36)!
    add_row(L"短い台詞だ。", "Thirty-four ASCII characters here!");
    add_row(L"壊れた行", "(garbled data)");

    WriteFileBinary(tsv_path, tsv_blob);

    TranslationSession session;
    ASSERT_TRUE(session.LoadTsvFile(tsv_path.u8string()));

    auto run_turn = [&](std::string_view raw_jp, bool with_controls) -> GlyphDecision {
        std::string b38;
        std::vector<char> b3c;
        int glyphs = 0;
        BuildYurisOpcodeStream(raw_jp, with_controls, b38, b3c, glyphs);
        GlyphDecision first{};
        for (int pass = 0; pass < glyphs * TranslationSession::kDefaultPassesPerGlyph; ++pass) {
            const GlyphDecision dec = session.OnCp932Glyph(
                b38.data(), b38.size(), b3c.data(), b3c.size());
            EXPECT_EQ(dec.is_new_message, pass == 0);
            EXPECT_EQ(dec.slot_index, pass / TranslationSession::kDefaultPassesPerGlyph);
            if (pass == 0) {
                first = dec;
            }
        }
        return first;
    };

    // Turn 0 (Miss): poison row "(garbled data)" was dropped at load, so it misses cleanly.
    const GlyphDecision turn0 = run_turn(ToCp932(L"壊れた行"), false);
    EXPECT_FALSE(turn0.has_translation);
    EXPECT_EQ(turn0.blank_width, 0u);
    EXPECT_EQ(turn0.speaker_en, "");
    EXPECT_EQ(turn0.body_en, "");

    // Turn 1 (Hit with mixed leading ASCII ' ' + control opcodes + 0x815C em-dash + 0x8163 ellipsis).
    const GlyphDecision turn1 = run_turn(" " + ToCp932(L"大智「噂の表―構わない…？」"), true);
    ASSERT_TRUE(turn1.has_translation);
    EXPECT_EQ(turn1.speaker_en, "Daichi");
    EXPECT_EQ(turn1.speaker_slots, 2);
    EXPECT_EQ(turn1.body_en, "\"Wait--that--no--right...?\"");
    EXPECT_EQ(turn1.total_slots, 14);
    EXPECT_EQ(turn1.plan_chunks.size(), 14u);
    EXPECT_EQ(turn1.blank_width, static_cast<std::size_t>(turn1.chars_per_slot));

    // Turn 2a (Hit — standalone homograph "愛" must resolve to prose "Love", NOT speaker "Ai"!).
    const GlyphDecision turn2a = run_turn(ToCp932(L"愛"), false);
    ASSERT_TRUE(turn2a.has_translation);
    EXPECT_EQ(turn2a.speaker_en, "");
    EXPECT_EQ(turn2a.body_en, "Love");

    // Turn 2b (Hit — speaker+quote "愛「お兄ちゃん、待って！」" + trailing narration segment).
    const GlyphDecision turn2b = run_turn(
        ToCp932(L"愛「お兄ちゃん、待って！」静かな朝。"), true);
    ASSERT_TRUE(turn2b.has_translation);
    EXPECT_EQ(turn2b.speaker_en, "Ai");
    EXPECT_EQ(turn2b.speaker_slots, 1);
    EXPECT_EQ(turn2b.body_en, "\"\"Wait up!\"\" A quiet morning.");

    // Turn 3 (Upper-tail density Hit — 34-char EN on 6 JP slots narrows cps from 4 -> 6).
    const GlyphDecision turn3 = run_turn(ToCp932(L"短い台詞だ。"), false);
    ASSERT_TRUE(turn3.has_translation);
    EXPECT_EQ(turn3.chars_per_slot, 6);
    EXPECT_EQ(turn3.body_en, "Thirty-four ASCII characters here!");
    ASSERT_EQ(turn3.plan_chunks.size(), 6u);
    EXPECT_EQ(turn3.plan_chunks[0], "Thirty");
    EXPECT_EQ(turn3.plan_chunks[5], "ere!  ");

    // Turn 4 (Trailing Miss — zero speaker/body bleed from Turn 3).
    const GlyphDecision turn4 = run_turn(ToCp932(L"未登録の最終行。"), false);
    EXPECT_FALSE(turn4.has_translation);
    EXPECT_EQ(turn4.blank_width, 0u);
    EXPECT_EQ(turn4.speaker_en, "");
    EXPECT_EQ(turn4.body_en, "");

    const SessionStats stats = session.GetStats();
    EXPECT_EQ(stats.plan_builds, 4);
    EXPECT_EQ(stats.plan_misses, 2);
    EXPECT_EQ(stats.out_of_range_glyphs, 0);
}

TEST(TranslationPipelineCt, ShrinkingSetReloadAndFailedReloadRollbackOnSameSessionInstance) {
    const ScopedTempDir sandbox;
    const fs::path tsv_path = sandbox.path() / "live.tsv";
    const fs::path bad_path = sandbox.path() / "corrupt.tsv";

    const std::string jp_a = ToCp932(L"静かな朝。");
    const std::string jp_b = ToCp932(L"雨が降る。");
    WriteFileBinary(tsv_path, jp_a + "\tA quiet morning.\n" + jp_b + "\tRain falls.\n");
    WriteFileBinary(bad_path, jp_a + "\t(garbled data)\n");

    TranslationSession session;
    ASSERT_TRUE(session.LoadTsvFile(tsv_path.u8string()));

    std::string b38_a, b38_b;
    std::vector<char> b3c_a, b3c_b;
    int glyphs_a = 0, glyphs_b = 0;
    BuildYurisOpcodeStream(jp_a, false, b38_a, b3c_a, glyphs_a);
    BuildYurisOpcodeStream(jp_b, false, b38_b, b3c_b, glyphs_b);

    EXPECT_EQ(session.OnCp932Glyph(b38_a.data(), b38_a.size(), b3c_a.data(), b3c_a.size()).body_en,
              "A quiet morning.");
    EXPECT_EQ(session.OnCp932Glyph(b38_b.data(), b38_b.size(), b3c_b.data(), b3c_b.size()).body_en,
              "Rain falls.");

    // Shrinking-set reload ({A, B} -> {A}) on the SAME session instance must drop B!
    WriteFileBinary(tsv_path, jp_a + "\tUpdated morning.\n");
    ASSERT_TRUE(session.LoadTsvFile(tsv_path.u8string()));

    const GlyphDecision after_a =
        session.OnCp932Glyph(b38_a.data(), b38_a.size(), b3c_a.data(), b3c_a.size());
    EXPECT_TRUE(after_a.has_translation);
    EXPECT_EQ(after_a.body_en, "Updated morning.");

    const GlyphDecision after_b =
        session.OnCp932Glyph(b38_b.data(), b38_b.size(), b3c_b.data(), b3c_b.size());
    EXPECT_FALSE(after_b.has_translation);
    EXPECT_EQ(after_b.blank_width, 0u);

    // Failed reload from missing or poison-only file preserves {A} untouched.
    EXPECT_FALSE(session.LoadTsvFile((sandbox.path() / "nonexistent.tsv").u8string()));
    EXPECT_FALSE(session.LoadTsvFile(bad_path.u8string()));
    session.ResetTurnState();
    EXPECT_EQ(session.OnCp932Glyph(b38_a.data(), b38_a.size(), b3c_a.data(), b3c_a.size()).body_en,
              "Updated morning.");
}

TEST(TranslationPipelineCt, FullStagedTranslationTable60kSweepAnd1080pOverlayPhysicalFit) {
    ASSERT_STRNE(GAME_TSV_PATH, "") << "GAME_TSV_PATH must be defined by CMake";
    const fs::path staged_tsv = fs::u8path(GAME_TSV_PATH);
    ASSERT_TRUE(fs::is_regular_file(staged_tsv))
        << "Missing built runtime translation_table.tsv: " << staged_tsv;

    TranslationSession session;
    ASSERT_TRUE(session.LoadTsvFile(staged_tsv.u8string()));
    ASSERT_GT(session.EntryCount(), kMinStagedTableEntries);

    const std::string raw_tsv = ReadFileBinary(staged_tsv);
    ASSERT_FALSE(raw_tsv.empty());

    const ScopedMemoryDc mem_dc;
    ASSERT_NE(mem_dc.get(), nullptr);
    OverlayFontBank font_bank;
    const int max_allowed_body_h = kCalibrated1080pBodyBoxHeightPx;

    std::size_t valid_rows = 0u;
    std::size_t poison_rows = 0u;
    std::size_t shrunk_rows = 0u;
    int min_fitted_px = kCalibrated1080pBaseFontPx;
    int max_measured_h = 0;
    std::unordered_map<std::string, std::pair<int, int>> fit_memo;

    std::size_t pos = 0u;
    while (pos < raw_tsv.size()) {
        const std::size_t line_start = pos;
        while (pos < raw_tsv.size() && raw_tsv[pos] != '\n' && raw_tsv[pos] != '\r') {
            ++pos;
        }
        const std::size_t line_end = pos;
        while (pos < raw_tsv.size() && (raw_tsv[pos] == '\r' || raw_tsv[pos] == '\n')) {
            ++pos;
        }
        if (line_start == line_end) {
            continue;
        }
        const std::size_t tab = raw_tsv.find('\t', line_start);
        ASSERT_NE(tab, std::string::npos);
        ASSERT_LT(tab, line_end);

        const std::string jp_col = UnescapeTsvFieldForOracle(
            std::string_view(raw_tsv.data() + line_start, tab - line_start));
        const std::string en_col = UnescapeTsvFieldForOracle(
            std::string_view(raw_tsv.data() + tab + 1u, line_end - (tab + 1u)));
        ASSERT_FALSE(jp_col.empty());

        std::string b38;
        std::vector<char> b3c;
        int glyphs = 0;
        BuildYurisOpcodeStream(jp_col, false, b38, b3c, glyphs);

        session.ResetTurnState();
        const GlyphDecision dec = session.OnCp932Glyph(
            b38.data(), b38.size(), b3c.data(), b3c.size());

        if (en_col == "(garbled data)") {
            EXPECT_NE(dec.body_en, "(garbled data)");
            ++poison_rows;
            continue;
        }

        const std::size_t row_idx = valid_rows + poison_rows;
        ASSERT_TRUE(dec.has_translation)
            << "Valid row #" << row_idx << " missed TranslationSession (en=" << en_col << ")";
        ASSERT_FALSE(dec.body_en.empty())
            << "Valid row #" << row_idx << " produced empty body_en (en=" << en_col << ")";

        for (unsigned char ch : dec.speaker_en) {
            ASSERT_NE(ch, 0x81u) << "Leaked raw 0x81 in speaker_en at row #" << row_idx;
        }
        for (unsigned char ch : dec.body_en) {
            ASSERT_NE(ch, 0x81u) << "Leaked raw 0x81 in body_en at row #" << row_idx;
        }

        int fitted_px = 0;
        int measured_h = 0;
        if (const auto it = fit_memo.find(dec.body_en); it != fit_memo.end()) {
            fitted_px = it->second.first;
            measured_h = it->second.second;
        } else {
            const std::wstring body_wide = FromCp932ForOracle(dec.body_en);
            ASSERT_FALSE(body_wide.empty());
            fitted_px = font_bank.FitBodyFontPx(
                mem_dc.get(), body_wide, kNativeClientW, kNativeClientH, &measured_h);
            fit_memo.emplace(dec.body_en, std::pair{fitted_px, measured_h});
        }
        ASSERT_LE(measured_h, max_allowed_body_h)
            << "Row #" << row_idx << " overflowed 1728x1080 box (" << measured_h
            << " > " << max_allowed_body_h << " px) at font=" << fitted_px
            << "px: " << dec.body_en;
        if (fitted_px < kCalibrated1080pBaseFontPx) {
            ++shrunk_rows;
        }
        if (fitted_px < min_fitted_px) {
            min_fitted_px = fitted_px;
        }
        if (measured_h > max_measured_h) {
            max_measured_h = measured_h;
        }
        ++valid_rows;
    }

    EXPECT_GT(valid_rows, kMinStagedTableEntries);
    EXPECT_GT(poison_rows, 0u);
    EXPECT_LE(max_measured_h, max_allowed_body_h);
    EXPECT_GE(min_fitted_px, OverlayFontBank::kMinFontPx);
}
