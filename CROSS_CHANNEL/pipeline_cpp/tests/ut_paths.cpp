// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Unit tests for src/apps/paths.{h,cpp}: UTF-8 project-root discovery across
// checkout and staged release layouts (including Japanese directory names),
// CLI option parsing, CreateProcessW UTF-16 command-line building, and
// child process exit-code propagation.
#include "apps/paths.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;
namespace apps = crc::apps;

namespace {

constexpr int kNestedEmptyLevels = 8;
constexpr int kExpectedNonZeroExitCode = 7;
constexpr unsigned char kInvalidUtf8LeadByte = 0xFF;

class ScopedTempDir {
public:
    explicit ScopedTempDir(const char* prefix) {
        static std::atomic<unsigned int> seq{0};
        path_ = fs::temp_directory_path() /
                fs::u8path(std::string(prefix) + "_" + std::to_string(++seq));
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

class LocalFreeGuard {
public:
    explicit LocalFreeGuard(void* ptr) noexcept : ptr_(ptr) {}
    LocalFreeGuard(const LocalFreeGuard&) = delete;
    LocalFreeGuard& operator=(const LocalFreeGuard&) = delete;

    ~LocalFreeGuard() {
        if (ptr_ != nullptr) {
            ::LocalFree(ptr_);
        }
    }

private:
    void* ptr_;
};

// Pads `base` with `kNestedEmptyLevels` empty ancestor directories so the
// bounded ancestor walk cannot escape into any outer directory above `%TEMP%`.
fs::path CreateNestedEmptyPad(const fs::path& base) {
    fs::path cur = base;
    for (int level = 1; level <= kNestedEmptyLevels; ++level) {
        cur /= "pad_" + std::to_string(level);
    }
    fs::create_directories(cur);
    return cur;
}

void WriteDummyBuildPy(const fs::path& dir) {
    std::ofstream out(dir / "build.py", std::ios::binary);
    out << "# dummy build driver\n";
}

std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
        static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        throw std::runtime_error("WideCharToMultiByte failed");
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    const int written = ::WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
        static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    if (written != needed) {
        throw std::runtime_error("WideCharToMultiByte mismatch");
    }
    return out;
}

std::vector<std::string> SplitCommandLineUtf16ToUtf8(const std::wstring& cmd) {
    int argc = 0;
    wchar_t** argv = ::CommandLineToArgvW(cmd.c_str(), &argc);
    const LocalFreeGuard guard(argv);
    if (argv == nullptr) {
        throw std::runtime_error("CommandLineToArgvW returned null");
    }
    std::vector<std::string> tokens;
    tokens.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        tokens.push_back(WideToUtf8(argv[i]));
    }
    return tokens;
}

std::string SystemCmdExeUtf8() {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT n = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        throw std::runtime_error("GetSystemDirectoryW failed");
    }
    return (fs::path(sys_dir) / L"cmd.exe").u8string();
}

}  // namespace

TEST(Paths, FindProjectDirResolvesCheckoutReleaseLegacyAndEmptyLayouts) {
    const ScopedTempDir temp("vn_ut_paths_layouts");
    const fs::path base = CreateNestedEmptyPad(temp.path());

    // 1. Release zip layout (bin + game, no script_output).
    const fs::path release_root = base / "release_root";
    fs::create_directories(release_root / "bin");
    fs::create_directories(release_root / "game");
    ASSERT_FALSE(fs::exists(release_root / "script_output"));
    EXPECT_EQ(fs::u8path(apps::find_project_dir_from(release_root / "bin")), release_root);

    // 2. Checkout root (pipeline_cpp + build.py) wins over nested build/install/{bin,game}.
    const fs::path checkout = base / "checkout_root";
    fs::create_directories(checkout / "pipeline_cpp");
    WriteDummyBuildPy(checkout);
    const fs::path staged_bin = checkout / "build" / "install" / "bin";
    fs::create_directories(staged_bin);
    fs::create_directories(checkout / "build" / "install" / "game");
    EXPECT_EQ(fs::u8path(apps::find_project_dir_from(staged_bin)), checkout);

    // 3. Legacy staged layout (bin + script_output, no game).
    const fs::path legacy_root = base / "legacy_root";
    fs::create_directories(legacy_root / "bin");
    fs::create_directories(legacy_root / "script_output");
    ASSERT_FALSE(fs::exists(legacy_root / "game"));
    EXPECT_EQ(fs::u8path(apps::find_project_dir_from(legacy_root / "bin")), legacy_root);

    // 4. Unrelated deep directory and empty path return empty.
    EXPECT_TRUE(apps::find_project_dir_from(base).empty());
    EXPECT_TRUE(apps::find_project_dir_from(fs::path{}).empty());
}

TEST(Paths, FindProjectDirPreservesUtf8JapaneseRoots) {
    const ScopedTempDir temp("vn_ut_paths_jp");
    const fs::path base = CreateNestedEmptyPad(temp.path());

    const fs::path checkout = base / fs::u8path("日本語_チェックアウト");
    fs::create_directories(checkout / "pipeline_cpp");
    WriteDummyBuildPy(checkout);
    const fs::path staged_bin = checkout / "build" / "install" / "bin";
    fs::create_directories(staged_bin);
    fs::create_directories(checkout / "build" / "install" / "game");

    const std::string found_checkout = apps::find_project_dir_from(staged_bin);
    EXPECT_EQ(found_checkout, checkout.u8string());
    EXPECT_EQ(fs::u8path(found_checkout), checkout);

    const fs::path release = base / fs::u8path("日本語_リリース");
    fs::create_directories(release / "bin");
    fs::create_directories(release / "game");

    const std::string found_release = apps::find_project_dir_from(release / "bin");
    EXPECT_EQ(found_release, release.u8string());
    EXPECT_EQ(fs::u8path(found_release), release);
}

