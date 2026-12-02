// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include "st_process_harness.h"

#include "common/utf8_text.h"
#include "domain/vn_line_syntax.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace spot_checker {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace bj = boost::json;
namespace http = beast::http;
using tcp = asio::ip::tcp;

using test_support::TempSandbox;
using test_support::locate_installed_spot_check_exe;
using test_support::run_process_utf8;

constexpr DWORD kCliTimeoutMs = 30000;
constexpr std::chrono::seconds kServerReadyTimeout{5};

constexpr std::string_view kLoopbackHost = "127.0.0.1";
constexpr std::string_view kStubModelName = "stub-shisa-v2:q4_k_m";
constexpr std::string_view kStubModelUppercase = "STUB-SHISA-V2:Q4_K_M";
constexpr std::string_view kDecoyModelName = "decoy-llama3:8b";
constexpr std::string_view kOfflineSentinelKey = "offline_sentinel_tripwire_key";
constexpr std::string_view kJsonContentType = "application/json";
constexpr std::string_view kTagsEndpoint = "/api/tags";
constexpr std::string_view kChatEndpoint = "/api/chat";
constexpr std::string_view kGenerateEndpoint = "/api/generate";
constexpr std::string_view kTranslatedSubdir = "translated_intervals";
constexpr std::string_view kIndexFilename = "index.json";
constexpr std::string_view kTmpSuffix = ".tmp";
constexpr std::string_view kTranslateLinesOpenTag = "<translate_lines>";
constexpr std::string_view kTranslateLinesCloseTag = "</translate_lines>";

constexpr std::uint64_t kStubModelSizeBytes = 7480000000ULL;
constexpr std::int64_t kStubPromptEvalCount = 180;
constexpr std::int64_t kStubEvalCount = 64;
constexpr std::size_t kDecimalRadix = 10;
constexpr std::size_t kMaxLineIndexDigits = 4;

constexpr std::size_t kExpectedIntervalCount = 2;
constexpr std::size_t kInterval1Index = 1;
constexpr std::size_t kInterval2Index = 2;
constexpr std::size_t kInterval1GlobalStart = 100;
constexpr std::size_t kInterval1EntryStart = 10;
constexpr std::size_t kInterval1LineCount = 15;
constexpr std::size_t kInterval1ContextBeforeCount = 2;
constexpr std::size_t kInterval1ContextAfterCount = 2;
constexpr std::size_t kInterval1ControlTokenLineIdx = 5;
constexpr std::size_t kInterval2GlobalStart = 300;
constexpr std::size_t kInterval2EntryStart = 40;
constexpr std::size_t kInterval2LineCount = 5;
constexpr std::size_t kInterval2ContextBeforeCount = 1;
constexpr std::size_t kInterval2ContextAfterCount = 1;
constexpr std::size_t kTotalFixtureLines =
    kInterval1LineCount + kInterval2LineCount;
constexpr std::size_t kMinInterval1ChatCalls = 2;
constexpr std::size_t kMinTotalChatCalls = 3;
constexpr std::size_t kFixtureTotalEntries = 500;
constexpr std::size_t kFixtureContextLines = 2;
constexpr std::size_t kInterval1ActiveCueLines = 9;
constexpr std::size_t kInterval1AnchorLines = 8;
constexpr std::size_t kInterval2ActiveCueLines = 3;
constexpr std::size_t kInterval2AnchorLines = 3;
constexpr double kFixtureCueDensity = 0.6;

constexpr unsigned char kMinPrintableAscii = 0x20U;
constexpr unsigned char kMaxPrintableAscii = 0x7EU;

constexpr std::string_view kInterval1Filename =
    "h_scene_001_scene_alpha_ks_10-24.json";
constexpr std::string_view kInterval1Script = "scene_alpha.ks";
constexpr std::string_view kInterval2Filename =
    "h_scene_002_scene_beta_hcb_40-44.json";
constexpr std::string_view kInterval2Script = "scene_beta.hcb";
constexpr std::string_view kFixtureInputPath =
    "SampleNovel/script_output/extracted_text.json";

constexpr std::string_view kToneGuideMarkdown =
    "# Tone Guide\n"
    "<name_reference>\n"
    "| 蒼井 遥 | Haruka Aoi |\n"
    "| 高瀬 蓮 | Ren Takase |\n"
    "| 雪村 詩織 | Shiori Yukimura |\n"
    "</name_reference>\n";

struct FixtureLine {
    std::string_view speaker;
    std::string_view cue_tier;
    std::string_view jp;
    std::string_view en_v1;
    std::string_view en_v2;
};

struct ContextLine {
    std::size_t global_index = 0;
    std::size_t entry_index = 0;
    std::string_view speaker;
    std::string_view jp;
};

constexpr std::array<ContextLine, kInterval1ContextBeforeCount>
    kInterval1ContextBefore{{
        {98, 8, "NARRATION",
         "夕暮れの光がカーテンの隙間から静かな部屋へ差し込んでいた。"},
        {99, 9, "蒼井 遥",
         "「ねぇ、もう少しだけ近くに座ってもいいかな……」"},
    }};

constexpr std::array<ContextLine, kInterval1ContextAfterCount>
    kInterval1ContextAfter{{
        {115, 25, "NARRATION",
         "夜の風が窓ガラスをそっと揺らし、二人はしばらく言葉を交わさなかった。"},
        {116, 26, "蒼井 遥",
         "「……ありがとう。温かいお茶を淹れてくるね」"},
    }};

