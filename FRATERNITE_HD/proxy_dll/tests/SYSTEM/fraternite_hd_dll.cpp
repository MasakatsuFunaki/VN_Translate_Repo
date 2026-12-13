// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// SYSTEM -- Hermetic out-of-process end-to-end test for FRATERNITE_HD winmm.dll.
//
// Exercises the built winmm.dll out-of-process inside a self-cleaning ScopedTempDir
// where CWD (<tmp>\launcher_cwd) != dll_dir (<tmp>\game_dir) != exe_dir:
//   1. Launch 1 (--simulate-yuris-dialogue): forwarded WinMM calls, first-launch
//      pac\cgsys.ypf auto-patching + .bak + 40-byte FRATAPLD sentinel, <dll_dir>
//      TSV load, GDI32!TextOutA IAT hook + 40 glyph substitutions (0x815C em-dash
//      + 0x8163 ellipsis), non-hung FraterniteOverlay creation, <dll_dir>-only
//      proxy_log.txt, and zero corpus_buf38.txt pollution.
//   2. Launch 2 (--simulate-yuris-dialogue immediate replay): verifies .applied
//      fast-path idempotency (zero redundant archive rewrites) and repeat hook/overlay.
//   3. Launch 3 (opt-in VN_FRAT_CAPTURE_CORPUS=1 under RAII env-var restoration):
//      verifies hex corpus capture into <dll_dir>\corpus_buf38.txt only.
//   4. Full 100% 507-record structural sweep of shipped FRATERNITE_HD/cgsys_patch.bin.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifndef PROXY_DLL_PATH
#define PROXY_DLL_PATH ""
#endif
#ifndef DRIVER_EXE_PATH
#define DRIVER_EXE_PATH ""
#endif
#ifndef FRAT_CGSYS_PATCH_BIN_PATH
#define FRAT_CGSYS_PATCH_BIN_PATH ""
#endif
#ifndef EXPECTED_BANNER
#define EXPECTED_BANNER ""
#endif

namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

constexpr DWORD       kDriverWaitTimeoutMs      = 30000u;
constexpr UINT        kTimeoutTerminateExitCode = 99u;
constexpr DWORD       kSentinelExitCode         = 0xDEADBEEFu;
constexpr std::size_t kBackslashEscapeFactor    = 2u;

class ScopedHandle {
public:
    explicit ScopedHandle(HANDLE h) noexcept : handle_(h) {}
    ~ScopedHandle() {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    HANDLE get() const noexcept { return handle_; }

private:
    HANDLE handle_ = nullptr;
};

class ScopedTempDir {
public:
    ScopedTempDir() {
        static std::atomic<unsigned> seq{0u};
        const std::string dir_name =
            "frat_proxy_st_" + std::to_string(GetCurrentProcessId()) + "_" +
            std::to_string(++seq);
        path_ = fs::temp_directory_path() / fs::u8path(dir_name);
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

// Saves any pre-existing process environment variable and restores it on exit.
class ScopedEnvVar {
public:
    explicit ScopedEnvVar(const wchar_t* name) : name_(name) {
        const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0u);
        if (needed > 0u) {
            prev_value_.resize(needed);
            const DWORD got = GetEnvironmentVariableW(name, prev_value_.data(), needed);
            if (got > 0u && got < needed) {
                prev_value_.resize(got);
                had_prev_ = true;
            } else if (needed == 1u && GetLastError() == ERROR_SUCCESS) {
                prev_value_.clear();
                had_prev_ = true;
            }
        }
    }
    ~ScopedEnvVar() {
        SetEnvironmentVariableW(
            name_.c_str(), had_prev_ ? prev_value_.c_str() : nullptr);
    }
    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

private:
    std::wstring name_;
    std::wstring prev_value_;
    bool         had_prev_ = false;
};

std::uint32_t ReadU32Le(const Bytes& b, std::size_t off) {
    return static_cast<std::uint32_t>(b[off]) |
           (static_cast<std::uint32_t>(b[off + 1u]) << 8) |
           (static_cast<std::uint32_t>(b[off + 2u]) << 16) |
           (static_cast<std::uint32_t>(b[off + 3u]) << 24);
}

std::size_t CountOccurrences(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return 0u;
    }
    std::size_t count = 0u;
    std::size_t pos = 0u;
    while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

std::wstring QuoteWindowsCommandArgW(std::wstring_view arg) {
    std::wstring out;
    out.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            out.append(backslashes * kBackslashEscapeFactor + 1u, L'\\');
            out.push_back(L'"');
            backslashes = 0;
            continue;
        }
        out.append(backslashes, L'\\');
        out.push_back(ch);
        backslashes = 0;
    }
    out.append(backslashes * kBackslashEscapeFactor, L'\\');
    out.push_back(L'"');
    return out;
}

