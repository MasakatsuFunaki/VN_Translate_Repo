// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "client/ollama_wire_codec.h"

#include "client/ollama_client.h"
#include "common/status.h"
#include "common/utf8_text.h"
#include "ports/llm_transport.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spot_checker {
namespace {

namespace bj = boost::json;

constexpr int kHttpBelowOk = 199;
constexpr int kHttpOkLower = 200;
constexpr int kHttpOkUpper = 299;
constexpr int kHttpAboveOk = 300;
constexpr int kHttpNotFound = 404;
constexpr int kHttpInternalError = 500;
constexpr int kHttpBadGateway = 502;
constexpr int kHttpServiceUnavailable = 503;
constexpr std::uint16_t kTestOllamaPort = 18080U;
constexpr int kCustomReadTimeoutSec = 420;
constexpr int kFastStartupTimeoutMs = 250;
constexpr int kCustomNumCtx = 8192;
constexpr int kCustomNumPredict = 2048;
constexpr int kRequestMaxOutputTokens = 3072;
constexpr int kUnusedThinkingBudget = 8192;
constexpr int kNegativeMaxOutputTokens = -10;
constexpr double kCustomTemperature = 0.15;
constexpr double kTolerance = 1e-9;
constexpr std::int64_t kSamplePromptTokens = 1234;
constexpr std::int64_t kSampleOutputTokens = 567;
constexpr std::int64_t kClientFirstPromptTokens = 42;
constexpr std::int64_t kClientFirstOutputTokens = 11;
constexpr std::int64_t kLargeTokenCount = 3000000000LL;
constexpr int kLongUtf8ErrorCodepoints = 110;
constexpr std::chrono::seconds kMaxFastFailElapsed{3};

struct RecordedHttpCall {
    std::string method;
    std::string host;
    std::uint16_t port = 0U;
    std::string target;
    std::string body;
    int timeout_sec = 0;
};

class ScriptedLocalHttpClient final : public ILocalHttpClient {
public:
    void enqueue_get(Result<LocalHttpResponse> resp) {
        get_queue_.push_back(std::move(resp));
    }

    void enqueue_post(Result<LocalHttpResponse> resp) {
        post_queue_.push_back(std::move(resp));
    }

    const std::vector<RecordedHttpCall>& calls() const noexcept {
        return calls_;
    }

    Result<LocalHttpResponse> get(std::string_view host,
                                  std::uint16_t port,
                                  std::string_view target,
                                  int timeout_sec) override {
        calls_.push_back({"GET", std::string(host), port, std::string(target),
                          {}, timeout_sec});
        if (get_queue_.empty()) {
            return Result<LocalHttpResponse>::failure(
                ErrorCode::NetworkError, "unexpected GET call");
        }
        Result<LocalHttpResponse> res = std::move(get_queue_.front());
        get_queue_.pop_front();
        return res;
    }

