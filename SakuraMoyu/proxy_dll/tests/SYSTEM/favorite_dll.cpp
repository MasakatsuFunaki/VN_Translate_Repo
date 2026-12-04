// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Pure out-of-process Clean-Room System Tests (`ST`) for the packaged FAVORITE
// proxy DLL (`winmm.dll`).
//
// Strict `clean-room-st` Rule 1 isolation:
//   - Links ZERO production libraries (`translator_runtime`, `translator_logic`)
//     and recompiles ZERO production `.cpp` files into the test binary.
//   - Every test stages the real built `winmm.dll` + `favorite_driver.exe` into
//     an isolated RAII sandbox and exercises `winmm.dll` strictly out-of-process
//     via `CreateProcessW` -> `LoadLibraryW` -> live x86 inline detour (`0x033610`)
//     & IAT hooks (`0x05D0DC`, `0x05D088`) -> `FreeLibrary`, grading exit status,
//     telemetry reports, and `proxy_log.txt`.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#ifndef PROXY_DLL_PATH
#define PROXY_DLL_PATH ""
#endif
#ifndef DRIVER_EXE_PATH
#define DRIVER_EXE_PATH ""
#endif

namespace {

namespace fs = std::filesystem;

constexpr const wchar_t* kSimulateAcpEnvVar = L"VN_TEST_SIMULATE_ACP";
constexpr const wchar_t* kNoUiDialogEnvVar = L"VN_NO_UI_DIALOG";
constexpr DWORD kUnsupportedCodePageExitCode = 1u;

constexpr DWORD kDriverTimeoutMs = 90000u;
constexpr UINT kTerminateTimeoutExitCode = 99u;
constexpr DWORD kInitialSentinelExitCode = 0xDEADBEEFu;
constexpr DWORD kExpectedCleanExitCode = 0u;
constexpr std::size_t kSurroundingQuoteCount = 2u;
constexpr std::size_t kEscapedBackslashMultiplier = 2u;
constexpr std::size_t kLiteralQuoteEscapeBackslashOffset = 1u;

constexpr int kMinExpectedArchives = 2;
constexpr int kMinExpectedTotalEntries = 1700;
constexpr int kMinExpectedCorpusRows = 18000;
constexpr int kMinExpectedHcbScriptProbes = 50000;
constexpr int kMinExpectedFacesSwept = 1;
constexpr int kExpectedLiveHookTrampolineCalls = 12;
constexpr int kDialogueUsableWidthPx = 767;
constexpr int kBacklogUsableWidthPx = 800;
constexpr int kHorizontalWrapGuardPx = 2;
constexpr int kDialogueMaxAllowedWidthPx = kDialogueUsableWidthPx - kHorizontalWrapGuardPx;
constexpr int kDialogueSafeHeightPx = 134;
constexpr int kBacklogMaxAllowedWidthPx = kBacklogUsableWidthPx - kHorizontalWrapGuardPx;
constexpr int kBacklogSafeHeightPx = 116;

constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";
constexpr std::string_view kExpectedLoadBanner =
    "=== FAVORITE (FVP/Yoru-Tomosu) Proxy DLL loaded ===";
constexpr std::string_view kExpectedProxyExportsLine =
    "Proxy: loaded real winmm.dll, resolved 181/181 exports";
constexpr std::string_view kExpectedTsvLoadLine =
    "Translator: loaded 5 translations from translation_table.tsv "
    "(re-keyed UTF-8->CP932 strict, 1 dropped, 4 unique CP932 keys)";
constexpr std::string_view kExpectedUnloadBanner =
    "=== FAVORITE Proxy DLL unloaded ===";
constexpr std::string_view kExpectedUnsupportedCp1252FatalLine =
    "FATAL: Unsupported Windows ANSI code page CP1252 (Japanese CP932 required). "
    "Launch Sakura.exe with Locale Emulator or set Windows System Locale to Japanese (Japan).";

class ScopedHandle {
public:
    explicit ScopedHandle(HANDLE h = nullptr) noexcept : handle_(h) {}
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ~ScopedHandle() {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }
    HANDLE get() const noexcept { return handle_; }

private:
    HANDLE handle_ = nullptr;
};

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() /
                fs::u8path(std::string(prefix) + "_" + std::to_string(stamp));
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

