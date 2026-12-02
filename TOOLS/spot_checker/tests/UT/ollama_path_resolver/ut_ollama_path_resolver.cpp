// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "client/ollama_path_resolver.h"

#include "common/status.h"
#include "common/utf8_text.h"
#include "common/win32_cli_env.h"
#include "ports/file_store.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace spot_checker {
namespace {

constexpr std::uint16_t kMinValidPort = 1U;
constexpr std::uint16_t kMaxValidPort = 65535U;
constexpr std::uint16_t kCustomPort = 18434U;
constexpr std::uint16_t kUnusedPort = 0U;

static std::string normalize_slash_key(const std::filesystem::path& path) {
    std::string out = wide_to_utf8(path.lexically_normal().wstring());
    std::replace(out.begin(), out.end(), '\\', '/');
    while (out.size() > 1U && out.back() == '/') {
        if (out.size() == 3U && out[1] == ':') {
            break;
        }
        out.pop_back();
    }
    return out;
}

static bool has_trailing_non_root_separator(const std::filesystem::path& path) {
    const std::wstring raw = path.wstring();
    if (raw.empty() || path == path.root_path()) {
        return false;
    }
    const wchar_t tail = raw.back();
    return tail == L'/' || tail == L'\\';
}

class TempDir {
public:
    explicit TempDir(std::string_view prefix) {
        static std::atomic<std::uint64_t> counter{1U};
        const std::uint64_t seq =
            counter.fetch_add(1U, std::memory_order_relaxed);
        const auto tick = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::random_device rd;
        const auto nonce = static_cast<std::uint64_t>(rd());

        std::ostringstream name;
        name << prefix << "_" << tick << "_" << nonce << "_" << seq;
        const std::filesystem::path raw_root =
            std::filesystem::temp_directory_path() / name.str();
        std::filesystem::create_directories(raw_root);
        std::error_code ec;
        const std::filesystem::path canon =
            std::filesystem::weakly_canonical(raw_root, ec);
        root_ = ec ? raw_root.lexically_normal() : canon;
    }

    ~TempDir() noexcept {
        if (root_.empty()) {
            return;
        }
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& path() const noexcept { return root_; }

    std::filesystem::path make_dir(const std::filesystem::path& rel) const {
        const std::filesystem::path full = (root_ / rel).lexically_normal();
        std::filesystem::create_directories(full);
        return full;
    }

    std::filesystem::path touch_file(const std::filesystem::path& rel,
                                     std::string_view body = {}) const {
        const std::filesystem::path full = (root_ / rel).lexically_normal();
        if (full.has_parent_path()) {
            std::filesystem::create_directories(full.parent_path());
        }
        std::ofstream out(full, std::ios::binary | std::ios::trunc);
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        out.flush();
        return full;
    }

private:
    std::filesystem::path root_;
};

class InMemoryFileStore final : public IFileStore {
public:
    void add_dir(const std::filesystem::path& path) {
        std::filesystem::path cur = path.lexically_normal();
        while (!cur.empty() && normalize_slash_key(cur) != ".") {
            const std::string key = normalize_slash_key(cur);
            if (!dirs_.insert(key).second) {
                break;
            }
            const std::filesystem::path parent = cur.parent_path();
            if (parent == cur) {
                break;
            }
            cur = parent;
        }
    }

    void add_file(const std::filesystem::path& path, std::string content = {}) {
        if (path.has_parent_path()) {
            add_dir(path.parent_path());
        }
        files_[normalize_slash_key(path)] = std::move(content);
    }

    bool exists(const std::filesystem::path& path) const override {
        const std::string key = normalize_slash_key(path);
        return files_.find(key) != files_.end() ||
               dirs_.find(key) != dirs_.end();
    }

    bool is_directory(const std::filesystem::path& path) const override {
        return dirs_.find(normalize_slash_key(path)) != dirs_.end();
    }

    std::vector<std::filesystem::path> list_regular_files(
        const std::filesystem::path& dir) const override {
        const std::string dir_key = normalize_slash_key(dir);
        std::vector<std::pair<std::string, std::filesystem::path>> matched;
        for (const auto& [file_key, unused_body] : files_) {
            (void)unused_body;
            const std::filesystem::path p(utf8_to_wide(file_key));
            if (normalize_slash_key(p.parent_path()) == dir_key) {
                matched.emplace_back(wide_to_utf8(p.filename().wstring()), p);
            }
        }
        std::sort(matched.begin(), matched.end(),
                  [](const auto& lhs, const auto& rhs) {
                      return lhs.first < rhs.first;
                  });
        std::vector<std::filesystem::path> out;
        out.reserve(matched.size());
        for (auto& item : matched) {
            out.push_back(std::move(item.second));
        }
        return out;
    }

