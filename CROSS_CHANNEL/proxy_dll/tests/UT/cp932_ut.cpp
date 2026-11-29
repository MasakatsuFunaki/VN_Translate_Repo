// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// UT — CP932 lead-byte predicates and UTF-8 <-> CP932 codec contracts.
#include "translator_logic.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace {

using translator_logic::Cp932ToUtf8;
using translator_logic::HasJPLeadByte;
using translator_logic::IsCp932LeadByte;
using translator_logic::Utf8ToCp932;

}  // namespace

TEST(Cp932, LeadByteClassifiesAllRangeSeams) {
    struct Case {
        unsigned char byte;
        bool expected;
    };
    constexpr Case kCases[] = {
        {0x00u, false},
        {0x7Fu, false},
        {0x80u, false},
        {0x81u, true},
        {0x9Fu, true},
        {0xA0u, false},
        {0xDFu, false},
        {0xE0u, true},
        {0xFCu, true},
        {0xFDu, false},
        {0xFFu, false},
    };
    for (const auto& tc : kCases) {
        SCOPED_TRACE(static_cast<unsigned int>(tc.byte));
        EXPECT_EQ(IsCp932LeadByte(tc.byte), tc.expected);
    }
}

TEST(Cp932, HasJpLeadByteEnforcesTwoByteSeamAndHighByteBounds) {
    struct Case {
        const char* label;
        std::string_view bytes;
        bool expected;
    };
    constexpr Case kCases[] = {
        {"empty", std::string_view("", 0u), false},
        {"ascii", std::string_view("Hello world", 11u), false},
        {"dangling_single_lead", std::string_view("\x82", 1u), false},
        {"dangling_trailing_lead", std::string_view("abc\x82", 4u), false},
        {"non_lead_0x80_pair", std::string_view("\x80\x40", 2u), false},
        {"halfwidth_kana_low", std::string_view("\xA0\x40", 2u), false},
        {"halfwidth_kana_high", std::string_view("\xDF\x40", 2u), false},
        {"non_lead_0xFD_pair", std::string_view("\xFD\x40", 2u), false},
        {"non_lead_0xFF_pair", std::string_view("\xFF\x40", 2u), false},
        {"range1_hiragana", std::string_view("\x82\xA0", 2u), true},
        {"range2_start", std::string_view("\xE0\x40", 2u), true},
        {"range2_end", std::string_view("\xFC\x40", 2u), true},
        {"after_ascii_prefix", std::string_view("abc\x82\xA0", 5u), true},
        {"after_embedded_nul", std::string_view("\x00\x81\x40", 3u), true},
    };
    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        EXPECT_EQ(HasJPLeadByte(tc.bytes.data(), tc.bytes.size()), tc.expected);
    }
}

TEST(Cp932, Utf8AndCp932CodecMatchesCanonicalVectors) {
    EXPECT_EQ(Utf8ToCp932(""), "");
    EXPECT_EQ(Cp932ToUtf8(""), "");
    EXPECT_EQ(Utf8ToCp932("Hello 123!"), "Hello 123!");
    EXPECT_EQ(Cp932ToUtf8("Hello 123!"), "Hello 123!");

#ifdef _WIN32
    struct Vector {
        const char* utf8;
        const char* cp932;
    };
    // Independent canonical Shift-JIS / CP932 byte mappings, including 0x5C
    // trail byte ('ソ' = 0x83 0x5C).
    constexpr Vector kVectors[] = {
        {"あ", "\x82\xA0"},
        {"ソ", "\x83\x5C"},
        {"※", "\x81\xA6"},
        {"「", "\x81\x75"},
        {"Ａ", "\x82\x60"},
    };
    for (const auto& v : kVectors) {
        SCOPED_TRACE(v.utf8);
        const std::string encoded = Utf8ToCp932(v.utf8);
        EXPECT_EQ(encoded, v.cp932);
        EXPECT_EQ(Cp932ToUtf8(encoded), v.utf8);
    }

    // Unmappable BMP character (U+2603 snowman) maps to '?'.
    EXPECT_EQ(Utf8ToCp932("\xE2\x98\x83"), "?");
#endif
}
