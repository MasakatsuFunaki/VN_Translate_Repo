// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki

#include "common/util.h"
#include "translate/gemini_client.h"
#include "translate/glossary.h"
#include "translate/speaker_gate.h"
#include "translate/translate_core.h"
#include "translator_logic.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace bj = boost::json;

constexpr std::size_t kExpectedGlossarySpeakers = 324U;
constexpr std::size_t kExpectedCoreCastSpeakers = 19U;
constexpr std::size_t kExpectedInlineTaggedLines = 2U;

struct CapturedWireCall {
    std::string target;
    bj::object root;
    std::string system_text;
    std::string user_text;
    std::int64_t max_output_tokens = 0;
    std::string thinking_level;
    std::size_t numbered_target_count = 0U;
};

std::size_t CountNumberedTargetsInUserPrompt(std::string_view user_prompt) {
    constexpr std::string_view kOpenTag = "<lines_to_translate>";
    constexpr std::string_view kCloseTag = "</lines_to_translate>";
    const std::size_t open_pos = user_prompt.find(kOpenTag);
    const std::size_t close_pos = user_prompt.find(kCloseTag);
    if (open_pos == std::string_view::npos || close_pos == std::string_view::npos ||
        close_pos <= open_pos) {
        return 0U;
    }
    const std::string_view section = user_prompt.substr(
        open_pos + kOpenTag.size(), close_pos - (open_pos + kOpenTag.size()));
    std::size_t count = 0U;
    std::size_t pos = 0U;
    while (pos < section.size()) {
        const std::size_t nl = section.find('\n', pos);
        std::string_view line =
            (nl == std::string_view::npos) ? section.substr(pos) : section.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? section.size() : (nl + 1U);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
            line.remove_prefix(1U);
        }
        std::size_t d = 0U;
        while (d < line.size() && std::isdigit(static_cast<unsigned char>(line[d]))) {
            ++d;
        }
        if (d > 0U && d < line.size() && line[d] == '.') {
            ++count;
        }
    }
    return count;
}

CapturedWireCall ParseCapturedWireRequest(std::string_view target,
                                          std::string_view request_body) {
    CapturedWireCall cap;
    cap.target = std::string(target);
    cap.root = bj::parse(request_body).as_object();
    if (const auto* sys = cap.root.if_contains("systemInstruction");
        sys != nullptr && sys->is_object()) {
        const auto& parts = sys->as_object().at("parts").as_array();
        if (!parts.empty()) {
            cap.system_text = std::string(parts[0].as_object().at("text").as_string());
        }
    }
    const auto& contents = cap.root.at("contents").as_array();
    if (!contents.empty()) {
        const auto& parts = contents[0].as_object().at("parts").as_array();
        if (!parts.empty()) {
            cap.user_text = std::string(parts[0].as_object().at("text").as_string());
        }
    }
    const auto& gen_cfg = cap.root.at("generationConfig").as_object();
    cap.max_output_tokens = gen_cfg.at("maxOutputTokens").as_int64();
    if (const auto* tc = gen_cfg.if_contains("thinkingConfig");
        tc != nullptr && tc->is_object()) {
        if (const auto* tl = tc->as_object().if_contains("thinkingLevel");
            tl != nullptr && tl->is_string()) {
            cap.thinking_level = std::string(tl->as_string());
        }
    }
    cap.numbered_target_count = CountNumberedTargetsInUserPrompt(cap.user_text);
    return cap;
}

bj::value BuildCoreCastCorpusJson() {
    const std::vector<std::string> core_cast = {
        "鷹志",
        "聖騎士ホーク",
        "鷲介",
        "隼人",
        "ヨージ",
        "ガルーダ",
        "翔",
        "小鳩",
        "明日香",
        "日和子",
        "鳴",
        "京",
        "亜衣",
        "狩男",
        "英里子",
        "紀奈子",
        "和馬",
        "春恵",
        "蔵人",
    };

    bj::array s00_strings;
    for (std::size_t i = 0; i < core_cast.size(); ++i) {
        bj::object entry;
        entry["speaker"] = core_cast[i];
        if (i == 0U) {
            entry["text"] = "<10>\\　<\"柳原|やなぎはら\">の街$&寒い";
        } else if (i == 1U) {
            entry["text"] = "「待て！\\行くな！」";
        } else {
            entry["text"] = "「冬の柳原で会おう」";
        }
        s00_strings.push_back(std::move(entry));
    }

    bj::object s00_obj;
    s00_obj["strings"] = std::move(s00_strings);

    bj::object root;
    root["s00_00.sob"] = std::move(s00_obj);
    return root;
}

}  // namespace