// 15 distinct target lines (> 12-line default chunk size) exercising multi-chunk
// translation, rolling context, speaker formatting, and inline `$&` token parity.
constexpr std::array<FixtureLine, kInterval1LineCount> kInterval1Lines{{
    {"蒼井 遥", "erotic_vocal_or_sfx",
     "「んっ……あっ、そんなに耳元で息をされたら……」",
     "\"Nngh... ah, if you breathe right against my ear like that...\"",
     "\"Nngh... ah, breathing so close to my ear makes me shiver...\""},
    {"NARRATION", "none",
     "蒼井 遥の肩が小さく震え、重なった指先へ熱い吐息が零れ落ちた。",
     "Haruka Aoi's shoulders trembled faintly as a warm breath brushed their clasped fingers.",
     "A subtle tremor ran through Haruka Aoi's shoulders as warm breath spilled over their hands."},
    {"蒼井 遥", "erotic_vocal_or_sfx",
     "「ふぁ……んぅ、声が勝手に漏れてしまうよ……」",
     "\"Fwah... ngh, my voice keeps slipping out on its own...\"",
     "\"Fwah... ngh, I cannot stop my voice from escaping...\""},
    {"NARRATION", "erotic_vocal_or_sfx",
     "んちゅ、ちゅぱ……と柔らかな唇が触れ合う水音が静かな部屋に響く。",
     "Soft wet kissing sounds echoed gently through the quiet room.",
     "Tender, lingering sounds of their lips parting filled the hushed room."},
    {"蒼井 遥", "ambiguous_breath",
     "「はぁっ……はぁ……胸の奥まで熱くなってきたの……」",
     "\"Haah... haah... I feel burning hot all the way inside my chest...\"",
     "\"Haah... haah... a deep warmth is spreading straight through my chest...\""},
    {"蒼井 遥", "erotic_vocal_or_sfx",
     "「あっ……$&そんなに強く抱きしめないで……」",
     "\"Ah...$& don't hold me so tightly...\"",
     "\"Ah...$& please don't hold me quite so tightly...\""},
    {"NARRATION", "none",
     "シーツの皺を握りしめたまま、遥は潤んだ瞳をそっと伏せた。",
     "Clutching the creased bedsheet, Haruka lowered her glistening eyes.",
     "Holding tight to the rumpled sheets, Haruka shyly cast her moist gaze down."},
    {"蒼井 遥", "erotic_vocal_or_sfx",
     "「んんっ……そこばかり優しく撫でられたら、だめなのに……」",
     "\"Mmgh... you shouldn't keep stroking right there so gently...\"",
     "\"Mmgh... stroking me so softly right there is unfair...\""},
    {"NARRATION", "none",
     "窓の外で遠くの街灯が揺れ、二人の影が壁の上で静かに重なり合った。",
     "Distant streetlights flickered beyond the window as their shadows merged on the wall.",
     "Outside, far-off streetlights shimmered while their shadows blended across the wall."},
    {"蒼井 遥", "erotic_vocal_or_sfx",
     "「ひゃんっ……くぅ、指先がまだ震えているよ……」",
     "\"Hyan... kuh, even my fingertips are still shaking...\"",
     "\"Hyan... kuh, my very fingertips won't stop trembling...\""},
    {"NARRATION", "explicit_or_tagged",
     "甘い吐息と濡れた音がいっそう近づき、夜の静けさを優しく塗り替えていく。",
     "Sweet gasps and wet sounds drew closer, gently overtaking the hush of night.",
     "Warm sighs and slick sounds grew nearer, softening the stillness of the night."},
    {"蒼井 遥", "erotic_vocal_or_sfx",
     "「やぁ……頭の中が真っ白になって、何も考えられないの……」",
     "\"No... my mind is going completely blank and I can't think straight...\"",
     "\"No... my head is turning completely blank, I can barely think...\""},
    {"NARRATION", "none",
     "首筋を伝う汗の熱さに、互いの鼓動がすぐ近くではっきりと伝わってくる。",
     "Through the warm beads of sweat along her neck, their racing heartbeats echoed closely.",
     "With warm sweat tracing her neck, each heartbeat pulsed clearly between them."},
    {"蒼井 遥", "erotic_vocal_or_sfx",
     "「あっ、あんっ……そのまま、もう少しだけ離さないで……」",
     "\"Ah, aah... stay just like this a little longer and don't let go...\"",
     "\"Ah, aah... please stay right here a moment longer without letting go...\""},
    {"NARRATION", "ambiguous_breath",
     "浅い呼吸を繰り返しながら、遥は安心したようにそっと目を閉じた。",
     "Drawing shallow breaths, Haruka gently closed her eyes in quiet relief.",
     "Breathing softly and unevenly, Haruka let her eyes flutter shut in relief."},
}};

constexpr std::array<ContextLine, kInterval2ContextBeforeCount>
    kInterval2ContextBefore{{
        {299, 39, "NARRATION",
         "ランプの柔らかな灯りがシーツの皺を静かに照らしていた。"},
    }};

constexpr std::array<ContextLine, kInterval2ContextAfterCount>
    kInterval2ContextAfter{{
        {305, 45, "NARRATION",
         "時計の秒針だけが暗い部屋の隅で規則正しく響いていた。"},
    }};

constexpr std::array<FixtureLine, kInterval2LineCount> kInterval2Lines{{
    {"高瀬 蓮", "ambiguous_breath",
     "「くぅっ……はぁ……こんなに熱いなんて思わなかったぞ……」",
     "\"Kuh... haah... I didn't expect it to feel this burning hot...\"",
     "\"Kuh... haah... I never imagined it would feel quite this hot...\""},
    {"NARRATION", "none",
     "高瀬 蓮は荒い息を整えながら、震える手つきでそっと髪を撫でた。",
     "Steadying his ragged breath, Ren Takase stroked her hair with a trembling hand.",
     "Trying to calm his breathing, Ren Takase brushed her hair with unsteady fingers."},
    {"高瀬 蓮", "erotic_vocal_or_sfx",
     "「んっ……無理をしていないか、ちゃんと教えてくれ……」",
     "\"Ngh... tell me honestly if I'm pushing you too hard...\"",
     "\"Ngh... please let me know right away if this is too much...\""},
    {"NARRATION", "erotic_vocal_or_sfx",
     "絡み合う吐息が枕元へ溶けていき、柔らかな余韻が静かに広がった。",
     "Their tangled breaths melted into the pillow as a gentle afterglow spread.",
     "Intertwined breaths softened against the pillow in the lingering afterglow."},
    {"高瀬 蓮", "erotic_vocal_or_sfx",
     "「はぁっ……大丈夫だ、このまま朝までそばにいるからな」",
     "\"Haah... it's alright, I'll stay right beside you until morning.\"",
     "\"Haah... don't worry, I'm staying right by your side until dawn.\""},
}};

static bj::string_view to_bj_sv(std::string_view sv) noexcept {
    return bj::string_view(sv.data(), sv.size());
}

static bool is_printable_7bit_ascii(std::string_view text) noexcept {
    return std::all_of(text.begin(), text.end(), [](char ch) {
        const auto byte = static_cast<unsigned char>(ch);
        return byte >= kMinPrintableAscii && byte <= kMaxPrintableAscii;
    });
}

static bool has_any_tmp_files(const std::filesystem::path& dir) {
    std::error_code ec;
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(dir, ec)) {
        const std::string name = wide_to_utf8(entry.path().filename().wstring());
        if (name.size() >= kTmpSuffix.size() &&
            name.substr(name.size() - kTmpSuffix.size()) == kTmpSuffix) {
            return true;
        }
    }
    return false;
}

static std::vector<std::pair<std::string, std::string>> make_translation_table(
    bool use_v2) {
    std::vector<std::pair<std::string, std::string>> pairs;
    pairs.reserve(kTotalFixtureLines);
    for (const auto& row : kInterval1Lines) {
        pairs.emplace_back(std::string(row.jp),
                           std::string(use_v2 ? row.en_v2 : row.en_v1));
    }
    for (const auto& row : kInterval2Lines) {
        pairs.emplace_back(std::string(row.jp),
                           std::string(use_v2 ? row.en_v2 : row.en_v1));
    }
    return pairs;
}

template <std::size_t NBefore, std::size_t NLines, std::size_t NAfter>
static std::string serialize_interval_json(
    std::size_t interval_index,
    std::string_view filename,
    std::string_view script_name,
    std::size_t global_start,
    std::size_t entry_start,
    std::size_t active_cue_lines,
    std::size_t anchor_lines,
    const std::array<ContextLine, NBefore>& context_before,
    const std::array<FixtureLine, NLines>& lines,
    const std::array<ContextLine, NAfter>& context_after) {
    bj::array before_arr;
    before_arr.reserve(NBefore);
    for (const auto& ctx : context_before) {
        bj::object obj;
        obj["global_index"] = static_cast<std::uint64_t>(ctx.global_index);
        obj["entry_index"] = static_cast<std::uint64_t>(ctx.entry_index);
        obj["speaker"] = to_bj_sv(ctx.speaker);
        obj["cue_tier"] = "none";
        obj["jp"] = to_bj_sv(ctx.jp);
        before_arr.push_back(std::move(obj));
    }

    bj::array lines_arr;
    lines_arr.reserve(NLines);
    for (std::size_t i = 0; i < NLines; ++i) {
        bj::object obj;
        obj["global_index"] = static_cast<std::uint64_t>(global_start + i);
        obj["entry_index"] = static_cast<std::uint64_t>(entry_start + i);
        obj["speaker"] = to_bj_sv(lines[i].speaker);
        obj["cue_tier"] = to_bj_sv(lines[i].cue_tier);
        obj["jp"] = to_bj_sv(lines[i].jp);
        lines_arr.push_back(std::move(obj));
    }

    bj::array after_arr;
    after_arr.reserve(NAfter);
    for (const auto& ctx : context_after) {
        bj::object obj;
        obj["global_index"] = static_cast<std::uint64_t>(ctx.global_index);
        obj["entry_index"] = static_cast<std::uint64_t>(ctx.entry_index);
        obj["speaker"] = to_bj_sv(ctx.speaker);
        obj["cue_tier"] = "none";
        obj["jp"] = to_bj_sv(ctx.jp);
        after_arr.push_back(std::move(obj));
    }

    bj::object doc;
    doc["interval_index"] = static_cast<std::uint64_t>(interval_index);
    doc["filename"] = to_bj_sv(filename);
    doc["input_path"] = to_bj_sv(kFixtureInputPath);
    doc["script_name"] = to_bj_sv(script_name);
    doc["global_start"] = static_cast<std::uint64_t>(global_start);
    doc["global_end_exclusive"] =
        static_cast<std::uint64_t>(global_start + NLines);
    doc["entry_index_start"] = static_cast<std::uint64_t>(entry_start);
    doc["entry_index_end_inclusive"] =
        static_cast<std::uint64_t>(entry_start + NLines - 1U);
    doc["line_count"] = static_cast<std::uint64_t>(NLines);
    doc["active_cue_lines"] = static_cast<std::uint64_t>(active_cue_lines);
    doc["anchor_lines"] = static_cast<std::uint64_t>(anchor_lines);
    doc["cue_density"] = kFixtureCueDensity;
    doc["context_before"] = std::move(before_arr);
    doc["lines"] = std::move(lines_arr);
    doc["context_after"] = std::move(after_arr);
    return bj::serialize(doc) + "\n";
}