    Result<std::string> read_text(
        const std::filesystem::path& path) const override {
        const auto it = files_.find(normalize_slash_key(path));
        if (it == files_.end()) {
            return Result<std::string>::failure(ErrorCode::IoError,
                                                "file not found");
        }
        return Result<std::string>::success(it->second);
    }

    Status write_text_atomic(const std::filesystem::path& path,
                             std::string_view content) override {
        add_file(path, std::string(content));
        return Status::ok();
    }

    Status remove_file(const std::filesystem::path& path) override {
        if (path.empty()) {
            return Status::error(ErrorCode::InvalidArgument, "empty path");
        }
        const std::string key = normalize_slash_key(path);
        if (dirs_.find(key) != dirs_.end()) {
            return Status::error(ErrorCode::IoError, "cannot remove directory");
        }
        files_.erase(key);
        return Status::ok();
    }

private:
    std::map<std::string, std::string> files_;
    std::set<std::string> dirs_;
};

TEST(OllamaPathResolver,
     ResolvesCliPathsAcrossEmptyRelativeBackslashRepoRootDriveRootAndUtf8) {
    TempDir sandbox("ut_resolve_cli_path");
    const std::filesystem::path cwd = sandbox.make_dir("work");
    const std::filesystem::path repo = sandbox.make_dir("repo");

    const std::filesystem::path cwd_shared = sandbox.make_dir("work/shared/dir");
    sandbox.make_dir("repo/shared/dir");
    const std::filesystem::path repo_only =
        sandbox.make_dir("repo/tools/local_llm");
    const std::filesystem::path utf8_dir =
        sandbox.make_dir(std::filesystem::path(utf8_to_wide("repo/日本語/間隔")));

    EXPECT_TRUE(resolve_cli_path("", cwd, repo).empty());
    EXPECT_TRUE(resolve_cli_path("  \t\r\n ", cwd, repo).empty());

    // Relative path present in both CWD and repo_root resolves against CWD first.
    const std::filesystem::path shared_resolved =
        resolve_cli_path("shared/dir", cwd, repo);
    EXPECT_EQ(shared_resolved, cwd_shared);
    EXPECT_FALSE(has_trailing_non_root_separator(shared_resolved));

    // Relative path absent in CWD falls back to repo_root (with Windows backslashes,
    // dot-dot segments, surrounding whitespace, and trailing backslashes stripped).
    const std::filesystem::path repo_fallback =
        resolve_cli_path("  tools\\..\\tools\\local_llm\\\\  ", cwd, repo);
    EXPECT_EQ(repo_fallback, repo_only);
    EXPECT_FALSE(has_trailing_non_root_separator(repo_fallback));

    // Relative path absent from both resolves normalized under CWD AND strips
    // trailing directory separators on non-existent targets.
    const std::filesystem::path missing_fwd =
        resolve_cli_path("missing/sub/", cwd, repo);
    EXPECT_EQ(missing_fwd, (cwd / "missing" / "sub").lexically_normal());
    EXPECT_FALSE(has_trailing_non_root_separator(missing_fwd));

    const std::filesystem::path missing_back =
        resolve_cli_path("missing\\sub\\\\", cwd, repo);
    EXPECT_EQ(missing_back, (cwd / "missing" / "sub").lexically_normal());
    EXPECT_FALSE(has_trailing_non_root_separator(missing_back));

    // Empty `cwd` falls back to `std::filesystem::current_path()`.
    std::error_code ec;
    const std::filesystem::path canon_cur =
        std::filesystem::weakly_canonical(std::filesystem::current_path(), ec);
    const std::filesystem::path expected_default_cwd =
        ((ec ? std::filesystem::current_path() : canon_cur) /
         "nonexistent_cli_path_probe_xyz")
            .lexically_normal();
    const std::filesystem::path default_cwd_resolved =
        resolve_cli_path("nonexistent_cli_path_probe_xyz/", {}, {});
    EXPECT_EQ(default_cwd_resolved, expected_default_cwd);
    EXPECT_FALSE(has_trailing_non_root_separator(default_cwd_resolved));

    // Windows drive root (`C:\` / `D:\`) preserves its root directory separator
    // and never collapses into a drive-relative `C:` path.
    const std::filesystem::path drive_root = sandbox.path().root_path();
    if (!drive_root.empty()) {
        const std::filesystem::path root_resolved =
            resolve_cli_path(wide_to_utf8(drive_root.wstring()), cwd, repo);
        EXPECT_TRUE(root_resolved.has_root_directory())
            << wide_to_utf8(root_resolved.wstring());
        EXPECT_EQ(root_resolved, drive_root);
    }

    // Absolute UTF-8 path trims whitespace and strips trailing separators.
    const std::string abs_with_trailing =
        "  " + wide_to_utf8(utf8_dir.wstring()) + "\\/  ";
    const std::filesystem::path abs_resolved =
        resolve_cli_path(abs_with_trailing, cwd, repo);
    EXPECT_EQ(abs_resolved, utf8_dir);
    EXPECT_FALSE(has_trailing_non_root_separator(abs_resolved));
}

TEST(OllamaPathResolver, ParsesValidHttpUrlsAndRejectsMalformedOverflowOrNonHttpUrls) {
    struct ValidUrlCase {
        const char* label;
        std::string_view raw;
        std::string_view expected_host;
        std::uint16_t expected_port;
        std::string_view expected_base_url;
    };
    constexpr ValidUrlCase kValidCases[] = {
        {"explicit_loopback_default_port",
         "http://127.0.0.1:11434",
         "127.0.0.1",
         kDefaultOllamaPort,
         "http://127.0.0.1:11434"},
        {"omitted_port_uses_default_11434",
         "http://127.0.0.1",
         "127.0.0.1",
         kDefaultOllamaPort,
         "http://127.0.0.1:11434"},
        {"trimmed_min_port_and_root_slash",
         "  http://localhost:1/  ",
         "localhost",
         kMinValidPort,
         "http://localhost:1"},
        {"max_uint16_port_65535",
         "http://127.0.0.1:65535",
         "127.0.0.1",
         kMaxValidPort,
         "http://127.0.0.1:65535"},
        {"custom_port",
         "http://localhost:18434",
         "localhost",
         kCustomPort,
         "http://localhost:18434"},
    };

    OllamaPathResolverOptions opts;
    opts.path_env_override = "";
    for (const auto& tc : kValidCases) {
        SCOPED_TRACE(tc.label);
        const Result<ResolvedOllamaSpec> res =
            resolve_local_llm_spec(tc.raw, opts);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        const ResolvedOllamaSpec& spec = res.value();
        EXPECT_EQ(spec.mode, OllamaLaunchMode::RemoteUrl);
        EXPECT_EQ(spec.host, tc.expected_host);
        EXPECT_EQ(spec.port, tc.expected_port);
        EXPECT_EQ(spec.base_url, tc.expected_base_url);
        EXPECT_TRUE(spec.ollama_exe.empty());
        EXPECT_TRUE(spec.models_dir.empty());
        EXPECT_TRUE(spec.pinned_model.empty());
    }

    struct InvalidUrlCase {
        const char* label;
        std::string_view raw;
    };
    constexpr InvalidUrlCase kInvalidCases[] = {
        {"https_scheme_rejected", "https://127.0.0.1:11434"},
        {"ftp_scheme_rejected", "ftp://127.0.0.1:11434"},
        {"missing_host", "http://"},
        {"empty_host_with_port", "http://:11434"},
        {"port_zero_boundary", "http://127.0.0.1:0"},
        {"port_overflow_65536_boundary", "http://127.0.0.1:65536"},
        {"port_uint16_wraparound_76970", "http://127.0.0.1:76970"},
        {"port_uint64_overflow", "http://127.0.0.1:99999999999999999999"},
        {"negative_port", "http://127.0.0.1:-1"},
        {"signed_plus_port", "http://127.0.0.1:+11434"},
        {"trailing_alpha_after_port", "http://127.0.0.1:11434abc"},
        {"non_numeric_port", "http://127.0.0.1:abc"},
        {"empty_port_after_colon", "http://127.0.0.1:"},
        {"userinfo_rejected", "http://user:pass@127.0.0.1:11434"},
        {"non_root_path_rejected", "http://127.0.0.1:11434/api/tags"},
        {"double_slash_path_rejected", "http://127.0.0.1:11434//"},
        {"dots_only_hostname_rejected", "http://...:11434"},
        {"leading_hyphen_hostname_rejected", "http://-bad:11434"},
        {"trailing_hyphen_hostname_rejected", "http://bad-:11434"},
        {"consecutive_dots_hostname_rejected", "http://bad..host:11434"},
        {"invalid_ipv6_colon_rejected", "http://[:]:11434"},
        {"unclosed_ipv6_bracket_rejected", "http://[::1:11434"},
        {"query_rejected", "http://127.0.0.1:11434?x=1"},
        {"fragment_rejected", "http://127.0.0.1:11434#frag"},
        {"whitespace_in_host", "http://bad host:11434"},
    };

    for (const auto& tc : kInvalidCases) {
        SCOPED_TRACE(tc.label);
        const Result<ResolvedOllamaSpec> res =
            resolve_local_llm_spec(tc.raw, opts);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), ErrorCode::InvalidArgument);
    }
}

