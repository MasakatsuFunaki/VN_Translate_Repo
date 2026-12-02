// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "client/ollama_path_resolver.h"

#include "common/utf8_text.h"
#include "common/win32_cli_env.h"

#include <boost/asio/ip/address_v6.hpp>

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace spot_checker {
namespace {

namespace fs = std::filesystem;

constexpr std::uint32_t kMinTcpPort = 1;
constexpr std::uint32_t kMaxTcpPort = 65535;
constexpr unsigned char kMinPrintableAscii = 0x21U;
constexpr unsigned char kMaxPrintableAscii = 0x7EU;
constexpr std::size_t kMinUriSchemeLen = 2;
constexpr std::size_t kSchemeDelimiterLen = 3;  // "://"
constexpr std::size_t kMinQuotedLength = 2;
constexpr char kPathEnvDelimiter = ';';

constexpr std::string_view kSchemeDelimiter = "://";
constexpr std::string_view kHttpScheme = "http";
constexpr std::string_view kOllamaExeLower = "ollama.exe";
constexpr std::string_view kGgufExtLower = ".gguf";
constexpr std::string_view kManifestsDirLower = "manifests";
constexpr std::string_view kDefaultRegistryLower = "registry.ollama.ai";
constexpr std::string_view kDefaultLibraryNamespaceLower = "library";

struct CAllocGuard {
    explicit CAllocGuard(wchar_t* ptr) noexcept : raw(ptr) {}
    ~CAllocGuard() {
        if (raw != nullptr) {
            std::free(raw);
        }
    }

    CAllocGuard(const CAllocGuard&) = delete;
    CAllocGuard& operator=(const CAllocGuard&) = delete;

    wchar_t* raw = nullptr;
};

static std::string path_to_utf8(const fs::path& path) {
    return wide_to_utf8(path.wstring());
}

static fs::path path_from_utf8(std::string_view utf8) {
    return fs::path(utf8_to_wide(utf8));
}

static fs::path strip_trailing_separator(fs::path path) {
    path = path.lexically_normal();
    while (!path.empty() && path != path.root_path()) {
        const std::wstring filename = path.filename().wstring();
        if (!filename.empty() && filename != L".") {
            break;
        }
        const fs::path parent = path.parent_path();
        if (parent.empty() || parent == path) {
            break;
        }
        path = parent;
    }
    return path;
}

static bool has_distinct_parent(const fs::path& path) {
    if (path.empty()) {
        return false;
    }
    const fs::path parent = path.parent_path();
    return !parent.empty() && parent != path;
}

static bool is_regular_file(const IFileStore& store, const fs::path& path) {
    return !path.empty() && store.exists(path) && !store.is_directory(path);
}

static bool is_models_dir(const IFileStore& store, const fs::path& dir) {
    return store.is_directory(dir / "manifests") &&
           store.is_directory(dir / "blobs");
}

static bool is_ascii_alpha(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

static bool is_ascii_digit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

static bool is_valid_scheme(std::string_view scheme) noexcept {
    if (scheme.size() < kMinUriSchemeLen || !is_ascii_alpha(scheme.front())) {
        return false;
    }
    for (const char ch : scheme) {
        if (!is_ascii_alpha(ch) && !is_ascii_digit(ch) && ch != '+' &&
            ch != '-' && ch != '.') {
            return false;
        }
    }
    return true;
}

static bool is_valid_hostname(std::string_view host) noexcept {
    if (host.empty() || host.front() == '.' || host.back() == '.') {
        return false;
    }
    std::size_t label_start = 0;
    while (label_start <= host.size()) {
        const std::size_t dot = host.find('.', label_start);
        const std::string_view label =
            dot == std::string_view::npos
                ? host.substr(label_start)
                : host.substr(label_start, dot - label_start);
        if (label.empty() || label.front() == '-' || label.back() == '-') {
            return false;
        }
        for (const char ch : label) {
            if (!is_ascii_alpha(ch) && !is_ascii_digit(ch) && ch != '-' &&
                ch != '_') {
                return false;
            }
        }
        if (dot == std::string_view::npos) {
            break;
        }
        label_start = dot + 1U;
    }
    return true;
}

static bool is_valid_ipv6_literal(std::string_view host) noexcept {
    if (host.empty() || host.find('%') != std::string_view::npos) {
        return false;
    }
    boost::system::error_code ec;
    (void)boost::asio::ip::make_address_v6(std::string(host), ec);
    return !ec;
}

static Result<std::uint16_t> parse_port_number(std::string_view port_str) {
    if (port_str.empty()) {
        return Result<std::uint16_t>::failure(
            ErrorCode::InvalidArgument,
            "local LLM URL has an empty port after ':'");
    }
    for (const char ch : port_str) {
        if (!is_ascii_digit(ch)) {
            return Result<std::uint16_t>::failure(
                ErrorCode::InvalidArgument,
                "local LLM URL port is not numeric: '" +
                    std::string(port_str) + "'");
        }
    }

    std::uint32_t parsed = 0;
    const char* const begin = port_str.data();
    const char* const end = begin + port_str.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed);
    if (ec != std::errc{} || ptr != end || parsed < kMinTcpPort ||
        parsed > kMaxTcpPort) {
        return Result<std::uint16_t>::failure(
            ErrorCode::InvalidArgument,
            "local LLM URL port is out of valid range [1, 65535]: '" +
                std::string(port_str) + "'");
    }
    return Result<std::uint16_t>::success(static_cast<std::uint16_t>(parsed));
}

static Result<ResolvedOllamaSpec> parse_http_url(std::string_view url) {
    const std::size_t sep = url.find(kSchemeDelimiter);
    const std::string scheme = to_lower_ascii(url.substr(0, sep));
    if (scheme != kHttpScheme) {
        return Result<ResolvedOllamaSpec>::failure(
            ErrorCode::InvalidArgument,
            "unsupported local LLM URL scheme '" + scheme +
                "': only plain http://host[:port] is supported");
    }

    const std::string_view rest = url.substr(sep + kSchemeDelimiterLen);
    if (rest.empty()) {
        return Result<ResolvedOllamaSpec>::failure(
            ErrorCode::InvalidArgument,
            "local LLM URL is missing host: '" + std::string(url) + "'");
    }

    for (const char ch : rest) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < kMinPrintableAscii || byte > kMaxPrintableAscii) {
            return Result<ResolvedOllamaSpec>::failure(
                ErrorCode::InvalidArgument,
                "local LLM URL contains whitespace or control characters: '" +
                    std::string(url) + "'");
        }
    }

    const std::size_t suffix_pos = rest.find_first_of("/?#");
    const std::string_view authority =
        suffix_pos == std::string_view::npos ? rest : rest.substr(0, suffix_pos);
    if (suffix_pos != std::string_view::npos) {
        const std::string_view suffix = rest.substr(suffix_pos);
        if (suffix != "/") {
            return Result<ResolvedOllamaSpec>::failure(
                ErrorCode::InvalidArgument,
                "local LLM URL must not include a path, query, or fragment: '" +
                    std::string(url) + "'");
        }
    }

    if (authority.empty()) {
        return Result<ResolvedOllamaSpec>::failure(
            ErrorCode::InvalidArgument,
            "local LLM URL is missing host: '" + std::string(url) + "'");
    }
    if (authority.find('@') != std::string_view::npos) {
        return Result<ResolvedOllamaSpec>::failure(
            ErrorCode::InvalidArgument,
            "local LLM URL must not contain userinfo credentials: '" +
                std::string(url) + "'");
    }

    std::string host;
    std::uint16_t port = kDefaultOllamaPort;
    bool bracketed_ipv6 = false;

    if (authority.front() == '[') {
        const std::size_t close_bracket = authority.find(']');
        if (close_bracket == std::string_view::npos) {
            return Result<ResolvedOllamaSpec>::failure(
                ErrorCode::InvalidArgument,
                "local LLM URL has unclosed IPv6 bracket: '" +
                    std::string(url) + "'");
        }
        const std::string_view ipv6_host =
            authority.substr(1, close_bracket - 1);
        if (!is_valid_ipv6_literal(ipv6_host)) {
            return Result<ResolvedOllamaSpec>::failure(
                ErrorCode::InvalidArgument,
                "local LLM URL has invalid IPv6 host: '" + std::string(url) +
                    "'");
        }
        host.assign(ipv6_host);
        bracketed_ipv6 = true;

        const std::string_view after_bracket =
            authority.substr(close_bracket + 1);
        if (!after_bracket.empty()) {
            if (after_bracket.front() != ':') {
                return Result<ResolvedOllamaSpec>::failure(
                    ErrorCode::InvalidArgument,
                    "local LLM URL has unexpected characters after IPv6 host: '" +
                        std::string(url) + "'");
            }
            Result<std::uint16_t> parsed_port =
                parse_port_number(after_bracket.substr(1));
            if (!parsed_port.is_ok()) {
                return Result<ResolvedOllamaSpec>::failure(parsed_port.status());
            }
            port = parsed_port.value();
        }
    } else {
        const std::size_t first_colon = authority.find(':');
        if (first_colon == std::string_view::npos) {
            host.assign(authority);
        } else {
            if (authority.find(':', first_colon + 1) != std::string_view::npos) {
                return Result<ResolvedOllamaSpec>::failure(
                    ErrorCode::InvalidArgument,
                    "local LLM URL has invalid host/port syntax: '" +
                        std::string(url) + "'");
            }
            host.assign(authority.substr(0, first_colon));
            Result<std::uint16_t> parsed_port =
                parse_port_number(authority.substr(first_colon + 1));
            if (!parsed_port.is_ok()) {
                return Result<ResolvedOllamaSpec>::failure(parsed_port.status());
            }
            port = parsed_port.value();
        }
        if (!is_valid_hostname(host)) {
            return Result<ResolvedOllamaSpec>::failure(
                ErrorCode::InvalidArgument,
                "local LLM URL has invalid hostname: '" + std::string(url) +
                    "'");
        }
    }

    ResolvedOllamaSpec spec;
    spec.mode = OllamaLaunchMode::RemoteUrl;
    spec.host = host;
    spec.port = port;
    spec.base_url = std::string("http://") +
                    (bracketed_ipv6 ? ("[" + host + "]") : host) + ":" +
                    std::to_string(port);
    return Result<ResolvedOllamaSpec>::success(std::move(spec));
}