static std::string serialize_source_index_json() {
    auto make_summary = [](std::size_t interval_index,
                           std::string_view filename,
                           std::string_view script_name,
                           std::size_t global_start,
                           std::size_t entry_start,
                           std::size_t line_count,
                           std::size_t active_cue_lines,
                           std::size_t anchor_lines,
                           std::string_view first_jp,
                           std::string_view last_jp) {
        bj::object obj;
        obj["interval_index"] = static_cast<std::uint64_t>(interval_index);
        obj["filename"] = to_bj_sv(filename);
        obj["script_name"] = to_bj_sv(script_name);
        obj["global_start"] = static_cast<std::uint64_t>(global_start);
        obj["global_end_exclusive"] =
            static_cast<std::uint64_t>(global_start + line_count);
        obj["entry_index_start"] = static_cast<std::uint64_t>(entry_start);
        obj["entry_index_end_inclusive"] =
            static_cast<std::uint64_t>(entry_start + line_count - 1U);
        obj["line_count"] = static_cast<std::uint64_t>(line_count);
        obj["active_cue_lines"] = static_cast<std::uint64_t>(active_cue_lines);
        obj["anchor_lines"] = static_cast<std::uint64_t>(anchor_lines);
        obj["cue_density"] = kFixtureCueDensity;
        obj["first_jp"] = to_bj_sv(first_jp);
        obj["last_jp"] = to_bj_sv(last_jp);
        return obj;
    };

    bj::array intervals;
    intervals.push_back(make_summary(
        kInterval1Index,
        kInterval1Filename,
        kInterval1Script,
        kInterval1GlobalStart,
        kInterval1EntryStart,
        kInterval1LineCount,
        kInterval1ActiveCueLines,
        kInterval1AnchorLines,
        kInterval1Lines.front().jp,
        kInterval1Lines.back().jp));
    intervals.push_back(make_summary(
        kInterval2Index,
        kInterval2Filename,
        kInterval2Script,
        kInterval2GlobalStart,
        kInterval2EntryStart,
        kInterval2LineCount,
        kInterval2ActiveCueLines,
        kInterval2AnchorLines,
        kInterval2Lines.front().jp,
        kInterval2Lines.back().jp));

    bj::object doc;
    doc["input_path"] = to_bj_sv(kFixtureInputPath);
    doc["total_entries"] = static_cast<std::uint64_t>(kFixtureTotalEntries);
    doc["h_scene_interval_count"] =
        static_cast<std::uint64_t>(kExpectedIntervalCount);
    doc["h_scene_total_lines"] =
        static_cast<std::uint64_t>(kTotalFixtureLines);
    doc["context_lines"] = static_cast<std::uint64_t>(kFixtureContextLines);
    doc["intervals"] = std::move(intervals);
    return bj::serialize(doc) + "\n";
}

struct SeededSandbox {
    std::filesystem::path intervals_dir;
    std::filesystem::path index_path;
    std::filesystem::path interval1_path;
    std::filesystem::path interval2_path;
    std::filesystem::path tone_path;
    std::string index_bytes;
    std::string interval1_bytes;
    std::string interval2_bytes;
    std::string tone_bytes;
};

static SeededSandbox seed_multi_interval_sandbox(const TempSandbox& sandbox,
                                                 bool include_tone_guide) {
    SeededSandbox out;
    out.intervals_dir =
        sandbox.path() / "SampleNovel" / "script_output" / "h_scenes";

    out.index_bytes = serialize_source_index_json();
    out.interval1_bytes = serialize_interval_json(
        kInterval1Index,
        kInterval1Filename,
        kInterval1Script,
        kInterval1GlobalStart,
        kInterval1EntryStart,
        kInterval1ActiveCueLines,
        kInterval1AnchorLines,
        kInterval1ContextBefore,
        kInterval1Lines,
        kInterval1ContextAfter);
    out.interval2_bytes = serialize_interval_json(
        kInterval2Index,
        kInterval2Filename,
        kInterval2Script,
        kInterval2GlobalStart,
        kInterval2EntryStart,
        kInterval2ActiveCueLines,
        kInterval2AnchorLines,
        kInterval2ContextBefore,
        kInterval2Lines,
        kInterval2ContextAfter);

    out.index_path = sandbox.write_bytes(
        "SampleNovel/script_output/h_scenes/index.json", out.index_bytes);
    out.interval1_path = sandbox.write_bytes(
        std::filesystem::path("SampleNovel/script_output/h_scenes") /
            std::string(kInterval1Filename),
        out.interval1_bytes);
    out.interval2_path = sandbox.write_bytes(
        std::filesystem::path("SampleNovel/script_output/h_scenes") /
            std::string(kInterval2Filename),
        out.interval2_bytes);

    if (include_tone_guide) {
        out.tone_bytes = std::string(kToneGuideMarkdown);
        out.tone_path =
            sandbox.write_bytes("SampleNovel/TONE_OF_NOVEL.md", out.tone_bytes);
    }
    return out;
}

static bool parse_leading_line_number(std::string_view line,
                                      std::size_t& number_out,
                                      std::string_view& rest_out) noexcept {
    std::size_t pos = 0;
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
        ++pos;
    }
    bool bracketed = false;
    if (pos < line.size() && line[pos] == '[') {
        bracketed = true;
        ++pos;
    }
    std::size_t num = 0;
    std::size_t digits = 0;
    while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') {
        if (digits >= kMaxLineIndexDigits) {
            return false;
        }
        num = num * kDecimalRadix + static_cast<std::size_t>(line[pos] - '0');
        ++digits;
        ++pos;
    }
    if (digits == 0U || num == 0U || pos >= line.size()) {
        return false;
    }
    if (bracketed) {
        if (line[pos] != ']') {
            return false;
        }
        ++pos;
        if (pos < line.size() && (line[pos] == '.' || line[pos] == ':')) {
            ++pos;
        }
    } else {
        if (line[pos] != '.' && line[pos] != ')' && line[pos] != ':') {
            return false;
        }
        ++pos;
    }
    if (pos >= line.size() || (line[pos] != ' ' && line[pos] != '\t')) {
        return false;
    }
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
        ++pos;
    }
    number_out = num;
    rest_out = line.substr(pos);
    return !rest_out.empty();
}