TEST(OllamaPathResolver, AutoDetectsBundleModelsDirExeAndManifestsAcrossRelativeAndAbsolutePaths) {
    TempDir sandbox("ut_ollama_layouts");
    const std::filesystem::path cwd = sandbox.make_dir("work");
    const std::filesystem::path repo = sandbox.make_dir("repo");

    // Layout 1: Portable bundle under repo_root (`ollama/ollama.exe` + `models/`).
    const std::filesystem::path bundle =
        sandbox.make_dir("repo/tools/local_llm");
    const std::filesystem::path bundle_exe =
        sandbox.touch_file("repo/tools/local_llm/ollama/ollama.exe");
    const std::filesystem::path bundle_models =
        sandbox.make_dir("repo/tools/local_llm/models");
    sandbox.make_dir("repo/tools/local_llm/models/blobs");
    const std::filesystem::path std_manifest = sandbox.touch_file(
        "repo/tools/local_llm/models/manifests/registry.ollama.ai/library/"
        "llama3.1/8b",
        "{}");
    const std::filesystem::path ns_manifest = sandbox.touch_file(
        "repo/tools/local_llm/models/manifests/registry.ollama.ai/huihui_ai/"
        "qwen3/8b-v2",
        "{}");
    const std::filesystem::path hf_manifest = sandbox.touch_file(
        "repo/tools/local_llm/models/manifests/hf.co/mradermacher/"
        "Shisa-v2-Mistral-Nemo-12B-Abliterated-i1-GGUF/Q4_K_M",
        "{}");

    // Layout 2: Flat bundle under CWD (`ollama.exe` + `models/`).
    sandbox.make_dir("work/flat_ollama");
    const std::filesystem::path flat_exe =
        sandbox.touch_file("work/flat_ollama/ollama.exe");
    const std::filesystem::path flat_models =
        sandbox.make_dir("work/flat_ollama/models");
    sandbox.make_dir("work/flat_ollama/models/manifests");
    sandbox.make_dir("work/flat_ollama/models/blobs");

    // Layout 3: Standalone `ollama.exe` with no models directory.
    const std::filesystem::path solo_dir = sandbox.make_dir("solo");
    const std::filesystem::path solo_exe =
        sandbox.touch_file("solo/ollama.exe");

    // Layout 4: Standalone `models/` dir discovered via `path_env_override`.
    const std::filesystem::path detached_models =
        sandbox.make_dir("detached/models");
    sandbox.make_dir("detached/models/manifests");
    sandbox.make_dir("detached/models/blobs");
    const std::filesystem::path detached_manifest = sandbox.touch_file(
        "detached/models/manifests/hf.co/org/model/q4", "{}");
    const std::filesystem::path path_empty = sandbox.make_dir("path_empty");
    const std::filesystem::path path_bin = sandbox.make_dir("path_bin");
    const std::filesystem::path path_exe =
        sandbox.touch_file("path_bin/ollama.exe");

    OllamaPathResolverOptions opts;
    opts.cwd = cwd;
    opts.repo_root = repo;
    opts.path_env_override = "";

    // 1. Portable bundle via relative forward-slash AND Windows-backslash repo_root fallback.
    for (std::string_view rel_arg :
         {std::string_view("tools/local_llm"),
          std::string_view("tools\\local_llm\\")}) {
        SCOPED_TRACE(rel_arg);
        const Result<ResolvedOllamaSpec> res =
            resolve_local_llm_spec(rel_arg, opts);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        EXPECT_EQ(res.value().mode, OllamaLaunchMode::ManagedProcess);
        EXPECT_EQ(res.value().port, kUnusedPort);
        EXPECT_TRUE(res.value().host.empty());
        EXPECT_TRUE(res.value().base_url.empty());
        EXPECT_EQ(res.value().ollama_exe, bundle_exe);
        EXPECT_EQ(res.value().models_dir, bundle_models);
        EXPECT_TRUE(res.value().pinned_model.empty());
    }

    // 2. Portable bundle via absolute path with trailing backslash.
    {
        const Result<ResolvedOllamaSpec> res =
            resolve_local_llm_spec(wide_to_utf8(bundle.wstring()) + "\\", opts);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        EXPECT_EQ(res.value().ollama_exe, bundle_exe);
        EXPECT_EQ(res.value().models_dir, bundle_models);
    }

    // 3. Flat bundle via relative CWD path + nested `ollama/` subdir with sibling `../models`.
    {
        const Result<ResolvedOllamaSpec> flat_res =
            resolve_local_llm_spec("flat_ollama", opts);
        ASSERT_TRUE(flat_res.is_ok()) << flat_res.error_message();
        EXPECT_EQ(flat_res.value().ollama_exe, flat_exe);
        EXPECT_EQ(flat_res.value().models_dir, flat_models);

        const Result<ResolvedOllamaSpec> bin_dir_res = resolve_local_llm_spec(
            wide_to_utf8((bundle / "ollama").wstring()), opts);
        ASSERT_TRUE(bin_dir_res.is_ok()) << bin_dir_res.error_message();
        EXPECT_EQ(bin_dir_res.value().ollama_exe, bundle_exe);
        EXPECT_EQ(bin_dir_res.value().models_dir, bundle_models);
    }

    // 4. `models/` directory locating sibling `../ollama/ollama.exe` and `../ollama.exe`.
    {
        const Result<ResolvedOllamaSpec> nested_res = resolve_local_llm_spec(
            wide_to_utf8(bundle_models.wstring()), opts);
        ASSERT_TRUE(nested_res.is_ok()) << nested_res.error_message();
        EXPECT_EQ(nested_res.value().ollama_exe, bundle_exe);
        EXPECT_EQ(nested_res.value().models_dir, bundle_models);

        const Result<ResolvedOllamaSpec> flat_models_res =
            resolve_local_llm_spec(wide_to_utf8(flat_models.wstring()), opts);
        ASSERT_TRUE(flat_models_res.is_ok()) << flat_models.wstring();
        EXPECT_EQ(flat_models_res.value().ollama_exe, flat_exe);
        EXPECT_EQ(flat_models_res.value().models_dir, flat_models);
    }

    // 5. Direct `ollama.exe`: sibling `../models`, sibling `./models`, and standalone without models.
    {
        const Result<ResolvedOllamaSpec> exe_parent = resolve_local_llm_spec(
            wide_to_utf8(bundle_exe.wstring()), opts);
        ASSERT_TRUE(exe_parent.is_ok()) << exe_parent.error_message();
        EXPECT_EQ(exe_parent.value().ollama_exe, bundle_exe);
        EXPECT_EQ(exe_parent.value().models_dir, bundle_models);

        const Result<ResolvedOllamaSpec> exe_same = resolve_local_llm_spec(
            wide_to_utf8(flat_exe.wstring()), opts);
        ASSERT_TRUE(exe_same.is_ok()) << exe_same.error_message();
        EXPECT_EQ(exe_same.value().ollama_exe, flat_exe);
        EXPECT_EQ(exe_same.value().models_dir, flat_models);

        const Result<ResolvedOllamaSpec> exe_solo = resolve_local_llm_spec(
            wide_to_utf8(solo_exe.wstring()), opts);
        ASSERT_TRUE(exe_solo.is_ok()) << exe_solo.error_message();
        EXPECT_EQ(exe_solo.value().ollama_exe, solo_exe);
        EXPECT_TRUE(exe_solo.value().models_dir.empty());

        const Result<ResolvedOllamaSpec> dir_solo = resolve_local_llm_spec(
            wide_to_utf8(solo_dir.wstring()), opts);
        ASSERT_TRUE(dir_solo.is_ok()) << dir_solo.error_message();
        EXPECT_EQ(dir_solo.value().ollama_exe, solo_exe);
        EXPECT_TRUE(dir_solo.value().models_dir.empty());
    }

    // 6. Manifest files: standard library prefix stripped, custom namespace stripped,
    //    and custom `hf.co` registry preserved verbatim.
    struct ManifestCase {
        const char* label;
        std::filesystem::path manifest_path;
        std::string_view expected_model;
    };
    const ManifestCase kManifestCases[] = {
        {"standard_library_prefix_stripped", std_manifest, "llama3.1:8b"},
        {"ollama_custom_namespace_prefix_stripped",
         ns_manifest,
         "huihui_ai/qwen3:8b-v2"},
        {"hf_registry_preserved",
         hf_manifest,
         "hf.co/mradermacher/Shisa-v2-Mistral-Nemo-12B-Abliterated-i1-GGUF:Q4_K_M"},
    };
    for (const auto& mc : kManifestCases) {
        SCOPED_TRACE(mc.label);
        const Result<ResolvedOllamaSpec> res = resolve_local_llm_spec(
            wide_to_utf8(mc.manifest_path.wstring()), opts);
        ASSERT_TRUE(res.is_ok()) << res.error_message();
        EXPECT_EQ(res.value().mode, OllamaLaunchMode::ManagedProcess);
        EXPECT_EQ(res.value().ollama_exe, bundle_exe);
        EXPECT_EQ(res.value().models_dir, bundle_models);
        EXPECT_EQ(res.value().pinned_model, mc.expected_model);
    }

    // 7. Standalone `models/` dir and manifest require discoverable `ollama.exe`:
    //    fail with IoError when PATH is empty, succeed when `path_env_override` points to it
    //    (including empty `;;` segments and trailing backslash).
    {
        const Result<ResolvedOllamaSpec> no_exe_models = resolve_local_llm_spec(
            wide_to_utf8(detached_models.wstring()), opts);
        ASSERT_FALSE(no_exe_models.is_ok());
        EXPECT_EQ(no_exe_models.error_code(), ErrorCode::IoError);

        const Result<ResolvedOllamaSpec> no_exe_manifest =
            resolve_local_llm_spec(wide_to_utf8(detached_manifest.wstring()),
                                   opts);
        ASSERT_FALSE(no_exe_manifest.is_ok());
        EXPECT_EQ(no_exe_manifest.error_code(), ErrorCode::IoError);

        OllamaPathResolverOptions path_opts = opts;
        path_opts.path_env_override =
            ";;" + wide_to_utf8(path_empty.wstring()) + ";" +
            wide_to_utf8(path_bin.wstring()) + "\\;";
        const Result<ResolvedOllamaSpec> via_path = resolve_local_llm_spec(
            wide_to_utf8(detached_models.wstring()), path_opts);
        ASSERT_TRUE(via_path.is_ok()) << via_path.error_message();
        EXPECT_TRUE(via_path.value().ollama_exe.is_absolute());
        EXPECT_EQ(via_path.value().ollama_exe, path_exe);
        EXPECT_EQ(via_path.value().models_dir, detached_models);

        // Relative PATH segment resolves against `opts.cwd` to an absolute executable path.
        OllamaPathResolverOptions rel_path_opts = opts;
        rel_path_opts.cwd = sandbox.path();
        rel_path_opts.path_env_override = "path_empty;path_bin";
        const Result<ResolvedOllamaSpec> via_rel_path = resolve_local_llm_spec(
            wide_to_utf8(detached_models.wstring()), rel_path_opts);
        ASSERT_TRUE(via_rel_path.is_ok()) << via_rel_path.error_message();
        EXPECT_TRUE(via_rel_path.value().ollama_exe.is_absolute());
        EXPECT_EQ(via_rel_path.value().ollama_exe, path_exe);
    }
}

