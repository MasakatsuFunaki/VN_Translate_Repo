// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// UT — TSV unescaping, buffer parsing, and UTF-8 path file loading contracts.
#include "translator_logic.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

namespace {

using translator_logic::LoadTsvFile;
using translator_logic::ParseTsvBuffer;
using translator_logic::TranslationMap;
using translator_logic::UnescapeInPlace;

namespace fs = std::filesystem;

class ScopedTempDir {
public:
    explicit ScopedTempDir(const char* utf8_prefix) {
        static std::atomic<std::uint32_t> counter{0};
        const auto tick = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const std::string name = std::string(utf8_prefix) +
                                 std::to_string(tick) + "_" +
                                 std::to_string(++counter);
        dir_ = fs::temp_directory_path() / fs::u8path(name);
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

    const fs::path& path() const noexcept { return dir_; }

private:
    fs::path dir_;
};

}  // namespace

TEST(TsvParser, UnescapeInPlaceDecodesAllEscapeSeams) {
    struct Case {
        const char* label;
        std::string_view input;
        std::string_view expected;
    };
    constexpr Case kCases[] = {
        {"empty", "", ""},
        {"plain_ascii", "plain ascii", "plain ascii"},
        {"all_four_escapes", "a\\nb\\tc\\\\d\\re", "a\nb\tc\\d\re"},
        {"escaped_backslash_before_n", "\\\\n", "\\n"},
        {"unknown_escape_preserved", "a\\qb", "a\\qb"},
        {"trailing_backslash_preserved", "trailing\\", "trailing\\"},
        {"embedded_nul_preserved",
         std::string_view("a\0\\nb", 5u),
         std::string_view("a\0\nb", 4u)},
    };
    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        std::string value(tc.input.data(), tc.input.size());
        UnescapeInPlace(value);
        EXPECT_EQ(value, tc.expected);
    }
}

TEST(TsvParser, ParseTsvBufferHandlesDelimitersLineEndingsAndCp932Keys) {
    TranslationMap empty_map;
    EXPECT_EQ(ParseTsvBuffer("", 0u, empty_map), 0);
    EXPECT_TRUE(empty_map.empty());

    TranslationMap map{{"preexisting", "kept"}};
    const std::string tsv =
        "hello\tHello\n"
        "crlf_k\tcrlf_v\r\n"
        "a\\nb\tA\\nB\n"
        "extra_tab\tv1\tv2\n"
        "no-tab\n"
        "empty-en\t\n"
        "\tempty-jp\n"
        "\n"
        "あ\thello\n"
        "eof_k\teof_v";

    const int added = ParseTsvBuffer(tsv.data(), tsv.size(), map);
    EXPECT_EQ(added, 6);
    EXPECT_EQ(map.size(), 7u);
    EXPECT_EQ(map.at("preexisting"), "kept");
    EXPECT_EQ(map.at("hello"), "Hello");
    EXPECT_EQ(map.at("crlf_k"), "crlf_v");
    EXPECT_EQ(map.at("a\nb"), "A\nB");
    EXPECT_EQ(map.at("extra_tab"), "v1\tv2");
    EXPECT_EQ(map.at("eof_k"), "eof_v");

#ifdef _WIN32
    // Canonical CP932 bytes for 'あ' (U+3042) are 0x82 0xA0.
    ASSERT_EQ(map.count("\x82\xA0"), 1u);
    EXPECT_EQ(map.at("\x82\xA0"), "hello");
#else
    ASSERT_EQ(map.count("あ"), 1u);
    EXPECT_EQ(map.at("あ"), "hello");
#endif
}

TEST(TsvParser, LoadTsvFileReadsUtf8PathAndRejectsMissingOrEmptyFiles) {
    ScopedTempDir scratch("crc_tsv_日本語_");

    TranslationMap untouched{{"sentinel", "keep"}};
    EXPECT_FALSE(LoadTsvFile("", untouched));
    EXPECT_FALSE(LoadTsvFile((scratch.path() / "missing.tsv").u8string(), untouched));
    EXPECT_EQ(untouched.size(), 1u);

    const fs::path empty_tsv = scratch.path() / "empty.tsv";
    {
        std::ofstream out(empty_tsv, std::ios::binary);
        out << "malformed-line-without-tab\n";
    }
    EXPECT_FALSE(LoadTsvFile(empty_tsv.u8string(), untouched));
    EXPECT_EQ(untouched.size(), 1u);

    const fs::path valid_tsv = scratch.path() / "translations.tsv";
    {
        std::ofstream out(valid_tsv, std::ios::binary);
        out << "「あ」\t\"Ah.\"\n"
            << "※あ\tNote\r\n";
    }
    TranslationMap loaded;
    ASSERT_TRUE(LoadTsvFile(valid_tsv.u8string(), loaded));
    ASSERT_EQ(loaded.size(), 2u);
#ifdef _WIN32
    // Canonical CP932: 「=81 75, あ=82 A0, 」=81 76, ※=81 A6.
    ASSERT_EQ(loaded.count("\x81\x75\x82\xA0\x81\x76"), 1u);
    EXPECT_EQ(loaded.at("\x81\x75\x82\xA0\x81\x76"), "\"Ah.\"");
    ASSERT_EQ(loaded.count("\x81\xA6\x82\xA0"), 1u);
    EXPECT_EQ(loaded.at("\x81\xA6\x82\xA0"), "Note");
#else
    EXPECT_EQ(loaded.at("「あ」"), "\"Ah.\"");
    EXPECT_EQ(loaded.at("※あ"), "Note");
#endif
}