static bool is_unload_keep_alive_request(const bj::object& obj) noexcept {
    const bj::value* keep_alive = obj.if_contains("keep_alive");
    if (keep_alive == nullptr) {
        return false;
    }
    bool zero_keep_alive = false;
    if (keep_alive->is_int64() && keep_alive->as_int64() == 0) {
        zero_keep_alive = true;
    } else if (keep_alive->is_uint64() && keep_alive->as_uint64() == 0U) {
        zero_keep_alive = true;
    } else if (keep_alive->is_string() && keep_alive->as_string() == "0") {
        zero_keep_alive = true;
    }
    if (!zero_keep_alive) {
        return false;
    }
    const bj::value* messages = obj.if_contains("messages");
    return messages == nullptr ||
           (messages->is_array() && messages->as_array().empty());
}

// Thread-safe deterministic loopback HTTP server emulating Ollama's `/api/tags`
// and `/api/chat` endpoints on an ephemeral `127.0.0.1:0` port.
class LocalOllamaStubServer {
public:
    struct ChatCallRecord {
        bool valid_json = false;
        std::string model;
        bool has_stream_false = false;
        bool has_messages_array = false;
        bool has_system_role_message = false;
        std::string prompt_content;
        std::size_t matched_line_count = 0;
    };

    LocalOllamaStubServer(
        std::string model_name,
        std::vector<std::pair<std::string, std::string>> jp_to_en)
        : model_name_(std::move(model_name)),
          advertised_models_{model_name_},
          translations_(std::move(jp_to_en)),
          acceptor_(ioc_) {
        const tcp::endpoint bind_ep(asio::ip::address_v4::loopback(), 0);
        acceptor_.open(bind_ep.protocol());
        acceptor_.set_option(asio::socket_base::reuse_address(true));
        acceptor_.bind(bind_ep);
        acceptor_.listen(asio::socket_base::max_listen_connections);
        port_ = acceptor_.local_endpoint().port();

        start_accept();

        auto ready_promise = std::make_shared<std::promise<void>>();
        std::future<void> ready_future = ready_promise->get_future();
        asio::post(ioc_, [ready_promise]() { ready_promise->set_value(); });

        worker_thread_ = std::thread([this]() { ioc_.run(); });
        if (ready_future.wait_for(kServerReadyTimeout) ==
            std::future_status::ready) {
            ready_future.get();
            ready_ = true;
            return;
        }
        stop();
    }

    ~LocalOllamaStubServer() noexcept { stop(); }

    LocalOllamaStubServer(const LocalOllamaStubServer&) = delete;
    LocalOllamaStubServer& operator=(const LocalOllamaStubServer&) = delete;

    void stop() noexcept {
        if (stopped_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        ioc_.stop();
        if (worker_thread_.joinable()) {
            worker_thread_.join();
        }
        beast::error_code ec;
        acceptor_.close(ec);
    }

    void set_translations(
        std::vector<std::pair<std::string, std::string>> jp_to_en) {
        std::lock_guard<std::mutex> lock(mutex_);
        translations_ = std::move(jp_to_en);
    }

    void set_advertised_models(std::vector<std::string> models) {
        std::lock_guard<std::mutex> lock(mutex_);
        advertised_models_ = std::move(models);
    }

    void reset_records() {
        std::lock_guard<std::mutex> lock(mutex_);
        tags_call_count_ = 0;
        unexpected_call_count_ = 0;
        chat_calls_.clear();
    }

    bool is_ready() const noexcept { return ready_; }
    std::uint16_t port() const noexcept { return port_; }

    std::string base_url() const {
        return "http://" + std::string(kLoopbackHost) + ":" +
               std::to_string(port_);
    }

    std::size_t tags_call_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return tags_call_count_;
    }

    std::size_t unexpected_call_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return unexpected_call_count_;
    }

    std::vector<ChatCallRecord> chat_calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return chat_calls_;
    }

