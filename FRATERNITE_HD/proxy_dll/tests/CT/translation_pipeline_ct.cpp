// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Hermetic component tests for FRATERNITE_HD's runtime proxy translation
// pipeline (`LoadTsvFile` -> `SplitSpeakerQuote` -> `ReconstructJpFromBuffers`
// -> `ReconstructEnglish` -> `BuildRenderPlan` -> `ComputeAutoFitCharsPerSlot`).
// Also validates the staged `GAME_TSV_PATH` table whenever present on disk.
#include "translator_logic.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

using translator_logic::BuildRenderPlan;
using translator_logic::ComputeAutoFitCharsPerSlot;
using translator_logic::CountCp932Glyphs;
using translator_logic::EnglishLine;
using translator_logic::LoadTsvFile;
using translator_logic::ParseTsvBuffer;
using translator_logic::ReconstructEnglish;
using translator_logic::ReconstructJpFromBuffers;
using translator_logic::SplitSpeakerQuote;
using translator_logic::TranslationMap;

#ifndef GAME_TSV_PATH
#define GAME_TSV_PATH ""
#endif

namespace {

namespace fs = std::filesystem;

constexpr unsigned int kCp932 = 932u;
constexpr std::size_t kMinExpectedTsvEntries = 10u;
constexpr unsigned char kOpDoubleByteText = 0x32u;
constexpr int kDefaultCharsPerSlot = 2;
constexpr int kMinAutoFitCps = 2;
constexpr int kMaxAutoFitCps = 6;

class ScopedTempDir {
public:
    ScopedTempDir() {
        static std::atomic<unsigned int> seq{0u};
        dir_ = fs::temp_directory_path() /
               fs::u8path("frat_ct_日本語_" + std::to_string(++seq));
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

std::string ToCp932(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    BOOL used_default = FALSE;
    const int n = WideCharToMultiByte(
        kCp932, WC_NO_BEST_FIT_CHARS, wide.data(),
        static_cast<int>(wide.size()), nullptr, 0, nullptr, &used_default);
    if (n <= 0 || used_default) {
        throw std::runtime_error("CP932 encode failed");
    }
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(
        kCp932, WC_NO_BEST_FIT_CHARS, wide.data(),
        static_cast<int>(wide.size()), out.data(), n, nullptr, &used_default);
    return out;
}

bool TryLoadStagedTsv(TranslationMap& out) {
#ifdef _WIN32
    const char* narrow = GAME_TSV_PATH;
    if (narrow == nullptr || *narrow == '\0') {
        return false;
    }
    std::error_code ec;
    if (!fs::is_regular_file(fs::u8path(narrow), ec)) {
        return false;
    }
    return LoadTsvFile(narrow, out);
#else
    (void)out;
    return false;
#endif
}

std::string BuildSyntheticCp932Tsv() {
    struct Row {
        std::wstring_view jp;
        std::wstring_view en;
    };
    constexpr Row kRows[] = {
        {L"大智「よし、行こう。」", L"Daichi「Alright, let's go.」"},
        {L"美桜「おはようございます。」", L"Mio「Good morning.」"},
        {L"愛「お兄ちゃん、待って！」", L"Ai「Wait up!」"},
        {L"紗英子「静かにしなさい。」", L"Saeko「Be quiet.」"},
        {L"園田Ｈ「ふふっ……」", L"Sonoda (H)「Heh...」"},
        {L"芽生「こんにちは。」", L"Mei「Hello.」"},
        {L"心音「どうしたの？」", L"Kokone「What's wrong?」"},
        {L"瑛「問題ない。」", L"Akira「No problem.」"},
        {L"円夏「また明日ね。」", L"Madoka「See you tomorrow.」"},
        {L"静かな放課後の教室だった。", L"It was a quiet classroom after school."},
        {L"雨が窓を叩いていた。", L"Rain was tapping against the window."},
        {L"愛", L"Love"},
        // Corrupt / garbled row must be filtered out by ParseTsvBuffer:
        {L"壊れた行", L"(garbled data)"},
    };
    std::string blob;
    for (const auto& r : kRows) {
        blob += ToCp932(r.jp) + "\t" + ToCp932(r.en) + "\n";
    }
    return blob;
}

}  // namespace

class TranslationPipelineTest : public ::testing::Test {
protected:
    ScopedTempDir sandbox;
    TranslationMap map;
    fs::path tsv_path;