static std::string read_process_path_env() {
    wchar_t* raw_env = nullptr;
    std::size_t raw_len = 0;
    if (_wdupenv_s(&raw_env, &raw_len, L"PATH") != 0 || raw_env == nullptr) {
        return {};
    }
    const CAllocGuard guard(raw_env);
    return wide_to_utf8(raw_env);
}

static std::vector<fs::path> split_path_env_dirs(
    std::string_view path_env,
    const OllamaPathResolverOptions& options) {
    std::error_code ec;
    fs::path effective_cwd = options.cwd;
    if (effective_cwd.empty()) {
        effective_cwd = fs::current_path(ec);
        ec.clear();
    }

    std::vector<fs::path> dirs;
    std::size_t pos = 0;
    while (pos <= path_env.size()) {
        const std::size_t next = path_env.find(kPathEnvDelimiter, pos);
        const std::string_view raw_seg =
            next == std::string_view::npos
                ? path_env.substr(pos)
                : path_env.substr(pos, next - pos);
        std::string_view seg = trim_ascii_view(raw_seg);
        if (seg.size() >= kMinQuotedLength && seg.front() == '"' &&
            seg.back() == '"') {
            seg = trim_ascii_view(seg.substr(1, seg.size() - kMinQuotedLength));
        }
        if (!seg.empty()) {
            if (options.file_store == nullptr) {
                dirs.push_back(resolve_cli_path(seg, effective_cwd, {}));
            } else {
                const fs::path parsed = path_from_utf8(seg);
                const fs::path resolved =
                    (parsed.is_absolute() || effective_cwd.empty())
                        ? parsed
                        : (effective_cwd / parsed);
                dirs.push_back(strip_trailing_separator(resolved));
            }
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 1;
    }
    return dirs;
}

static fs::path resolve_target_path(std::string_view trimmed,
                                    const OllamaPathResolverOptions& options,
                                    const IFileStore& store) {
    if (options.file_store == nullptr) {
        return resolve_cli_path(trimmed, options.cwd, options.repo_root);
    }

    const fs::path parsed = path_from_utf8(trimmed);
    if (parsed.is_absolute()) {
        return strip_trailing_separator(parsed);
    }

    std::error_code ec;
    fs::path effective_cwd = options.cwd;
    if (effective_cwd.empty()) {
        effective_cwd = fs::current_path(ec);
        ec.clear();
    }

    const fs::path cwd_candidate = strip_trailing_separator(
        effective_cwd.empty() ? parsed : (effective_cwd / parsed));
    if (store.exists(cwd_candidate)) {
        return cwd_candidate;
    }

    if (!options.repo_root.empty()) {
        const fs::path repo_candidate =
            strip_trailing_separator(options.repo_root / parsed);
        if (store.exists(repo_candidate)) {
            return repo_candidate;
        }
    }

    return cwd_candidate;
}

static fs::path find_ollama_exe_near(const IFileStore& store,
                                     const fs::path& models_dir,
                                     const std::vector<fs::path>& path_dirs) {
    if (has_distinct_parent(models_dir)) {
        const fs::path bundle_root = models_dir.parent_path();
        const fs::path nested =
            strip_trailing_separator(bundle_root / "ollama" / "ollama.exe");
        if (is_regular_file(store, nested)) {
            return nested;
        }
        const fs::path flat =
            strip_trailing_separator(bundle_root / "ollama.exe");
        if (is_regular_file(store, flat)) {
            return flat;
        }
    }

    for (const fs::path& dir : path_dirs) {
        const fs::path candidate =
            strip_trailing_separator(dir / "ollama.exe");
        if (is_regular_file(store, candidate)) {
            return candidate;
        }
    }
    return {};
}

static fs::path find_sibling_models_dir(const IFileStore& store,
                                        const fs::path& exe_dir) {
    if (exe_dir.empty()) {
        return {};
    }
    const fs::path direct = strip_trailing_separator(exe_dir / "models");
    if (store.is_directory(direct)) {
        return direct;
    }
    if (has_distinct_parent(exe_dir)) {
        const fs::path parent_models =
            strip_trailing_separator(exe_dir.parent_path() / "models");
        if (store.is_directory(parent_models)) {
            return parent_models;
        }
    }
    return {};
}

static bool is_valid_manifest_segment(std::string_view seg) noexcept {
    return !seg.empty() && seg != "." && seg != "..";
}

static bool try_extract_manifest_info(const fs::path& manifest_path,
                                      fs::path& out_models_dir,
                                      std::string& out_pinned_model) {
    if (!has_distinct_parent(manifest_path)) {
        return false;
    }
    const fs::path model_dir = manifest_path.parent_path();
    if (!has_distinct_parent(model_dir)) {
        return false;
    }
    const fs::path ns_dir = model_dir.parent_path();
    if (!has_distinct_parent(ns_dir)) {
        return false;
    }
    const fs::path reg_dir = ns_dir.parent_path();
    if (!has_distinct_parent(reg_dir)) {
        return false;
    }
    const fs::path manifests_dir = reg_dir.parent_path();
    if (!has_distinct_parent(manifests_dir)) {
        return false;
    }

    const std::string manifests_name =
        to_lower_ascii(path_to_utf8(manifests_dir.filename()));
    if (manifests_name != kManifestsDirLower) {
        return false;
    }

    const std::string tag = path_to_utf8(manifest_path.filename());
    const std::string model = path_to_utf8(model_dir.filename());
    const std::string ns = path_to_utf8(ns_dir.filename());
    const std::string registry = path_to_utf8(reg_dir.filename());
    if (!is_valid_manifest_segment(tag) || !is_valid_manifest_segment(model) ||
        !is_valid_manifest_segment(ns) ||
        !is_valid_manifest_segment(registry)) {
        return false;
    }

    out_models_dir = strip_trailing_separator(manifests_dir.parent_path());
    const std::string reg_lower = to_lower_ascii(registry);
    const std::string ns_lower = to_lower_ascii(ns);
    if (reg_lower == kDefaultRegistryLower) {
        if (ns_lower == kDefaultLibraryNamespaceLower) {
            out_pinned_model = model + ":" + tag;
        } else {
            out_pinned_model = ns + "/" + model + ":" + tag;
        }
    } else {
        out_pinned_model = registry + "/" + ns + "/" + model + ":" + tag;
    }
    return true;
}

}  // namespace