TEST(OllamaPathResolver,
     RejectsEmptyMissingNonOllamaDirShallowManifestBlobAndRawGgufWithExactErrorCodes) {
    TempDir sandbox("ut_ollama_errors");
    const std::filesystem::path non_ollama_dir =
        sandbox.make_dir("plain_folder");
    sandbox.touch_file("plain_folder/readme.txt", "not ollama");
    const std::filesystem::path manifests_only =
        sandbox.make_dir("partial_manifests");
    sandbox.make_dir("partial_manifests/manifests");
    const std::filesystem::path blobs_only = sandbox.make_dir("partial_blobs");
    sandbox.make_dir("partial_blobs/blobs");
    const std::filesystem::path lower_gguf =
        sandbox.touch_file("weights/shisa.gguf", "GGUF");
    const std::filesystem::path upper_gguf =
        sandbox.touch_file("weights/SHISA.GGUF", "GGUF");
    const std::filesystem::path unrelated_file =
        sandbox.touch_file("notes.txt", "hello");

    // Bundle with shallow/malformed manifest files and a raw blob file.
    sandbox.touch_file("bundle/ollama/ollama.exe");
    sandbox.make_dir("bundle/models/blobs");
    const std::filesystem::path shallow_manifest_1 =
        sandbox.touch_file("bundle/models/manifests/README", "text");
    const std::filesystem::path shallow_manifest_2 = sandbox.touch_file(
        "bundle/models/manifests/hf.co/missing_model_and_tag", "{}");
    const std::filesystem::path raw_blob_file =
        sandbox.touch_file("bundle/models/blobs/sha256-deadbeef", "blob");

    // Manifest file whose enclosing `models/` directory is missing `blobs/`.
    sandbox.touch_file("broken_bundle/ollama/ollama.exe");
    const std::filesystem::path manifest_without_blobs = sandbox.touch_file(
        "broken_bundle/models/manifests/hf.co/org/model/q4", "{}");

    // Windows drive path with double forward slash (`C://...`) must be treated as a
    // filesystem path (`IoError` when missing), never as a 1-letter URL scheme!
    std::string drive_double_slash_missing;
    const std::filesystem::path root_prefix = sandbox.path().root_name();
    if (!root_prefix.empty()) {
        drive_double_slash_missing =
            wide_to_utf8(root_prefix.wstring()) +
            "//nonexistent_drive_double_slash_ollama_ut_99182";
    }

    OllamaPathResolverOptions opts;
    opts.cwd = sandbox.path();
    opts.path_env_override = "";

    struct RejectCase {
        const char* label;
        std::string target;
        ErrorCode expected_code;
        bool expect_gguf_hint;
    };
    const RejectCase kRejectCases[] = {
        {"empty_target", "", ErrorCode::InvalidArgument, false},
        {"whitespace_only_target", "   \t\r\n ", ErrorCode::InvalidArgument, false},
        {"missing_relative_path", "does_not_exist_dir", ErrorCode::IoError, false},
        {"missing_absolute_path",
         wide_to_utf8((sandbox.path() / "missing_abs").wstring()),
         ErrorCode::IoError,
         false},
        {"non_ollama_directory",
         wide_to_utf8(non_ollama_dir.wstring()),
         ErrorCode::InvalidArgument,
         false},
        {"manifests_without_blobs",
         wide_to_utf8(manifests_only.wstring()),
         ErrorCode::InvalidArgument,
         false},
        {"blobs_without_manifests",
         wide_to_utf8(blobs_only.wstring()),
         ErrorCode::InvalidArgument,
         false},
        {"shallow_manifest_single_segment",
         wide_to_utf8(shallow_manifest_1.wstring()),
         ErrorCode::InvalidArgument,
         false},
        {"shallow_manifest_two_segments",
         wide_to_utf8(shallow_manifest_2.wstring()),
         ErrorCode::InvalidArgument,
         false},
        {"manifest_missing_sibling_blobs_dir",
         wide_to_utf8(manifest_without_blobs.wstring()),
         ErrorCode::InvalidArgument,
         false},
        {"raw_blob_file_not_manifest",
         wide_to_utf8(raw_blob_file.wstring()),
         ErrorCode::InvalidArgument,
         false},
        {"raw_gguf_lowercase",
         wide_to_utf8(lower_gguf.wstring()),
         ErrorCode::InvalidArgument,
         true},
        {"raw_gguf_uppercase",
         wide_to_utf8(upper_gguf.wstring()),
         ErrorCode::InvalidArgument,
         true},
        {"unrelated_regular_file",
         wide_to_utf8(unrelated_file.wstring()),
         ErrorCode::InvalidArgument,
         false},
    };

    for (const auto& tc : kRejectCases) {
        SCOPED_TRACE(tc.label);
        const Result<ResolvedOllamaSpec> res =
            resolve_local_llm_spec(tc.target, opts);
        ASSERT_FALSE(res.is_ok());
        EXPECT_EQ(res.error_code(), tc.expected_code) << res.error_message();
        if (tc.expect_gguf_hint) {
            EXPECT_NE(to_lower_ascii(res.error_message()).find("gguf"),
                      std::string::npos)
                << res.error_message();
        }
    }

    if (!drive_double_slash_missing.empty()) {
        const Result<ResolvedOllamaSpec> drive_res =
            resolve_local_llm_spec(drive_double_slash_missing, opts);
        ASSERT_FALSE(drive_res.is_ok());
        EXPECT_EQ(drive_res.error_code(), ErrorCode::IoError)
            << drive_res.error_message();
    }
}