void WriteBinary(const fs::path& p, const Bytes& data) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    ASSERT_TRUE(static_cast<bool>(out));
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    ASSERT_TRUE(static_cast<bool>(out));
}

Bytes ReadBinary(const fs::path& p) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    if (!in) {
        return {};
    }
    const auto sz = in.tellg();
    if (sz <= 0) {
        return {};
    }
    in.seekg(0, std::ios::beg);
    Bytes buf(static_cast<std::size_t>(sz));
    if (!in.read(reinterpret_cast<char*>(buf.data()), sz)) {
        return {};
    }
    return buf;
}

std::string ReadText(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        return {};
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool RunDriverExeWithCwd(const fs::path& exe_path,
                         const fs::path& dll_path,
                         const fs::path& working_dir,
                         bool simulate_dialogue,
                         DWORD* out_exit_code) {
    const std::wstring exe_w = exe_path.wstring();
    const std::wstring dll_w = dll_path.wstring();
    const std::wstring cwd_w = working_dir.wstring();

    std::wstring cmd_line =
        QuoteWindowsCommandArgW(exe_w) + L" " + QuoteWindowsCommandArgW(dll_w);
    if (simulate_dialogue) {
        cmd_line += L" --simulate-yuris-dialogue";
    }
    std::vector<wchar_t> cmd_buf(cmd_line.begin(), cmd_line.end());
    cmd_buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe_w.c_str(), cmd_buf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, cwd_w.c_str(), &si, &pi)) {
        return false;
    }
    ScopedHandle process_handle(pi.hProcess);
    ScopedHandle thread_handle(pi.hThread);

    const DWORD wait_rc =
        WaitForSingleObject(process_handle.get(), kDriverWaitTimeoutMs);
    if (wait_rc != WAIT_OBJECT_0) {
        TerminateProcess(process_handle.get(), kTimeoutTerminateExitCode);
        return false;
    }
    return GetExitCodeProcess(process_handle.get(), out_exit_code) != FALSE;
}

}  // namespace