    const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

std::optional<std::wstring> ReadEnvVarWide(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0u);
    if (needed == 0u) {
        return std::nullopt;
    }
    std::wstring value(static_cast<std::size_t>(needed), L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    if (written == 0u || written >= needed) {
        return std::nullopt;
    }
    value.resize(written);
    return value;
}

class ScopedEnvVar {
public:
    ScopedEnvVar(const wchar_t* name, const wchar_t* value)
        : name_(name), prior_(ReadEnvVarWide(name)) {
        SetEnvironmentVariableW(name_.c_str(), value);
    }
    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
    ~ScopedEnvVar() {
        SetEnvironmentVariableW(
            name_.c_str(), prior_.has_value() ? prior_->c_str() : nullptr);
    }

private:
    std::wstring name_;
    std::optional<std::wstring> prior_;
};

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int size_needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
        static_cast<int>(utf8.size()), nullptr, 0);
    if (size_needed <= 0) {
        throw std::runtime_error("Invalid UTF-8 sequence in path");
    }
    std::wstring wide(static_cast<std::size_t>(size_needed), L'\0');
    const int written = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
        static_cast<int>(utf8.size()), wide.data(), size_needed);
    if (written != size_needed) {
        throw std::runtime_error("UTF-8 to UTF-16 path conversion failed");
    }
    return wide;
}

bool NeedsWindowsQuotesWide(std::wstring_view arg) noexcept {
    if (arg.empty()) {
        return true;
    }
    for (const wchar_t ch : arg) {
        if (ch == L' ' || ch == L'\t' || ch == L'\n' || ch == L'\v' || ch == L'"') {
            return true;
        }
    }
    return false;
}

std::wstring QuoteWindowsArgWide(std::wstring_view arg) {
    if (!NeedsWindowsQuotesWide(arg)) {
        return std::wstring(arg);
    }
    std::wstring out;
    out.reserve(arg.size() + kSurroundingQuoteCount);
    out.push_back(L'"');

    std::size_t backslashes = 0u;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            out.append(backslashes * kEscapedBackslashMultiplier +
                           kLiteralQuoteEscapeBackslashOffset,
                       L'\\');
            out.push_back(L'"');
            backslashes = 0u;
            continue;
        }
        out.append(backslashes, L'\\');
        out.push_back(ch);
        backslashes = 0u;
    }
    out.append(backslashes * kEscapedBackslashMultiplier, L'\\');
    out.push_back(L'"');
    return out;
}

bool WriteAllBytes(const fs::path& file_path, std::string_view bytes) {
    std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

std::string ReadAllBytes(const fs::path& file_path) {
    std::ifstream file(file_path, std::ios::binary);
    if (!file) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(file),
                       std::istreambuf_iterator<char>());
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

bool RunDriverProcess(const fs::path& exe_path,
                      const std::vector<std::wstring>& args,
                      const fs::path& working_dir,
                      DWORD* out_exit_code) {
    std::wstring cmd_wide = L"\"" + exe_path.native() + L"\"";
    for (const std::wstring& arg : args) {
        cmd_wide.push_back(L' ');
        cmd_wide.append(QuoteWindowsArgWide(arg));
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe_path.c_str(),
                        cmd_wide.data(),
                        nullptr,
                        nullptr,
                        FALSE,
                        CREATE_NO_WINDOW,
                        nullptr,
                        working_dir.c_str(),
                        &si,
                        &pi)) {
        return false;
    }
    const ScopedHandle proc_handle(pi.hProcess);
    const ScopedHandle thread_handle(pi.hThread);

    const DWORD wait_rc = WaitForSingleObject(proc_handle.get(), kDriverTimeoutMs);
    if (wait_rc != WAIT_OBJECT_0) {
        TerminateProcess(proc_handle.get(), kTerminateTimeoutExitCode);
        return false;
    }
    return GetExitCodeProcess(proc_handle.get(), out_exit_code) != FALSE;
}