TEST(OllamaPathResolver,
     ResolvesPortableBundleAndManifestUsingInMemoryFileStoreAcrossPosixAndWindowsPaths) {
    // 1. Virtual POSIX layout (`hf.co` manifest).
    {
        InMemoryFileStore store;
        store.add_file("/virtual/repo/tools/local_llm/ollama/ollama.exe");
        store.add_dir("/virtual/repo/tools/local_llm/models/blobs");
        store.add_file(
            "/virtual/repo/tools/local_llm/models/manifests/hf.co/org/demo/Q4_K_M",
            "{}");

        OllamaPathResolverOptions opts;
        opts.cwd = "/virtual/work";
        opts.repo_root = "/virtual/repo";
        opts.path_env_override = "";
        opts.file_store = &store;

        const Result<ResolvedOllamaSpec> bundle_res =
            resolve_local_llm_spec("tools/local_llm", opts);
        ASSERT_TRUE(bundle_res.is_ok()) << bundle_res.error_message();
        EXPECT_EQ(bundle_res.value().mode, OllamaLaunchMode::ManagedProcess);
        EXPECT_EQ(normalize_slash_key(bundle_res.value().ollama_exe),
                  "/virtual/repo/tools/local_llm/ollama/ollama.exe");
        EXPECT_EQ(normalize_slash_key(bundle_res.value().models_dir),
                  "/virtual/repo/tools/local_llm/models");
        EXPECT_TRUE(bundle_res.value().pinned_model.empty());

        const Result<ResolvedOllamaSpec> manifest_res = resolve_local_llm_spec(
            "/virtual/repo/tools/local_llm/models/manifests/hf.co/org/demo/Q4_K_M",
            opts);
        ASSERT_TRUE(manifest_res.is_ok()) << manifest_res.error_message();
        EXPECT_EQ(normalize_slash_key(manifest_res.value().ollama_exe),
                  "/virtual/repo/tools/local_llm/ollama/ollama.exe");
        EXPECT_EQ(normalize_slash_key(manifest_res.value().models_dir),
                  "/virtual/repo/tools/local_llm/models");
        EXPECT_EQ(manifest_res.value().pinned_model, "hf.co/org/demo:Q4_K_M");
    }

    // 2. Virtual Windows drive-letter + backslash layout (`registry.ollama.ai/library/`).
    {
        InMemoryFileStore win_store;
        win_store.add_file("Z:\\virtual\\repo\\tools\\local_llm\\ollama\\ollama.exe");
        win_store.add_dir("Z:\\virtual\\repo\\tools\\local_llm\\models\\blobs");
        win_store.add_file(
            "Z:\\virtual\\repo\\tools\\local_llm\\models\\manifests\\"
            "registry.ollama.ai\\library\\qwen2.5\\14b",
            "{}");

        OllamaPathResolverOptions win_opts;
        win_opts.cwd = "Z:\\virtual\\work";
        win_opts.repo_root = "Z:\\virtual\\repo";
        win_opts.path_env_override = "";
        win_opts.file_store = &win_store;

        const Result<ResolvedOllamaSpec> rel_res =
            resolve_local_llm_spec("tools\\local_llm\\", win_opts);
        ASSERT_TRUE(rel_res.is_ok()) << rel_res.error_message();
        EXPECT_EQ(normalize_slash_key(rel_res.value().ollama_exe),
                  "Z:/virtual/repo/tools/local_llm/ollama/ollama.exe");
        EXPECT_EQ(normalize_slash_key(rel_res.value().models_dir),
                  "Z:/virtual/repo/tools/local_llm/models");

        const Result<ResolvedOllamaSpec> lib_manifest_res =
            resolve_local_llm_spec(
                "Z:\\virtual\\repo\\tools\\local_llm\\models\\manifests\\"
                "registry.ollama.ai\\library\\qwen2.5\\14b",
                win_opts);
        ASSERT_TRUE(lib_manifest_res.is_ok())
            << lib_manifest_res.error_message();
        EXPECT_EQ(lib_manifest_res.value().pinned_model, "qwen2.5:14b");
    }
}

}  // namespace
}  // namespace spot_checker
