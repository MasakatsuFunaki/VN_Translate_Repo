// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once

#include "common/status.h"
#include "ports/file_store.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace spot_checker {

inline constexpr std::uint16_t kDefaultOllamaPort = 11434;

enum class OllamaLaunchMode {
    RemoteUrl,
    ManagedProcess,
};

// Returns stable snake_case identifier ("remote_url" or "managed_process").
std::string_view to_string(OllamaLaunchMode mode) noexcept;

struct ResolvedOllamaSpec {
    OllamaLaunchMode mode = OllamaLaunchMode::ManagedProcess;

    // Populated when `mode == RemoteUrl` (e.g. host="127.0.0.1", port=11434,
    // base_url="http://127.0.0.1:11434", without trailing slash).
    // Empty / 0 when `mode == ManagedProcess` (ephemeral loopback port is
    // assigned at runtime by `OllamaClient::create`).
    std::string host;
    std::uint16_t port = 0;
    std::string base_url;

    // Populated when `mode == ManagedProcess`. Empty when `mode == RemoteUrl`.
    std::filesystem::path ollama_exe;

    // Populated when `mode == ManagedProcess` and a models directory was
    // discovered; may be empty for a standalone `ollama.exe` without a sibling
    // `models/` directory.
    std::filesystem::path models_dir;

    // Non-empty when `raw_target` pointed directly at an Ollama manifest file
    // under `.../manifests/<registry>/<namespace>/<model>/<tag>`.
    // Standard Ollama library prefixes (`registry.ollama.ai/library/`) are
    // stripped to `<model>:<tag>`, and `registry.ollama.ai/<ns>/` is stripped
    // to `<ns>/<model>:<tag>`; custom registries (e.g. `hf.co`) are preserved
    // as `<registry>/<namespace>/<model>:<tag>`.
    std::string pinned_model;
};

struct OllamaPathResolverOptions {
    // Working directory searched first for relative paths. When empty, falls
    // back to `std::filesystem::current_path()`.
    std::filesystem::path cwd;

    // Optional repository root searched when a relative path does not exist
    // under `cwd`.
    std::filesystem::path repo_root;

    // Optional semicolon-delimited PATH override used when locating
    // `ollama.exe` for a standalone `models/` directory or manifest file.
    // - `std::nullopt`: reads the process `PATH` environment variable.
    // - Empty string `""`: disables `PATH` fallback deterministically.
    std::optional<std::string> path_env_override;

    // Optional filesystem seam for deterministic in-memory unit tests.
    // When `nullptr`, probes the real filesystem via `DiskFileStore` and
    // normalizes paths via `resolve_cli_path`.
    const IFileStore* file_store = nullptr;
};

// Auto-detects and validates a local Ollama target specification from
// `raw_target` (absolute path, relative path resolved CWD-first with
// `repo_root` fallback, or `http://host[:port]` URL).
//
// Supported target forms:
//   (a) `http://host[:port]` URL (`RemoteUrl`; port defaults to 11434; rejects
//       non-HTTP schemes such as `https://`, malformed/out-of-range ports,
//       userinfo, query/fragment, or non-root paths with `InvalidArgument`).
//   (b) Portable bundle directory containing `ollama/ollama.exe` or
//       `ollama.exe` (attaching `<dir>/models` or sibling `../models` if
//       present) -> `ManagedProcess`.
//   (c) Ollama `models/` directory containing both `manifests/` and `blobs/`
//       subdirectories -> `ManagedProcess`, locating `ollama.exe` in
//       `../ollama/ollama.exe`, `../ollama.exe`, or `PATH`.
//   (d) Direct `ollama.exe` file -> `ManagedProcess` (attaching sibling
//       `models/` or `../models/` directory if present).
//   (e) Manifest file under `.../manifests/<registry>/<ns>/<model>/<tag>` ->
//       `ManagedProcess` with deduced `models_dir`, `pinned_model`, and
//       discovered `ollama.exe`.
//
// Error codes:
//   - `ErrorCode::InvalidArgument`: empty/whitespace target, malformed or
//     non-HTTP URL, raw `.gguf` file (explicitly unsupported — no auto-import),
//     or existing file/directory that does not match any supported layout.
//   - `ErrorCode::IoError`: target filesystem path does not exist, or a valid
//     `models/` directory / manifest file has no discoverable `ollama.exe`
//     nearby or on `PATH`.
Result<ResolvedOllamaSpec> resolve_local_llm_spec(
    std::string_view raw_target,
    const OllamaPathResolverOptions& options = {});

}  // namespace spot_checker