std::unordered_map<std::string, std::string> ParseKeyValueReport(const fs::path& report_path) {
    std::unordered_map<std::string, std::string> kv;
    const std::string text = ReadAllBytes(report_path);
    std::size_t pos = 0u;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        std::size_t end = nl;
        if (end > pos && text[end - 1u] == '\r') --end;
        const std::string_view line(text.data() + pos, end - pos);
        pos = (nl < text.size()) ? (nl + 1u) : text.size();
        const std::size_t eq = line.find('=');
        if (eq != std::string_view::npos && eq > 0u) {
            kv.emplace(std::string(line.substr(0u, eq)), std::string(line.substr(eq + 1u)));
        }
    }
    return kv;
}

int RequireIntField(const std::unordered_map<std::string, std::string>& kv,
                    const std::string& key) {
    const auto it = kv.find(key);
    if (it == kv.end()) {
        throw std::runtime_error("Missing key in driver report: " + key);
    }
    return std::stoi(it->second);
}

}  // namespace

TEST(ProxyDllSystem, StagedProxyLoadsTsvForwardsWinMmAndUnloadsCleanly) {
    ASSERT_STRNE(PROXY_DLL_PATH, "") << "PROXY_DLL_PATH must be set at build time";
    ASSERT_STRNE(DRIVER_EXE_PATH, "") << "DRIVER_EXE_PATH must be set at build time";

    const fs::path built_dll(Utf8ToWide(PROXY_DLL_PATH));
    const fs::path built_driver(Utf8ToWide(DRIVER_EXE_PATH));
    ASSERT_TRUE(fs::is_regular_file(built_dll)) << "Missing built proxy DLL: " << PROXY_DLL_PATH;
    ASSERT_TRUE(fs::is_regular_file(built_driver))
        << "Missing built driver EXE: " << DRIVER_EXE_PATH;

    const ScopedEnvVar ensure_dump_disabled(L"VN_DUMP_RUNTIME", nullptr);
    const ScopedEnvVar ensure_sim_acp_unset(kSimulateAcpEnvVar, nullptr);
    const ScopedTempDir sandbox("fav_st_staged_proxy");

    const fs::path staged_dll = sandbox.path() / "winmm.dll";
    const fs::path staged_driver = sandbox.path() / "favorite_driver.exe";
    const fs::path staged_tsv = sandbox.path() / "translation_table.tsv";
    const fs::path staged_probe = sandbox.path() / "probe_archive.bin";
    const fs::path sandbox_log = sandbox.path() / "proxy_log.txt";
    const fs::path forbidden_dump = sandbox.path() / "sakura_runtime.bin";
    const fs::path cwd_log = fs::current_path() / "proxy_log.txt";
    const bool had_cwd_log_before = fs::exists(cwd_log);

    std::error_code ec;
    ASSERT_TRUE(fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing, ec))
        << "Failed to stage winmm.dll: " << ec.message();
    ASSERT_TRUE(
        fs::copy_file(built_driver, staged_driver, fs::copy_options::overwrite_existing, ec))
        << "Failed to stage favorite_driver.exe: " << ec.message();

    const std::string tsv_payload =
        "\xEF\xBB\xBF"
        "クロ\tKuro\r\n"
        "表と能\tSurface and ability\r\n"
        "魔法の噂を拭う\t\"Wipe away the magic rumor.\"\r\n"
        "「大丈夫。約束する、約束するよ。決してきみを独りにはしない」\t"
        "It's okay. I promise, I promise. I won't ever let you be alone.\r\n"
        "caf\xC3\xA9\tUnmappableDropped\r\n";
    const std::string probe_payload = "FVP_MMIO_PROBE_0";

    ASSERT_TRUE(WriteAllBytes(staged_tsv, tsv_payload));
    ASSERT_TRUE(WriteAllBytes(staged_probe, probe_payload));

    DWORD exit_code = kInitialSentinelExitCode;
    ASSERT_TRUE(RunDriverProcess(
        staged_driver, {staged_dll.native(), L"probe_archive.bin"}, sandbox.path(), &exit_code))
        << "Staged favorite_driver failed to launch or timed out; gle=" << GetLastError();
    ASSERT_EQ(exit_code, kExpectedCleanExitCode);

    EXPECT_FALSE(fs::exists(forbidden_dump));
    if (!had_cwd_log_before) {
        EXPECT_FALSE(fs::exists(cwd_log));
    }

    ASSERT_TRUE(fs::is_regular_file(sandbox_log));
    const std::string log = ReadAllBytes(sandbox_log);
    ASSERT_GE(log.size(), kUtf8Bom.size());
    EXPECT_EQ(std::string_view(log.data(), kUtf8Bom.size()), kUtf8Bom);
    EXPECT_NE(log.find(kExpectedLoadBanner), std::string::npos) << log;
    EXPECT_NE(log.find(kExpectedProxyExportsLine), std::string::npos) << log;
    EXPECT_NE(log.find(kExpectedTsvLoadLine), std::string::npos) << log;
    EXPECT_NE(log.find(kExpectedUnloadBanner), std::string::npos) << log;

    for (const std::string_view token :
         {"FATAL:", "EXCEPTION", "FAILED", "failed", "not found"}) {
        EXPECT_EQ(log.find(token), std::string::npos) << log;
    }
    EXPECT_EQ(ReadAllBytes(staged_tsv), tsv_payload);
    EXPECT_EQ(ReadAllBytes(staged_probe), probe_payload);
}

