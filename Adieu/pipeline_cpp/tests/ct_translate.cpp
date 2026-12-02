// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Black-box component tests for Adieu's translation subsystem (`translate_all` <->
// `gemini::Client` <-> `vn::llm_client` <-> `ZeroThoughtCircuitBreaker` <-> disk
// `Cache` <-> `build_tsv` <-> compiled `02_translate.exe` CLI).
// Uses 100% real internal collaborators inside `ScopedTempDir`, isolating only the
// outer HTTPS boundary via `vn::llm::IRawHttpTransport`.
#include "apps/paths.h"
#include "common/util.h"
#include "translate/gemini_client.h"
#include "translate/glossary.h"
#include "translate/translate_core.h"
#include "translator_logic.h"

#if defined(_WINDOWS_) || defined(_INC_WINDOWS) || defined(_WINSOCKAPI_) || \
    defined(OPENSSL_VERSION_NUMBER)
#error "Public translate/apps headers leaked Windows, Winsock, or OpenSSL headers"
#endif

#include "vn/llm/llm_client.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace adi::translate {
namespace {

namespace bj = boost::json;
namespace fs = std::filesystem;

constexpr int kHttpOk = 200;
constexpr int kHttpTooManyRequests = 429;
constexpr int kComponentBatchSize = 16;
constexpr int kNoBatchLimit = 0;
constexpr int kExitSuccess = 0;
constexpr std::int64_t kHealthyPromptTokens = 420;
constexpr std::int64_t kHealthyCandidateTokens = 180;
constexpr std::int64_t kHealthyThoughtTokens = 260;
constexpr std::int64_t kZeroThoughtTokens = 0;
constexpr std::size_t kBatchLineCount = 16u;
constexpr std::size_t kUtf8BomBytes = 3u;
constexpr std::int64_t kExpectedBackoffMs = 60000;

constexpr const char* kStartScene = "_start";
constexpr const char* kPrologueScene = "seen900";
constexpr const char* kMainScene = "seen020";
constexpr const char* kNamaeA = "＊Ａ";
constexpr const char* kNamaeB = "＊Ｂ";
constexpr const char* kHitomiJp = "人見";
constexpr const char* kKousukeJp = "広介";
constexpr const char* kMutsukiJp = "睦　月";
constexpr const char* kTonaeJp = "となえ";

class ScopedTempDir {
public:
    ScopedTempDir() {
        static std::atomic<unsigned int> seq{0u};
        dir_ = fs::temp_directory_path() /
               fs::u8path("adi_ct_translate_さよなら_" + std::to_string(++seq));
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

struct QueuedHttpOutcome {
    int status_code = kHttpOk;
    std::int64_t thought_tokens = kHealthyThoughtTokens;
    std::string raw_error_body;
};

// Outer HTTPS boundary sandbox implementing `vn::llm::IRawHttpTransport`.
// Parses the real Gemini v1beta wire payload produced by `vn::llm_client` and
// returns raw Gemini v1beta HTTP JSON responses with zero network I/O.
class LoopbackGeminiHttpTransport final : public vn::llm::IRawHttpTransport {
public:
    vn::llm::RawHttpResponse post_json(std::string_view target_path,
                                       std::string_view json_body,
                                       int /*connect_timeout_sec*/,
                                       int /*read_timeout_sec*/) override {
        target_paths.emplace_back(target_path);
        request_bodies.emplace_back(json_body);

        const std::size_t call_idx = call_count++;
        const QueuedHttpOutcome spec =
            call_idx < queue.size() ? queue[call_idx] : QueuedHttpOutcome{};
        if (spec.status_code != kHttpOk) {
            return vn::llm::RawHttpResponse{spec.status_code, spec.raw_error_body};
        }

        const bj::object req = bj::parse(json_body).as_object();
        const std::string prompt(req.at("contents")
                                     .as_array()
                                     .at(0)
                                     .as_object()
                                     .at("parts")
                                     .as_array()
                                     .at(0)
                                     .as_object()
                                     .at("text")
                                     .as_string());

        const std::string open_tag = "<lines_to_translate>\n";
        const std::string close_tag = "</lines_to_translate>";
        const std::size_t start = prompt.find(open_tag);
        const std::size_t content_start =
            start == std::string::npos ? std::string::npos : start + open_tag.size();
        const std::size_t end =
            content_start == std::string::npos ? std::string::npos
                                               : prompt.find(close_tag, content_start);
        std::size_t lines = 0u;
        if (content_start != std::string::npos && end != std::string::npos) {
            const std::string block = prompt.substr(content_start, end - content_start);
            std::size_t p = 0u;
            while (p < block.size()) {
                const std::size_t nl = block.find('\n', p);
                const std::size_t lend = (nl == std::string::npos) ? block.size() : nl;
                const std::string row = trim(block.substr(p, lend - p));
                if (!row.empty() && row.rfind("[READ-ONLY CONTEXT]", 0u) != 0u) {
                    ++lines;
                }
                if (nl == std::string::npos) {
                    break;
                }
                p = nl + 1u;
            }
        }

        std::string numbered_en;
        for (std::size_t i = 1u; i <= lines; ++i) {
            numbered_en += std::to_string(i) + ". English_http" +
                           std::to_string(call_count) + "_line" +
                           std::to_string(i) + ".\n";
        }

        bj::object resp;
        resp["candidates"] = bj::array{
            bj::object{
                {"content",
                 bj::object{
                     {"role", "model"},
                     {"parts",
                      bj::array{
                          bj::object{{"text", "Reasoning over Adieu context..."},
                                     {"thought", true}},
                          bj::object{{"text", std::move(numbered_en)}},
                      }},
                 }},
                {"finishReason", "STOP"},
            },
        };
        resp["usageMetadata"] = bj::object{
            {"promptTokenCount", kHealthyPromptTokens},
            {"candidatesTokenCount", kHealthyCandidateTokens},
            {"thoughtsTokenCount", spec.thought_tokens},
        };
        return vn::llm::RawHttpResponse{kHttpOk, bj::serialize(resp)};
    }

    std::vector<QueuedHttpOutcome> queue;
    std::size_t call_count = 0u;
    std::vector<std::string> target_paths;
    std::vector<std::string> request_bodies;
};

bj::object MakeEntry(std::string_view text, std::string_view type,
                     std::string_view speaker = {}) {
    bj::object o;
    o["text"] = std::string(text);
    o["type"] = std::string(type);
    o["speaker"] = std::string(speaker);
    return o;
}

std::vector<std::string> MakeBatchJpLines(std::string_view tag, std::size_t count) {
    std::vector<std::string> out;
    out.reserve(count);
    for (std::size_t i = 0u; i < count; ++i) {
        out.push_back("　" + std::string(tag) + "の台詞その" +
                      std::to_string(i + 1u) + "。");
    }
    return out;
}

fs::path ResolveCompiledTranslateExe() {
    const fs::path test_dir = fs::u8path(apps::exe_dir());
    const std::vector<fs::path> candidates = {
        test_dir / "02_translate.exe",
        test_dir.parent_path() / "02_translate.exe",
        test_dir.parent_path().parent_path() / "Release" / "02_translate.exe",
        test_dir.parent_path().parent_path() / "install" / "bin" / "02_translate.exe",
    };
    for (const fs::path& cand : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(cand, ec)) {
            return cand;
        }
    }
    return {};
}

}  // namespace

TEST(TranslateCt,
     StrikeOneZeroThoughtRefusedStrikeTwoAbortsFlushingBatchOneThenRecoveryAndReplayIdempotence) {
    ScopedTempDir sandbox;
    const fs::path project_dir = sandbox.path() / "project";
    const fs::path out_dir = project_dir / "script_output";
    fs::create_directories(out_dir);

    const std::vector<std::string> batch1_jps = MakeBatchJpLines("第一幕", kBatchLineCount);
    const std::vector<std::string> batch2_jps = MakeBatchJpLines("第二幕", kBatchLineCount);
    const std::vector<std::string> batch3_jps = MakeBatchJpLines("第三幕", kBatchLineCount);

    bj::array start_arr;
    start_arr.push_back(MakeEntry(kNamaeA, "other"));
    start_arr.push_back(MakeEntry(kHitomiJp, "name"));
    start_arr.push_back(MakeEntry(kNamaeB, "other"));
    start_arr.push_back(MakeEntry(kKousukeJp, "name"));

    bj::array seen900_arr;
    for (const std::string& jp : batch1_jps) {
        seen900_arr.push_back(MakeEntry(jp, "narrative"));
    }

    bj::array seen020_arr;
    for (const std::string& jp : batch2_jps) {
        seen020_arr.push_back(MakeEntry(jp, "dialogue", kMutsukiJp));
    }
    for (const std::string& jp : batch3_jps) {
        seen020_arr.push_back(MakeEntry(jp, "dialogue", kTonaeJp));
    }

    bj::object extracted;
    extracted[kStartScene] = bj::object{{"strings", std::move(start_arr)}};
    extracted[kPrologueScene] = bj::object{{"strings", std::move(seen900_arr)}};
    extracted[kMainScene] = bj::object{{"strings", std::move(seen020_arr)}};

    TranslateOptions opt;
    opt.batch_size = kComponentBatchSize;
    opt.max_batches = kNoBatchLimit;
    opt.input_file = (out_dir / "extracted_text.json").u8string();
    opt.cache_file = (out_dir / "translation_cache_gemini.json").u8string();
    opt.output_file = (out_dir / "translated_text.json").u8string();
    opt.tsv_file = (project_dir / "translation_table.tsv").u8string();
    opt.test_dir = (project_dir / "test").u8string();
    opt.sleep_fn = [](std::chrono::milliseconds) {};

    write_file_text(opt.input_file, json_pretty(bj::value(std::move(extracted))));
    const Bytes pristine_input_bytes = read_file(opt.input_file);

    // Run 1: Batch 1 healthy (260 thoughts) -> Batch 2 Strike-1 (0 thoughts, must NOT
    // be cached) -> Batch 3 Strike-2 (0 thoughts, trips ZeroThoughtError and flushes
    // Batch 1 cache without writing partial translated_text.json or TSV).
    LoopbackGeminiHttpTransport transport_run1;
    transport_run1.queue = {
        {kHttpOk, kHealthyThoughtTokens, {}},
        {kHttpOk, kZeroThoughtTokens, {}},
        {kHttpOk, kZeroThoughtTokens, {}},
    };
    gemini::ClientOptions client_opts1;
    client_opts1.api_key = "offline-ct-key";
    client_opts1.max_retries = 0;
    client_opts1.zero_thought_max_retries = 0;
    client_opts1.raw_transport = &transport_run1;
    gemini::Client client1(std::move(client_opts1));

    EXPECT_THROW((void)translate_all(opt, client1), gemini::ZeroThoughtError);
    EXPECT_EQ(transport_run1.call_count, 3u);

    // Read-only input untouched; zero `.tmp` leftovers; Batch 1 persisted, Batch 2 & 3 absent.
    EXPECT_EQ(read_file(opt.input_file), pristine_input_bytes);
    EXPECT_FALSE(fs::exists(fs::u8path(opt.cache_file + ".tmp")));
    EXPECT_FALSE(fs::exists(fs::u8path(opt.output_file)));
    EXPECT_FALSE(fs::exists(fs::u8path(opt.tsv_file)));

    const Cache after_strike2 = load_cache(opt.cache_file);
    ASSERT_EQ(batch1_jps.size(), kBatchLineCount);
    for (std::size_t i = 0u; i < batch1_jps.size(); ++i) {
        const std::string* en = after_strike2.get(batch1_jps[i]);
        ASSERT_NE(en, nullptr) << "Batch 1 line lost: " << i;
        EXPECT_EQ(*en, "English_http1_line" + std::to_string(i + 1u) + ".");
    }
    ASSERT_EQ(batch2_jps.size(), kBatchLineCount);
    for (const std::string& jp : batch2_jps) {
        EXPECT_EQ(after_strike2.get(jp), nullptr) << "Strike-1 line leaked into cache: " << jp;
    }
    ASSERT_EQ(batch3_jps.size(), kBatchLineCount);
    for (const std::string& jp : batch3_jps) {
        EXPECT_EQ(after_strike2.get(jp), nullptr) << "Strike-2 line leaked into cache: " << jp;
    }

    // Run 2 (Recovery): Provider resumes healthy thinking (`thoughtsTokenCount = 260`).
    // Batch 1 is skipped from disk cache (`0` re-requests), while Batch 2 and Batch 3
    // are translated in 2 HTTP requests, producing `last_translation.json` and TSV.
    LoopbackGeminiHttpTransport transport_run2;
    transport_run2.queue = {
        {kHttpOk, kHealthyThoughtTokens, {}},
        {kHttpOk, kHealthyThoughtTokens, {}},
    };
    gemini::ClientOptions client_opts2;
    client_opts2.api_key = "offline-ct-key";
    client_opts2.max_retries = 0;
    client_opts2.zero_thought_max_retries = 0;
    client_opts2.raw_transport = &transport_run2;
    gemini::Client client2(std::move(client_opts2));

    ASSERT_EQ(translate_all(opt, client2), kExitSuccess);
    ASSERT_EQ(transport_run2.call_count, 2u);
    EXPECT_EQ(transport_run2.request_bodies[0].find(batch1_jps[0]), std::string::npos);
    for (const std::string& wire_body : transport_run2.request_bodies) {
        const bj::object wire_req = bj::parse(wire_body).as_object();
        const bj::object& gen_cfg = wire_req.at("generationConfig").as_object();
        EXPECT_EQ(gen_cfg.at("maxOutputTokens").as_int64(),
                  vn::llm::kMaxOutputTokensCeiling);
        EXPECT_EQ(gen_cfg.at("thinkingConfig").as_object().at("thinkingLevel").as_string(),
                  "MEDIUM");
        EXPECT_NE(bj::serialize(wire_req.at("systemInstruction"))
                      .find("Sayonara o Oshiete"),
                  std::string::npos);
    }

    const fs::path snap_path =
        out_dir / "last_gemini_translate" / "last_translation.json";
    ASSERT_TRUE(fs::is_regular_file(snap_path));
    const bj::object snap = json_parse_file(snap_path.u8string()).as_object();
    EXPECT_EQ(std::string(snap.at("model").as_string()), vn::llm::kDefaultModel);
    EXPECT_EQ(std::string(snap.at("thinking_level").as_string()),
              vn::llm::kDefaultThinkingLevel);
    EXPECT_EQ(snap.at("line_count").as_int64(),
              static_cast<std::int64_t>(kBatchLineCount));
    EXPECT_EQ(snap.at("thought_tokens").as_int64(), kHealthyThoughtTokens);
    EXPECT_EQ(std::string(snap.at("stop_reason").as_string()), "end_turn");

    const Bytes run2_tsv_bytes = read_file(opt.tsv_file);
    const std::string run2_tsv(run2_tsv_bytes.begin(), run2_tsv_bytes.end());
    ASSERT_FALSE(run2_tsv.empty());
    EXPECT_NE(run2_tsv.compare(0, kUtf8BomBytes, "\xEF\xBB\xBF"), 0);
    EXPECT_EQ(run2_tsv.find('\r'), std::string::npos);
    EXPECT_EQ(run2_tsv.find(kNamaeA), std::string::npos);
    EXPECT_EQ(run2_tsv.find(kNamaeB), std::string::npos);
    EXPECT_NE(run2_tsv.find("人見\tHitomi\n"), std::string::npos);
    EXPECT_NE(run2_tsv.find(batch2_jps[0] + "\tEnglish_http1_line1.\n"), std::string::npos);
    EXPECT_NE(run2_tsv.find(batch3_jps[0] + "\tEnglish_http2_line1.\n"), std::string::npos);

    // Run 3 (Idempotent Replay): Removing `last_translation.json` and re-running
    // makes strictly 0 HTTP calls and produces byte-identical TSV & cache.
    std::error_code rm_ec;
    ASSERT_TRUE(fs::remove(snap_path, rm_ec));
    const Bytes run2_cache_bytes = read_file(opt.cache_file);
    ASSERT_EQ(translate_all(opt, client2), kExitSuccess);
    EXPECT_EQ(transport_run2.call_count, 2u);
    EXPECT_FALSE(fs::exists(snap_path));
    EXPECT_EQ(read_file(opt.cache_file), run2_cache_bytes);
    EXPECT_EQ(read_file(opt.tsv_file), run2_tsv_bytes);
    EXPECT_EQ(read_file(opt.input_file), pristine_input_bytes);
}

TEST(TranslateCt,
     Http429RateLimitFollowedByZeroThoughtBatchOnePropagatesThroughRealClientStack) {
    ScopedTempDir sandbox;
    const fs::path out_dir = sandbox.path() / "script_output";
    fs::create_directories(out_dir);

    const std::vector<std::string> batch_jps = MakeBatchJpLines("制限検証", kBatchLineCount);
    bj::array strings;
    for (const std::string& jp : batch_jps) {
        strings.push_back(MakeEntry(jp, "narrative"));
    }
    bj::object extracted;
    extracted[kMainScene] = bj::object{{"strings", std::move(strings)}};

    TranslateOptions opt;
    opt.batch_size = kComponentBatchSize;
    opt.input_file = (out_dir / "extracted_text.json").u8string();
    opt.cache_file = (out_dir / "translation_cache_gemini.json").u8string();
    opt.output_file = (out_dir / "translated_text.json").u8string();
    opt.tsv_file = (sandbox.path() / "translation_table.tsv").u8string();
    opt.test_dir = (sandbox.path() / "test").u8string();

    std::vector<std::int64_t> recorded_sleeps;
    opt.sleep_fn = [&recorded_sleeps](std::chrono::milliseconds d) {
        recorded_sleeps.push_back(d.count());
    };
    write_file_text(opt.input_file, json_pretty(bj::value(std::move(extracted))));

    LoopbackGeminiHttpTransport transport;
    transport.queue = {
        {kHttpTooManyRequests,
         kZeroThoughtTokens,
         R"({"error":{"code":429,"status":"RESOURCE_EXHAUSTED","message":"Quota exceeded"}})"},
        {kHttpOk, kZeroThoughtTokens, {}},
    };
    gemini::ClientOptions client_opts;
    client_opts.api_key = "offline-ct-key";
    client_opts.max_retries = 0;
    client_opts.zero_thought_max_retries = 0;
    client_opts.raw_transport = &transport;
    gemini::Client client(std::move(client_opts));

    EXPECT_THROW((void)translate_all(opt, client), gemini::ZeroThoughtError);
    EXPECT_EQ(transport.call_count, 2u);
    ASSERT_EQ(recorded_sleeps.size(), 1u);
    EXPECT_EQ(recorded_sleeps[0], kExpectedBackoffMs);

    const Cache disk_cache = load_cache(opt.cache_file);
    for (const std::string& jp : batch_jps) {
        EXPECT_EQ(disk_cache.get(jp), nullptr);
    }
    EXPECT_FALSE(fs::exists(fs::u8path(opt.output_file)));
    EXPECT_FALSE(fs::exists(fs::u8path(opt.tsv_file)));
}

TEST(TranslateCt,
     CompiledTranslateCliResumesFullyCachedCorpusOfflineAndRefusesPaidCacheDiscard) {
    const fs::path translate_exe = ResolveCompiledTranslateExe();
    ASSERT_FALSE(translate_exe.empty())
        << "Compiled 02_translate.exe not found near test binary";

    ScopedTempDir sandbox;
    const fs::path project_dir = sandbox.path() / "AdieuProj";
    const fs::path out_dir = project_dir / "script_output";
    fs::create_directories(out_dir);

    bj::object extracted;
    extracted[kStartScene] = bj::object{
        {"strings",
         bj::array{
             MakeEntry(kNamaeA, "other"),
             MakeEntry(kHitomiJp, "name"),
             MakeEntry("　静かな放課後の保健室。", "narrative"),
         }},
    };
    write_file_text((out_dir / "extracted_text.json").u8string(),
                    json_pretty(bj::value(std::move(extracted))));

    Cache paid_cache;
    paid_cache.set("　静かな放課後の保健室。", "A quiet infirmary after school.");
    for (std::size_t i = 0u; i <= CACHE_DISCARD_THRESHOLD; ++i) {
        paid_cache.set("　既訳データ行" + std::to_string(i) + "。",
                       "Paid cached line " + std::to_string(i) + ".");
    }
    const fs::path cache_path = out_dir / "translation_cache_gemini.json";
    save_cache(paid_cache, cache_path.u8string());

    // 1. Offline 100%-cached run via real `02_translate.exe` succeeds with 0 API calls.
    const fs::path tsv_path = project_dir / "translation_table.tsv";
    ASSERT_EQ(apps::run_process_utf8(
                  translate_exe.u8string(),
                  {"--dir", project_dir.u8string(), "--batch", "40", "--out", tsv_path.u8string()}),
              apps::kExitOk);
    EXPECT_FALSE(fs::exists(out_dir / "last_gemini_translate" / "last_translation.json"));
    ASSERT_TRUE(fs::is_regular_file(tsv_path));
    const Bytes tsv_bytes = read_file(tsv_path.u8string());
    const std::string tsv(tsv_bytes.begin(), tsv_bytes.end());
    EXPECT_NE(tsv.find("　静かな放課後の保健室。\tA quiet infirmary after school.\n"),
              std::string::npos);
    EXPECT_EQ(tsv.find(kNamaeA), std::string::npos);

    // 2. Destructive `--retranslate` without `--discard-cache` refuses (`kExitRefused = 2`)
    //    and leaves `translation_cache_gemini.json` byte-for-byte intact.
    const Bytes cache_before_refusal = read_file(cache_path.u8string());
    EXPECT_EQ(apps::run_process_utf8(
                  translate_exe.u8string(),
                  {"--dir", project_dir.u8string(), "--retranslate"}),
              apps::kExitRefused);
    EXPECT_EQ(read_file(cache_path.u8string()), cache_before_refusal);
}

TEST(TranslateCt,
     SparseSceneWireContinuityGuardsTwoTrackBisectionAndRuntimeProxyFacadeRoundtrip) {
    constexpr int kHttpForbidden = 403;

    const std::string prev_jp = "　保健室の窓から夕陽が差し込む。";
    const std::string prev_en = "Evening sunlight slanted through the infirmary window.";
    const std::string u1_jp = "　人見は黙って煙草の煙を見つめた。";
    const std::string mid_jp = "「また来たのね、先生」";
    const std::string mid_en = "\"Back again, Sensei?\"";
    const std::string u2_namae_jp = "「おはよう、＊Ａ先生」";
    const std::string u3_why_jp = "……どうして？";
    const std::string u4_boku_jp = "　僕は答えを探した。";
    const std::string after_jp = "　遠くでチャイムが鳴った。";
    const std::string after2_jp = "　夕暮れの廊下に足音が消えていく。";

    auto make_ok_wire_json = [](std::string_view text,
                                std::string_view finish_reason = "STOP") {
        bj::object resp;
        resp["candidates"] = bj::array{
            bj::object{
                {"content",
                 bj::object{
                     {"role", "model"},
                     {"parts",
                      bj::array{
                          bj::object{{"text", "Checking Adieu cast & NVL cadence..."},
                                     {"thought", true}},
                          bj::object{{"text", std::string(text)}},
                      }},
                 }},
                {"finishReason", std::string(finish_reason)},
            },
        };
        resp["usageMetadata"] = bj::object{
            {"promptTokenCount", kHealthyPromptTokens},
            {"candidatesTokenCount", kHealthyCandidateTokens},
            {"thoughtsTokenCount", kHealthyThoughtTokens},
        };
        return bj::serialize(resp);
    };

    const std::string kBlockedWireJson =
        R"json({"promptFeedback":{"blockReason":"PROHIBITED_CONTENT"},"usageMetadata":{"promptTokenCount":200,"candidatesTokenCount":0,"thoughtsTokenCount":0}})json";

    struct CapturedWireCall {
        std::string target_path;
        std::string system_text;
        std::string user_prompt;
        std::int64_t max_output_tokens = 0;
        std::string thinking_level;
    };

    // Content-dispatching outer HTTPS spy: inspects EVERY inbound `wire_request`
    // and dispatches responses strictly by `<lines_to_translate>` / `<previous_context>`
    // payload content rather than blind call-index counters.
    class ContentDispatchingWireTransport final : public vn::llm::IRawHttpTransport {
    public:
        enum class Mode {
            PoisonedPass,
            RecoveryAndBisectionPass,
            AuthErrorStormPass,
        };

        explicit ContentDispatchingWireTransport(
            Mode m,
            const std::function<std::string(std::string_view, std::string_view)>& reply_builder,
            const std::string& blocked_json,
            const std::string& u1,
            const std::string& u2,
            const std::string& u3,
            const std::string& u4,
            const std::string& a1,
            const std::string& a2)
            : mode(m),
              make_reply(reply_builder),
              blocked_reply(blocked_json),
              u1_key(u1),
              u2_key(u2),
              u3_key(u3),
              u4_key(u4),
              after1_key(a1),
              after2_key(a2) {}

        Mode mode;
        const std::function<std::string(std::string_view, std::string_view)>& make_reply;
        const std::string& blocked_reply;
        const std::string& u1_key;
        const std::string& u2_key;
        const std::string& u3_key;
        const std::string& u4_key;
        const std::string& after1_key;
        const std::string& after2_key;
        std::vector<CapturedWireCall> calls;

        vn::llm::RawHttpResponse post_json(std::string_view target_path,
                                           std::string_view wire_request,
                                           int /*connect_timeout_sec*/,
                                           int /*read_timeout_sec*/) override {
            EXPECT_NE(target_path.find("gemini-4-carbon:generateContent"),
                      std::string_view::npos);
            const bj::object wire = bj::parse(wire_request).as_object();
            const bj::object& gen_cfg = wire.at("generationConfig").as_object();
            const std::int64_t max_tok = gen_cfg.at("maxOutputTokens").as_int64();
            const std::string think_lvl(
                gen_cfg.at("thinkingConfig").as_object().at("thinkingLevel").as_string());
            const std::string sys_txt = bj::serialize(wire.at("systemInstruction"));
            const std::string prompt(wire.at("contents")
                                         .as_array()[0]
                                         .as_object()
                                         .at("parts")
                                         .as_array()[0]
                                         .as_object()
                                         .at("text")
                                         .as_string());

            EXPECT_EQ(max_tok, vn::llm::kMaxOutputTokensCeiling);
            EXPECT_EQ(think_lvl, "MEDIUM");
            EXPECT_FALSE(sys_txt.empty());
            EXPECT_NE(prompt.find("<lines_to_translate>\n"), std::string::npos);

            calls.push_back(CapturedWireCall{
                std::string(target_path),
                sys_txt,
                prompt,
                max_tok,
                think_lvl,
            });

            if (mode == Mode::AuthErrorStormPass) {
                return vn::llm::RawHttpResponse{
                    kHttpForbidden,
                    R"({"error":{"code":403,"status":"PERMISSION_DENIED","message":"Revoked key"}})"};
            }

            const std::size_t lt_open = prompt.find("<lines_to_translate>\n");
            const std::size_t lt_close = prompt.find("</lines_to_translate>");
            const std::string lt_block =
                (lt_open != std::string::npos && lt_close != std::string::npos && lt_close > lt_open)
                    ? prompt.substr(lt_open, lt_close - lt_open)
                    : std::string{};
            const bool has_prev_ctx = prompt.find("</previous_context>") != std::string::npos;
            const bool has_u1 = lt_block.find(u1_key) != std::string::npos;
            const bool has_u2 = lt_block.find(u2_key) != std::string::npos;
            const bool has_u3 = lt_block.find(u3_key) != std::string::npos;
            const bool has_u4 = lt_block.find(u4_key) != std::string::npos;
            const bool has_a1 = lt_block.find(after1_key) != std::string::npos;
            const bool has_a2 = lt_block.find(after2_key) != std::string::npos;

            if (mode == Mode::PoisonedPass) {
                return vn::llm::RawHttpResponse{
                    kHttpOk,
                    make_reply("1. Hello, 人見.\n"
                               "2. \"Good morning, Sensei.\"\n"
                               "3. ...どうして?\n"
                               "4. boku searched for an answer.\n",
                               "STOP")};
            }

            // RecoveryAndBisectionPass: dispatch strictly by requested slice & context!
            if (has_u1 && has_u2 && has_u3 && has_u4) {
                return vn::llm::RawHttpResponse{kHttpOk, blocked_reply};
            }
            if (has_u1 && has_u2 && !has_u3) {
                return vn::llm::RawHttpResponse{
                    kHttpOk,
                    make_reply("1. Hitomi silently watched the cigarette smoke.\n"
                               "2. \"Good morning, ＊Ａ-sensei.\"\n",
                               "STOP")};
            }
            if (has_u3 && has_u4) {
                return vn::llm::RawHttpResponse{kHttpOk, blocked_reply};
            }
            if (has_u3 && !has_u4) {
                return vn::llm::RawHttpResponse{
                    kHttpOk,
                    make_reply("1. ...Why?\n", "STOP")};
            }
            if (has_u4 && !has_u3) {
                if (has_prev_ctx) {
                    return vn::llm::RawHttpResponse{kHttpOk, blocked_reply};
                }
                return vn::llm::RawHttpResponse{
                    kHttpOk,
                    make_reply("1. I searched for an answer.\n", "STOP")};
            }
            if (has_a1 && has_a2) {
                return vn::llm::RawHttpResponse{
                    kHttpOk,
                    make_reply("1. A chime rang in the distance.\n"
                               "2. Footsteps faded down the twi",
                               "MAX_TOKENS")};
            }
            if (has_a2 && !has_a1) {
                return vn::llm::RawHttpResponse{
                    kHttpOk,
                    make_reply("1. Footsteps faded down the twilight hallway.\n", "STOP")};
            }
            throw std::runtime_error("unexpected <lines_to_translate> slice in ContentDispatchingWireTransport");
        }
    };

    ScopedTempDir sandbox;
    const fs::path project_dir = sandbox.path() / "project";
    const fs::path out_dir = project_dir / "script_output";
    fs::create_directories(out_dir);

    // Scene 1 (`seen900`): Sparse `[Cached_Prefix, Uncached_1, Cached_Mid, Uncached_2,
    // Uncached_3, Uncached_4, Uncached_Lookahead_1, Uncached_Lookahead_2]`.
    bj::array seen900_arr;
    seen900_arr.push_back(MakeEntry(prev_jp, "narrative"));
    seen900_arr.push_back(MakeEntry(u1_jp, "narrative"));
    seen900_arr.push_back(MakeEntry(mid_jp, "dialogue", kTonaeJp));
    seen900_arr.push_back(MakeEntry(u2_namae_jp, "dialogue", kMutsukiJp));
    seen900_arr.push_back(MakeEntry(u3_why_jp, "narrative"));
    seen900_arr.push_back(MakeEntry(u4_boku_jp, "narrative"));
    seen900_arr.push_back(MakeEntry(after_jp, "narrative"));
    seen900_arr.push_back(MakeEntry(after2_jp, "narrative"));

    bj::object extracted;
    extracted[kPrologueScene] = bj::object{{"strings", std::move(seen900_arr)}};

    TranslateOptions opt;
    opt.batch_size = 4;
    opt.max_batches = 1;
    opt.input_file = (out_dir / "extracted_text.json").u8string();
    opt.cache_file = (out_dir / "translation_cache_gemini.json").u8string();
    opt.output_file = (out_dir / "translated_text.json").u8string();
    opt.tsv_file = (project_dir / "translation_table.tsv").u8string();
    opt.test_dir = (project_dir / "test").u8string();
    opt.sleep_fn = [](std::chrono::milliseconds) {};

    write_file_text(opt.input_file, json_pretty(bj::value(extracted)));

    Cache pre_cache;
    pre_cache.set(prev_jp, prev_en);
    pre_cache.set(mid_jp, mid_en);
    save_cache(pre_cache, opt.cache_file);

    std::function<std::string(std::string_view, std::string_view)> reply_fn = make_ok_wire_json;
    ContentDispatchingWireTransport pass1_transport(
        ContentDispatchingWireTransport::Mode::PoisonedPass,
        reply_fn, kBlockedWireJson, u1_jp, u2_namae_jp, u3_why_jp, u4_boku_jp,
        after_jp, after2_jp);
    gemini::ClientOptions client_opts1;
    client_opts1.api_key = "offline-ct-key";
    client_opts1.max_retries = 0;
    client_opts1.zero_thought_max_retries = 0;
    client_opts1.raw_transport = &pass1_transport;
    gemini::Client client1(std::move(client_opts1));

    ASSERT_EQ(translate_all(opt, client1), kExitSuccess);
    ASSERT_FALSE(pass1_transport.calls.empty());

    // Inspect EVERY outbound `wire_request` JSON payload in Pass 1!
    for (const CapturedWireCall& call : pass1_transport.calls) {
        const std::string& prompt = call.user_prompt;
        EXPECT_NE(prompt.find("<previous_context>\n[NARRATION] JP: " + prev_jp +
                              " | EN: " + prev_en),
                  std::string::npos);
        const std::size_t p1 = prompt.find("1. [NARRATION] " + u1_jp);
        const std::size_t p_ro = prompt.find(
            "[READ-ONLY CONTEXT] [Tonae] JP: " + mid_jp + " | EN: " + mid_en);
        const std::size_t p2 = prompt.find("2. [Mutsuki] " + u2_namae_jp);
        const std::size_t p_after = prompt.find("<context_after>\n[NARRATION] " + after_jp);
        ASSERT_NE(p1, std::string::npos);
        ASSERT_NE(p_ro, std::string::npos);
        ASSERT_NE(p2, std::string::npos);
        ASSERT_NE(p_after, std::string::npos);
        EXPECT_LT(p1, p_ro);
        EXPECT_LT(p_ro, p2);
        EXPECT_LT(p2, p_after);
    }

    // Every poisoned candidate in Pass 1 + common-noun seeds must be absent from `cache`!
    const Cache after_pass1 = load_cache(opt.cache_file);
    EXPECT_EQ(after_pass1.get(u1_jp), nullptr);
    EXPECT_EQ(after_pass1.get(u2_namae_jp), nullptr);
    EXPECT_EQ(after_pass1.get(u3_why_jp), nullptr);
    EXPECT_EQ(after_pass1.get(u4_boku_jp), nullptr);
    EXPECT_EQ(after_pass1.get("少女達"), nullptr);
    EXPECT_EQ(after_pass1.get("天使"), nullptr);
    EXPECT_EQ(after_pass1.get("引用"), nullptr);

    // Pass 2: Exercise Track A (`PROHIBITED_CONTENT` refusal bisection down to `{}`
    // leaf isolation with SFW `<name_reference>`) AND Track B (`MAX_TOKENS` on
    // `[after_jp, after2_jp]` salvaging `after_jp` and recursing on `after2_jp`
    // while retaining full `SYSTEM_PROMPT` & `</previous_context>`), dispatched by content!
    opt.max_batches = kNoBatchLimit;
    ContentDispatchingWireTransport pass2_transport(
        ContentDispatchingWireTransport::Mode::RecoveryAndBisectionPass,
        reply_fn, kBlockedWireJson, u1_jp, u2_namae_jp, u3_why_jp, u4_boku_jp,
        after_jp, after2_jp);
    gemini::ClientOptions client_opts2;
    client_opts2.api_key = "offline-ct-key";
    client_opts2.max_retries = 0;
    client_opts2.zero_thought_max_retries = 0;
    client_opts2.raw_transport = &pass2_transport;
    gemini::Client client2(std::move(client_opts2));

    ASSERT_EQ(translate_all(opt, client2), kExitSuccess);
    ASSERT_FALSE(pass2_transport.calls.empty());

    bool saw_leaf_isolation = false;
    bool saw_track_b_continuation = false;
    for (const CapturedWireCall& call : pass2_transport.calls) {
        const std::size_t lt_open = call.user_prompt.find("<lines_to_translate>\n");
        const std::size_t lt_close = call.user_prompt.find("</lines_to_translate>");
        ASSERT_NE(lt_open, std::string::npos);
        ASSERT_NE(lt_close, std::string::npos);
        const std::string lt_block = call.user_prompt.substr(lt_open, lt_close - lt_open);

        if (lt_block.find(u4_boku_jp) != std::string::npos &&
            call.user_prompt.find("</previous_context>") == std::string::npos) {
            saw_leaf_isolation = true;
            EXPECT_NE(call.system_text.find("<name_reference>"), std::string::npos);
            EXPECT_NE(call.system_text.find("Hitomi"), std::string::npos);
            EXPECT_EQ(call.user_prompt.find("</context_after>"), std::string::npos);
        }
        if (lt_block.find(after2_jp) != std::string::npos &&
            lt_block.find(after_jp) == std::string::npos) {
            saw_track_b_continuation = true;
            EXPECT_NE(call.system_text.find("Sayonara o Oshiete"), std::string::npos);
            EXPECT_NE(call.user_prompt.find("</previous_context>"), std::string::npos);
            EXPECT_NE(call.user_prompt.find("A chime rang in the distance."),
                      std::string::npos);
        }
    }
    EXPECT_TRUE(saw_leaf_isolation);
    EXPECT_TRUE(saw_track_b_continuation);

    // Feed emitted `translation_table.tsv` into real `Adieu/proxy_dll`
    // `translator_logic::TranslationRuntimeFacade`, including pre-populated stale
    // instance reload (`{Stale} -> {Current}`) proving stale entries clear cleanly!
    translator_logic::TranslationRuntimeFacade runtime;
    ASSERT_EQ(runtime.LoadTsvBuffer("　古い行。\tStale row that must clear.\n"), 1u);
    ASSERT_TRUE(runtime.LoadTsvFile(fs::u8path(opt.tsv_file)));
    EXPECT_GE(runtime.EntryCount(), 7u);

    std::wstring w_stale;
    ASSERT_TRUE(translator_logic::Utf8ToUtf16("　古い行。", w_stale));
    std::wstring w_rendered;
    EXPECT_FALSE(runtime.ApplyPostHook(
        w_stale, [&](std::wstring_view out) { w_rendered.assign(out); }))
        << "LoadTsvFile must clear stale entries on reload";

    std::wstring w_namae_jp;
    ASSERT_TRUE(translator_logic::Utf8ToUtf16(u2_namae_jp, w_namae_jp));
    ASSERT_TRUE(runtime.ApplyPostHook(
        w_namae_jp, [&](std::wstring_view out) { w_rendered.assign(out); }));
    std::string utf8_rendered;
    ASSERT_TRUE(translator_logic::Utf16ToUtf8(w_rendered, utf8_rendered));
    EXPECT_EQ(utf8_rendered, "\"Good morning, ＊Ａ-sensei.\"");

    // Pass 3: Sustained 403 error storm on 4 new uncached batches must trip the
    // consecutive-API-error circuit breaker, return non-zero, and leave the previously
    // built `translation_table.tsv` byte-for-byte intact!
    const Bytes good_tsv_bytes = read_file(opt.tsv_file);
    bj::array storm_arr;
    for (int i = 0; i < 4; ++i) {
        storm_arr.push_back(
            MakeEntry("　嵐の未訳行その" + std::to_string(i + 1) + "。", "narrative"));
    }
    extracted["seen_storm"] = bj::object{{"strings", std::move(storm_arr)}};
    write_file_text(opt.input_file, json_pretty(bj::value(extracted)));

    ContentDispatchingWireTransport storm_transport(
        ContentDispatchingWireTransport::Mode::AuthErrorStormPass,
        reply_fn, kBlockedWireJson, u1_jp, u2_namae_jp, u3_why_jp, u4_boku_jp,
        after_jp, after2_jp);
    gemini::ClientOptions storm_opts;
    storm_opts.api_key = "offline-ct-key";
    storm_opts.max_retries = 0;
    storm_opts.zero_thought_max_retries = 0;
    storm_opts.raw_transport = &storm_transport;
    gemini::Client storm_client(std::move(storm_opts));

    opt.batch_size = 1;
    EXPECT_NE(translate_all(opt, storm_client), kExitSuccess);
    EXPECT_LT(storm_transport.calls.size(), 4u)
        << "circuit breaker must halt before attempting the 4th consecutive failing batch";
    EXPECT_EQ(read_file(opt.tsv_file), good_tsv_bytes);
}

}  // namespace adi::translate
