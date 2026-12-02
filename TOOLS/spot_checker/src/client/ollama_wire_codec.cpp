// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "client/ollama_wire_codec.h"

#include "common/utf8_text.h"

#include <boost/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spot_checker {
namespace {

constexpr int kHttpOkMin = 200;
constexpr int kHttpOkMax = 299;
constexpr std::size_t kMaxErrorSnippetBytes = 256;
constexpr std::string_view kFoldedPromptSeparator = "\n\n";
constexpr std::string_view kDefaultDoneReason = "stop";

static boost::json::string_view to_json_sv(std::string_view sv) noexcept {
    return boost::json::string_view(sv.data(), sv.size());
}

static std::string from_json_string(const boost::json::string& s) {
    return std::string(s.data(), s.size());
}

static std::string extract_json_error_field(const boost::json::object& obj) {
    const boost::json::value* const err = obj.if_contains("error");
    if (err == nullptr || !err->is_string()) {
        return {};
    }
    return std::string(trim_ascii_view(from_json_string(err->as_string())));
}

static std::string_view truncate_utf8_prefix(std::string_view text,
                                             std::size_t max_bytes) noexcept {
    if (text.size() <= max_bytes) {
        return text;
    }
    std::size_t pos = 0;
    std::size_t safe_end = 0;
    while (pos < text.size()) {
        (void)utf8_next(text, pos);
        if (pos > max_bytes) {
            break;
        }
        safe_end = pos;
    }
    return text.substr(0, safe_end);
}

static std::string format_http_error(std::string_view endpoint,
                                     int http_status,
                                     std::string_view body) {
    boost::system::error_code ec;
    const boost::json::value parsed =
        boost::json::parse(to_json_sv(body), ec);
    if (!ec && parsed.is_object()) {
        const std::string err_field =
            extract_json_error_field(parsed.as_object());
        if (!err_field.empty()) {
            return "Ollama " + std::string(endpoint) + " failed with HTTP " +
                   std::to_string(http_status) + ": " + err_field;
        }
    }

    const std::string_view trimmed = trim_ascii_view(body);
    if (trimmed.empty()) {
        return "Ollama " + std::string(endpoint) + " failed with HTTP " +
               std::to_string(http_status);
    }
    return "Ollama " + std::string(endpoint) + " failed with HTTP " +
           std::to_string(http_status) + ": " +
           std::string(truncate_utf8_prefix(trimmed, kMaxErrorSnippetBytes));
}

static std::int64_t extract_non_negative_int64(const boost::json::object& obj,
                                               std::string_view key) noexcept {
    const boost::json::value* const val = obj.if_contains(to_json_sv(key));
    if (val == nullptr) {
        return 0;
    }
    if (val->is_int64()) {
        return std::max<std::int64_t>(0, val->as_int64());
    }
    if (val->is_uint64()) {
        constexpr auto kMaxInt64 =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        return static_cast<std::int64_t>(std::min(val->as_uint64(), kMaxInt64));
    }
    return 0;
}

static std::string join_model_names(const std::vector<std::string>& models) {
    std::string joined;
    for (std::size_t i = 0; i < models.size(); ++i) {
        if (i > 0) {
            joined += ", ";
        }
        joined += models[i];
    }
    return joined;
}

}  // namespace