TEST(ProxyDllSystem, EndToEndDialogueOverlayWinmmForwardingMenuAutoPatchAndReplayIdempotency) {
    ASSERT_STRNE(PROXY_DLL_PATH, "") << "PROXY_DLL_PATH must be set at build time";
    ASSERT_STRNE(DRIVER_EXE_PATH, "") << "DRIVER_EXE_PATH must be set at build time";
    ASSERT_STRNE(EXPECTED_BANNER, "") << "EXPECTED_BANNER must be set at build time";

    const ScopedEnvVar restore_corpus_env(L"VN_FRAT_CAPTURE_CORPUS");

    const fs::path built_dll = fs::u8path(PROXY_DLL_PATH);
    const fs::path driver_exe = fs::u8path(DRIVER_EXE_PATH);
    ASSERT_TRUE(fs::is_regular_file(built_dll)) << "Missing built winmm.dll: " << built_dll;
    ASSERT_TRUE(fs::is_regular_file(driver_exe)) << "Missing driver_exe: " << driver_exe;

    const ScopedTempDir sandbox;
    const fs::path game_dir = sandbox.path() / "game_dir";
    const fs::path launcher_cwd = sandbox.path() / "launcher_cwd";
    fs::create_directories(game_dir / "pac");
    fs::create_directories(launcher_cwd);

    const fs::path staged_dll = game_dir / "winmm.dll";
    fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing);

    const Bytes pinned_orig_ypf = {
        0x59u, 0x50u, 0x46u, 0x00u, 0xEAu, 0x01u, 0x00u, 0x00u,
        0x01u, 0x00u, 0x00u, 0x00u, 0x40u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0xE4u, 0xDFu, 0xA8u, 0xA2u, 0xFAu, 0x9Eu, 0xD1u, 0x8Fu,
        0x91u, 0x98u, 0x02u, 0x00u, 0x25u, 0x00u, 0x00u, 0x00u,
        0x25u, 0x00u, 0x00u, 0x00u, 0x40u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x4Cu, 0x07u, 0xB3u, 0xFFu,
        0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au,
        0x00u, 0x00u, 0x00u, 0x0Du, 0x49u, 0x48u, 0x44u, 0x52u,
        0x00u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x01u,
        0x08u, 0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x7Fu, 0x80u, 0xFFu, 0x00u, 0x00u, 0x00u,
        0x00u,
    };
    const Bytes pinned_patch = {
        0x46u, 0x52u, 0x41u, 0x54u, 0x4Du, 0x45u, 0x4Eu, 0x55u,
        0x01u, 0x00u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u,
        0x69u, 0x00u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x4Cu, 0x07u, 0xB3u, 0xFFu,
        0x26u, 0x00u, 0x00u, 0x00u, 0x59u, 0xEBu, 0x5Eu, 0x54u,
        0x7Bu, 0xD2u, 0xC0u, 0xEEu, 0xE3u, 0x4Au, 0x58u, 0x76u,
        0x6Bu, 0xC2u, 0xD0u, 0xFEu, 0xD3u, 0x3Au, 0x68u, 0x86u,
        0x5Bu, 0xB2u, 0xE0u, 0x0Eu, 0xC3u, 0x2Au, 0x78u, 0x96u,
        0x4Bu, 0xA2u, 0xF0u, 0x1Eu, 0x33u, 0x1Au, 0x08u, 0xA6u,
        0xBBu, 0x83u, 0xDDu, 0x9Du, 0x98u, 0xD6u,
    };
    const Bytes expected_patched_ypf = {
        0x59u, 0x50u, 0x46u, 0x00u, 0xEAu, 0x01u, 0x00u, 0x00u,
        0x01u, 0x00u, 0x00u, 0x00u, 0x40u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0xE4u, 0xDFu, 0xA8u, 0xA2u, 0xFAu, 0x9Eu, 0xD1u, 0x8Fu,
        0x91u, 0x98u, 0x02u, 0x00u, 0x26u, 0x00u, 0x00u, 0x00u,
        0x26u, 0x00u, 0x00u, 0x00u, 0x40u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x59u, 0xEBu, 0x5Eu, 0x54u,
        0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au,
        0x00u, 0x00u, 0x00u, 0x0Du, 0x49u, 0x48u, 0x44u, 0x52u,
        0x00u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x01u,
        0x08u, 0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x00u, 0x00u,
        0x00u, 0x00u,
    };
    const Bytes expected_sentinel = {
        0x46u, 0x52u, 0x41u, 0x54u, 0x41u, 0x50u, 0x4Cu, 0x44u,
        0x01u, 0x00u, 0x00u, 0x00u, 0xFEu, 0xC2u, 0xD5u, 0x90u,
        0x26u, 0x0Au, 0xEBu, 0xF4u, 0x91u, 0x17u, 0xD3u, 0x10u,
        0x4Eu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x6Au, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    };

    WriteBinary(game_dir / "pac" / "cgsys.ypf", pinned_orig_ypf);
    WriteBinary(game_dir / "cgsys_patch.bin", pinned_patch);

    // Matches driver_exe's 10-glyph CP932 dialogue: 大智「噂―本当…？」 -> Daichi「Wait―really…?」
    const std::string tsv_row =
        "\x91\xE5\x92\x71\x81\x75\x89\x5C\x81\x5C"
        "\x96\x7B\x93\x96\x81\x63\x81\x48\x81\x76\t"
        "Daichi\x81\x75Wait\x81\x5creally\x81\x63?\x81\x76\n";
    WriteBinary(game_dir / "translation_table.tsv",
                Bytes(tsv_row.begin(), tsv_row.end()));

    // Launch 1: default player environment (corpus capture unset).
    SetEnvironmentVariableW(L"VN_FRAT_CAPTURE_CORPUS", nullptr);
    DWORD exit_code1 = kSentinelExitCode;
    ASSERT_TRUE(RunDriverExeWithCwd(
        driver_exe, staged_dll, launcher_cwd, true, &exit_code1))
        << "Launch 1 failed to spawn or timed out (gle=" << GetLastError() << ")";
    ASSERT_EQ(exit_code1, 0u) << "Launch 1 returned non-zero exit code";

    const fs::path dll_dir_log = game_dir / "proxy_log.txt";
    const fs::path cwd_log = launcher_cwd / "proxy_log.txt";
    ASSERT_TRUE(fs::is_regular_file(dll_dir_log));
    EXPECT_FALSE(fs::exists(cwd_log));
    EXPECT_FALSE(fs::exists(game_dir / "corpus_buf38.txt"));
    EXPECT_FALSE(fs::exists(launcher_cwd / "corpus_buf38.txt"));

    const std::string log1 = ReadText(dll_dir_log);
    ASSERT_FALSE(log1.empty());
    EXPECT_NE(log1.find(EXPECTED_BANNER), std::string::npos) << log1;
    EXPECT_NE(log1.find("Proxy: loaded real winmm.dll, resolved 181/181 exports"),
              std::string::npos) << log1;
    EXPECT_NE(log1.find("MenuAutoPatch: patched pac\\cgsys.ypf (105 -> 106 bytes)"),
              std::string::npos) << log1;
    EXPECT_NE(log1.find("Translator: loaded 1 TSV entries (+2 speaker/quote splits)"),
              std::string::npos) << log1;
    EXPECT_NE(log1.find("Translator: TextOutA IAT hooked."),
              std::string::npos) << log1;
    EXPECT_NE(log1.find("EN #0: spk=[Daichi] slots=2 body=[\"Wait--really...?\"]"),
              std::string::npos) << log1;
    EXPECT_NE(log1.find("Plan #1:"), std::string::npos) << log1;
    EXPECT_NE(log1.find("Overlay: created hwnd="), std::string::npos) << log1;
    EXPECT_NE(log1.find("textout_subs=40 plan_builds=1 plan_misses=0"),
              std::string::npos) << log1;
    EXPECT_NE(log1.find("=== FRATERNITE_HD Proxy DLL unloaded ==="),
              std::string::npos) << log1;

    EXPECT_EQ(ReadBinary(game_dir / "pac" / "cgsys.ypf"), expected_patched_ypf);
    EXPECT_EQ(ReadBinary(game_dir / "pac" / "cgsys.ypf.bak"), pinned_orig_ypf);
    EXPECT_EQ(ReadBinary(game_dir / "pac" / "cgsys.ypf.applied"), expected_sentinel);

    // Launch 2: immediate replay hits .applied fast-path (0 redundant archive rewrites).
    DWORD exit_code2 = kSentinelExitCode;
    ASSERT_TRUE(RunDriverExeWithCwd(
        driver_exe, staged_dll, launcher_cwd, true, &exit_code2));
    ASSERT_EQ(exit_code2, 0u);

    const std::string log2 = ReadText(dll_dir_log);
    EXPECT_EQ(CountOccurrences(log2, "--- Session "), 2u) << log2;
    EXPECT_EQ(CountOccurrences(log2, "MenuAutoPatch: patched pac\\cgsys.ypf"), 1u) << log2;
    EXPECT_EQ(CountOccurrences(log2, "textout_subs=40 plan_builds=1 plan_misses=0"), 2u) << log2;
    EXPECT_FALSE(fs::exists(game_dir / "corpus_buf38.txt"));

    // Launch 3: opt-in VN_FRAT_CAPTURE_CORPUS=1 writes hex CP932 line to <dll_dir> only.
    SetEnvironmentVariableW(L"VN_FRAT_CAPTURE_CORPUS", L"1");
    DWORD exit_code3 = kSentinelExitCode;
    ASSERT_TRUE(RunDriverExeWithCwd(
        driver_exe, staged_dll, launcher_cwd, true, &exit_code3));
    ASSERT_EQ(exit_code3, 0u);
    EXPECT_TRUE(fs::is_regular_file(game_dir / "corpus_buf38.txt"));
    EXPECT_FALSE(fs::exists(launcher_cwd / "corpus_buf38.txt"));
    EXPECT_EQ(ReadText(game_dir / "corpus_buf38.txt"),
              "91e592718175895c815c967b9396816381488176\n");
}