TEST(ProxyDllSystem, StagedProxyEnforcesSimulatedHostCodePageWithoutModalDialog) {
    ASSERT_STRNE(PROXY_DLL_PATH, "") << "PROXY_DLL_PATH must be set at build time";
    ASSERT_STRNE(DRIVER_EXE_PATH, "") << "DRIVER_EXE_PATH must be set at build time";

    const fs::path built_dll(Utf8ToWide(PROXY_DLL_PATH));
    const fs::path built_driver(Utf8ToWide(DRIVER_EXE_PATH));
    ASSERT_TRUE(fs::is_regular_file(built_dll));
    ASSERT_TRUE(fs::is_regular_file(built_driver));

    const ScopedEnvVar ensure_dump_disabled(L"VN_DUMP_RUNTIME", nullptr);
    const ScopedEnvVar suppress_ui_dialog(kNoUiDialogEnvVar, L"1");

    {
        const ScopedEnvVar simulate_cp1252(kSimulateAcpEnvVar, L"1252");
        const ScopedTempDir sandbox("fav_st_failfast_cp1252");
        const fs::path staged_dll = sandbox.path() / "winmm.dll";
        const fs::path staged_driver = sandbox.path() / "favorite_driver.exe";
        const fs::path staged_tsv = sandbox.path() / "translation_table.tsv";
        const fs::path staged_probe = sandbox.path() / "probe_archive.bin";
        const fs::path sandbox_log = sandbox.path() / "proxy_log.txt";
        const fs::path forbidden_dump = sandbox.path() / "sakura_runtime.bin";

        std::error_code ec;
        ASSERT_TRUE(fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing, ec));
        ASSERT_TRUE(
            fs::copy_file(built_driver, staged_driver, fs::copy_options::overwrite_existing, ec));
        ASSERT_TRUE(WriteAllBytes(staged_tsv, "\xEF\xBB\xBFクロ\tKuro\r\n"));
        ASSERT_TRUE(WriteAllBytes(staged_probe, "FVP_MMIO_PROBE_1"));

        DWORD exit_code = kInitialSentinelExitCode;
        ASSERT_TRUE(RunDriverProcess(
            staged_driver, {staged_dll.native(), L"probe_archive.bin"}, sandbox.path(), &exit_code));
        EXPECT_EQ(exit_code, kUnsupportedCodePageExitCode);
        EXPECT_FALSE(fs::exists(forbidden_dump));

        ASSERT_TRUE(fs::is_regular_file(sandbox_log));
        const std::string log = ReadAllBytes(sandbox_log);
        EXPECT_NE(log.find(kExpectedLoadBanner), std::string::npos) << log;
        EXPECT_EQ(CountOccurrences(log, kExpectedUnsupportedCp1252FatalLine), 1u) << log;
        EXPECT_EQ(CountOccurrences(log, "FATAL:"), 1u) << log;
    }

    {
        const ScopedEnvVar simulate_cp932(kSimulateAcpEnvVar, L"932");
        const ScopedTempDir sandbox("fav_st_allow_cp932");
        const fs::path staged_dll = sandbox.path() / "winmm.dll";
        const fs::path staged_driver = sandbox.path() / "favorite_driver.exe";
        const fs::path staged_tsv = sandbox.path() / "translation_table.tsv";
        const fs::path staged_probe = sandbox.path() / "probe_archive.bin";
        const fs::path sandbox_log = sandbox.path() / "proxy_log.txt";

        std::error_code ec;
        ASSERT_TRUE(fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing, ec));
        ASSERT_TRUE(
            fs::copy_file(built_driver, staged_driver, fs::copy_options::overwrite_existing, ec));
        ASSERT_TRUE(WriteAllBytes(staged_tsv, "\xEF\xBB\xBFクロ\tKuro\r\n"));
        ASSERT_TRUE(WriteAllBytes(staged_probe, "FVP_MMIO_PROBE_2"));

        DWORD exit_code = kInitialSentinelExitCode;
        ASSERT_TRUE(RunDriverProcess(
            staged_driver, {staged_dll.native(), L"probe_archive.bin"}, sandbox.path(), &exit_code));
        EXPECT_EQ(exit_code, kExpectedCleanExitCode);

        ASSERT_TRUE(fs::is_regular_file(sandbox_log));
        const std::string log = ReadAllBytes(sandbox_log);
        EXPECT_NE(log.find(kExpectedLoadBanner), std::string::npos) << log;
        EXPECT_NE(log.find(kExpectedProxyExportsLine), std::string::npos) << log;
        EXPECT_NE(log.find(kExpectedUnloadBanner), std::string::npos) << log;
        EXPECT_EQ(log.find("FATAL:"), std::string::npos) << log;
    }
}