Result<std::vector<std::string>> parse_ollama_tags_response(
    std::string_view body,
    int http_status) {
    if (http_status < kHttpOkMin || http_status > kHttpOkMax) {
        return Result<std::vector<std::string>>::failure(
            ErrorCode::HttpError,
            format_http_error("/api/tags", http_status, body),
            http_status);
    }

    boost::system::error_code ec;
    const boost::json::value parsed =
        boost::json::parse(to_json_sv(body), ec);
    if (ec || !parsed.is_object()) {
        return Result<std::vector<std::string>>::failure(
            ErrorCode::CorruptJson,
            "invalid JSON in Ollama /api/tags response");
    }

    const boost::json::object& root = parsed.as_object();
    const std::string err_field = extract_json_error_field(root);
    if (!err_field.empty()) {
        return Result<std::vector<std::string>>::failure(
            ErrorCode::HttpError,
            "Ollama /api/tags error: " + err_field,
            http_status);
    }

    const boost::json::value* const models_val = root.if_contains("models");
    if (models_val == nullptr || !models_val->is_array()) {
        return Result<std::vector<std::string>>::failure(
            ErrorCode::CorruptJson,
            "Ollama /api/tags response is missing a 'models' array");
    }

    const boost::json::array& models_arr = models_val->as_array();
    std::vector<std::string> names;
    names.reserve(models_arr.size());
    for (const boost::json::value& item : models_arr) {
        if (!item.is_object()) {
            return Result<std::vector<std::string>>::failure(
                ErrorCode::CorruptJson,
                "Ollama /api/tags 'models' entry is not a JSON object");
        }
        const boost::json::object& obj = item.as_object();
        const boost::json::value* name_val = obj.if_contains("name");
        if (name_val == nullptr || !name_val->is_string() ||
            trim_ascii_view(from_json_string(name_val->as_string())).empty()) {
            name_val = obj.if_contains("model");
        }
        if (name_val == nullptr || !name_val->is_string()) {
            return Result<std::vector<std::string>>::failure(
                ErrorCode::CorruptJson,
                "Ollama /api/tags 'models' entry is missing a string 'name'");
        }
        const std::string raw_name = from_json_string(name_val->as_string());
        const std::string_view trimmed_name = trim_ascii_view(raw_name);
        if (trimmed_name.empty()) {
            return Result<std::vector<std::string>>::failure(
                ErrorCode::CorruptJson,
                "Ollama /api/tags 'models' entry has an empty 'name'");
        }
        names.emplace_back(trimmed_name);
    }
    return Result<std::vector<std::string>>::success(std::move(names));
}

Result<std::string> select_ollama_model(
    const std::vector<std::string>& installed_models,
    std::string_view requested_model) {
    if (installed_models.empty()) {
        return Result<std::string>::failure(
            ErrorCode::InvalidArgument,
            "no Ollama models are installed in the local Ollama instance");
    }

    const std::string_view trimmed = trim_ascii_view(requested_model);
    if (trimmed.empty()) {
        if (installed_models.size() == 1U) {
            return Result<std::string>::success(installed_models.front());
        }
        return Result<std::string>::failure(
            ErrorCode::InvalidArgument,
            "multiple Ollama models are installed; specify --local-model "
            "<name>. Available models: " +
                join_model_names(installed_models));
    }

    for (const std::string& candidate : installed_models) {
        if (candidate == trimmed) {
            return Result<std::string>::success(candidate);
        }
    }

    const std::string requested_lower = to_lower_ascii(trimmed);
    std::vector<std::string> ci_matches;
    for (const std::string& candidate : installed_models) {
        if (to_lower_ascii(candidate) == requested_lower) {
            ci_matches.push_back(candidate);
        }
    }

    if (ci_matches.size() == 1U) {
        return Result<std::string>::success(std::move(ci_matches.front()));
    }
    if (ci_matches.size() > 1U) {
        return Result<std::string>::failure(
            ErrorCode::InvalidArgument,
            "requested Ollama model '" + std::string(trimmed) +
                "' is ambiguous (case-insensitive matches: " +
                join_model_names(ci_matches) + ")");
    }

    return Result<std::string>::failure(
        ErrorCode::InvalidArgument,
        "requested Ollama model '" + std::string(trimmed) +
            "' was not found. Available models: " +
            join_model_names(installed_models));
}