TEST(ProxyDllSystem, ShippedCgsysPatchBin507RecordIntegritySweep) {
    ASSERT_STRNE(FRAT_CGSYS_PATCH_BIN_PATH, "")
        << "FRAT_CGSYS_PATCH_BIN_PATH must be defined at build time";
    const fs::path patch_path = fs::u8path(FRAT_CGSYS_PATCH_BIN_PATH);
    ASSERT_TRUE(fs::is_regular_file(patch_path))
        << "Missing shipped cgsys_patch.bin: " << patch_path;

    const Bytes blob = ReadBinary(patch_path);
    ASSERT_EQ(blob.size(), 6486042u);
    ASSERT_EQ(std::memcmp(blob.data(), "FRATMENU", 8u), 0);
    EXPECT_EQ(ReadU32Le(blob, 8u), 1u);
    const std::uint32_t total_entries = ReadU32Le(blob, 12u);
    const std::uint32_t orig_ypf_size = ReadU32Le(blob, 16u);
    const std::uint32_t record_count  = ReadU32Le(blob, 20u);
    EXPECT_EQ(total_entries, 1483u);
    EXPECT_EQ(orig_ypf_size, 21383008u);
    ASSERT_EQ(record_count, 507u);

    constexpr std::uint8_t kPngSig[8] = {
        0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    EXPECT_EQ(std::search(blob.begin(), blob.end(),
                          std::begin(kPngSig), std::end(kPngSig)),
              blob.end());

    std::set<std::uint32_t> seen_indices;
    std::size_t off = 24u;
    for (std::uint32_t r = 0u; r < record_count; ++r) {
        ASSERT_LE(off + 16u, blob.size());
        const std::uint32_t idx = ReadU32Le(blob, off);
        const std::uint32_t orig_hash = ReadU32Le(blob, off + 4u);
        const std::uint32_t new_size = ReadU32Le(blob, off + 8u);
        const std::uint32_t new_hash = ReadU32Le(blob, off + 12u);
        off += 16u;
        EXPECT_LT(idx, total_entries);
        EXPECT_TRUE(seen_indices.insert(idx).second);
        EXPECT_NE(orig_hash, 0u);
        EXPECT_GT(new_size, 26u);
        EXPECT_NE(new_hash, 0u);
        ASSERT_LE(off + new_size, blob.size());
        off += new_size;
    }
    EXPECT_EQ(off, blob.size());
}
