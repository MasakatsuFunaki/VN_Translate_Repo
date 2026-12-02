// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once

#include "client/ollama_path_resolver.h"
#include "client/ollama_wire_codec.h"
#include "common/status.h"
#include "ports/clock_and_logger.h"
#include "ports/llm_transport.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace spot_checker {

inline constexpr int kDefaultOllamaReadTimeoutSec = 600;
inline constexpr int kDefaultOllamaStartupTimeoutMs = 20000;
inline constexpr int kDefaultOllamaPollIntervalMs = 150;

struct LocalHttpResponse {
    int status_code = 0;
    std::string body;
};

// Pure protocol seam for plain-HTTP localhost communication with Ollama.
// Default production implementation uses Boost.Beast/Asio privately inside
// `ollama_client.cpp`; tests can inject a deterministic stub via
// `OllamaClientOptions::http_client`.
class ILocalHttpClient {
public:
    virtual ~ILocalHttpClient();

    ILocalHttpClient(const ILocalHttpClient&) = delete;
    ILocalHttpClient& operator=(const ILocalHttpClient&) = delete;

    // Sends HTTP GET `http://<host>:<port><target>` with connect/read timeout
    // `timeout_sec`. Returns `ErrorCode::NetworkError` on socket, connect, or
    // timeout failure.
    virtual Result<LocalHttpResponse> get(std::string_view host,
                                          std::uint16_t port,
                                          std::string_view target,
                                          int timeout_sec) = 0;

    // Sends HTTP POST `http://<host>:<port><target>` with
    // `Content-Type: application/json` and payload `json_body`. Returns
    // `ErrorCode::NetworkError` on socket, connect, or timeout failure.
    virtual Result<LocalHttpResponse> post_json(std::string_view host,
                                                std::uint16_t port,
                                                std::string_view target,
                                                std::string_view json_body,
                                                int timeout_sec) = 0;

protected:
    ILocalHttpClient() = default;
    ILocalHttpClient(ILocalHttpClient&&) noexcept = default;
    ILocalHttpClient& operator=(ILocalHttpClient&&) noexcept = default;
};

struct OllamaClientOptions {
    ResolvedOllamaSpec spec;

    // Optional model override (`--local-model`). Takes precedence over
    // `spec.pinned_model` when non-empty; otherwise `spec.pinned_model` is
    // used; when both are empty, auto-selects when exactly one model is
    // installed.
    std::string requested_model;

    int read_timeout_sec = kDefaultOllamaReadTimeoutSec;
    int startup_timeout_ms = kDefaultOllamaStartupTimeoutMs;
    OllamaChatOptions chat_options;

    // Optional non-owning dependency seams. When `nullptr`, defaults to a
    // private Boost.Beast localhost HTTP client, `SystemClock`, and
    // `NullLogSink`.
    ILocalHttpClient* http_client = nullptr;
    IClock* clock = nullptr;
    ILogSink* log_sink = nullptr;
};

// PIMPL-insulated local Ollama `ILlmTransport` implementation.
// Zero Boost.Beast, Boost.Asio, Win32, or WinSock headers are exposed here.
//
// Lifecycle & RAII guarantees:
// - `create(options)`:
//   - For `OllamaLaunchMode::RemoteUrl`: validates `spec.host` and `spec.port`,
//     queries `GET /api/tags`, and resolves the active model via
//     `select_ollama_model`.
//   - For `OllamaLaunchMode::ManagedProcess`: allocates an ephemeral loopback
//     port (`127.0.0.1:<port>`), launches `ollama.exe serve` (`CREATE_NO_WINDOW`)
//     inside a Win32 Job Object (`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`) with an
//     isolated child environment (`OLLAMA_HOST`, optional `OLLAMA_MODELS`,
//     preserving default FP16 KV cache without setting `OLLAMA_KV_CACHE_TYPE`),
//     polls `GET /api/tags` up to `startup_timeout_ms` while failing fast if
//     the child exits early, and resolves the active model.
// - `~OllamaClient()`:
//   - For managed processes, issues a best-effort model unload (`keep_alive: 0`)
//     and closes the Win32 Job Object handle so `ollama.exe` and any GPU
//     runner subprocesses terminate immediately with zero leaked VRAM.
//
// Thread-safety: Thread-compatible (external synchronization required for
// concurrent `generate()` calls).
class OllamaClient final : public ILlmTransport {
public:
    static Result<OllamaClient> create(OllamaClientOptions options);

    ~OllamaClient() override;

    OllamaClient(OllamaClient&&) noexcept;
    OllamaClient& operator=(OllamaClient&&) noexcept;

    OllamaClient(const OllamaClient&) = delete;
    OllamaClient& operator=(const OllamaClient&) = delete;

    Result<LlmResponse> generate(const LlmRequest& request) override;

    const std::string& resolved_model() const noexcept;
    const std::string& endpoint_url() const noexcept;

private:
    struct Impl;
    explicit OllamaClient(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

}  // namespace spot_checker