private:
    class HttpSession : public std::enable_shared_from_this<HttpSession> {
    public:
        HttpSession(tcp::socket socket, LocalOllamaStubServer& server)
            : stream_(std::move(socket)), server_(server) {}

        void run() { do_read(); }

    private:
        void do_read() {
            req_ = {};
            http::async_read(
                stream_,
                buffer_,
                req_,
                [self = shared_from_this()](beast::error_code ec,
                                            std::size_t) {
                    self->on_read(ec);
                });
        }

        void on_read(beast::error_code ec) {
            if (ec) {
                close_gracefully();
                return;
            }
            auto res = std::make_shared<http::response<http::string_body>>(
                server_.handle_request(req_));
            const bool close_after = res->need_eof();
            http::async_write(
                stream_,
                *res,
                [self = shared_from_this(), res, close_after](
                    beast::error_code write_ec, std::size_t) {
                    self->on_write(write_ec, close_after);
                });
        }

        void on_write(beast::error_code ec, bool close_after) {
            if (ec || close_after) {
                close_gracefully();
                return;
            }
            do_read();
        }

        void close_gracefully() noexcept {
            beast::error_code ec;
            stream_.socket().shutdown(tcp::socket::shutdown_send, ec);
        }

        beast::tcp_stream stream_;
        beast::flat_buffer buffer_;
        http::request<http::string_body> req_;
        LocalOllamaStubServer& server_;
    };

    void start_accept() {
        acceptor_.async_accept(
            [this](beast::error_code ec, tcp::socket socket) {
                if (ec) {
                    return;
                }
                std::make_shared<HttpSession>(std::move(socket), *this)->run();
                if (!stopped_.load(std::memory_order_acquire)) {
                    start_accept();
                }
            });
    }

    static http::response<http::string_body> make_json_response(
        const http::request<http::string_body>& req,
        http::status status,
        std::string body) {
        http::response<http::string_body> res{status, req.version()};
        res.set(http::field::content_type,
                beast::string_view(kJsonContentType.data(),
                                   kJsonContentType.size()));
        res.keep_alive(req.keep_alive());
        res.body() = std::move(body);
        res.prepare_payload();
        return res;
    }

    http::response<http::string_body> handle_tags_request(
        const http::request<http::string_body>& req) {
        std::vector<std::string> models_snapshot;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++tags_call_count_;
            models_snapshot = advertised_models_;
        }
        bj::array models_arr;
        for (const auto& name : models_snapshot) {
            bj::object model_entry;
            model_entry["name"] = to_bj_sv(name);
            model_entry["model"] = to_bj_sv(name);
            model_entry["size"] = kStubModelSizeBytes;
            models_arr.push_back(std::move(model_entry));
        }

        bj::object payload;
        payload["models"] = std::move(models_arr);
        return make_json_response(req, http::status::ok, bj::serialize(payload));
    }

    static std::map<std::size_t, std::string> extract_numbered_translations(
        std::string_view prompt_text,
        const std::vector<std::pair<std::string, std::string>>& translations) {
        std::string_view scan_slice = prompt_text;
        const std::size_t open_pos = prompt_text.find(kTranslateLinesOpenTag);
        if (open_pos != std::string_view::npos) {
            const std::size_t content_start =
                open_pos + kTranslateLinesOpenTag.size();
            const std::size_t close_pos =
                prompt_text.find(kTranslateLinesCloseTag, content_start);
            scan_slice = close_pos != std::string_view::npos
                             ? prompt_text.substr(content_start,
                                                  close_pos - content_start)
                             : prompt_text.substr(content_start);
        }

        std::map<std::size_t, std::string> matched;
        std::size_t cursor = 0;
        while (cursor < scan_slice.size()) {
            const std::size_t nl = scan_slice.find('\n', cursor);
            std::string_view raw_line =
                nl == std::string_view::npos
                    ? scan_slice.substr(cursor)
                    : scan_slice.substr(cursor, nl - cursor);
            cursor = nl == std::string_view::npos ? scan_slice.size() : nl + 1U;
            if (!raw_line.empty() && raw_line.back() == '\r') {
                raw_line.remove_suffix(1U);
            }

            std::size_t line_num = 0;
            std::string_view rest;
            if (!parse_leading_line_number(raw_line, line_num, rest)) {
                continue;
            }
            for (const auto& [jp, en] : translations) {
                if (rest.find(jp) != std::string_view::npos) {
                    matched[line_num] = en;
                    break;
                }
            }
        }
        return matched;
    }

    http::response<http::string_body> handle_chat_request(
        const http::request<http::string_body>& req) {
        boost::system::error_code parse_ec;
        const bj::value parsed = bj::parse(req.body(), parse_ec);
        if (parse_ec || !parsed.is_object()) {
            ChatCallRecord bad;
            bad.valid_json = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                chat_calls_.push_back(std::move(bad));
            }
            return make_json_response(
                req, http::status::bad_request, R"({"error":"invalid json"})");
        }

        const bj::object& obj = parsed.as_object();
        if (is_unload_keep_alive_request(obj)) {
            return make_json_response(req, http::status::ok, R"({"done":true})");
        }

        ChatCallRecord rec;
        rec.valid_json = true;
        if (const bj::value* model_val = obj.if_contains("model");
            model_val != nullptr && model_val->is_string()) {
            rec.model = std::string(model_val->as_string());
        }
        if (const bj::value* stream_val = obj.if_contains("stream");
            stream_val != nullptr && stream_val->is_bool()) {
            rec.has_stream_false = !stream_val->as_bool();
        }
        if (const bj::value* msgs_val = obj.if_contains("messages");
            msgs_val != nullptr && msgs_val->is_array() &&
            !msgs_val->as_array().empty()) {
            rec.has_messages_array = true;
            for (const bj::value& msg_item : msgs_val->as_array()) {
                if (!msg_item.is_object()) {
                    continue;
                }
                const bj::object& msg_obj = msg_item.as_object();
                if (const bj::value* role_val = msg_obj.if_contains("role");
                    role_val != nullptr && role_val->is_string() &&
                    role_val->as_string() == "system") {
                    rec.has_system_role_message = true;
                }
                if (const bj::value* content_val =
                        msg_obj.if_contains("content");
                    content_val != nullptr && content_val->is_string()) {
                    if (!rec.prompt_content.empty()) {
                        rec.prompt_content.push_back('\n');
                    }
                    rec.prompt_content.append(content_val->as_string().data(),
                                              content_val->as_string().size());
                }
            }
        }

        std::vector<std::pair<std::string, std::string>> translations_snapshot;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            translations_snapshot = translations_;
        }

        const std::map<std::size_t, std::string> matched =
            extract_numbered_translations(rec.prompt_content,
                                          translations_snapshot);
        rec.matched_line_count = matched.size();

        {
            std::lock_guard<std::mutex> lock(mutex_);
            chat_calls_.push_back(rec);
        }

        if (matched.empty()) {
            return make_json_response(
                req,
                http::status::internal_server_error,
                R"({"error":"stub failed to match numbered JP lines"})");
        }

        std::ostringstream reply_lines;
        bool first = true;
        for (const auto& [idx, en] : matched) {
            if (!first) {
                reply_lines << '\n';
            }
            first = false;
            reply_lines << idx << ". " << en;
        }

        bj::object message_obj;
        message_obj["role"] = "assistant";
        message_obj["content"] = reply_lines.str();

        bj::object resp;
        resp["model"] = to_bj_sv(model_name_);
        resp["created_at"] = "2026-12-01T00:00:00Z";
        resp["message"] = std::move(message_obj);
        resp["done"] = true;
        resp["done_reason"] = "stop";
        resp["prompt_eval_count"] = kStubPromptEvalCount;
        resp["eval_count"] = kStubEvalCount;
        return make_json_response(req, http::status::ok, bj::serialize(resp));
    }

    http::response<http::string_body> handle_request(
        const http::request<http::string_body>& req) {
        const std::string_view target(req.target().data(), req.target().size());
        if (req.method() == http::verb::get && target == kTagsEndpoint) {
            return handle_tags_request(req);
        }
        if (req.method() == http::verb::post && target == kChatEndpoint) {
            return handle_chat_request(req);
        }
        if (req.method() == http::verb::post && target == kGenerateEndpoint) {
            boost::system::error_code ec;
            const bj::value parsed = bj::parse(req.body(), ec);
            if (!ec && parsed.is_object() &&
                is_unload_keep_alive_request(parsed.as_object())) {
                return make_json_response(
                    req, http::status::ok, R"({"done":true})");
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++unexpected_call_count_;
        }
        return make_json_response(
            req, http::status::not_found, R"({"error":"unknown endpoint"})");
    }

    const std::string model_name_;
    mutable std::mutex mutex_;
    std::vector<std::string> advertised_models_;
    std::vector<std::pair<std::string, std::string>> translations_;
    std::size_t tags_call_count_ = 0;
    std::size_t unexpected_call_count_ = 0;
    std::vector<ChatCallRecord> chat_calls_;
    asio::io_context ioc_;
    tcp::acceptor acceptor_;
    std::atomic<bool> stopped_{false};
    std::uint16_t port_ = 0;
    bool ready_ = false;
    std::thread worker_thread_;
};

template <std::size_t NLines>
static void verify_translated_interval_file(
    const std::filesystem::path& file_path,
    std::string_view source_interval_bytes,
    std::size_t expected_interval_index,
    std::string_view expected_filename,
    std::string_view expected_script_name,
    std::size_t expected_global_start,
    std::size_t expected_entry_start,
    const std::array<FixtureLine, NLines>& expected_lines,
    bool expect_v2) {
    ASSERT_TRUE(std::filesystem::is_regular_file(file_path))
        << "Missing translated interval file: "
        << wide_to_utf8(file_path.wstring());

    const auto src_doc = bj::parse(to_bj_sv(source_interval_bytes)).as_object();
    const auto doc =
        bj::parse(TempSandbox::read_bytes(file_path)).as_object();
    EXPECT_EQ(doc.at("interval_index").to_number<std::size_t>(),
              expected_interval_index);
    EXPECT_EQ(doc.at("filename").as_string(), expected_filename);
    EXPECT_EQ(doc.at("input_path").as_string(), kFixtureInputPath);
    EXPECT_EQ(doc.at("script_name").as_string(), expected_script_name);
    EXPECT_EQ(doc.at("global_start").to_number<std::size_t>(),
              expected_global_start);
    EXPECT_EQ(doc.at("global_end_exclusive").to_number<std::size_t>(),
              expected_global_start + NLines);
    EXPECT_EQ(doc.at("entry_index_start").to_number<std::size_t>(),
              expected_entry_start);
    EXPECT_EQ(doc.at("entry_index_end_inclusive").to_number<std::size_t>(),
              expected_entry_start + NLines - 1U);
    EXPECT_EQ(doc.at("line_count").to_number<std::size_t>(), NLines);
    EXPECT_EQ(doc.at("translated_lines").to_number<std::size_t>(), NLines);
    EXPECT_EQ(doc.at("failed_lines").to_number<std::size_t>(), 0U);
    EXPECT_EQ(doc.at("local_model").as_string(), kStubModelName);
    EXPECT_EQ(doc.at("context_before"), src_doc.at("context_before"));
    EXPECT_EQ(doc.at("context_after"), src_doc.at("context_after"));

    const auto& lines = doc.at("lines").as_array();
    ASSERT_EQ(lines.size(), NLines);
    for (std::size_t i = 0; i < NLines; ++i) {
        SCOPED_TRACE(i);
        const auto& row = lines[i].as_object();
        const std::string_view expected_en =
            expect_v2 ? expected_lines[i].en_v2 : expected_lines[i].en_v1;
        EXPECT_EQ(row.at("global_index").to_number<std::size_t>(),
                  expected_global_start + i);
        EXPECT_EQ(row.at("entry_index").to_number<std::size_t>(),
                  expected_entry_start + i);
        EXPECT_EQ(row.at("speaker").as_string(), expected_lines[i].speaker);
        EXPECT_EQ(row.at("cue_tier").as_string(), expected_lines[i].cue_tier);
        EXPECT_EQ(row.at("jp").as_string(), expected_lines[i].jp);
        ASSERT_NE(row.if_contains("en"), nullptr);
        EXPECT_EQ(row.if_contains("translation_failed"), nullptr);

        const std::string actual_en(row.at("en").as_string());
        EXPECT_EQ(actual_en, expected_en);
        EXPECT_TRUE(is_printable_7bit_ascii(actual_en)) << actual_en;
        EXPECT_FALSE(has_real_japanese(actual_en)) << actual_en;
        EXPECT_FALSE(has_cjk_or_fullwidth_punctuation(actual_en)) << actual_en;
        EXPECT_EQ(extract_engine_control_tokens(actual_en),
                  extract_engine_control_tokens(expected_lines[i].jp));
    }
}