    Result<LocalHttpResponse> post_json(std::string_view host,
                                        std::uint16_t port,
                                        std::string_view target,
                                        std::string_view json_body,
                                        int timeout_sec) override {
        calls_.push_back({"POST", std::string(host), port, std::string(target),
                          std::string(json_body), timeout_sec});
        if (post_queue_.empty()) {
            return Result<LocalHttpResponse>::failure(
                ErrorCode::NetworkError, "unexpected POST call");
        }
        Result<LocalHttpResponse> res = std::move(post_queue_.front());
        post_queue_.pop_front();
        return res;
    }

private:
    std::vector<RecordedHttpCall> calls_;
    std::deque<Result<LocalHttpResponse>> get_queue_;
    std::deque<Result<LocalHttpResponse>> post_queue_;
};

TEST(OllamaWireCodec, ParsesTagsAcrossZeroOneMultiNonJsonHttpAndCorruptBoundaries) {
    // 0 installed models.
    {
        const Result<std::vector<std::string>> res =
            parse_ollama_tags_response(R"({"models":[]})", kHttpOkLower);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        EXPECT_EQ(res.value().size(), 0U);
    }

    // 1 installed model.
    {
        constexpr std::string_view kSingleBody =
            R"({"models":[{"name":"hf.co/mradermacher/Shisa-v2-Mistral-Nemo-12B-Abliterated-i1-GGUF:Q4_K_M","size":7477210632}]})";
        const Result<std::vector<std::string>> res =
            parse_ollama_tags_response(kSingleBody, kHttpOkLower);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        const std::vector<std::string> expected{
            "hf.co/mradermacher/Shisa-v2-Mistral-Nemo-12B-Abliterated-i1-GGUF:Q4_K_M"};
        EXPECT_EQ(res.value(), expected);
    }

    // Multiple models at upper 2xx boundary (299), including `"model"` fallback key.
    {
        constexpr std::string_view kMultiBody =
            R"({"models":[{"name":"llama3.1:8b"},{"model":"mistral-nemo:12b"}]})";
        const Result<std::vector<std::string>> res =
            parse_ollama_tags_response(kMultiBody, kHttpOkUpper);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        const std::vector<std::string> expected{"llama3.1:8b",
                                                "mistral-nemo:12b"};
        EXPECT_EQ(res.value(), expected);
    }

    struct TagsErrorCase {
        const char* label;
        int http_status;
        std::string_view body;
        ErrorCode expected_code;
        std::string_view expected_msg_substring;
    };
    constexpr TagsErrorCase kErrorCases[] = {
        {"http_199_below_ok",
         kHttpBelowOk,
         R"({"models":[]})",
         ErrorCode::HttpError,
         ""},
        {"http_300_above_ok",
         kHttpAboveOk,
         R"({"models":[]})",
         ErrorCode::HttpError,
         ""},
        {"http_404_plain_text_not_corrupt_json",
         kHttpNotFound,
         "404 page not found\n",
         ErrorCode::HttpError,
         ""},
        {"http_502_empty_body_not_corrupt_json",
         kHttpBadGateway,
         "",
         ErrorCode::HttpError,
         ""},
        {"http_500_with_error_field",
         kHttpInternalError,
         R"({"error":"ollama daemon unavailable"})",
         ErrorCode::HttpError,
         "ollama daemon unavailable"},
        {"http_200_top_level_error_field",
         kHttpOkLower,
         R"({"error":"manifest directory unreadable"})",
         ErrorCode::HttpError,
         "manifest directory unreadable"},
        {"corrupt_json",
         kHttpOkLower,
         R"({"models":[)",
         ErrorCode::CorruptJson,
         ""},
        {"non_object_root",
         kHttpOkLower,
         R"(["llama3:8b"])",
         ErrorCode::CorruptJson,
         ""},
        {"missing_models_key",
         kHttpOkLower,
         R"({"status":"ok"})",
         ErrorCode::CorruptJson,
         ""},
        {"non_array_models_key",
         kHttpOkLower,
         R"({"models":{"name":"llama3:8b"}})",
         ErrorCode::CorruptJson,
         ""},
        {"non_object_entry_in_models_array",
         kHttpOkLower,
         R"({"models":["llama3:8b"]})",
         ErrorCode::CorruptJson,
         ""},
        {"non_string_name_in_models_entry",
         kHttpOkLower,
         R"({"models":[{"name":42}]})",
         ErrorCode::CorruptJson,
         ""},
        {"entry_missing_name_and_model",
         kHttpOkLower,
         R"({"models":[{"size":123}]})",
         ErrorCode::CorruptJson,
         ""},
        {"entry_empty_name_string",
         kHttpOkLower,
         R"({"models":[{"name":""}]})",
         ErrorCode::CorruptJson,
         ""},
    };

    for (const auto& tc : kErrorCases) {
        SCOPED_TRACE(tc.label);
        const Result<std::vector<std::string>> res =
            parse_ollama_tags_response(tc.body, tc.http_status);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), tc.expected_code);
        if (tc.expected_code == ErrorCode::HttpError) {
            EXPECT_EQ(res.status().http_status, tc.http_status);
        }
        if (!tc.expected_msg_substring.empty()) {
            EXPECT_NE(res.error_message().find(tc.expected_msg_substring),
                      std::string::npos)
                << res.error_message();
        }
    }
}