TEST(TranslateCorpusTest, GlossaryAndSpeakerGateValidateTrackedToneAndCoreCastCorpus) {
    using namespace oretsuba::translate;

    const fs::path proj_dir = fs::u8path(ORETSUBA_PROJECT_DIR);
    const fs::path tone_path = proj_dir / "TONE_OF_NOVEL.md";
    ASSERT_TRUE(fs::is_regular_file(tone_path)) << tone_path.u8string();

    Glossary glossary;
    ASSERT_TRUE(glossary.LoadFromToneFile(tone_path.u8string()));
    EXPECT_EQ(glossary.SpeakerTranslationMap().size(), kExpectedGlossarySpeakers);
    EXPECT_EQ(glossary.LookupSpeaker("鷹志").value_or(""), "Takashi");
    EXPECT_EQ(glossary.LookupSpeaker("聖騎士ホーク").value_or(""), "Holy Knight Hawk");
    EXPECT_EQ(glossary.LookupSpeaker("鷲介").value_or(""), "Shuusuke");
    EXPECT_EQ(glossary.LookupSpeaker("隼人").value_or(""), "Hayato");
    EXPECT_EQ(glossary.LookupSpeaker("ヨージ").value_or(""), "Yoji");
    EXPECT_EQ(glossary.LookupSpeaker("蔵人").value_or(""), "Kurando");
    EXPECT_FALSE(glossary.LookupSpeaker("「").has_value());
    EXPECT_FALSE(glossary.LookupSpeaker("。").has_value());
    EXPECT_NE(glossary.SystemPrompt().find("Kurando Hariu"), std::string::npos);
    EXPECT_EQ(glossary.SystemPrompt().find("Karuo Hariu"), std::string::npos);
    EXPECT_EQ(glossary.SystemPrompt().find("Gretagard"), std::string::npos);
    EXPECT_NE(glossary.NeutralSystemPrompt().find("<name_reference>"), std::string::npos);
    EXPECT_NE(glossary.NeutralSystemPrompt().find("グレタガルド = Gretagik"), std::string::npos);

    SpeakerGate gate;
    const auto decomp = gate.DecomposeInlineControls("<10>\\　<\"柳原|やなぎはら\">の街$&寒い");
    EXPECT_EQ(decomp.leading_control_prefix, "<10>\\");
    EXPECT_EQ(decomp.clean_text, "　柳原の街$&寒い");
    EXPECT_TRUE(decomp.has_midline_pause);

    const std::string preserved =
        gate.PreserveInlineControls("「待て！$&行くな！」", "\"Wait right there! Don't go!\"");
    EXPECT_NE(preserved.find("$&"), std::string::npos);

    const bj::value corpus = BuildCoreCastCorpusJson();
    const SpeakerCheckReport report = gate.ValidateCorpus(corpus, glossary);
    EXPECT_TRUE(report.passed) << report.reason;
    EXPECT_EQ(report.corpus_speakers, kExpectedCoreCastSpeakers);
    EXPECT_EQ(report.inline_tag_lines, kExpectedInlineTaggedLines);

    bj::object unmapped_entry;
    unmapped_entry["speaker"] = "未登録スピーカー";
    unmapped_entry["text"] = "「テスト」";
    bj::object unmapped_script;
    unmapped_script["strings"] = bj::array{std::move(unmapped_entry)};
    bj::object unmapped_root;
    unmapped_root["s99_99.sob"] = std::move(unmapped_script);

    const SpeakerCheckReport failed_report = gate.ValidateCorpus(unmapped_root, glossary);
    EXPECT_FALSE(failed_report.passed);
    EXPECT_EQ(failed_report.failed_check, 1);
}

namespace {

class ScopedSandboxDir {
public:
    explicit ScopedSandboxDir(std::string_view tag) {
        static std::atomic<unsigned int> counter{0U};
        const unsigned int id = counter.fetch_add(1U, std::memory_order_relaxed);
        dir_ = fs::temp_directory_path() /
               fs::u8path(std::string("oretsuba_ct_") + std::string(tag) + "_" +
                          std::to_string(id));
        std::error_code ec;
        fs::remove_all(dir_, ec);
        fs::create_directories(dir_, ec);
    }