static void verify_translated_index_file(
    const std::filesystem::path& index_path,
    const std::filesystem::path& expected_source_dir,
    const std::filesystem::path& expected_output_dir,
    std::size_t expected_api_calls) {
    ASSERT_TRUE(std::filesystem::is_regular_file(index_path))
        << "Missing translated index.json: "
        << wide_to_utf8(index_path.wstring());

    const auto doc =
        bj::parse(TempSandbox::read_bytes(index_path)).as_object();
    std::error_code ec;
    const std::filesystem::path actual_src(
        utf8_to_wide(std::string(doc.at("source_intervals_dir").as_string())));
    const std::filesystem::path actual_out(
        utf8_to_wide(std::string(doc.at("output_dir").as_string())));
    EXPECT_TRUE(std::filesystem::equivalent(actual_src, expected_source_dir, ec))
        << doc.at("source_intervals_dir").as_string();
    EXPECT_TRUE(std::filesystem::equivalent(actual_out, expected_output_dir, ec))
        << doc.at("output_dir").as_string();
    EXPECT_EQ(doc.at("local_model").as_string(), kStubModelName);
    EXPECT_EQ(doc.at("total_intervals").to_number<std::size_t>(),
              kExpectedIntervalCount);
    EXPECT_EQ(doc.at("intervals_translated").to_number<std::size_t>(),
              kExpectedIntervalCount);
    EXPECT_EQ(doc.at("total_lines").to_number<std::size_t>(),
              kTotalFixtureLines);
    EXPECT_EQ(doc.at("lines_translated").to_number<std::size_t>(),
              kTotalFixtureLines);
    EXPECT_EQ(doc.at("lines_failed").to_number<std::size_t>(), 0U);
    EXPECT_EQ(doc.at("api_calls").to_number<std::size_t>(), expected_api_calls);
    EXPECT_EQ(doc.at("prompt_tokens").to_number<std::int64_t>(),
              static_cast<std::int64_t>(expected_api_calls) *
                  kStubPromptEvalCount);
    EXPECT_EQ(doc.at("output_tokens").to_number<std::int64_t>(),
              static_cast<std::int64_t>(expected_api_calls) * kStubEvalCount);

    const auto& intervals = doc.at("intervals").as_array();
    ASSERT_EQ(intervals.size(), kExpectedIntervalCount);

    const auto& iv1 = intervals[0].as_object();
    EXPECT_EQ(iv1.at("interval_index").to_number<std::size_t>(),
              kInterval1Index);
    EXPECT_EQ(iv1.at("filename").as_string(), kInterval1Filename);
    EXPECT_EQ(iv1.at("script_name").as_string(), kInterval1Script);
    EXPECT_EQ(iv1.at("global_start").to_number<std::size_t>(),
              kInterval1GlobalStart);
    EXPECT_EQ(iv1.at("global_end_exclusive").to_number<std::size_t>(),
              kInterval1GlobalStart + kInterval1LineCount);
    EXPECT_EQ(iv1.at("entry_index_start").to_number<std::size_t>(),
              kInterval1EntryStart);
    EXPECT_EQ(iv1.at("entry_index_end_inclusive").to_number<std::size_t>(),
              kInterval1EntryStart + kInterval1LineCount - 1U);
    EXPECT_EQ(iv1.at("line_count").to_number<std::size_t>(),
              kInterval1LineCount);
    EXPECT_EQ(iv1.at("translated_lines").to_number<std::size_t>(),
              kInterval1LineCount);
    EXPECT_EQ(iv1.at("failed_lines").to_number<std::size_t>(), 0U);
    EXPECT_GE(iv1.at("api_calls").to_number<std::size_t>(),
              kMinInterval1ChatCalls);

    const auto& iv2 = intervals[1].as_object();
    EXPECT_EQ(iv2.at("interval_index").to_number<std::size_t>(),
              kInterval2Index);
    EXPECT_EQ(iv2.at("filename").as_string(), kInterval2Filename);
    EXPECT_EQ(iv2.at("script_name").as_string(), kInterval2Script);
    EXPECT_EQ(iv2.at("global_start").to_number<std::size_t>(),
              kInterval2GlobalStart);
    EXPECT_EQ(iv2.at("global_end_exclusive").to_number<std::size_t>(),
              kInterval2GlobalStart + kInterval2LineCount);
    EXPECT_EQ(iv2.at("entry_index_start").to_number<std::size_t>(),
              kInterval2EntryStart);
    EXPECT_EQ(iv2.at("entry_index_end_inclusive").to_number<std::size_t>(),
              kInterval2EntryStart + kInterval2LineCount - 1U);
    EXPECT_EQ(iv2.at("line_count").to_number<std::size_t>(),
              kInterval2LineCount);
    EXPECT_EQ(iv2.at("translated_lines").to_number<std::size_t>(),
              kInterval2LineCount);
    EXPECT_EQ(iv2.at("failed_lines").to_number<std::size_t>(), 0U);
    EXPECT_GE(iv2.at("api_calls").to_number<std::size_t>(), 1U);
}

static void verify_source_immutability(const SeededSandbox& seeded) {
    EXPECT_EQ(TempSandbox::read_bytes(seeded.index_path), seeded.index_bytes);
    EXPECT_EQ(TempSandbox::read_bytes(seeded.interval1_path),
              seeded.interval1_bytes);
    EXPECT_EQ(TempSandbox::read_bytes(seeded.interval2_path),
              seeded.interval2_bytes);
    if (!seeded.tone_path.empty()) {
        EXPECT_EQ(TempSandbox::read_bytes(seeded.tone_path), seeded.tone_bytes);
    }
}

static void verify_wire_chat_calls(
    const std::vector<LocalOllamaStubServer::ChatCallRecord>& calls) {
    ASSERT_GE(calls.size(), kMinTotalChatCalls);
    std::size_t total_matched_lines = 0;
    for (std::size_t i = 0; i < calls.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_TRUE(calls[i].valid_json);
        EXPECT_EQ(calls[i].model, kStubModelName);
        EXPECT_TRUE(calls[i].has_stream_false);
        EXPECT_TRUE(calls[i].has_messages_array);
        EXPECT_FALSE(calls[i].has_system_role_message)
            << "Expected system instructions folded into user message for "
               "Mistral-Nemo/Shisa-v2 compatibility";
        EXPECT_GE(calls[i].matched_line_count, 1U);
        total_matched_lines += calls[i].matched_line_count;
    }
    EXPECT_EQ(total_matched_lines, kTotalFixtureLines);
}