TEST(OllamaWireCodec, SelectsModelWithAutoSelectionExplicitOverrideAndAmbiguityListing) {
    // 0 installed models.
    {
        const Result<std::string> res = select_ollama_model({}, "");
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::InvalidArgument);
    }

    // 1 installed model: auto-selects on empty/whitespace, matches CI override, rejects unknown.
    const std::vector<std::string> single_model{
        "hf.co/mradermacher/Shisa-v2:Q4_K_M"};
    {
        const Result<std::string> auto_res =
            select_ollama_model(single_model, "  \t ");
        ASSERT_TRUE(auto_res.is_ok()) << auto_res.error_message();
        EXPECT_EQ(auto_res.value(), single_model[0]);

        const Result<std::string> ci_res = select_ollama_model(
            single_model, "  HF.CO/MRADERMACHER/SHISA-V2:q4_k_m ");
        ASSERT_TRUE(ci_res.is_ok()) << ci_res.error_message();
        EXPECT_EQ(ci_res.value(), single_model[0]);

        const Result<std::string> missing_res =
            select_ollama_model(single_model, "other:latest");
        ASSERT_FALSE(missing_res.is_ok());
        EXPECT_EQ(missing_res.error_code(), ErrorCode::InvalidArgument);
        EXPECT_NE(missing_res.error_message().find(single_model[0]),
                  std::string::npos)
            << missing_res.error_message();
    }

    // Multiple installed models: ambiguous when omitted (lists all models), selects override.
    const std::vector<std::string> multi_models{"llama3.1:8b", "shisa-v2:12b"};
    {
        const Result<std::string> ambig_res =
            select_ollama_model(multi_models, "");
        ASSERT_FALSE(ambig_res.is_ok());
        EXPECT_EQ(ambig_res.error_code(), ErrorCode::InvalidArgument);
        EXPECT_NE(ambig_res.error_message().find("llama3.1:8b"),
                  std::string::npos)
            << ambig_res.error_message();
        EXPECT_NE(ambig_res.error_message().find("shisa-v2:12b"),
                  std::string::npos)
            << ambig_res.error_message();

        const Result<std::string> exact_res =
            select_ollama_model(multi_models, "shisa-v2:12b");
        ASSERT_TRUE(exact_res.is_ok()) << exact_res.error_message();
        EXPECT_EQ(exact_res.value(), "shisa-v2:12b");

        const Result<std::string> ci_res =
            select_ollama_model(multi_models, "LLAMA3.1:8B");
        ASSERT_TRUE(ci_res.is_ok()) << ci_res.error_message();
        EXPECT_EQ(ci_res.value(), "llama3.1:8b");

        const Result<std::string> unknown_res =
            select_ollama_model(multi_models, "gemma:2b");
        ASSERT_FALSE(unknown_res.is_ok());
        EXPECT_EQ(unknown_res.error_code(), ErrorCode::InvalidArgument);
        EXPECT_NE(unknown_res.error_message().find("llama3.1:8b"),
                  std::string::npos);
        EXPECT_NE(unknown_res.error_message().find("shisa-v2:12b"),
                  std::string::npos);
    }

    // Exact match wins over case-variant; ambiguous case-insensitive match fails listing both.
    const std::vector<std::string> case_collision{"Model:A", "model:a"};
    {
        const Result<std::string> exact_res =
            select_ollama_model(case_collision, "model:a");
        ASSERT_TRUE(exact_res.is_ok()) << exact_res.error_message();
        EXPECT_EQ(exact_res.value(), "model:a");

        const Result<std::string> ambig_ci =
            select_ollama_model(case_collision, "MODEL:A");
        ASSERT_FALSE(ambig_ci.is_ok());
        EXPECT_EQ(ambig_ci.error_code(), ErrorCode::InvalidArgument);
        EXPECT_NE(ambig_ci.error_message().find("Model:A"), std::string::npos);
        EXPECT_NE(ambig_ci.error_message().find("model:a"), std::string::npos);
    }
}