std::string build_ollama_chat_request(std::string_view model,
                                      const LlmRequest& request,
                                      const OllamaChatOptions& options) {
    boost::json::object root;
    root["model"] = to_json_sv(model);
    root["stream"] = false;
    if (!options.keep_alive.empty()) {
        root["keep_alive"] = options.keep_alive;
    }

    boost::json::array messages;
    if (options.fold_system_into_user) {
        std::string combined;
        if (!request.system_prompt.empty() && !request.user_prompt.empty()) {
            combined.reserve(request.system_prompt.size() +
                             kFoldedPromptSeparator.size() +
                             request.user_prompt.size());
            combined.append(request.system_prompt);
            combined.append(kFoldedPromptSeparator);
            combined.append(request.user_prompt);
        } else if (!request.system_prompt.empty()) {
            combined = request.system_prompt;
        } else {
            combined = request.user_prompt;
        }

        boost::json::object user_msg;
        user_msg["role"] = "user";
        user_msg["content"] = std::move(combined);
        messages.push_back(std::move(user_msg));
    } else {
        if (!request.system_prompt.empty()) {
            boost::json::object sys_msg;
            sys_msg["role"] = "system";
            sys_msg["content"] = request.system_prompt;
            messages.push_back(std::move(sys_msg));
        }
        boost::json::object user_msg;
        user_msg["role"] = "user";
        user_msg["content"] = request.user_prompt;
        messages.push_back(std::move(user_msg));
    }
    root["messages"] = std::move(messages);

    const int effective_num_ctx =
        options.num_ctx > 0 ? options.num_ctx : kDefaultOllamaNumCtx;
    const int effective_num_predict =
        options.num_predict > 0
            ? options.num_predict
            : (request.max_output_tokens > 0 ? request.max_output_tokens
                                             : kDefaultOllamaNumPredict);

    boost::json::object chat_opts;
    chat_opts["temperature"] = options.temperature;
    chat_opts["num_ctx"] = effective_num_ctx;
    chat_opts["num_predict"] = effective_num_predict;
    root["options"] = std::move(chat_opts);

    return boost::json::serialize(root);
}

Result<LlmResponse> parse_ollama_chat_response(std::string_view body,
                                               int http_status) {
    if (http_status < kHttpOkMin || http_status > kHttpOkMax) {
        return Result<LlmResponse>::failure(
            ErrorCode::HttpError,
            format_http_error("/api/chat", http_status, body),
            http_status);
    }

    boost::system::error_code ec;
    const boost::json::value parsed =
        boost::json::parse(to_json_sv(body), ec);
    if (ec || !parsed.is_object()) {
        return Result<LlmResponse>::failure(
            ErrorCode::CorruptJson,
            "invalid JSON in Ollama /api/chat response");
    }

    const boost::json::object& root = parsed.as_object();
    const std::string err_field = extract_json_error_field(root);
    if (!err_field.empty()) {
        return Result<LlmResponse>::failure(
            ErrorCode::HttpError,
            "Ollama /api/chat error: " + err_field,
            http_status);
    }

    const boost::json::value* const msg_val = root.if_contains("message");
    if (msg_val == nullptr || !msg_val->is_object()) {
        return Result<LlmResponse>::failure(
            ErrorCode::CorruptJson,
            "Ollama /api/chat response is missing a 'message' object");
    }

    const boost::json::object& msg_obj = msg_val->as_object();
    const boost::json::value* const content_val = msg_obj.if_contains("content");
    if (content_val == nullptr || !content_val->is_string()) {
        return Result<LlmResponse>::failure(
            ErrorCode::CorruptJson,
            "Ollama /api/chat response is missing a string 'message.content'");
    }

    LlmResponse out;
    out.text = from_json_string(content_val->as_string());

    const boost::json::value* const done_val = root.if_contains("done");
    if (done_val != nullptr && (!done_val->is_bool() || !done_val->as_bool())) {
        return Result<LlmResponse>::failure(
            ErrorCode::CorruptJson,
            "Ollama /api/chat response indicates incomplete generation ('done' "
            "is not true)");
    }

    const boost::json::value* const done_reason_val =
        root.if_contains("done_reason");
    if (done_reason_val != nullptr && done_reason_val->is_string() &&
        !done_reason_val->as_string().empty()) {
        out.finish_reason = from_json_string(done_reason_val->as_string());
    } else if (done_val != nullptr && done_val->is_bool() &&
               done_val->as_bool()) {
        out.finish_reason = std::string(kDefaultDoneReason);
    }

    out.prompt_tokens = extract_non_negative_int64(root, "prompt_eval_count");
    out.output_tokens = extract_non_negative_int64(root, "eval_count");
    out.thought_tokens = 0;
    out.content_blocked = false;
    return Result<LlmResponse>::success(std::move(out));
}

}  // namespace spot_checker