TEST(Paths, ParseCommandLineHandlesHelpErrorsAsciiAndUtf8Paths) {
    std::string project;
    std::string game;
    apps::po::options_description desc("test_cli");
    desc.add(apps::common_options(project, game));

    {
        apps::po::variables_map vm;
        const char* argv[] = {"test_cli", "--help"};
        const auto rc = apps::parse_command_line(
            static_cast<int>(std::size(argv)), const_cast<char**>(argv), desc, vm);
        ASSERT_TRUE(rc.has_value());
        EXPECT_EQ(*rc, apps::kExitHelp);
    }

    {
        apps::po::variables_map vm;
        const char* argv[] = {"test_cli", "--dir", "X:\\vn_project"};
        const auto rc = apps::parse_command_line(
            static_cast<int>(std::size(argv)), const_cast<char**>(argv), desc, vm);
        ASSERT_TRUE(rc.has_value());
        EXPECT_EQ(*rc, apps::kExitError);
    }

    {
        apps::po::variables_map vm;
        const char* argv[] = {
            "test_cli", "--dir", "X:\\vn_project", "--game-dir", "Y:\\vn_game", "stray_token"};
        const auto rc = apps::parse_command_line(
            static_cast<int>(std::size(argv)), const_cast<char**>(argv), desc, vm);
        ASSERT_TRUE(rc.has_value());
        EXPECT_EQ(*rc, apps::kExitError);
    }

    {
        apps::po::variables_map vm;
        const char* argv[] = {
            "test_cli",
            "--dir",
            "X:\\日本語_プロジェクト\\CROSS_CHANNEL",
            "--game-dir",
            "Y:\\ゲーム\\CROSS†CHANNEL",
        };
        const auto rc = apps::parse_command_line(
            static_cast<int>(std::size(argv)), const_cast<char**>(argv), desc, vm);
        EXPECT_FALSE(rc.has_value());
        EXPECT_EQ(project, "X:\\日本語_プロジェクト\\CROSS_CHANNEL");
        EXPECT_EQ(game, "Y:\\ゲーム\\CROSS†CHANNEL");
    }
}

TEST(Paths, BuildCommandLineUtf16RoundTripsThroughCommandLineToArgvW) {
    const std::string exe_path = "X:\\日本語 フォルダ\\bin\\01_extract.exe";
    const std::vector<std::string> args = {
        "--dir",
        "X:\\日本語 プロジェクト\\CROSS CHANNEL\\",
        "--game-dir",
        "Y:\\Games\\CROSS†CHANNEL\\\\",
        "plain_no_spaces\\",
        "",
        "say \"hello\" world",
        "trailing_backslash_before_quote\\\"end",
        "double_backslash_before_quote\\\\\"end",
    };

    const std::wstring cmd = apps::build_command_line_utf16(exe_path, args);
    const std::vector<std::string> parsed = SplitCommandLineUtf16ToUtf8(cmd);

    ASSERT_EQ(parsed.size(), args.size() + 1u);
    EXPECT_EQ(parsed[0], exe_path);
    for (std::size_t i = 0; i < args.size(); ++i) {
        EXPECT_EQ(parsed[i + 1u], args[i]) << "arg index " << i;
    }

    // Argv[0] trailing backslash must not be doubled.
    const std::string exe_with_slash = "X:\\Tools\\";
    const std::vector<std::string> slash_args = {"--game-dir", "Y:\\My Game\\"};
    const std::wstring slash_cmd = apps::build_command_line_utf16(exe_with_slash, slash_args);
    EXPECT_EQ(slash_cmd.rfind(L"\"X:\\Tools\\\"", 0), 0u);
    const std::vector<std::string> parsed_slash = SplitCommandLineUtf16ToUtf8(slash_cmd);
    ASSERT_EQ(parsed_slash.size(), 3u);
    EXPECT_EQ(parsed_slash[0], exe_with_slash);
    EXPECT_EQ(parsed_slash[1], "--game-dir");
    EXPECT_EQ(parsed_slash[2], "Y:\\My Game\\");
}

TEST(Paths, BuildCommandLineUtf16RejectsInvalidExePathAndBadUtf8) {
    EXPECT_THROW((void)apps::build_command_line_utf16("", {}), std::invalid_argument);
    EXPECT_THROW((void)apps::build_command_line_utf16("X:\\bad\"exe.exe", {}),
                 std::invalid_argument);

    const char invalid_utf8[] = {static_cast<char>(kInvalidUtf8LeadByte), '\0'};
    EXPECT_THROW(
        (void)apps::build_command_line_utf16("X:\\valid.exe", {std::string(invalid_utf8)}),
        std::runtime_error);
}

TEST(Paths, RunProcessUtf8PropagatesZeroNonZeroExitCodesAndThrowsOnMissingExe) {
    const std::string cmd_exe = SystemCmdExeUtf8();
    EXPECT_EQ(apps::run_process_utf8(cmd_exe, {"/c", "exit", "0"}), 0);
    EXPECT_EQ(apps::run_process_utf8(cmd_exe, {"/c", "exit", "7"}), kExpectedNonZeroExitCode);

    const ScopedTempDir temp("vn_ut_paths_missing_exe");
    const std::string missing = (temp.path() / "does_not_exist.exe").u8string();
    EXPECT_THROW((void)apps::run_process_utf8(missing, {}), std::runtime_error);
}