TEST(OllamaWireCodec,
     SerializesChatRequestVectorsWithSystemFoldingUtf8EscapesAndFallbackOptions) {
    // 1. Default Mistral-Nemo / Shisa-v2 safe vector: stream=false, system folded into user,
    //    UTF-8 multi-byte characters + backslashes + quotes preserved, Gemini fields ignored.
    {
        LlmRequest req;
        req.system_prompt = "Translate JP lines faithfully.";
        req.user_prompt = "1. 「おはよう、%s」\\n$&静かな朝だ。";
        req.thinking_level = "MEDIUM";
        req.thinking_budget = kUnusedThinkingBudget;
        req.json_mode = true;

        const std::string raw = build_ollama_chat_request(
            "hf.co/mradermacher/Shisa-v2:Q4_K_M", req);
        const bj::object doc = bj::parse(raw).as_object();

        EXPECT_EQ(doc.at("model").as_string(),
                  "hf.co/mradermacher/Shisa-v2:Q4_K_M");
        EXPECT_FALSE(doc.at("stream").as_bool());
        EXPECT_EQ(doc.at("keep_alive").as_string(), "5m");
        EXPECT_EQ(doc.if_contains("format"), nullptr);

        const bj::array& messages = doc.at("messages").as_array();
        ASSERT_EQ(messages.size(), 1U);
        EXPECT_EQ(messages[0].as_object().at("role").as_string(), "user");
        EXPECT_EQ(messages[0].as_object().at("content").as_string(),
                  "Translate JP lines faithfully.\n\n1. 「おはよう、%s」\\n$&静かな朝だ。");

        const bj::object& opts = doc.at("options").as_object();
        EXPECT_NEAR(opts.at("temperature").to_number<double>(),
                    kDefaultOllamaTemperature, kTolerance);
        EXPECT_EQ(opts.at("num_ctx").to_number<int>(), kDefaultOllamaNumCtx);
        EXPECT_EQ(opts.at("num_predict").to_number<int>(),
                  kDefaultOllamaNumPredict);
    }

    // 2. Folded single-side boundaries: empty system_prompt OR empty user_prompt
    //    never emits spurious leading or trailing "\n\n".
    {
        LlmRequest user_only;
        user_only.system_prompt.clear();
        user_only.user_prompt = "1. 「ただいま」";

        const bj::object user_doc =
            bj::parse(build_ollama_chat_request("shisa:12b", user_only))
                .as_object();
        const bj::array& user_msgs = user_doc.at("messages").as_array();
        ASSERT_EQ(user_msgs.size(), 1U);
        EXPECT_EQ(user_msgs[0].as_object().at("role").as_string(), "user");
        EXPECT_EQ(user_msgs[0].as_object().at("content").as_string(),
                  "1. 「ただいま」");

        LlmRequest sys_only;
        sys_only.system_prompt = "System instructions only";
        sys_only.user_prompt.clear();

        const bj::object sys_doc =
            bj::parse(build_ollama_chat_request("shisa:12b", sys_only))
                .as_object();
        const bj::array& sys_msgs = sys_doc.at("messages").as_array();
        ASSERT_EQ(sys_msgs.size(), 1U);
        EXPECT_EQ(sys_msgs[0].as_object().at("role").as_string(), "user");
        EXPECT_EQ(sys_msgs[0].as_object().at("content").as_string(),
                  "System instructions only");
    }

    // 3. Unfolded mode emits separate "system" + "user" when system_prompt is non-empty,
    //    and omits "system" when system_prompt is empty.
    {
        LlmRequest req;
        req.system_prompt = "System rules";
        req.user_prompt = "User payload";

        OllamaChatOptions opts;
        opts.fold_system_into_user = false;
        opts.temperature = kCustomTemperature;
        opts.num_ctx = kCustomNumCtx;
        opts.num_predict = kCustomNumPredict;
        opts.keep_alive.clear();

        const bj::object doc =
            bj::parse(build_ollama_chat_request("llama3:8b", req, opts))
                .as_object();
        EXPECT_EQ(doc.if_contains("keep_alive"), nullptr);
        const bj::array& messages = doc.at("messages").as_array();
        ASSERT_EQ(messages.size(), 2U);
        EXPECT_EQ(messages[0].as_object().at("role").as_string(), "system");
        EXPECT_EQ(messages[0].as_object().at("content").as_string(),
                  "System rules");
        EXPECT_EQ(messages[1].as_object().at("role").as_string(), "user");
        EXPECT_EQ(messages[1].as_object().at("content").as_string(),
                  "User payload");

        const bj::object& wire_opts = doc.at("options").as_object();
        EXPECT_NEAR(wire_opts.at("temperature").to_number<double>(),
                    kCustomTemperature, kTolerance);
        EXPECT_EQ(wire_opts.at("num_ctx").to_number<int>(), kCustomNumCtx);
        EXPECT_EQ(wire_opts.at("num_predict").to_number<int>(),
                  kCustomNumPredict);

        req.system_prompt.clear();
        const bj::object no_sys_doc =
            bj::parse(build_ollama_chat_request("llama3:8b", req, opts))
                .as_object();
        const bj::array& no_sys_msgs = no_sys_doc.at("messages").as_array();
        ASSERT_EQ(no_sys_msgs.size(), 1U);
        EXPECT_EQ(no_sys_msgs[0].as_object().at("role").as_string(), "user");
    }

    // 4. Non-positive num_predict falls back to request.max_output_tokens (>0) or default;
    //    non-positive num_ctx falls back to kDefaultOllamaNumCtx.
    {
        LlmRequest req;
        req.user_prompt = "Ping";
        req.max_output_tokens = kRequestMaxOutputTokens;

        OllamaChatOptions opts;
        opts.num_ctx = 0;
        opts.num_predict = 0;

        const bj::object doc =
            bj::parse(build_ollama_chat_request("m:1", req, opts)).as_object();
        const bj::object& wire_opts = doc.at("options").as_object();
        EXPECT_EQ(wire_opts.at("num_ctx").to_number<int>(),
                  kDefaultOllamaNumCtx);
        EXPECT_EQ(wire_opts.at("num_predict").to_number<int>(),
                  kRequestMaxOutputTokens);

        req.max_output_tokens = kNegativeMaxOutputTokens;
        const bj::object fallback_doc =
            bj::parse(build_ollama_chat_request("m:1", req, opts)).as_object();
        EXPECT_EQ(fallback_doc.at("options")
                      .as_object()
                      .at("num_predict")
                      .to_number<int>(),
                  kDefaultOllamaNumPredict);
    }
}