TEST(LocalIntervalTranslateSystemTest,
     RelativeIntervalsPathTranslatesMultiIntervalSandboxAndPreservesSources) {
    const auto exe = locate_installed_spot_check_exe();
    ASSERT_TRUE(std::filesystem::is_regular_file(exe))
        << "Missing staged packaged binary at: " << wide_to_utf8(exe.wstring());

    TempSandbox sandbox("st_local_ollama_relative");
    const SeededSandbox seeded = seed_multi_interval_sandbox(sandbox, true);

    LocalOllamaStubServer stub(std::string(kStubModelName),
                               make_translation_table(false));
    ASSERT_TRUE(stub.is_ready());
    ASSERT_NE(stub.port(), 0U);

    const std::vector<std::pair<std::string, std::string>> env_sentinel{
        {"GEMINI_API_KEY", std::string(kOfflineSentinelKey)}};

    const auto res = run_process_utf8(
        exe,
        {"--local-llm", stub.base_url(),
         "--intervals", "SampleNovel\\script_output\\h_scenes\\"},
        sandbox.path(),
        kCliTimeoutMs,
        env_sentinel);

    ASSERT_FALSE(res.launch_failed) << res.launch_error;
    ASSERT_FALSE(res.timed_out);
    EXPECT_EQ(res.exit_code, 0)
        << "stdout:\n" << res.stdout_text << "\nstderr:\n" << res.stderr_text;
    EXPECT_TRUE(res.stderr_text.empty()) << res.stderr_text;
    EXPECT_NE(res.stdout_text.find(kStubModelName), std::string::npos)
        << res.stdout_text;
    EXPECT_NE(res.stdout_text.find(kInterval1Filename), std::string::npos)
        << res.stdout_text;
    EXPECT_NE(res.stdout_text.find(kInterval2Filename), std::string::npos)
        << res.stdout_text;
    EXPECT_NE(res.stdout_text.find(kTranslatedSubdir), std::string::npos)
        << res.stdout_text;

    EXPECT_GE(stub.tags_call_count(), 1U);
    EXPECT_EQ(stub.unexpected_call_count(), 0U);
    const auto chat_calls = stub.chat_calls();
    verify_wire_chat_calls(chat_calls);

    // Verify auto-loaded ancestor `TONE_OF_NOVEL.md` injected only relevant names.
    const bool saw_haruka = std::any_of(
        chat_calls.begin(), chat_calls.end(), [](const auto& call) {
            return call.prompt_content.find("Haruka Aoi") != std::string::npos;
        });
    const bool saw_ren = std::any_of(
        chat_calls.begin(), chat_calls.end(), [](const auto& call) {
            return call.prompt_content.find("Ren Takase") != std::string::npos;
        });
    const bool saw_unused_shiori = std::any_of(
        chat_calls.begin(), chat_calls.end(), [](const auto& call) {
            return call.prompt_content.find("Shiori Yukimura") !=
                   std::string::npos;
        });
    EXPECT_TRUE(saw_haruka);
    EXPECT_TRUE(saw_ren);
    EXPECT_FALSE(saw_unused_shiori);

    const auto out_dir = seeded.intervals_dir / std::string(kTranslatedSubdir);
    verify_translated_interval_file(
        out_dir / std::string(kInterval1Filename),
        seeded.interval1_bytes,
        kInterval1Index,
        kInterval1Filename,
        kInterval1Script,
        kInterval1GlobalStart,
        kInterval1EntryStart,
        kInterval1Lines,
        false);
    verify_translated_interval_file(
        out_dir / std::string(kInterval2Filename),
        seeded.interval2_bytes,
        kInterval2Index,
        kInterval2Filename,
        kInterval2Script,
        kInterval2GlobalStart,
        kInterval2EntryStart,
        kInterval2Lines,
        false);
    verify_translated_index_file(
        out_dir / std::string(kIndexFilename),
        seeded.intervals_dir,
        out_dir,
        chat_calls.size());

    // Confirm inline `$&` engine token survived the real CLI round-trip.
    const auto iv1_doc =
        bj::parse(TempSandbox::read_bytes(
                      out_dir / std::string(kInterval1Filename)))
            .as_object();
    const std::string control_en(
        iv1_doc.at("lines")
            .as_array()[kInterval1ControlTokenLineIdx]
            .as_object()
            .at("en")
            .as_string());
    EXPECT_NE(control_en.find("$&"), std::string::npos) << control_en;

    verify_source_immutability(seeded);
    EXPECT_FALSE(has_any_tmp_files(sandbox.path()));
}

TEST(LocalIntervalTranslateSystemTest,
     AbsoluteIntervalsPathAndOverwriteRerunReplaceOutputsCleanly) {
    const auto exe = locate_installed_spot_check_exe();
    ASSERT_TRUE(std::filesystem::is_regular_file(exe))
        << "Missing staged packaged binary at: " << wide_to_utf8(exe.wstring());

    TempSandbox sandbox("st_local_ollama_absolute");
    const SeededSandbox seeded = seed_multi_interval_sandbox(sandbox, false);
    const auto unrelated_cwd = sandbox.path() / "unrelated_cwd";
    std::filesystem::create_directories(unrelated_cwd);

    LocalOllamaStubServer stub(std::string(kStubModelName),
                               make_translation_table(false));
    ASSERT_TRUE(stub.is_ready());
    ASSERT_NE(stub.port(), 0U);

    const std::string abs_intervals_arg =
        wide_to_utf8(seeded.intervals_dir.wstring());
    const std::vector<std::pair<std::string, std::string>> env_sentinel{
        {"GEMINI_API_KEY", std::string(kOfflineSentinelKey)}};

    // Pass 1: absolute `--intervals` path from an unrelated working directory.
    const auto run1 = run_process_utf8(
        exe,
        {"--local-llm", stub.base_url(), "--intervals", abs_intervals_arg},
        unrelated_cwd,
        kCliTimeoutMs,
        env_sentinel);
    ASSERT_FALSE(run1.launch_failed) << run1.launch_error;
    ASSERT_FALSE(run1.timed_out);
    EXPECT_EQ(run1.exit_code, 0)
        << "stdout:\n" << run1.stdout_text << "\nstderr:\n" << run1.stderr_text;
    EXPECT_TRUE(run1.stderr_text.empty()) << run1.stderr_text;
    EXPECT_GE(stub.tags_call_count(), 1U);
    EXPECT_EQ(stub.unexpected_call_count(), 0U);
    const auto calls_run1 = stub.chat_calls();
    verify_wire_chat_calls(calls_run1);

    const auto out_dir = seeded.intervals_dir / std::string(kTranslatedSubdir);
    verify_translated_interval_file(
        out_dir / std::string(kInterval1Filename),
        seeded.interval1_bytes,
        kInterval1Index,
        kInterval1Filename,
        kInterval1Script,
        kInterval1GlobalStart,
        kInterval1EntryStart,
        kInterval1Lines,
        false);
    verify_translated_interval_file(
        out_dir / std::string(kInterval2Filename),
        seeded.interval2_bytes,
        kInterval2Index,
        kInterval2Filename,
        kInterval2Script,
        kInterval2GlobalStart,
        kInterval2EntryStart,
        kInterval2Lines,
        false);
    verify_translated_index_file(
        out_dir / std::string(kIndexFilename),
        seeded.intervals_dir,
        out_dir,
        calls_run1.size());
    EXPECT_FALSE(has_any_tmp_files(sandbox.path()));

    // Multi-model ambiguity gate: when `/api/tags` advertises 2 models and `--local-model`
    // is omitted, CLI must exit non-zero, list both models in stderr, make 0 `/api/chat`
    // calls, and leave Pass 1 outputs intact.
    stub.set_advertised_models(
        {std::string(kDecoyModelName), std::string(kStubModelName)});
    stub.set_translations(make_translation_table(true));
    stub.reset_records();

    const auto ambig_run = run_process_utf8(
        exe,
        {"--local-llm", stub.base_url(), "--intervals", abs_intervals_arg},
        unrelated_cwd,
        kCliTimeoutMs,
        env_sentinel);
    ASSERT_FALSE(ambig_run.launch_failed) << ambig_run.launch_error;
    ASSERT_FALSE(ambig_run.timed_out);
    EXPECT_NE(ambig_run.exit_code, 0)
        << "stdout:\n" << ambig_run.stdout_text
        << "\nstderr:\n" << ambig_run.stderr_text;
    EXPECT_NE(ambig_run.stderr_text.find(kDecoyModelName), std::string::npos)
        << ambig_run.stderr_text;
    EXPECT_NE(ambig_run.stderr_text.find(kStubModelName), std::string::npos)
        << ambig_run.stderr_text;
    EXPECT_GE(stub.tags_call_count(), 1U);
    EXPECT_TRUE(stub.chat_calls().empty());
    verify_translated_interval_file(
        out_dir / std::string(kInterval1Filename),
        seeded.interval1_bytes,
        kInterval1Index,
        kInterval1Filename,
        kInterval1Script,
        kInterval1GlobalStart,
        kInterval1EntryStart,
        kInterval1Lines,
        false);

    // Pass 2: pass explicit `--local-model` (case-insensitive) against the 2-model server
    // and verify clean v2 overwrite.
    stub.reset_records();

    const auto run2 = run_process_utf8(
        exe,
        {"--local-llm", stub.base_url(),
         "--intervals", abs_intervals_arg,
         "--local-model", std::string(kStubModelUppercase)},
        unrelated_cwd,
        kCliTimeoutMs,
        env_sentinel);
    ASSERT_FALSE(run2.launch_failed) << run2.launch_error;
    ASSERT_FALSE(run2.timed_out);
    EXPECT_EQ(run2.exit_code, 0)
        << "stdout:\n" << run2.stdout_text << "\nstderr:\n" << run2.stderr_text;
    EXPECT_TRUE(run2.stderr_text.empty()) << run2.stderr_text;
    EXPECT_GE(stub.tags_call_count(), 1U);
    EXPECT_EQ(stub.unexpected_call_count(), 0U);
    const auto calls_run2 = stub.chat_calls();
    verify_wire_chat_calls(calls_run2);

    verify_translated_interval_file(
        out_dir / std::string(kInterval1Filename),
        seeded.interval1_bytes,
        kInterval1Index,
        kInterval1Filename,
        kInterval1Script,
        kInterval1GlobalStart,
        kInterval1EntryStart,
        kInterval1Lines,
        true);
    verify_translated_interval_file(
        out_dir / std::string(kInterval2Filename),
        seeded.interval2_bytes,
        kInterval2Index,
        kInterval2Filename,
        kInterval2Script,
        kInterval2GlobalStart,
        kInterval2EntryStart,
        kInterval2Lines,
        true);
    verify_translated_index_file(
        out_dir / std::string(kIndexFilename),
        seeded.intervals_dir,
        out_dir,
        calls_run2.size());

    verify_source_immutability(seeded);
    EXPECT_FALSE(has_any_tmp_files(sandbox.path()));
}