TEST(ProxyDllSystem, StagedProxyInstallsLiveInlineDetourAndIatHooksAndRestoresTextObjStyle) {
    const fs::path built_dll(Utf8ToWide(PROXY_DLL_PATH));
    const fs::path built_driver(Utf8ToWide(DRIVER_EXE_PATH));
    ASSERT_TRUE(fs::is_regular_file(built_dll));
    ASSERT_TRUE(fs::is_regular_file(built_driver));

    const ScopedEnvVar ensure_dump_disabled(L"VN_DUMP_RUNTIME", nullptr);
    const ScopedEnvVar suppress_ui_dialog(kNoUiDialogEnvVar, L"1");
    const ScopedEnvVar simulate_cp932(kSimulateAcpEnvVar, L"932");
    const ScopedTempDir sandbox("fav_st_live_detour_and_iat");

    const fs::path staged_dll = sandbox.path() / "winmm.dll";
    const fs::path staged_driver = sandbox.path() / "favorite_driver.exe";
    const fs::path staged_tsv = sandbox.path() / "translation_table.tsv";
    const fs::path staged_probe = sandbox.path() / "probe_archive.bin";
    const fs::path report_path = sandbox.path() / "live_hook_report.txt";
    const fs::path sandbox_log = sandbox.path() / "proxy_log.txt";

    std::error_code ec;
    ASSERT_TRUE(fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing, ec));
    ASSERT_TRUE(fs::copy_file(built_driver, staged_driver, fs::copy_options::overwrite_existing, ec));

    const std::string tsv_payload =
        "\xEF\xBB\xBF"
        "？クロ\t?Kuro\n"
        "夜月神社\tYozuki Shrine\n"
        "大丈夫？　怪我はないかい\t\"Are you okay? You aren't hurt, are you?\"\n"
        "もう春だよ、顔を上げて\t\"It is spring already, so lift your head.\"\n"
        "……え？\t\"...Huh?\"\n"
        "大丈夫？　怪我はないかい" "\x1F" "……え？\t\"...Are you sure?\"\n"
        "もう春だよ、顔を上げて" "\x1F" "……え？\t\"...Wait, spring already?\"\n"
        "えっ、それで完璧って言うの？\t"
        "Ehh~? You call that perfect? Let's test <brackets>, [ruby], and {wait} too~!\n"
        "全編予測最長日本語テキスト三百四十六文字検証用\t"
        "Even if the night wind scatters every last blossom from the hill before dawn, "
        "I will keep walking down this lantern-lit street with you until the morning sun "
        "finally rises over the quiet rooftops, remembering every single promise that we "
        "whispered beneath those pale silver moonbeams tonight, "
        "holding fast to the warmth of your hand until spring.\n";
    ASSERT_TRUE(WriteAllBytes(staged_tsv, tsv_payload));
    ASSERT_TRUE(WriteAllBytes(staged_probe, "FVP_MMIO_PROBE_LIVE"));

    DWORD exit_code = kInitialSentinelExitCode;
    ASSERT_TRUE(RunDriverProcess(
        staged_driver,
        {staged_dll.native(), L"probe_archive.bin", L"--verify-live-hooks", report_path.native()},
        sandbox.path(),
        &exit_code));
    ASSERT_EQ(exit_code, kExpectedCleanExitCode) << ReadAllBytes(sandbox_log);

    const auto kv = ParseKeyValueReport(report_path);
    EXPECT_EQ(kv.at("status"), "ok");
    EXPECT_EQ(RequireIntField(kv, "trampoline_calls"), kExpectedLiveHookTrampolineCalls);
    EXPECT_LE(RequireIntField(kv, "dlg346_w"), kDialogueMaxAllowedWidthPx);
    EXPECT_LE(RequireIntField(kv, "dlg346_h"), kDialogueSafeHeightPx);
    EXPECT_LE(RequireIntField(kv, "log346_w"), kBacklogMaxAllowedWidthPx);
    EXPECT_LE(RequireIntField(kv, "log346_h"), kBacklogSafeHeightPx);

    const std::string log = ReadAllBytes(sandbox_log);
    EXPECT_NE(log.find("TEXT HOOK: installed at 0x00433610 (RVA 0x33610)"), std::string::npos)
        << log;
    EXPECT_NE(log.find("LOCALE IAT HOOK: patched lstrcmpiA at RVA 0x5D0DC"), std::string::npos)
        << log;
    EXPECT_NE(log.find("LOCALE IAT HOOK: patched lstrcmpA at RVA 0x5D088"), std::string::npos)
        << log;
    EXPECT_NE(log.find("Layout: active pixel layout engine engaged"), std::string::npos) << log;
    EXPECT_NE(log.find("overflows=0)"), std::string::npos) << log;
    EXPECT_EQ(log.find("FATAL:"), std::string::npos) << log;
    EXPECT_EQ(log.find("EXCEPTION"), std::string::npos) << log;
}