TEST(OllamaWireCodec, ParsesChatResponsesTokenCountsAndErrorBoundaries) {
    // Full valid response with explicit done_reason and counts.
    {
        constexpr std::string_view kOkPayload = R"({
          "model": "shisa-v2:12b",
          "message": {"role": "assistant", "content": "1. \"Good morning.\"\n2. Quiet street."},
          "done": true,
          "done_reason": "stop",
          "prompt_eval_count": 1234,
          "eval_count": 567
        })";
        const Result<LlmResponse> res =
            parse_ollama_chat_response(kOkPayload, kHttpOkLower);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        EXPECT_EQ(res.value().text, "1. \"Good morning.\"\n2. Quiet street.");
        EXPECT_EQ(res.value().finish_reason, "stop");
        EXPECT_EQ(res.value().prompt_tokens, kSamplePromptTokens);
        EXPECT_EQ(res.value().output_tokens, kSampleOutputTokens);
        EXPECT_EQ(res.value().thought_tokens, 0);
        EXPECT_FALSE(res.value().content_blocked);
    }

    // Absent done_reason defaults to "stop" when done==true; empty "error": "" is ignored;
    // negative counts clamp to 0; 64-bit counts preserved; "done": false is rejected as CorruptJson.
    {
        constexpr std::string_view kClampedPayload = R"({
          "error": "",
          "message": {"role": "assistant", "content": "1. Done."},
          "done": true,
          "prompt_eval_count": -5,
          "eval_count": -1
        })";
        const Result<LlmResponse> clamped =
            parse_ollama_chat_response(kClampedPayload, kHttpOkUpper);
        ASSERT_TRUE(clamped.is_ok()) << clamped.error_message();
        EXPECT_EQ(clamped.value().text, "1. Done.");
        EXPECT_EQ(clamped.value().finish_reason, "stop");
        EXPECT_EQ(clamped.value().prompt_tokens, 0);
        EXPECT_EQ(clamped.value().output_tokens, 0);
        EXPECT_EQ(clamped.value().thought_tokens, 0);
        EXPECT_FALSE(clamped.value().content_blocked);

        constexpr std::string_view kIncompletePayload = R"({
          "message": {"role": "assistant", "content": "1. Partial"},
          "done": false
        })";
        const Result<LlmResponse> incomplete =
            parse_ollama_chat_response(kIncompletePayload, kHttpOkLower);
        ASSERT_FALSE(incomplete.is_ok());
        EXPECT_EQ(incomplete.error_code(), ErrorCode::CorruptJson);

        // Long multi-byte UTF-8 HTTP error body (> 256 bytes) must truncate on a valid
        // UTF-8 codepoint boundary with zero U+FFFD replacement characters.
        std::string long_utf8_err;
        for (int i = 0; i < kLongUtf8ErrorCodepoints; ++i) {
            long_utf8_err += "桜";
        }
        const Result<LlmResponse> utf8_http_err =
            parse_ollama_chat_response(long_utf8_err, kHttpInternalError);
        ASSERT_FALSE(utf8_http_err.is_ok());
        EXPECT_EQ(utf8_http_err.error_code(), ErrorCode::HttpError);
        std::size_t idx = 0U;
        while (idx < utf8_http_err.error_message().size()) {
            EXPECT_NE(utf8_next(utf8_http_err.error_message(), idx),
                      kUnicodeReplacementChar);
        }

        constexpr std::string_view kLargeCountsPayload = R"({
          "message": {"role": "assistant", "content": "1. Truncated"},
          "done": true,
          "done_reason": "length",
          "prompt_eval_count": 3000000000,
          "eval_count": 567
        })";
        const Result<LlmResponse> large =
            parse_ollama_chat_response(kLargeCountsPayload, kHttpOkLower);
        ASSERT_TRUE(large.is_ok()) << large.error_message();
        EXPECT_EQ(large.value().finish_reason, "length");
        EXPECT_EQ(large.value().prompt_tokens, kLargeTokenCount);
        EXPECT_EQ(large.value().output_tokens, kSampleOutputTokens);
    }

    struct ChatErrorCase {
        const char* label;
        int http_status;
        std::string_view body;
        ErrorCode expected_code;
        std::string_view expected_msg_substring;
    };
    constexpr ChatErrorCase kErrorCases[] = {
        {"http_199_below_ok",
         kHttpBelowOk,
         R"({"message":{"content":"ok"}})",
         ErrorCode::HttpError,
         ""},
        {"http_300_above_ok",
         kHttpAboveOk,
         R"({"message":{"content":"ok"}})",
         ErrorCode::HttpError,
         ""},
        {"http_404_model_not_found",
         kHttpNotFound,
         R"({"error":"model 'missing:latest' not found"})",
         ErrorCode::HttpError,
         "model 'missing:latest' not found"},
        {"http_503_plain_text_not_corrupt_json",
         kHttpServiceUnavailable,
         "Service Unavailable",
         ErrorCode::HttpError,
         ""},
        {"http_500_empty_body_not_corrupt_json",
         kHttpInternalError,
         "",
         ErrorCode::HttpError,
         ""},
        {"http_500_internal",
         kHttpInternalError,
         R"({"error":"cuda runner exited"})",
         ErrorCode::HttpError,
         "cuda runner exited"},
        {"http_200_error_field",
         kHttpOkLower,
         R"({"error":"out of memory"})",
         ErrorCode::HttpError,
         "out of memory"},
        {"malformed_json",
         kHttpOkLower,
         "{broken",
         ErrorCode::CorruptJson,
         ""},
        {"non_object_root",
         kHttpOkLower,
         "[]",
         ErrorCode::CorruptJson,
         ""},
        {"missing_message_object",
         kHttpOkLower,
         R"({"done":true})",
         ErrorCode::CorruptJson,
         ""},
        {"non_object_message",
         kHttpOkLower,
         R"({"message":"raw string"})",
         ErrorCode::CorruptJson,
         ""},
        {"missing_message_content",
         kHttpOkLower,
         R"({"message":{"role":"assistant"}})",
         ErrorCode::CorruptJson,
         ""},
        {"non_string_message_content",
         kHttpOkLower,
         R"({"message":{"role":"assistant","content":123}})",
         ErrorCode::CorruptJson,
         ""},
    };

    for (const auto& tc : kErrorCases) {
        SCOPED_TRACE(tc.label);
        const Result<LlmResponse> res =
            parse_ollama_chat_response(tc.body, tc.http_status);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), tc.expected_code);
        if (tc.expected_code == ErrorCode::HttpError) {
            EXPECT_EQ(res.status().http_status, tc.http_status);
        }
        if (!tc.expected_msg_substring.empty()) {
            EXPECT_NE(res.error_message().find(tc.expected_msg_substring),
                      std::string::npos)
                << res.error_message();
        }
    }
}