    void SetUp() override {
        tsv_path = sandbox.path() / fs::u8path("translation_table.tsv");
        const std::string payload = BuildSyntheticCp932Tsv();
        {
            std::ofstream out(tsv_path, std::ios::binary);
            ASSERT_TRUE(static_cast<bool>(out));
            out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        }
        ASSERT_TRUE(LoadTsvFile(tsv_path.u8string(), map));
        SplitSpeakerQuote(map);
    }
};

TEST_F(TranslationPipelineTest, HasReasonableSizeAndDropsGarbledRows) {
    EXPECT_GT(map.size(), kMinExpectedTsvEntries);
    EXPECT_EQ(map.count(ToCp932(L"壊れた行")), 0u);
    // Prose homograph "愛" -> "Love" is preserved distinct from speaker prefix "愛" -> "Ai"!
    ASSERT_EQ(map.count(ToCp932(L"愛")), 1u);
    EXPECT_EQ(map.at(ToCp932(L"愛")), "Love");
    // SplitSpeakerQuote splits quote body into standalone lookup while keeping prose "愛" = "Love".
    ASSERT_EQ(map.count(ToCp932(L"「お兄ちゃん、待って！」")), 1u);
    EXPECT_EQ(map.at(ToCp932(L"「お兄ちゃん、待って！」")), ToCp932(L"「Wait up!」"));

    TranslationMap staged;
    if (TryLoadStagedTsv(staged)) {
        EXPECT_GT(staged.size(), kMinExpectedTsvEntries);
    }
}

TEST_F(TranslationPipelineTest, EveryValueIsNullFreeAndReconstructsFromOpcodeBuffers) {
    for (const auto& kv : map) {
        EXPECT_EQ(kv.second.find('\0'), std::string::npos);
    }

    // Reconstruct CP932 Japanese from YU-RIS buf38/buf3c opcode streams and run
    // full runtime lookup + render-plan generation.
    const std::string target_jp = ToCp932(L"大智「よし、行こう。」");
    const int glyph_count = CountCp932Glyphs(target_jp);
    ASSERT_EQ(target_jp.size(), static_cast<std::size_t>(glyph_count) * 2u);
    std::vector<char> buf3c(static_cast<std::size_t>(glyph_count),
                            static_cast<char>(kOpDoubleByteText));

    const std::string reconstructed_jp = ReconstructJpFromBuffers(
        target_jp.data(), target_jp.size(), buf3c.data(), buf3c.size(), glyph_count);
    EXPECT_EQ(reconstructed_jp, target_jp);

    const EnglishLine line = ReconstructEnglish(reconstructed_jp, map);
    ASSERT_TRUE(line.valid);
    EXPECT_EQ(line.speaker, "Daichi");
    EXPECT_NE(line.body.find("Alright, let's go."), std::string::npos);

    const int cps = ComputeAutoFitCharsPerSlot(
        reconstructed_jp, map, kMinAutoFitCps, kMaxAutoFitCps);
    EXPECT_GE(cps, kMinAutoFitCps);
    std::vector<std::string> chunks;
    BuildRenderPlan(reconstructed_jp, map, kDefaultCharsPerSlot, chunks);
    EXPECT_EQ(chunks.size(), static_cast<std::size_t>(glyph_count));
}

TEST_F(TranslationPipelineTest, NoEmptyKeysOrValuesAndIdempotentReload) {
    for (const auto& kv : map) {
        EXPECT_FALSE(kv.first.empty());
        EXPECT_FALSE(kv.second.empty());
    }

    // Reloading into a second map yields identical key-value contents.
    TranslationMap reloaded;
    ASSERT_TRUE(LoadTsvFile(tsv_path.u8string(), reloaded));
    SplitSpeakerQuote(reloaded);
    EXPECT_EQ(reloaded, map);
}