TEST(ProxyDllSystem, RealGameArchiveTocsBinarySearchZeroMissesUnderHookedStrcmpi) {
    const std::optional<std::wstring> game_dir_env = ReadEnvVarWide(L"VN_GAME_DIR");
    if (!game_dir_env.has_value() || game_dir_env->empty()) {
        GTEST_SKIP()
            << "VN_GAME_DIR is not set; set VN_GAME_DIR to a retail SakuraMoyu install "
               "directory to sweep 100% of .bin archive TOCs via staged winmm.dll out-of-process.";
    }
    const fs::path game_dir(*game_dir_env);
    ASSERT_TRUE(fs::exists(game_dir) && fs::is_directory(game_dir))
        << "VN_GAME_DIR does not point to an existing directory";

    const fs::path built_dll(Utf8ToWide(PROXY_DLL_PATH));
    const fs::path built_driver(Utf8ToWide(DRIVER_EXE_PATH));
    ASSERT_TRUE(fs::is_regular_file(built_dll));
    ASSERT_TRUE(fs::is_regular_file(built_driver));

    const ScopedEnvVar ensure_dump_disabled(L"VN_DUMP_RUNTIME", nullptr);
    const ScopedEnvVar suppress_ui_dialog(kNoUiDialogEnvVar, L"1");
    const ScopedEnvVar simulate_cp932(kSimulateAcpEnvVar, L"932");
    const ScopedTempDir sandbox("fav_st_live_archive_sweep");

    const fs::path staged_dll = sandbox.path() / "winmm.dll";
    const fs::path staged_driver = sandbox.path() / "favorite_driver.exe";
    const fs::path staged_tsv = sandbox.path() / "translation_table.tsv";
    const fs::path report_path = sandbox.path() / "archive_report.txt";
    const fs::path sandbox_log = sandbox.path() / "proxy_log.txt";

    std::error_code ec;
    ASSERT_TRUE(fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing, ec));
    ASSERT_TRUE(fs::copy_file(built_driver, staged_driver, fs::copy_options::overwrite_existing, ec));
    ASSERT_TRUE(WriteAllBytes(staged_tsv, "\xEF\xBB\xBFクロ\tKuro\r\n"));

    DWORD exit_code = kInitialSentinelExitCode;
    ASSERT_TRUE(RunDriverProcess(
        staged_driver,
        {staged_dll.native(), L"--sweep-archives", game_dir.native(), report_path.native()},
        sandbox.path(),
        &exit_code));
    ASSERT_EQ(exit_code, kExpectedCleanExitCode)
        << ReadAllBytes(report_path) << "\n" << ReadAllBytes(sandbox_log);

    const auto kv = ParseKeyValueReport(report_path);
    const int archives_verified = RequireIntField(kv, "archives_verified");
    const int entries_verified = RequireIntField(kv, "entries_verified");
    RecordProperty("archives_verified", archives_verified);
    RecordProperty("entries_verified", entries_verified);
    EXPECT_GE(archives_verified, kMinExpectedArchives);
    EXPECT_GE(entries_verified, kMinExpectedTotalEntries);
    EXPECT_EQ(RequireIntField(kv, "inversions"), 0);
    EXPECT_EQ(RequireIntField(kv, "misses"), 0);
    EXPECT_EQ(RequireIntField(kv, "graph_bs"), 1);
    EXPECT_EQ(RequireIntField(kv, "graph"), 1);
    EXPECT_EQ(RequireIntField(kv, "pinned_ok"), 1);
}

