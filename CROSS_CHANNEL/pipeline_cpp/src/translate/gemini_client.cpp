// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "translate/gemini_client.h"

#include "common/util.h"
#include "vn/llm/gemini_wire_codec.h"
#include "vn/llm/llm_client.h"
#include "vn/llm/llm_types.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace crc::translate {

ITranslationTransport::~ITranslationTransport() = default;

namespace {

vn::llm::LlmRequest to_llm_request(const GeminiRequest& request,
                                   bool enforce_min_output_floor) {
    vn::llm::LlmRequest req;
    req.system_prompt = request.system_prompt;
    req.user_prompt = request.user_prompt;
    req.max_output_tokens = request.max_output_tokens;
    req.thinking_budget = request.thinking_budget;
    req.thinking_level = request.thinking_level;
    req.enforce_min_output_floor = enforce_min_output_floor;
    req.safety_block_none = request.safety_block_none;
    req.retry_on_zero_thoughts = request.retry_on_zero_thoughts;
    return req;
}

GeminiResponse from_llm_response(vn::llm::LlmResponse resp) {
    GeminiResponse out;
    out.text = std::move(resp.text);
    out.finish_reason = std::move(resp.finish_reason);
    out.content_blocked = resp.content_blocked;
    out.prompt_tokens = resp.usage.prompt_tokens;
    out.cached_tokens = resp.usage.cached_tokens;
    out.output_tokens = resp.usage.candidate_tokens;
    out.thought_tokens = resp.usage.thought_tokens;
    return out;
}

}  // namespace

std::string build_gemini_request_json(const GeminiRequest& request) {
    return vn::llm::build_gemini_request_json(
        to_llm_request(request, /*enforce_min_output_floor=*/false));
}

GeminiResponse parse_gemini_response_json(std::string_view raw_json,
                                          int http_status) {
    return from_llm_response(
        vn::llm::parse_gemini_response_json(raw_json, http_status));
}

std::string parse_dotenv_value(std::string_view dotenv_contents,
                               std::string_view key_name) {
    return vn::llm::parse_dotenv_value(dotenv_contents, key_name);
}

struct GeminiClient::Impl {
    std::unique_ptr<vn::llm::ILlmClient> client;

    explicit Impl(GeminiClientOptions opts) {
        vn::llm::LlmClientOptions llm_opts;
        llm_opts.provider = vn::llm::LlmProvider::Gemini;
        llm_opts.api_key = std::move(opts.api_key);
        llm_opts.default_model = opts.model.empty()
                                     ? std::string(vn::llm::kDefaultModel)
                                     : std::move(opts.model);
        llm_opts.max_retries = opts.max_retries;
        llm_opts.read_timeout_seconds =
            opts.timeout_seconds > 0 ? opts.timeout_seconds
                                     : vn::llm::kDefaultReadTimeoutSeconds;
        llm_opts.connect_timeout_seconds = std::min(
            llm_opts.read_timeout_seconds,
            vn::llm::kDefaultConnectTimeoutSeconds);
        llm_opts.initial_backoff = opts.initial_backoff;
        llm_opts.sleep_fn = std::move(opts.sleep_fn);
        llm_opts.log_fn = [](std::string_view msg) {
            log_info(std::string(msg));
        };
        client = vn::llm::create_llm_client(std::move(llm_opts));
    }
};

GeminiClient::GeminiClient(GeminiClientOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

GeminiClient::~GeminiClient() = default;
GeminiClient::GeminiClient(GeminiClient&&) noexcept = default;
GeminiClient& GeminiClient::operator=(GeminiClient&&) noexcept = default;

GeminiResponse GeminiClient::generate(const GeminiRequest& request) {
    return from_llm_response(impl_->client->generate(
        to_llm_request(request, /*enforce_min_output_floor=*/true)));
}

std::string GeminiClient::resolve_gemini_api_key(
    const std::filesystem::path& dotenv_override) {
    return vn::llm::resolve_gemini_api_key(dotenv_override);
}

}  // namespace crc::translate
