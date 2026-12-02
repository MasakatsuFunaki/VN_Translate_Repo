// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Unit tests for FRATERNITE_HD's pre-translation speaker gate (`run_speaker_checks`)
// and its report-formatting primitives.
#include "cache/speaker_gate.h"
#include "cache/glossary.h"
#include "common/util.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

using namespace frat;
using namespace frat::translate;

namespace {

constexpr std::size_t kPadWidthLeft = 8;
constexpr std::size_t kPadWidthRight = 10;
constexpr long long kSampleLargeCount = 32893;
constexpr long long kSampleFiveThousand = 5000;
constexpr long long kSampleThreeDigits = 999;
constexpr long long kSampleOneMillion = 1000000;
constexpr std::size_t kSubstrCountThree = 3;
constexpr std::size_t kSubstrStartTwo = 2;
constexpr std::size_t kExpectedFiveCodepoints = 5u;

}  // namespace

TEST(SpeakerGate, QuotedFormAndCodepointPadding) {
    EXPECT_EQ(quote_repr("大智"), "'大智'");
    EXPECT_EQ(quote_repr("Daichi"), "'Daichi'");
    // Double quotes when the string has an apostrophe and no double quote, so
    // "Yuka's Mother" needs no escape.
    EXPECT_EQ(quote_repr("Yuka's Mother"), "\"Yuka's Mother\"");
    EXPECT_EQ(quote_repr("say \"hi\""), "'say \"hi\"'");
    EXPECT_EQ(quote_repr("both ' and \""), "'both \\' and \"'");
    EXPECT_EQ(quote_repr("a\\b"), "'a\\\\b'");
    EXPECT_EQ(quote_repr("a\r\nb"), "'a\\r\\nb'");
    // U+3000 is not printable, so it is escaped rather than shown as a blank.
    EXPECT_EQ(quote_repr("　"), "'\\u3000'");

    // "'愛'" is 3 codepoints (8 bytes) -- a byte-counted pad would prepend 0.
    EXPECT_EQ(pad_left_cp(quote_repr("愛"), kPadWidthLeft), "     '愛'");
    EXPECT_EQ(pad_right_cp(quote_repr("Daichi"), kPadWidthRight), "'Daichi'  ");
    // Longer than the field -> returned unchanged, never truncated.
    EXPECT_EQ(pad_left_cp(quote_repr("Middle-aged Man"), kPadWidthLeft),
              "'Middle-aged Man'");
}

TEST(SpeakerGate, CommaGroupsThousands) {
    EXPECT_EQ(comma(kSampleLargeCount), "32,893");
    EXPECT_EQ(comma(kSampleFiveThousand), "5,000");
    EXPECT_EQ(comma(kSampleThreeDigits), "999");
    EXPECT_EQ(comma(kSampleOneMillion), "1,000,000");
}

TEST(SpeakerGate, CpSubstrCountsCodepoints) {
    EXPECT_EQ(cp_substr("あいうえお", 0, kSubstrCountThree), "あいう");
    EXPECT_EQ(cp_substr("あいうえお", kSubstrStartTwo), "うえお");
    EXPECT_EQ(char_len("あいうえお"), kExpectedFiveCodepoints);
}

namespace {

constexpr std::size_t kBelowMinEntries = 99u;
constexpr std::size_t kExactMinEntries = 100u;
constexpr std::size_t kBelowMinSpeakers = 9u;
constexpr std::size_t kAllowedLowFreq = 2u;
constexpr std::size_t kRejectedHighFreq = 3u;
constexpr int kCheckPassed = 0;
constexpr int kCheckDiscovery = 1;
constexpr int kCheckBidirectionalCoverage = 5;

boost::json::object make_gate_entry(std::string_view type, std::string_view text) {
    boost::json::object obj;
    obj["type"] = std::string(type);
    obj["text"] = std::string(text);
    return obj;
}

boost::json::object make_valid_corpus(std::string_view omitted_speaker = {},
                                      std::size_t unknown_speaker_freq = 0u) {
    boost::json::array strings;
    for (const auto& [jp, en] : name_translations_ordered()) {
        (void)en;
        if (!omitted_speaker.empty() && jp == omitted_speaker) {
            continue;
        }
        strings.push_back(make_gate_entry("dialogue", jp + "「テスト台詞」"));
    }
    for (std::size_t i = 0u; i < unknown_speaker_freq; ++i) {
        strings.push_back(make_gate_entry("dialogue", "未知人物「誰だ」"));
    }
    while (strings.size() < kExactMinEntries) {
        strings.push_back(make_gate_entry("narrative", "静かな放課後の廊下だった。"));
    }
    boost::json::object file_obj;
    file_obj["strings"] = std::move(strings);
    boost::json::object root;
    root["bn.ypf"] = std::move(file_obj);
    return root;
}

}  // namespace