std::string_view to_string(OllamaLaunchMode mode) noexcept {
    switch (mode) {
    case OllamaLaunchMode::RemoteUrl: return "remote_url";
    case OllamaLaunchMode::ManagedProcess: return "managed_process";
    }
    return "unknown";
}

Result<ResolvedOllamaSpec> resolve_local_llm_spec(
    std::string_view raw_target,
    const OllamaPathResolverOptions& options) {
    const std::string_view trimmed = trim_ascii_view(raw_target);
    if (trimmed.empty()) {
        return Result<ResolvedOllamaSpec>::failure(
            ErrorCode::InvalidArgument,
            "local LLM target path or URL must not be empty");
    }

    const std::size_t scheme_sep = trimmed.find(kSchemeDelimiter);
    if (scheme_sep != std::string_view::npos &&
        is_valid_scheme(trimmed.substr(0, scheme_sep))) {
        return parse_http_url(trimmed);
    }

    DiskFileStore default_store;
    const IFileStore& store =
        options.file_store != nullptr ? *options.file_store : default_store;

    const fs::path target_path = resolve_target_path(trimmed, options, store);
    const std::string target_utf8 = path_to_utf8(target_path);

    const std::string ext_lower =
        to_lower_ascii(path_to_utf8(target_path.extension()));
    if (ext_lower == kGgufExtLower && !store.is_directory(target_path)) {
        return Result<ResolvedOllamaSpec>::failure(
            ErrorCode::InvalidArgument,
            "raw .gguf files are not supported directly (automatic 'ollama "
            "create' import is disabled): '" +
                target_utf8 +
                "'; pass an Ollama bundle directory, models/ directory, "
                "ollama.exe, manifest file, or http://host:port URL");
    }

    if (!store.exists(target_path)) {
        return Result<ResolvedOllamaSpec>::failure(
            ErrorCode::IoError,
            "local LLM path does not exist: " + target_utf8);
    }

    const std::string path_env = options.path_env_override.has_value()
                                     ? *options.path_env_override
                                     : read_process_path_env();
    const std::vector<fs::path> path_dirs =
        split_path_env_dirs(path_env, options);

    if (store.is_directory(target_path)) {
        const fs::path nested_exe =
            strip_trailing_separator(target_path / "ollama" / "ollama.exe");
        if (is_regular_file(store, nested_exe)) {
            ResolvedOllamaSpec spec;
            spec.mode = OllamaLaunchMode::ManagedProcess;
            spec.ollama_exe = nested_exe;
            const fs::path models =
                strip_trailing_separator(target_path / "models");
            if (store.is_directory(models)) {
                spec.models_dir = models;
            }
            return Result<ResolvedOllamaSpec>::success(std::move(spec));
        }

        const fs::path direct_exe =
            strip_trailing_separator(target_path / "ollama.exe");
        if (is_regular_file(store, direct_exe)) {
            ResolvedOllamaSpec spec;
            spec.mode = OllamaLaunchMode::ManagedProcess;
            spec.ollama_exe = direct_exe;
            spec.models_dir = find_sibling_models_dir(store, target_path);
            return Result<ResolvedOllamaSpec>::success(std::move(spec));
        }

        if (is_models_dir(store, target_path)) {
            const fs::path exe =
                find_ollama_exe_near(store, target_path, path_dirs);
            if (exe.empty()) {
                return Result<ResolvedOllamaSpec>::failure(
                    ErrorCode::IoError,
                    "found Ollama models directory '" + target_utf8 +
                        "' but could not locate ollama.exe in sibling "
                        "directories or PATH");
            }
            ResolvedOllamaSpec spec;
            spec.mode = OllamaLaunchMode::ManagedProcess;
            spec.ollama_exe = exe;
            spec.models_dir = target_path;
            return Result<ResolvedOllamaSpec>::success(std::move(spec));
        }

        return Result<ResolvedOllamaSpec>::failure(
            ErrorCode::InvalidArgument,
            "directory '" + target_utf8 +
                "' is neither an Ollama bundle (containing ollama/ollama.exe "
                "or ollama.exe) nor an Ollama models directory (containing "
                "manifests/ and blobs/)");
    }

    const std::string filename_lower =
        to_lower_ascii(path_to_utf8(target_path.filename()));
    if (filename_lower == kOllamaExeLower) {
        ResolvedOllamaSpec spec;
        spec.mode = OllamaLaunchMode::ManagedProcess;
        spec.ollama_exe = target_path;
        spec.models_dir =
            find_sibling_models_dir(store, target_path.parent_path());
        return Result<ResolvedOllamaSpec>::success(std::move(spec));
    }

    fs::path models_dir;
    std::string pinned_model;
    if (try_extract_manifest_info(target_path, models_dir, pinned_model)) {
        if (!is_models_dir(store, models_dir)) {
            return Result<ResolvedOllamaSpec>::failure(
                ErrorCode::InvalidArgument,
                "Ollama manifest '" + target_utf8 +
                    "' is not inside a valid Ollama models directory (missing "
                    "manifests/ or blobs/ under '" +
                    path_to_utf8(models_dir) + "')");
        }
        const fs::path exe = find_ollama_exe_near(store, models_dir, path_dirs);
        if (exe.empty()) {
            return Result<ResolvedOllamaSpec>::failure(
                ErrorCode::IoError,
                "resolved Ollama manifest '" + target_utf8 + "' (model '" +
                    pinned_model + "') under '" + path_to_utf8(models_dir) +
                    "' but could not locate ollama.exe in sibling directories "
                    "or PATH");
        }
        ResolvedOllamaSpec spec;
        spec.mode = OllamaLaunchMode::ManagedProcess;
        spec.ollama_exe = exe;
        spec.models_dir = std::move(models_dir);
        spec.pinned_model = std::move(pinned_model);
        return Result<ResolvedOllamaSpec>::success(std::move(spec));
    }

    return Result<ResolvedOllamaSpec>::failure(
        ErrorCode::InvalidArgument,
        "unsupported local LLM file '" + target_utf8 +
            "': expected ollama.exe or a manifest file under "
            ".../models/manifests/<registry>/<namespace>/<model>/<tag>");
}

}  // namespace spot_checker
