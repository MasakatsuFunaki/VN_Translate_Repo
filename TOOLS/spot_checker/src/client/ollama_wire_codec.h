// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once

#include "common/status.h"
#include "ports/llm_transport.h"

#include <string>
#include <string_view>
#include <vector>

namespace spot_checker {

inline constexpr double kDefaultOllamaTemperature = 0.3;
inline constexpr int kDefaultOllamaNumCtx = 4096;
inline constexpr int kDefaultOllamaNumPredict = 4096;
inline constexpr std::string_view kDefaultOllamaKeepAlive = "5m";
inline constexpr int kOllamaHttpStatusOk = 200;

struct OllamaChatOptions {
    double temperature = kDefaultOllamaTemperature;
    int num_ctx = kDefaultOllamaNumCtx;
    int num_predict = kDefaultOllamaNumPredict;
    std::string keep_alive{kDefaultOllamaKeepAlive};

    // When true (default), a non-empty `LlmRequest::system_prompt` is merged
    // into the opening `"user"` message (joined by `"\n\n"`) instead of being
    // sent as a separate `role: "system"` message. This prevents literal
    // `[SYSTEM_PROMPT]` token leakage on Mistral-Nemo / Shisa-v2 Ollama
    // templates while remaining compatible with Qwen/Llama/Gemma templates.
    bool fold_system_into_user = true;
};

// Pure 0-I/O parser for Ollama `GET /api/tags` JSON responses.
//
// Contract:
// - Non-2xx `http_status` -> `ErrorCode::HttpError` (preserving `http_status`
//   and extracting any top-level JSON `"error"` message).
// - Malformed JSON, non-object root, missing/non-array `"models"`, or any
//   entry lacking a non-empty string `"name"` (fallback `"model"`) ->
//   `ErrorCode::CorruptJson`.
// - Top-level non-empty `"error"` string on 2xx -> `ErrorCode::HttpError`.
// - Valid `"models": []` returns an empty vector.
Result<std::vector<std::string>> parse_ollama_tags_response(
    std::string_view body,
    int http_status = kOllamaHttpStatusOk);

// Selects a single model identifier from `installed_models`:
// - Empty `installed_models` -> `ErrorCode::InvalidArgument`.
// - Empty/whitespace `requested_model`:
//     - `installed_models.size() == 1` -> returns that single model name.
//     - `installed_models.size() > 1` -> `ErrorCode::InvalidArgument` with an
//       error message listing every installed model name.
// - Non-empty `requested_model` (ASCII-trimmed):
//     - Prefers exact match, then unique ASCII case-insensitive match
//       (returning the canonical entry from `installed_models`).
//     - Missing or ambiguous case-insensitive match ->
//       `ErrorCode::InvalidArgument` listing all installed model names.
Result<std::string> select_ollama_model(
    const std::vector<std::string>& installed_models,
    std::string_view requested_model = {});

// Pure 0-I/O serializer for Ollama `POST /api/chat` JSON request payloads.
//
// Contract:
// - Emits `"model"`, `"stream": false`, optional `"keep_alive"` (when
//   `options.keep_alive` is non-empty), `"messages"`, and `"options"`
//   (`temperature`, `num_ctx`, `num_predict`).
// - When `options.fold_system_into_user` is true: emits exactly one `"user"`
//   message combining `system_prompt` and `user_prompt` with `"\n\n"` when
//   both are non-empty.
// - When `options.fold_system_into_user` is false: emits a `"system"` message
//   (only when `system_prompt` is non-empty) followed by a `"user"` message.
// - `options.num_predict > 0` takes precedence; if `<= 0`, falls back to
//   `request.max_output_tokens` when `> 0`, else `kDefaultOllamaNumPredict`.
// - `options.num_ctx > 0` takes precedence; if `<= 0`, falls back to
//   `kDefaultOllamaNumCtx`.
// - Gemini-specific fields (`thinking_level`, `thinking_budget`, `json_mode`)
//   are intentionally ignored so local plain-text prompts are never coerced
//   into JSON-only grammar output.
std::string build_ollama_chat_request(
    std::string_view model,
    const LlmRequest& request,
    const OllamaChatOptions& options = {});

// Pure 0-I/O parser for Ollama `POST /api/chat` (`stream: false`) responses.
//
// Contract:
// - Non-2xx `http_status` -> `ErrorCode::HttpError` (preserving `http_status`
//   and extracting any top-level JSON `"error"` string).
// - Malformed JSON, non-object root, missing/non-object `"message"`, or
//   missing/non-string `"message.content"` -> `ErrorCode::CorruptJson`.
// - Top-level non-empty `"error"` string -> `ErrorCode::HttpError`.
// - Populates `LlmResponse::text` (`message.content`), `finish_reason`
//   (`done_reason`, defaulting to `"stop"` when absent and `"done": true`),
//   `prompt_tokens` (`prompt_eval_count`, clamped >= 0), `output_tokens`
//   (`eval_count`, clamped >= 0), `thought_tokens = 0`, and
//   `content_blocked = false`.
Result<LlmResponse> parse_ollama_chat_response(
    std::string_view body,
    int http_status = kOllamaHttpStatusOk);

}  // namespace spot_checker