TEST(LocalIntervalTranslateSystemTest,
     InvalidLocalLlmAndIntervalsCliCombinationsFailCleanlyWithZeroHttpCalls) {
    const auto exe = locate_installed_spot_check_exe();
    ASSERT_TRUE(std::filesystem::is_regular_file(exe))
        << "Missing staged packaged binary at: " << wide_to_utf8(exe.wstring());

    TempSandbox sandbox("st_local_ollama_cli_invalid");
    const SeededSandbox seeded = seed_multi_interval_sandbox(sandbox, false);

    LocalOllamaStubServer stub(std::string(kStubModelName),
                               make_translation_table(false));
    ASSERT_TRUE(stub.is_ready());
    ASSERT_NE(stub.port(), 0U);

    const std::string stub_url = stub.base_url();
    const std::string intervals_arg =
        wide_to_utf8(seeded.intervals_dir.wstring());
    const std::string missing_intervals_arg =
        wide_to_utf8((sandbox.path() / "missing_h_scenes_dir").wstring());
    const std::string gguf_arg =
        wide_to_utf8(sandbox.write_bytes("raw_weights.gguf", "GGUF").wstring());
    const std::string missing_llm_arg =
        wide_to_utf8((sandbox.path() / "missing_local_llm_bundle").wstring());
    const std::vector<std::pair<std::string, std::string>> env_sentinel{
        {"GEMINI_API_KEY", std::string(kOfflineSentinelKey)}};

    struct InvalidCliCase {
        const char* name;
        std::vector<std::string> args;
        bool expect_gguf_diag = false;
    };

    const std::vector<InvalidCliCase> invalid_cases{
        {"local_llm_without_intervals", {"--local-llm", stub_url}, false},
        {"intervals_without_local_llm", {"--intervals", intervals_arg}, false},
        {"stray_local_model_without_local_llm",
         {"--local-model", std::string(kStubModelName)},
         false},
        {"local_llm_conflicts_with_dump_h_scenes",
         {"--local-llm", stub_url, "--intervals", intervals_arg,
          "--dump-h-scenes"},
         false},
        {"local_llm_conflicts_with_scan_only",
         {"--local-llm", stub_url, "--intervals", intervals_arg,
          "--scan-only"},
         false},
        {"local_llm_conflicts_with_apply",
         {"--local-llm", stub_url, "--intervals", intervals_arg, "--apply"},
         false},
        {"local_llm_conflicts_with_dry_run",
         {"--local-llm", stub_url, "--intervals", intervals_arg, "--dry-run"},
         false},
        {"local_llm_conflicts_with_game",
         {"--local-llm", stub_url, "--intervals", intervals_arg,
          "--game", "SampleNovel"},
         false},
        {"local_llm_conflicts_with_game_dir",
         {"--local-llm", stub_url, "--intervals", intervals_arg,
          "--game-dir", intervals_arg},
         false},
        {"local_llm_conflicts_with_out",
         {"--local-llm", stub_url, "--intervals", intervals_arg,
          "--out", intervals_arg},
         false},
        {"missing_intervals_directory",
         {"--local-llm", stub_url, "--intervals", missing_intervals_arg},
         false},
        {"missing_local_llm_path_rejected",
         {"--local-llm", missing_llm_arg, "--intervals", intervals_arg},
         false},
        {"raw_gguf_local_llm_rejected",
         {"--local-llm", gguf_arg, "--intervals", intervals_arg},
         true},
    };

    for (const auto& tc : invalid_cases) {
        SCOPED_TRACE(tc.name);
        const auto res = run_process_utf8(
            exe, tc.args, sandbox.path(), kCliTimeoutMs, env_sentinel);
        ASSERT_FALSE(res.launch_failed) << res.launch_error;
        ASSERT_FALSE(res.timed_out);
        EXPECT_NE(res.exit_code, 0)
            << "stdout:\n" << res.stdout_text << "\nstderr:\n"
            << res.stderr_text;
        EXPECT_FALSE(res.stderr_text.empty());
        if (tc.expect_gguf_diag) {
            EXPECT_NE(to_lower_ascii(res.stderr_text).find("gguf"),
                      std::string::npos)
                << res.stderr_text;
        }
    }

    EXPECT_EQ(stub.tags_call_count(), 0U);
    EXPECT_EQ(stub.unexpected_call_count(), 0U);
    EXPECT_TRUE(stub.chat_calls().empty());
    EXPECT_FALSE(std::filesystem::exists(
        seeded.intervals_dir / std::string(kTranslatedSubdir)));
    verify_source_immutability(seeded);
    EXPECT_FALSE(has_any_tmp_files(sandbox.path()));
}

}  // namespace
}  // namespace spot_checker