    ~ScopedSandboxDir() {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    ScopedSandboxDir(const ScopedSandboxDir&) = delete;
    ScopedSandboxDir& operator=(const ScopedSandboxDir&) = delete;

    const fs::path& path() const noexcept { return dir_; }

private:
    fs::path dir_;
};

std::string BuildNumberedGeminiWireJson(const std::vector<std::string>& lines,
                                        std::int64_t thoughts_tokens) {
    static constexpr std::int64_t kSyntheticPromptTokens = 480;
    static constexpr std::int64_t kSyntheticCandidateTokens = 120;

    bj::array parts;
    if (thoughts_tokens > 0) {
        parts.push_back(bj::object{
            {"thought", true},
            {"text", "Cross-line register and terminology verification."},
        });
    }
    std::string body;
    for (std::size_t i = 0U; i < lines.size(); ++i) {
        if (i > 0U) {
            body += '\n';
        }
        body += std::to_string(i + 1U) + ". " + lines[i];
    }
    parts.push_back(bj::object{{"text", body}});

    bj::object root;
    root["candidates"] = bj::array{
        bj::object{
            {"content", bj::object{{"role", "model"}, {"parts", std::move(parts)}}},
            {"finishReason", "STOP"},
        },
    };
    root["usageMetadata"] = bj::object{
        {"promptTokenCount", kSyntheticPromptTokens},
        {"candidatesTokenCount", kSyntheticCandidateTokens},
        {"thoughtsTokenCount", thoughts_tokens},
    };
    return bj::serialize(root);
}

std::unordered_map<std::string, std::string> ReadTsvEntriesStrictCp932(const fs::path& tsv_path) {
    const oretsuba::Bytes raw = oretsuba::ReadFileBytes(tsv_path.u8string());
    const std::string text(reinterpret_cast<const char*>(raw.data()), raw.size());
    std::istringstream iss(text);
    std::string line;
    std::unordered_map<std::string, std::string> out;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        const std::size_t tab = line.find('\t');
        EXPECT_NE(tab, std::string::npos) << "Malformed TSV row: " << line;
        if (tab == std::string::npos) {
            continue;
        }
        const std::string jp_col = line.substr(0, tab);
        const std::string en_col = line.substr(tab + 1U);
        const auto jp_cp932 = oretsuba::Utf8ToCp932Strict(jp_col);
        const auto en_cp932 = oretsuba::Utf8ToCp932Strict(en_col);
        EXPECT_TRUE(jp_cp932.has_value()) << jp_col;
        EXPECT_TRUE(en_cp932.has_value()) << en_col;
        if (jp_cp932.has_value()) {
            EXPECT_EQ(oretsuba::Cp932ToUtf8Strict(*jp_cp932).value_or(""), jp_col);
        }
        if (en_cp932.has_value()) {
            EXPECT_EQ(oretsuba::Cp932ToUtf8Strict(*en_cp932).value_or(""), en_col);
        }
        out.emplace(jp_col, en_col);
    }
    return out;
}

bool HasAnyTempArtifacts(const fs::path& root) {
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
        if (entry.path().extension() == ".tmp") {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST(TranslateCorpusTest,
     TranslatePipelineIsolatesSobBoundariesRefusesStrikeOneAndRecoversOnResume) {
    using namespace oretsuba::translate;

    static constexpr unsigned kHttpOk = static_cast<unsigned>(vn::llm::kHttpStatusOk);
    static constexpr int kComponentBatchSize = 16;
    static constexpr std::size_t kFirstScriptLines = 20U;   // 16 + 4 (.sob boundary flush!)
    static constexpr std::size_t kSecondScriptLines = 32U;  // 16 + 16 (Strike 1 + Strike 2)
    static constexpr std::size_t kTotalCorpusLines = kFirstScriptLines + kSecondScriptLines;
    static constexpr std::int64_t kActiveThoughts = 680;
    static constexpr std::size_t kExpectedPass1HttpCalls = 4U;
    static constexpr std::size_t kExpectedPass2HttpCalls = 2U;

    const fs::path repo_proj_dir = fs::u8path(ORETSUBA_PROJECT_DIR);
    const fs::path repo_tone_path = repo_proj_dir / "TONE_OF_NOVEL.md";
    ASSERT_TRUE(fs::is_regular_file(repo_tone_path));

    const ScopedSandboxDir sandbox("sob_boundary_and_strike");
    const fs::path tone_path = sandbox.path() / "TONE_OF_NOVEL.md";
    const fs::path script_out = sandbox.path() / "script_output";
    const fs::path extracted_path = script_out / "extracted_text.json";
    const fs::path translated_path = script_out / "translated_text.json";
    const fs::path cache_path = script_out / "translation_cache_gemini.json";
    const fs::path last_batch_path = script_out / "last_gemini_translate" / "last_translation.json";
    const fs::path tsv_path = sandbox.path() / "game" / "translation_table.tsv";
    fs::create_directories(script_out);
    fs::create_directories(tsv_path.parent_path());
    fs::copy_file(repo_tone_path, tone_path, fs::copy_options::overwrite_existing);

    const char* const kSpeakers[] = {"鷹志", "小鳩", "明日香", "聖騎士ホーク"};
    constexpr std::size_t kSpeakerCycle = 4U;

    std::vector<std::string> jp_lines;
    jp_lines.reserve(kTotalCorpusLines);
    bj::array s01_strings;
    bj::array s02_strings;
    for (std::size_t i = 0U; i < kTotalCorpusLines; ++i) {
        std::string jp;
        if (i == 0U) {
            jp = "<10>\\「お兄ちゃん、<\"柳原|やなぎはら\">のクレープ屋へ行こうよ！$&急ごう！」";
        } else if (i < kFirstScriptLines) {
            jp = "「第一章ルートＡの台詞番号" + std::to_string(i + 1U) + "番目だよ」";
        } else {
            jp = "「第二章別ルートの台詞番号" + std::to_string(i + 1U) + "番目だよ」";
        }
        jp_lines.push_back(jp);
        bj::object row{
            {"type", "dialogue"},
            {"speaker", kSpeakers[i % kSpeakerCycle]},
            {"text", jp},
        };
        if (i < kFirstScriptLines) {
            s01_strings.push_back(std::move(row));
        } else {
            s02_strings.push_back(std::move(row));
        }
    }

    bj::object extracted_root;
    extracted_root["s01_01a.sob"] = bj::object{{"file", "s01_01a.sob"}, {"strings", std::move(s01_strings)}};
    extracted_root["s01_02a.sob"] = bj::object{{"file", "s01_02a.sob"}, {"strings", std::move(s02_strings)}};
    const std::string extracted_bytes = oretsuba::JsonPretty(extracted_root) + "\n";
    oretsuba::WriteFileBytes(extracted_path.u8string(), extracted_bytes);

    TranslateOptions opts;
    opts.batch_size = kComponentBatchSize;
    opts.project_dir = sandbox.path().u8string();
    opts.extracted_file = extracted_path.u8string();
    opts.translated_file = translated_path.u8string();
    opts.cache_file = cache_path.u8string();
    opts.tsv_file = tsv_path.u8string();
    opts.last_batch_log_file = last_batch_path.u8string();
    opts.tone_file = tone_path.u8string();

    // Pass 1:
    // - Call 1: s01_01a.sob [0..15] (16 lines, thoughts = 680) -> cached.
    // - Call 2: s01_01a.sob [16..19] (4 lines flushed at .sob boundary!, thoughts = 680) -> cached.
    // - Call 3: s01_02a.sob [20..35] (16 lines, thoughts = 0) -> Strike 1 refused (uncached).
    // - Call 4: s01_02a.sob [36..51] (16 lines, thoughts = 0) -> Strike 2 ZeroThoughtError abort!
    std::vector<CapturedWireCall> pass1_wire_calls;
    GeminiClient pass1_client(
        "synthetic-ct-key",
        kDefaultModel,
        sandbox.path().u8string(),
        [&](std::string_view target,
            std::string_view request_body,
            int /*timeout_sec*/) -> HttpResponse {
            const CapturedWireCall cap = ParseCapturedWireRequest(target, request_body);
            pass1_wire_calls.push_back(cap);
            const std::size_t lt_open = cap.user_text.find("<lines_to_translate>");
            const std::size_t lt_close = cap.user_text.find("</lines_to_translate>");
            const std::string lt_sec =
                (lt_open != std::string::npos && lt_close != std::string::npos && lt_close > lt_open)
                    ? cap.user_text.substr(lt_open, lt_close - lt_open)
                    : std::string{};

            const bool has_crepe_opening =
                lt_sec.find("柳原のクレープ屋へ行こうよ") != std::string::npos;
            const bool is_s01_script =
                has_crepe_opening || lt_sec.find("第一章ルートＡ") != std::string::npos;

            std::vector<std::string> batch_en;
            batch_en.reserve(cap.numbered_target_count);
            for (std::size_t i = 0U; i < cap.numbered_target_count; ++i) {
                if (has_crepe_opening && i == 0U) {
                    batch_en.push_back(
                        "\"Big Brother, let's visit Yanagihara's crêpe café!$&Hurry up!\"");
                } else {
                    batch_en.push_back(
                        std::string(is_s01_script ? "\"Pass 1 s01 line " : "\"Pass 1 s02 line ") +
                        std::to_string(i + 1U) + ".\"");
                }
            }
            const std::int64_t thoughts = is_s01_script ? kActiveThoughts : 0;
            return HttpResponse{kHttpOk, BuildNumberedGeminiWireJson(batch_en, thoughts)};
        });

    TranslateCore pass1_core(&pass1_client);
    EXPECT_EQ(pass1_core.Run(opts), kExitError);
    ASSERT_EQ(pass1_wire_calls.size(), kExpectedPass1HttpCalls);
    EXPECT_FALSE(HasAnyTempArtifacts(sandbox.path()));

    // Inspect EVERY outbound wire_request in Pass 1:
    for (std::size_t c = 0U; c < pass1_wire_calls.size(); ++c) {
        SCOPED_TRACE(c);
        EXPECT_EQ(pass1_wire_calls[c].max_output_tokens, vn::llm::kMaxOutputTokensCeiling);
        EXPECT_EQ(pass1_wire_calls[c].thinking_level, "MEDIUM");
    }
    // Call 1 (s01_01a [0..15]): 16 targets, <context_after> has s01_01a [16..19] ONLY (zero s01_02a!).
    EXPECT_EQ(pass1_wire_calls[0].numbered_target_count, 16U);
    EXPECT_EQ(pass1_wire_calls[0].user_text.find("<previous_context>"), std::string::npos);
    EXPECT_NE(pass1_wire_calls[0].user_text.find("<context_after>"), std::string::npos);
    EXPECT_NE(pass1_wire_calls[0].user_text.find("第一章ルートＡの台詞番号17番目"), std::string::npos);
    EXPECT_EQ(pass1_wire_calls[0].user_text.find("第二章別ルート"), std::string::npos);

    // Call 2 (s01_01a [16..19]): 4 targets flushed at .sob boundary, bilingual JP | EN <previous_context>,
    // NO <context_after> (zero s01_02a bleed!).
    EXPECT_EQ(pass1_wire_calls[1].numbered_target_count, 4U);
    EXPECT_NE(pass1_wire_calls[1].user_text.find("<previous_context>"), std::string::npos);
    EXPECT_NE(pass1_wire_calls[1].user_text.find("JP: 「お兄ちゃん、柳原のクレープ屋へ行こうよ！$&急ごう！」 | EN: \"Big Brother, let's visit Yanagihara's crepe cafe!$&Hurry up!\""),
              std::string::npos);
    EXPECT_EQ(pass1_wire_calls[1].user_text.find("<context_after>"), std::string::npos);
    EXPECT_EQ(pass1_wire_calls[1].user_text.find("第二章別ルート"), std::string::npos);

    // Call 3 (s01_02a [20..35]): 16 targets, <previous_context> RESET at .sob boundary (zero s01_01a bleed!).
    EXPECT_EQ(pass1_wire_calls[2].numbered_target_count, 16U);
    EXPECT_EQ(pass1_wire_calls[2].user_text.find("<previous_context>"), std::string::npos);
    EXPECT_EQ(pass1_wire_calls[2].user_text.find("第一章ルートＡ"), std::string::npos);
    EXPECT_NE(pass1_wire_calls[2].user_text.find("第二章別ルートの台詞番号37番目"), std::string::npos);

    // Read-only input must remain byte-for-byte unmodified.
    const oretsuba::Bytes extracted_after_pass1 = oretsuba::ReadFileBytes(extracted_path.u8string());
    EXPECT_EQ(
        std::string(reinterpret_cast<const char*>(extracted_after_pass1.data()),
                    extracted_after_pass1.size()),
        extracted_bytes);

    ASSERT_TRUE(fs::is_regular_file(cache_path));
    const TranslationCache pass1_cache = LoadCache(cache_path.u8string());
    // Zero glossary homographs ("水" -> "Water", "声" -> "Voice") seeded into dialogue cache!
    EXPECT_EQ(pass1_cache.Size(), kFirstScriptLines);
    EXPECT_FALSE(pass1_cache.Contains("水"));
    EXPECT_FALSE(pass1_cache.Contains("声"));
    EXPECT_FALSE(pass1_cache.Contains("鷹志"));
    for (std::size_t i = 0U; i < kFirstScriptLines; ++i) {
        SCOPED_TRACE(i);
        ASSERT_NE(pass1_cache.Find(jp_lines[i]), nullptr);
    }
    EXPECT_EQ(*pass1_cache.Find(jp_lines[0]),
              "\"Big Brother, let's visit Yanagihara's crepe cafe!$&Hurry up!\"");
    for (std::size_t i = kFirstScriptLines; i < kTotalCorpusLines; ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(pass1_cache.Find(jp_lines[i]), nullptr)
            << "Strike-1 or Strike-2 0-thought line leaked into disk cache at index " << i;
    }

    // Pass 2: Provider reasoning recovers -> s01_01a.sob is 100% cached (0 calls),
    // s01_02a.sob translates 16 + 16 = 32 lines across exact 2 calls.
    std::vector<CapturedWireCall> pass2_wire_calls;
    GeminiClient pass2_client(
        "synthetic-ct-key",
        kDefaultModel,
        sandbox.path().u8string(),
        [&](std::string_view target,
            std::string_view request_body,
            int /*timeout_sec*/) -> HttpResponse {
            const CapturedWireCall cap = ParseCapturedWireRequest(target, request_body);
            pass2_wire_calls.push_back(cap);
            const std::size_t lt_open = cap.user_text.find("<lines_to_translate>");
            const std::size_t lt_close = cap.user_text.find("</lines_to_translate>");
            const std::string lt_sec =
                (lt_open != std::string::npos && lt_close != std::string::npos && lt_close > lt_open)
                    ? cap.user_text.substr(lt_open, lt_close - lt_open)
                    : std::string{};
            const bool is_s02_first_half =
                lt_sec.find(jp_lines[kFirstScriptLines]) != std::string::npos;
            const std::string_view batch_label = is_s02_first_half ? "1" : "2";

            std::vector<std::string> batch_en;
            batch_en.reserve(cap.numbered_target_count);
            for (std::size_t i = 0U; i < cap.numbered_target_count; ++i) {
                batch_en.push_back(
                    "\"Recovered batch " + std::string(batch_label) +
                    " line " + std::to_string(i + 1U) + " • naïve façade.\"");
            }
            return HttpResponse{kHttpOk, BuildNumberedGeminiWireJson(batch_en, kActiveThoughts)};
        });

    TranslateCore pass2_core(&pass2_client);
    ASSERT_EQ(pass2_core.Run(opts), kExitOk);
    ASSERT_EQ(pass2_wire_calls.size(), kExpectedPass2HttpCalls);
    EXPECT_EQ(pass2_wire_calls[0].user_text.find("<previous_context>"), std::string::npos);
    EXPECT_NE(pass2_wire_calls[1].user_text.find("<previous_context>"), std::string::npos);
    EXPECT_NE(pass2_wire_calls[1].user_text.find("JP: 「第二章別ルートの台詞番号21番目だよ」 | EN: \"Recovered batch 1 line 1 * naive facade.\""),
              std::string::npos);
    EXPECT_FALSE(HasAnyTempArtifacts(sandbox.path()));

    const TranslationCache pass2_cache = LoadCache(cache_path.u8string());
    EXPECT_EQ(pass2_cache.Size(), kTotalCorpusLines);
    for (std::size_t i = 0U; i < kTotalCorpusLines; ++i) {
        SCOPED_TRACE(i);
        const std::string* en = pass2_cache.Find(jp_lines[i]);
        ASSERT_NE(en, nullptr);
        EXPECT_TRUE(oretsuba::Utf8ToCp932Strict(*en).has_value()) << *en;
        EXPECT_FALSE(NeedsTranslation(*en)) << *en;
    }
    EXPECT_EQ(*pass2_cache.Find(jp_lines[kFirstScriptLines]),
              "\"Recovered batch 1 line 1 * naive facade.\"");

    ASSERT_TRUE(fs::is_regular_file(tsv_path));
    const auto tsv_entries = ReadTsvEntriesStrictCp932(tsv_path);
    ASSERT_GT(tsv_entries.size(), kTotalCorpusLines + kExpectedGlossarySpeakers - 5U);
    const std::string normalized_first_key =
        "「お兄ちゃん、柳原のクレープ屋へ行こうよ！$&急ごう！」";
    ASSERT_NE(tsv_entries.find(normalized_first_key), tsv_entries.end());
    EXPECT_EQ(tsv_entries.at(normalized_first_key),
              "\"Big Brother, let's visit Yanagihara's crepe cafe!$&Hurry up!\"");

    // Producer -> real proxy_dll consumer verification: load emitted TSV into
    // oretsuba::proxy::TranslationCatalog and translate raw CP932 SOB records.
    oretsuba::proxy::TranslationCatalog runtime_catalog;
    const std::size_t loaded_rows = runtime_catalog.LoadFromFile(tsv_path.wstring().c_str());
    ASSERT_EQ(loaded_rows, tsv_entries.size());

    const std::string raw_kobato_sob_cp932 =
        oretsuba::proxy::TranslationCatalog::Utf8ToCp932(
            "#小鳩\\KOB0101$&$<10>\\「お兄ちゃん、<\"柳原|やなぎはら\">のクレープ屋へ行こうよ！$&急ごう！」$");
    std::array<char, oretsuba::proxy::kDefaultScratchBufferCapacity> formatted_buf = {};
    ASSERT_TRUE(runtime_catalog.FormatDialogueOrNarration(
        raw_kobato_sob_cp932, formatted_buf.data(), formatted_buf.size()));
    EXPECT_STREQ(
        formatted_buf.data(),
        "#Kobato\\KOB0101$&$<10>\\\"Big Brother, let's visit Yanagihara's crepe cafe!$&Hurry up!\"$");

    const std::string raw_takashi_recovered_cp932 =
        oretsuba::proxy::TranslationCatalog::Utf8ToCp932(
            "#鷹志\\TAK0205$&$" + jp_lines[kFirstScriptLines] + "$");
    EXPECT_EQ(
        runtime_catalog.TranslateMessageRecord(raw_takashi_recovered_cp932),
        "#Takashi\\TAK0205$&$\"Recovered batch 1 line 1 * naive facade.\"$");

    // Pass 3: Immediate replay is 100% idempotent with 0 HTTP calls.
    std::vector<CapturedWireCall> pass3_wire_calls;
    GeminiClient pass3_client(
        "synthetic-ct-key",
        kDefaultModel,
        sandbox.path().u8string(),
        [&](std::string_view target, std::string_view request_body, int /*timeout_sec*/) -> HttpResponse {
            pass3_wire_calls.push_back(ParseCapturedWireRequest(target, request_body));
            return HttpResponse{kHttpOk, "{}"};
        });
    TranslateCore pass3_core(&pass3_client);
    ASSERT_EQ(pass3_core.Run(opts), kExitOk);
    EXPECT_TRUE(pass3_wire_calls.empty());
    EXPECT_EQ(LoadCache(cache_path.u8string()).values, pass2_cache.values);
}

TEST(TranslateCorpusTest,
     TranslatePipelineEnforcesGuardsInlineReadOnlyContextAndTwoTrackWireInvariants) {
    using namespace oretsuba::translate;

    static constexpr unsigned kHttpOk = static_cast<unsigned>(vn::llm::kHttpStatusOk);
    static constexpr int kComponentBatchSize = 12;
    static constexpr std::size_t kPreCachedIdx = 1U;
    static constexpr std::size_t kInvalidEuroIdx = 6U;
    static constexpr std::size_t kInvalidEmojiIdx = 7U;
    static constexpr std::size_t kInvalidLeakedJpIdx = 8U;
    static constexpr std::size_t kInvalidRomajiIdx = 9U;
    static constexpr std::size_t kInvalidHariuDriftIdx = 10U;
    static constexpr std::size_t kInvalidGretagardDriftIdx = 11U;
    static constexpr std::size_t kSpicyRefusedIdx = 15U;
    static constexpr std::size_t kTotalLines = 21U;  // 1 pre-cached + 12 Batch 1 + 8 Batch 2
    static constexpr std::int64_t kBatch1Thoughts = 540;

    const fs::path repo_proj_dir = fs::u8path(ORETSUBA_PROJECT_DIR);
    const fs::path repo_tone_path = repo_proj_dir / "TONE_OF_NOVEL.md";
    ASSERT_TRUE(fs::is_regular_file(repo_tone_path));

    const ScopedSandboxDir sandbox("guards_inline_and_twotrack");
    const fs::path tone_path = sandbox.path() / "TONE_OF_NOVEL.md";
    const fs::path script_out = sandbox.path() / "script_output";
    const fs::path extracted_path = script_out / "extracted_text.json";
    const fs::path translated_path = script_out / "translated_text.json";
    const fs::path cache_path = script_out / "translation_cache_gemini.json";
    const fs::path tsv_path = sandbox.path() / "game" / "translation_table.tsv";
    fs::create_directories(script_out);
    fs::create_directories(tsv_path.parent_path());
    fs::copy_file(repo_tone_path, tone_path, fs::copy_options::overwrite_existing);

    std::vector<std::string> jp_lines;
    jp_lines.reserve(kTotalLines);
    bj::array strings;
    for (std::size_t i = 0U; i < kTotalLines; ++i) {
        std::string jp = "「アレキサンドリアの会話その" + std::to_string(i + 1U) + "」";
        if (i == kInvalidRomajiIdx) {
            jp = "「俺はお金がないんだ」";
        } else if (i == kInvalidHariuDriftIdx) {
            jp = "「針生蔵人の記事を読んだか」";
        } else if (i == kInvalidGretagardDriftIdx) {
            jp = "「ここはグレタガルドの城だ」";
        } else if (i == kSpicyRefusedIdx) {
            jp = "「過激な検閲トリガー台詞」";
        }
        jp_lines.push_back(jp);
        strings.push_back(bj::object{
            {"type", "dialogue"},
            {"speaker", (i % 2U == 0U) ? "鷲介" : "日和子"},
            {"text", jp},
        });
    }

    bj::object extracted_root;
    extracted_root["s02_01a.sob"] = bj::object{
        {"file", "s02_01a.sob"},
        {"strings", std::move(strings)},
    };
    oretsuba::WriteFileBytes(extracted_path.u8string(), oretsuba::JsonPretty(extracted_root) + "\n");

    // Pre-seed index 1 to create a sparse [Uncached_0, Cached_1, Uncached_2..] window!
    TranslationCache seed_cache;
    seed_cache.Set(jp_lines[kPreCachedIdx], "\"Pre-cached Hiyoko turn #2.\"");
    SaveCache(cache_path.u8string(), seed_cache);

    std::vector<CapturedWireCall> wire_calls;
    GeminiClient client(
        "synthetic-ct-key",
        kDefaultModel,
        sandbox.path().u8string(),
        [&](std::string_view target,
            std::string_view request_body,
            int /*timeout_sec*/) -> HttpResponse {
            const CapturedWireCall cap = ParseCapturedWireRequest(target, request_body);
            wire_calls.push_back(cap);

            const std::size_t lt_open = cap.user_text.find("<lines_to_translate>");
            const std::size_t lt_close = cap.user_text.find("</lines_to_translate>");
            const std::string lt_sec =
                (lt_open != std::string::npos && lt_close != std::string::npos && lt_close > lt_open)
                    ? cap.user_text.substr(lt_open, lt_close - lt_open)
                    : std::string{};

            // Batch 1 (dispatched purely by inbound wire_request content containing jp_lines[0]:
            // 12 uncached targets + 1 inline [READ-ONLY CONTEXT]).
            if (lt_sec.find(jp_lines[0]) != std::string::npos) {
                std::vector<std::string> b1;
                b1.reserve(cap.numbered_target_count);
                // Note: index 1 in script is pre-cached, so target k >= 1 maps to script index k + 1.
                for (std::size_t k = 0U; k < cap.numbered_target_count; ++k) {
                    const std::size_t script_idx = (k == 0U) ? 0U : (k + 1U);
                    if (script_idx == kInvalidEuroIdx) {
                        b1.push_back("\"That tab is 500€!\"");
                    } else if (script_idx == kInvalidEmojiIdx) {
                        b1.push_back("\"Wing Road forever 🦅\"");
                    } else if (script_idx == kInvalidLeakedJpIdx) {
                        b1.push_back("\"Welcome to アレキサンドリア!\"");
                    } else if (script_idx == kInvalidRomajiIdx) {
                        b1.push_back("\"Boku and Ore have no money.\"");
                    } else if (script_idx == kInvalidHariuDriftIdx) {
                        b1.push_back("\"Did you read Karuo Hariu's article?\"");
                    } else if (script_idx == kInvalidGretagardDriftIdx) {
                        b1.push_back("\"This is the castle of Gretagard.\"");
                    } else {
                        b1.push_back("\"Clean crêpe dialogue #" + std::to_string(script_idx + 1U) + ".\"");
                    }
                }
                return HttpResponse{kHttpOk, BuildNumberedGeminiWireJson(b1, kBatch1Thoughts)};
            }

            // Batch 2 (8 lines, with 1 spicy line): Track B bisects WITH context + SystemPrompt
            // down to size == 1, then retries the size == 1 leaf with NeutralSystemPrompt + {}.
            const bool has_spicy = lt_sec.find(jp_lines[kSpicyRefusedIdx]) != std::string::npos;
            const bool is_neutral = cap.system_text.find("<name_reference>") != std::string::npos;

            if (has_spicy && !is_neutral) {
                return HttpResponse{
                    kHttpOk,
                    R"json({"candidates":[{"content":{"parts":[]},"finishReason":"PROHIBITED_CONTENT"}]})json",
                };
            }

            std::vector<std::string> sub_en;
            sub_en.reserve(cap.numbered_target_count);
            for (std::size_t i = 0U; i < cap.numbered_target_count; ++i) {
                sub_en.push_back(
                    is_neutral
                        ? "\"Neutral leaf recovery line.\""
                        : ("\"Contextual sub-slice line #" + std::to_string(i + 1U) + ".\""));
            }
            return HttpResponse{kHttpOk, BuildNumberedGeminiWireJson(sub_en, 0)};
        });

    TranslateOptions opts;
    opts.batch_size = kComponentBatchSize;
    opts.project_dir = sandbox.path().u8string();
    opts.extracted_file = extracted_path.u8string();
    opts.translated_file = translated_path.u8string();
    opts.cache_file = cache_path.u8string();
    opts.tsv_file = tsv_path.u8string();
    opts.tone_file = tone_path.u8string();

    TranslateCore core(&client);
    ASSERT_EQ(core.Run(opts), kExitOk);
    ASSERT_GE(wire_calls.size(), 6U);

    // Assert Batch 1 wire_request: inline [READ-ONLY CONTEXT] sits inside <lines_to_translate>
    // between target 1 and target 2 without shifting 1..12 numbering!
    EXPECT_EQ(wire_calls[0].numbered_target_count, 12U);
    EXPECT_EQ(wire_calls[0].max_output_tokens, vn::llm::kMaxOutputTokensCeiling);
    EXPECT_NE(
        wire_calls[0].user_text.find(
            "   [READ-ONLY CONTEXT] [Hiyoko] JP: " + jp_lines[kPreCachedIdx] +
            " | EN: \"Pre-cached Hiyoko turn #2.\""),
        std::string::npos);

    // Assert Batch 2 Track B wire_requests: every multi-line bisection call (`numbered_target_count > 1`)
    // MUST retain full SystemPrompt + <previous_context>, and ONLY the size == 1 refused leaf uses
    // NeutralSystemPrompt (with <name_reference>) and empty context!
    std::size_t neutral_calls = 0U;
    std::size_t contextual_bisect_calls = 0U;
    for (std::size_t c = 1U; c < wire_calls.size(); ++c) {
        SCOPED_TRACE(c);
        EXPECT_EQ(wire_calls[c].max_output_tokens, vn::llm::kMaxOutputTokensCeiling);
        const bool is_neutral =
            wire_calls[c].system_text.find("<name_reference>") != std::string::npos;
        if (is_neutral) {
            ++neutral_calls;
            EXPECT_EQ(wire_calls[c].numbered_target_count, 1U);
            EXPECT_EQ(wire_calls[c].user_text.find("<previous_context>"), std::string::npos);
            EXPECT_EQ(wire_calls[c].user_text.find("<context_after>"), std::string::npos);
            EXPECT_NE(wire_calls[c].system_text.find("針生蔵人=Kurando Hariu"), std::string::npos);
            EXPECT_NE(wire_calls[c].system_text.find("グレタガルド = Gretagik"), std::string::npos);
        } else {
            if (wire_calls[c].numbered_target_count < 8U) {
                ++contextual_bisect_calls;
            }
            EXPECT_NE(wire_calls[c].user_text.find("<previous_context>"), std::string::npos);
            EXPECT_NE(wire_calls[c].system_text.find("<character_dossier>"), std::string::npos);
        }
    }
    EXPECT_EQ(neutral_calls, 1U);
    EXPECT_GE(contextual_bisect_calls, 3U);

    // All 6 Guard 1-4 / CP932 poisoned lines in Batch 1 are rejected from cache, JSON, TSV, and DLL.
    const std::size_t rejected_indices[] = {
        kInvalidEuroIdx,
        kInvalidEmojiIdx,
        kInvalidLeakedJpIdx,
        kInvalidRomajiIdx,
        kInvalidHariuDriftIdx,
        kInvalidGretagardDriftIdx,
    };
    const TranslationCache disk_cache = LoadCache(cache_path.u8string());
    for (const std::size_t bad_idx : rejected_indices) {
        SCOPED_TRACE(bad_idx);
        EXPECT_EQ(disk_cache.Find(jp_lines[bad_idx]), nullptr);
    }
    ASSERT_NE(disk_cache.Find(jp_lines[kSpicyRefusedIdx]), nullptr);
    EXPECT_EQ(*disk_cache.Find(jp_lines[kSpicyRefusedIdx]), "\"Neutral leaf recovery line.\"");

    const bj::value tr_doc = oretsuba::JsonParseFile(translated_path.u8string());
    const auto& out_rows =
        tr_doc.as_object().at("s02_01a.sob").as_object().at("strings").as_array();
    ASSERT_EQ(out_rows.size(), kTotalLines);
    for (const std::size_t bad_idx : rejected_indices) {
        SCOPED_TRACE(bad_idx);
        EXPECT_EQ(out_rows[bad_idx].as_object().at("translated").as_string(),
                  jp_lines[bad_idx]);
    }

    const auto tsv_entries = ReadTsvEntriesStrictCp932(tsv_path);
    for (const std::size_t bad_idx : rejected_indices) {
        SCOPED_TRACE(bad_idx);
        EXPECT_EQ(tsv_entries.find(jp_lines[bad_idx]), tsv_entries.end());
    }
    EXPECT_NE(tsv_entries.find(jp_lines[kSpicyRefusedIdx]), tsv_entries.end());

    oretsuba::proxy::TranslationCatalog runtime_catalog;
    ASSERT_EQ(runtime_catalog.LoadFromFile(tsv_path.u8string().c_str()), tsv_entries.size());

    const std::string valid_b1_cp932 =
        oretsuba::proxy::TranslationCatalog::Utf8ToCp932(
            "#鷲介\\SHU0010$&$" + jp_lines[0] + "$");
    EXPECT_EQ(runtime_catalog.TranslateMessageRecord(valid_b1_cp932),
              "#Shuusuke\\SHU0010$&$\"Clean crepe dialogue #1.\"$");

    for (const std::size_t bad_idx : rejected_indices) {
        SCOPED_TRACE(bad_idx);
        const std::string jp_cp932 =
            oretsuba::proxy::TranslationCatalog::Utf8ToCp932(jp_lines[bad_idx]);
        EXPECT_FALSE(runtime_catalog.LookupTranslation(jp_cp932).has_value());
    }
}