TEST(ProxyDllSystem, RealGameCorpusFitsDialogueAndBacklogBoxesWithZeroOverflows) {
    const std::optional<std::wstring> game_dir_env = ReadEnvVarWide(L"VN_GAME_DIR");
    if (!game_dir_env.has_value() || game_dir_env->empty()) {
        GTEST_SKIP()
            << "VN_GAME_DIR is not set; set VN_GAME_DIR to a deployed SakuraMoyu install "
               "directory containing translation_table.tsv (and Sakura.hcb) to verify 100% of "
               "corpus rows and script strings through staged winmm.dll out-of-process.";
    }
    const fs::path game_dir(*game_dir_env);
    ASSERT_TRUE(fs::exists(game_dir) && fs::is_directory(game_dir))
        << "VN_GAME_DIR does not point to an existing directory";

    const fs::path tsv_src = game_dir / "translation_table.tsv";
    ASSERT_TRUE(fs::is_regular_file(tsv_src))
        << "VN_GAME_DIR is missing translation_table.tsv";
    const fs::path hcb_src = game_dir / "Sakura.hcb";
    ASSERT_TRUE(fs::is_regular_file(hcb_src))
        << "VN_GAME_DIR is missing Sakura.hcb";

    const fs::path built_dll(Utf8ToWide(PROXY_DLL_PATH));
    const fs::path built_driver(Utf8ToWide(DRIVER_EXE_PATH));
    ASSERT_TRUE(fs::is_regular_file(built_dll));
    ASSERT_TRUE(fs::is_regular_file(built_driver));

    const ScopedEnvVar ensure_dump_disabled(L"VN_DUMP_RUNTIME", nullptr);
    const ScopedEnvVar suppress_ui_dialog(kNoUiDialogEnvVar, L"1");
    const ScopedEnvVar simulate_cp932(kSimulateAcpEnvVar, L"932");
    const ScopedTempDir sandbox("fav_st_live_corpus_sweep");

    const fs::path staged_dll = sandbox.path() / "winmm.dll";
    const fs::path staged_driver = sandbox.path() / "favorite_driver.exe";
    const fs::path staged_tsv = sandbox.path() / "translation_table.tsv";
    const fs::path report_path = sandbox.path() / "corpus_report.txt";
    const fs::path sandbox_log = sandbox.path() / "proxy_log.txt";

    std::error_code ec;
    ASSERT_TRUE(fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing, ec));
    ASSERT_TRUE(fs::copy_file(built_driver, staged_driver, fs::copy_options::overwrite_existing, ec));
    ASSERT_TRUE(fs::copy_file(tsv_src, staged_tsv, fs::copy_options::overwrite_existing, ec));

    DWORD exit_code = kInitialSentinelExitCode;
    ASSERT_TRUE(RunDriverProcess(
        staged_driver,
        {staged_dll.native(),
         L"--sweep-corpus",
         staged_tsv.native(),
         hcb_src.native(),
         report_path.native()},
        sandbox.path(),
        &exit_code));

    const std::string raw_report = ReadAllBytes(report_path);
    const std::string log = ReadAllBytes(sandbox_log);
    ASSERT_EQ(exit_code, kExpectedCleanExitCode) << raw_report << "\n" << log;

    const auto kv = ParseKeyValueReport(report_path);
    const int rows = RequireIntField(kv, "rows");
    const int faces = RequireIntField(kv, "faces_swept");
    RecordProperty("rows", rows);
    RecordProperty("faces_swept", faces);
    RecordProperty("p95_width_px", RequireIntField(kv, "p95_width_px"));
    RecordProperty("p99_width_px", RequireIntField(kv, "p99_width_px"));
    RecordProperty("max_width_px", RequireIntField(kv, "max_width_px"));
    RecordProperty("max_height_px", RequireIntField(kv, "max_height_px"));
    RecordProperty("max_rows", RequireIntField(kv, "max_rows"));
    RecordProperty("stepdowns", RequireIntField(kv, "stepdowns"));
    RecordProperty("dialogue_max_width_px", RequireIntField(kv, "dialogue_max_width_px"));
    RecordProperty("dialogue_max_height_px", RequireIntField(kv, "dialogue_max_height_px"));
    RecordProperty("dialogue_stepdowns", RequireIntField(kv, "dialogue_stepdowns"));
    RecordProperty("backlog_max_width_px", RequireIntField(kv, "backlog_max_width_px"));
    RecordProperty("backlog_max_height_px", RequireIntField(kv, "backlog_max_height_px"));
    RecordProperty("backlog_stepdowns", RequireIntField(kv, "backlog_stepdowns"));

    EXPECT_GE(rows, kMinExpectedCorpusRows);
    EXPECT_GE(faces, kMinExpectedFacesSwept);
    EXPECT_EQ(RequireIntField(kv, "dropped_cp932_keys"), 0);
    EXPECT_EQ(RequireIntField(kv, "misses"), 0) << raw_report;
    EXPECT_EQ(RequireIntField(kv, "horiz_overflows"), 0) << raw_report;
    EXPECT_EQ(RequireIntField(kv, "vert_overflows"), 0) << raw_report;
    EXPECT_EQ(RequireIntField(kv, "truncations"), 0) << raw_report;
    EXPECT_EQ(RequireIntField(kv, "style_leaks"), 0) << raw_report;
    EXPECT_EQ(RequireIntField(kv, "restore_failures"), 0) << raw_report;

    const int script_probes = RequireIntField(kv, "script_probes");
    RecordProperty("script_probes", script_probes);
    EXPECT_GE(script_probes, kMinExpectedHcbScriptProbes);
    EXPECT_EQ(RequireIntField(kv, "script_misses"), 0) << raw_report;
    EXPECT_EQ(RequireIntField(kv, "script_dirty"), 0) << raw_report;

    EXPECT_NE(log.find("miss=0,"), std::string::npos) << log;
    EXPECT_NE(log.find("overflows=0)"), std::string::npos) << log;
    EXPECT_EQ(log.find("MISS #"), std::string::npos) << log;
    EXPECT_EQ(log.find("WARNING overflow"), std::string::npos) << log;
    EXPECT_EQ(log.find("EXCEPTION"), std::string::npos) << log;
}
