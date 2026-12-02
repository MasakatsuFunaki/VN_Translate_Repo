// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json.hpp>

#include "translate/glossary.h"
#include "vn/llm/llm_types.h"

namespace oretsuba::translate {

inline constexpr int kDefaultTimeoutSec = vn::llm::kDefaultReadTimeoutSeconds;
inline constexpr std::size_t kFallbackSubBatchSize = 20U;
inline constexpr const char* kDefaultThinkingLevel = vn::llm::kDefaultThinkingLevel.data();
inline constexpr std::int64_t kDefaultMaxOutputTokens = vn::llm::kMaxOutputTokensCeiling;

struct RateLimitError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct ApiError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct ZeroThoughtError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct GeminiUsage {
    std::int64_t input_tokens = 0;
    std::int64_t candidates_tokens = 0;
    std::int64_t thoughts_tokens = 0;
    std::int64_t output_tokens = 0;
    std::int64_t cache_read_input_tokens = 0;
    std::int64_t total_tokens = 0;
};

struct HttpResponse {
    unsigned status_code = 0;
    std::string body;
};

using HttpTransportFn = std::function<HttpResponse(
    std::string_view target,
    std::string_view request_body,
    int timeout_sec)>;

struct GeminiClientOptions {
    std::string api_key;
    std::string model = kDefaultModel;
    std::string project_dir;
    HttpTransportFn transport_override;
    int zero_thought_max_retries = vn::llm::kAutoZeroThoughtRetries;
    std::function<void(std::chrono::milliseconds)> sleep_fn;
};

// Exhaustive sum tag for a single batch/sub-slice call outcome.
enum class BatchStopKind {
    Completed,           // Contiguous 1..N translations parsed on normal STOP
    MaxTokensPartial,    // MAX_TOKENS truncated; contiguous prefix 1..K salvaged
    UnusableUnblocked,   // Non-refused count/numbering mismatch or thought spiral
    ContentBlocked,      // Confirmed safety/policy refusal (PROHIBITED_CONTENT/SAFETY)
    ZeroThoughtRefused,  // Top-level Strike-1 0-thought batch (never retry or cache)
};

// Unnumbered mid-window cached turn rendered inline as [READ-ONLY CONTEXT]
// immediately before 0-based `before_target_index` inside <lines_to_translate>.
struct InlineContextLine {
    std::size_t before_target_index = 0;
    std::string formatted_line;
};

struct BatchSliceRequest {
    std::vector<std::string> prompt_lines;
    std::vector<InlineContextLine> inline_context;
    std::vector<std::string> previous_context;
    std::vector<std::string> context_after;
    bool use_neutral_prompt = false;
    bool is_top_level = true;
};

struct BatchSliceOutcome {
    BatchStopKind kind = BatchStopKind::Completed;
    std::map<int, std::string> translations;
    std::string finish_reason;
};

// Contiguous scene turn inside one .sob script window: either an uncached
// target (`is_target = true`) or an already-cached inline turn (`is_target = false`).
struct WindowTurn {
    std::string prompt_line;
    std::string speaker_tag;
    std::string clean_jp;
    std::string resolved_en;
    bool is_target = true;
    bool blocked = false;
};

struct StrictParsedBatch {
    std::map<int, std::string> entries;
    int rejected = 0;
    std::string final_tail;
};

// Strategy interface for batch translation backends.
class ITranslationBackend {
public:
    virtual ~ITranslationBackend();

    virtual std::map<int, std::string> TranslateBatch(
        const std::vector<std::string>& prompt_lines,
        const std::vector<std::string>& previous_context,
        const std::vector<std::string>& context_after,
        bool use_neutral_prompt = false) = 0;

    virtual bool WasLastBatchZeroThoughtRefused() const noexcept { return false; }
    virtual bool WasLastBatchContentBlocked() const noexcept { return false; }

    virtual BatchSliceOutcome ExecuteSlice(const BatchSliceRequest& request);
};

// Thread-compatible HTTPS client for gemini-4-carbon over Boost.Beast + OpenSSL.
class GeminiClient final : public ITranslationBackend {
public:
    explicit GeminiClient(std::string api_key = {},
                          std::string model = kDefaultModel,
                          std::string project_dir = {});
    GeminiClient(std::string api_key,
                 std::string model,
                 std::string project_dir,
                 HttpTransportFn transport_override);
    explicit GeminiClient(GeminiClientOptions options);
    GeminiClient(const GeminiClient&) = delete;
    GeminiClient& operator=(const GeminiClient&) = delete;
    GeminiClient(GeminiClient&& other) noexcept;
    GeminiClient& operator=(GeminiClient&& other) noexcept;
    ~GeminiClient() override;

    std::map<int, std::string> TranslateBatch(
        const std::vector<std::string>& prompt_lines,
        const std::vector<std::string>& previous_context,
        const std::vector<std::string>& context_after,
        bool use_neutral_prompt = false) override;

    BatchSliceOutcome ExecuteSlice(const BatchSliceRequest& request) override;

    bool WasLastBatchZeroThoughtRefused() const noexcept override;
    bool WasLastBatchContentBlocked() const noexcept override;

    boost::json::value Messages(const boost::json::value& body,
                                int timeout_sec = kDefaultTimeoutSec);

    const std::string& Model() const;
    GeminiUsage LastUsage() const noexcept;
    GeminiUsage CumulativeUsage() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

boost::json::object BuildGenerateContentRequest(const boost::json::value& body);
boost::json::object ParseGenerateContentResponse(
    const boost::json::value& gemini_response,
    GeminiUsage* usage_out = nullptr);

std::string LoadGeminiApiKey(const std::string& project_dir = {});

std::string SanitizeAscii(std::string_view text);
std::string StripSpeakerTags(std::string_view text, std::string_view source_jp = {});
std::string EscapePromptNewlines(std::string_view text);
std::string FormatBilingualContextLine(std::string_view speaker_tag,
                                       std::string_view clean_jp,
                                       std::string_view clean_en);

std::string BuildUserPrompt(const std::vector<std::string>& batch_lines,
                            const std::vector<std::string>& previous_context,
                            const std::vector<std::string>& context_after = {});

std::string BuildUserPromptWithInlineContext(
    const std::vector<std::string>& batch_lines,
    const std::vector<InlineContextLine>& inline_context,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after = {});

std::map<int, std::string> ParseNumberedResponse(std::string_view response_text);
StrictParsedBatch ParseNumberedResponseStrict(std::string_view response_text,
                                              int expected);
BatchSliceOutcome ExtractUsableBatchTranslations(std::string_view response_text,
                                                 std::string_view finish_reason,
                                                 std::size_t requested);

std::map<int, std::string> TranslateWindowTwoTrack(
    ITranslationBackend& backend,
    std::vector<WindowTurn>& window,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after = {});

std::map<int, std::string> TranslateBatchWithFallback(
    ITranslationBackend& backend,
    const std::vector<std::string>& prompt_lines,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after = {});

}  // namespace oretsuba::translate