TEST(SpeakerGate, RunSpeakerChecksPassesFullBidirectionalCorpusAndIgnoresLowFreqFragments) {
    const SpeakerCheckReport clean = run_speaker_checks(make_valid_corpus());
    EXPECT_TRUE(clean.passed) << clean.reason;
    EXPECT_EQ(clean.failed_check, kCheckPassed);
    EXPECT_TRUE(clean.reason.empty());
    EXPECT_GE(clean.entries_total, kExactMinEntries);
    EXPECT_EQ(clean.speakers_in_data, name_translations().size());
    EXPECT_EQ(clean.glossary_entries, name_translations().size());

    // BVA freq = 2 (< 3 threshold): treated as one-off inline prose fragment, still passes.
    const SpeakerCheckReport low_freq =
        run_speaker_checks(make_valid_corpus({}, kAllowedLowFreq));
    EXPECT_TRUE(low_freq.passed) << low_freq.reason;
    EXPECT_EQ(low_freq.failed_check, kCheckPassed);
}

TEST(SpeakerGate, RunSpeakerChecksFailsDiscoveryOnThinOrNarrationOnlyCorpus) {
    // BVA B - 1 = 99 translatable entries -> Check 1 rejects empty/thin extraction.
    boost::json::array thin_strings;
    for (std::size_t i = 0u; i < kBelowMinEntries; ++i) {
        thin_strings.push_back(make_gate_entry("dialogue", "大智「よし」"));
    }
    boost::json::object thin_root;
    thin_root["bn.ypf"] = boost::json::object{{"strings", std::move(thin_strings)}};
    const SpeakerCheckReport thin_report = run_speaker_checks(thin_root);
    EXPECT_FALSE(thin_report.passed);
    EXPECT_EQ(thin_report.failed_check, kCheckDiscovery);

    // BVA B = 100 entries with only 9 distinct speakers (< 10 minimum) -> Check 1 fails.
    boost::json::array nine_speaker_strings;
    const auto& ordered = name_translations_ordered();
    for (std::size_t i = 0u; i < kBelowMinSpeakers && i < ordered.size(); ++i) {
        nine_speaker_strings.push_back(
            make_gate_entry("dialogue", ordered[i].first + "「台詞」"));
    }
    while (nine_speaker_strings.size() < kExactMinEntries) {
        nine_speaker_strings.push_back(make_gate_entry("narrative", "地の文だけが続く。"));
    }
    boost::json::object nine_root;
    nine_root["bn.ypf"] =
        boost::json::object{{"strings", std::move(nine_speaker_strings)}};
    const SpeakerCheckReport nine_report = run_speaker_checks(nine_root);
    EXPECT_FALSE(nine_report.passed);
    EXPECT_EQ(nine_report.failed_check, kCheckDiscovery);
}

TEST(SpeakerGate, RunSpeakerChecksFailsCoverageOnRecurringUnknownOrUnusedGlossaryEntry) {
    // BVA freq = 3: recurring unknown speaker triggers Check 5 failure.
    const SpeakerCheckReport missing_report =
        run_speaker_checks(make_valid_corpus({}, kRejectedHighFreq));
    EXPECT_FALSE(missing_report.passed);
    EXPECT_EQ(missing_report.failed_check, kCheckBidirectionalCoverage);
    EXPECT_NE(missing_report.reason.find("1 recurring speakers missing"), std::string::npos);

    // Unused glossary entry ("監督" omitted from corpus) triggers Check 5 failure.
    const SpeakerCheckReport unused_report =
        run_speaker_checks(make_valid_corpus("監督", 0u));
    EXPECT_FALSE(unused_report.passed);
    EXPECT_EQ(unused_report.failed_check, kCheckBidirectionalCoverage);
    EXPECT_NE(unused_report.reason.find("1 table entries never spoken"), std::string::npos);
}