TEST(OllamaWireCodec,
     OllamaClientLifecycleAutoSelectionPinnedFallbackMoveSafetyAndErrorRecovery) {
    // 1. Invalid RemoteUrl host / port AND invalid ManagedProcess executable fail fast.
    {
        ScriptedLocalHttpClient http;
        OllamaClientOptions bad_host;
        bad_host.spec.mode = OllamaLaunchMode::RemoteUrl;
        bad_host.spec.host = "";
        bad_host.spec.port = kTestOllamaPort;
        bad_host.http_client = &http;
        const Result<OllamaClient> res = OllamaClient::create(bad_host);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::InvalidArgument);
        EXPECT_EQ(http.calls().size(), 0U);

        OllamaClientOptions bad_port = bad_host;
        bad_port.spec.host = "127.0.0.1";
        bad_port.spec.port = 0U;
        const Result<OllamaClient> res_port = OllamaClient::create(bad_port);
        ASSERT_FALSE(res_port.is_ok());
        EXPECT_EQ(res_port.error_code(), ErrorCode::InvalidArgument);
        EXPECT_EQ(http.calls().size(), 0U);

        OllamaClientOptions empty_exe;
        empty_exe.spec.mode = OllamaLaunchMode::ManagedProcess;
        empty_exe.startup_timeout_ms = kFastStartupTimeoutMs;
        empty_exe.http_client = &http;
        const Result<OllamaClient> res_empty_exe =
            OllamaClient::create(empty_exe);
        ASSERT_FALSE(res_empty_exe.is_ok());
        EXPECT_EQ(http.calls().size(), 0U);

        OllamaClientOptions missing_exe = empty_exe;
        missing_exe.spec.ollama_exe =
            std::filesystem::temp_directory_path() /
            "nonexistent_ollama_binary_for_ut_9918273.exe";
        const auto start = std::chrono::steady_clock::now();
        const Result<OllamaClient> res_missing_exe =
            OllamaClient::create(missing_exe);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        ASSERT_FALSE(res_missing_exe.is_ok());
        EXPECT_EQ(res_missing_exe.error_code(), ErrorCode::IoError);
        EXPECT_LT(elapsed, kMaxFastFailElapsed);
        EXPECT_EQ(http.calls().size(), 0U);
    }

    // 2. /api/tags NetworkError, HttpError, CorruptJson, 0-model, and multi-model ambiguity.
    {
        struct CreateFailCase {
            const char* label;
            Result<LocalHttpResponse> tags_resp;
            ErrorCode expected_code;
            std::string_view expected_substring;
        };
        const CreateFailCase kFailCases[] = {
            {"tags_network_error",
             Result<LocalHttpResponse>::failure(ErrorCode::NetworkError,
                                                "connection refused"),
             ErrorCode::NetworkError,
             "connection refused"},
            {"tags_http_500",
             Result<LocalHttpResponse>::success(LocalHttpResponse{
                 kHttpInternalError, R"({"error":"daemon starting"})"}),
             ErrorCode::HttpError,
             "daemon starting"},
            {"tags_corrupt_json",
             Result<LocalHttpResponse>::success(
                 LocalHttpResponse{kHttpOkLower, "{bad_tags"}),
             ErrorCode::CorruptJson,
             ""},
            {"tags_zero_models_installed",
             Result<LocalHttpResponse>::success(
                 LocalHttpResponse{kHttpOkLower, R"({"models":[]})"}),
             ErrorCode::InvalidArgument,
             ""},
            {"tags_ambiguous_multi_models_lists_both",
             Result<LocalHttpResponse>::success(LocalHttpResponse{
                 kHttpOkLower,
                 R"({"models":[{"name":"alpha:7b"},{"name":"beta:12b"}]})"}),
             ErrorCode::InvalidArgument,
             "beta:12b"},
        };

        for (const auto& tc : kFailCases) {
            SCOPED_TRACE(tc.label);
            ScriptedLocalHttpClient http;
            http.enqueue_get(tc.tags_resp);

            OllamaClientOptions opts;
            opts.spec.mode = OllamaLaunchMode::RemoteUrl;
            opts.spec.host = "127.0.0.1";
            opts.spec.port = kTestOllamaPort;
            opts.spec.base_url = "http://127.0.0.1:18080";
            opts.http_client = &http;

            const Result<OllamaClient> res = OllamaClient::create(opts);
            ASSERT_FALSE(res.is_ok());
            EXPECT_EQ(res.error_code(), tc.expected_code);
            ASSERT_EQ(http.calls().size(), 1U);
            EXPECT_EQ(http.calls()[0].method, "GET");
            EXPECT_EQ(http.calls()[0].target, "/api/tags");
            if (!tc.expected_substring.empty()) {
                EXPECT_NE(res.error_message().find(tc.expected_substring),
                          std::string::npos)
                    << res.error_message();
            }
        }
    }

    // 3. Auto-selection with 1 installed model + spec.pinned_model fallback with 2 models.
    {
        ScriptedLocalHttpClient auto_http;
        auto_http.enqueue_get(Result<LocalHttpResponse>::success(LocalHttpResponse{
            kHttpOkLower,
            R"({"models":[{"name":"hf.co/mradermacher/Shisa-v2:Q4_K_M"}]})"}));

        OllamaClientOptions auto_opts;
        auto_opts.spec.mode = OllamaLaunchMode::RemoteUrl;
        auto_opts.spec.host = "127.0.0.1";
        auto_opts.spec.port = kTestOllamaPort;
        auto_opts.http_client = &auto_http;

        const Result<OllamaClient> auto_client = OllamaClient::create(auto_opts);
        ASSERT_TRUE(auto_client.is_ok()) << auto_client.error_message();
        EXPECT_EQ(auto_client.value().resolved_model(),
                  "hf.co/mradermacher/Shisa-v2:Q4_K_M");
        EXPECT_EQ(auto_client.value().endpoint_url(),
                  "http://127.0.0.1:18080");

        ScriptedLocalHttpClient pinned_http;
        pinned_http.enqueue_get(
            Result<LocalHttpResponse>::success(LocalHttpResponse{
                kHttpOkLower,
                R"({"models":[{"name":"model-a:q4"},{"name":"model-b:q4"}]})"}));

        OllamaClientOptions pinned_opts = auto_opts;
        pinned_opts.spec.pinned_model = "model-a:q4";
        pinned_opts.http_client = &pinned_http;

        const Result<OllamaClient> pinned_client =
            OllamaClient::create(pinned_opts);
        ASSERT_TRUE(pinned_client.is_ok()) << pinned_client.error_message();
        EXPECT_EQ(pinned_client.value().resolved_model(), "model-a:q4");
    }

    // 4. requested_model overrides spec.pinned_model, move construction/assignment is safe,
    //    and valid -> HttpError -> NetworkError -> CorruptJson -> valid state recovery holds.
    {
        ScriptedLocalHttpClient http;
        http.enqueue_get(Result<LocalHttpResponse>::success(LocalHttpResponse{
            kHttpOkLower,
            R"({"models":[{"name":"model-a:q4"},{"name":"model-b:q4"}]})"}));
        http.enqueue_post(Result<LocalHttpResponse>::success(LocalHttpResponse{
            kHttpOkLower,
            R"({"message":{"role":"assistant","content":"1. \"Morning.\""},"done":true,"done_reason":"stop","prompt_eval_count":42,"eval_count":11})"}));
        http.enqueue_post(Result<LocalHttpResponse>::success(LocalHttpResponse{
            kHttpInternalError,
            R"({"error":"temporary runner fault"})"}));
        http.enqueue_post(Result<LocalHttpResponse>::failure(
            ErrorCode::NetworkError, "socket read timeout"));
        http.enqueue_post(Result<LocalHttpResponse>::success(
            LocalHttpResponse{kHttpOkLower, "{truncated_chat"}));
        http.enqueue_post(Result<LocalHttpResponse>::success(LocalHttpResponse{
            kHttpOkLower,
            R"({"message":{"role":"assistant","content":"1. \"Recovered.\""},"done":true,"done_reason":"stop","prompt_eval_count":30,"eval_count":9})"}));

        OllamaClientOptions opts;
        opts.spec.mode = OllamaLaunchMode::RemoteUrl;
        opts.spec.host = "127.0.0.1";
        opts.spec.port = kTestOllamaPort;
        opts.spec.base_url = "http://127.0.0.1:18080";
        opts.spec.pinned_model = "model-a:q4";
        opts.requested_model = "MODEL-B:Q4";
        opts.read_timeout_sec = kCustomReadTimeoutSec;
        opts.http_client = &http;

        Result<OllamaClient> created = OllamaClient::create(opts);
        ASSERT_TRUE(created.is_ok()) << created.error_message();
        OllamaClient moved_ctor(std::move(created).value());

        ScriptedLocalHttpClient dummy_http;
        dummy_http.enqueue_get(Result<LocalHttpResponse>::success(
            LocalHttpResponse{kHttpOkLower, R"({"models":[{"name":"old:1b"}]})"}));
        OllamaClientOptions dummy_opts = opts;
        dummy_opts.requested_model.clear();
        dummy_opts.spec.pinned_model.clear();
        dummy_opts.http_client = &dummy_http;
        Result<OllamaClient> target_res = OllamaClient::create(dummy_opts);
        ASSERT_TRUE(target_res.is_ok());
        OllamaClient client = std::move(target_res).value();
        client = std::move(moved_ctor);

        EXPECT_EQ(client.resolved_model(), "model-b:q4");
        EXPECT_EQ(client.endpoint_url(), "http://127.0.0.1:18080");

        LlmRequest req;
        req.system_prompt = "System";
        req.user_prompt = "1. 「おはよう」";

        const Result<LlmResponse> first = client.generate(req);
        ASSERT_TRUE(first.is_ok()) << first.error_message();
        EXPECT_EQ(first.value().text, "1. \"Morning.\"");
        EXPECT_EQ(first.value().prompt_tokens, kClientFirstPromptTokens);
        EXPECT_EQ(first.value().output_tokens, kClientFirstOutputTokens);

        const Result<LlmResponse> http_fault = client.generate(req);
        ASSERT_FALSE(http_fault.is_ok());
        EXPECT_EQ(http_fault.error_code(), ErrorCode::HttpError);
        EXPECT_EQ(http_fault.status().http_status, kHttpInternalError);

        const Result<LlmResponse> net_fault = client.generate(req);
        ASSERT_FALSE(net_fault.is_ok());
        EXPECT_EQ(net_fault.error_code(), ErrorCode::NetworkError);

        const Result<LlmResponse> json_fault = client.generate(req);
        ASSERT_FALSE(json_fault.is_ok());
        EXPECT_EQ(json_fault.error_code(), ErrorCode::CorruptJson);

        const Result<LlmResponse> recovered = client.generate(req);
        ASSERT_TRUE(recovered.is_ok()) << recovered.error_message();
        EXPECT_EQ(recovered.value().text, "1. \"Recovered.\"");

        ASSERT_EQ(http.calls().size(), 6U);
        EXPECT_EQ(dummy_http.calls().size(), 1U);
        const RecordedHttpCall& post_call = http.calls()[1];
        EXPECT_EQ(post_call.method, "POST");
        EXPECT_EQ(post_call.host, "127.0.0.1");
        EXPECT_EQ(post_call.port, kTestOllamaPort);
        EXPECT_EQ(post_call.target, "/api/chat");
        EXPECT_EQ(post_call.timeout_sec, kCustomReadTimeoutSec);

        const bj::object sent = bj::parse(post_call.body).as_object();
        EXPECT_EQ(sent.at("model").as_string(), "model-b:q4");
        EXPECT_FALSE(sent.at("stream").as_bool());
        ASSERT_EQ(sent.at("messages").as_array().size(), 1U);
        EXPECT_EQ(
            sent.at("messages").as_array()[0].as_object().at("content").as_string(),
            "System\n\n1. 「おはよう」");
    }
}

}  // namespace
}  // namespace spot_checker
