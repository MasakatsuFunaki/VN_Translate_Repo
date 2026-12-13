// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// SYSTEM -- Hermetic out-of-process end-to-end tests for the built winmm.dll.
//
// Exercises the shipped winmm.dll inside a self-cleaning ScopedTempDir where
// the child process's CWD (<tmp>\launcher_cwd) differs from <tmp>\game_data
// (dll_dir), verifying:
//   1. Clean LoadLibraryW + real System32 winmm forwarding (timeBeginPeriod,
//      timeGetTime, timeEndPeriod) + clean process exit (exit_code == 0);
//   2. <dll_dir>\proxy_log.txt creation with zero CWD log pollution;
//   3. Out-of-process SHINMENU v1 auto-patching of Data\sin_sysd.dat,
//      Bootup.dat, .bak backups, and 48-byte menu_patch.applied sentinel, plus
//      0-mutation replay idempotency;
//   4. Optional live-archive out-of-process verification when VN_GAME_DIR is
//      configured (supporting both Plain <install> and DLsite <install>\data).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifndef PROXY_DLL_PATH
#define PROXY_DLL_PATH ""
#endif
#ifndef DRIVER_EXE_PATH
#define DRIVER_EXE_PATH ""
#endif
#ifndef SHIN_MENU_PATCH_BIN_PATH
#define SHIN_MENU_PATCH_BIN_PATH ""
#endif
#ifndef EXPECTED_BANNER
#define EXPECTED_BANNER ""
#endif

namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

constexpr DWORD kDriverWaitTimeoutMs = 30000u;
constexpr UINT kTimeoutTerminateExitCode = 99u;
constexpr DWORD kSentinelExitCode = 0xDEADBEEFu;
constexpr std::size_t kBackslashEscapeFactor = 2u;
constexpr std::size_t kDdp2HeaderSize = 32u;
constexpr std::size_t kDdp2EntrySize = 16u;
constexpr std::size_t kSentinelFileBytes = 48u;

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
    explicit ScopedTempDir(std::string_view name)
        : path_(fs::temp_directory_path() /
                (std::string(name) + "_" + std::to_string(GetCurrentProcessId()))) {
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

std::string ReadTextFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        return {};
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

Bytes ReadBinaryFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) {
        return {};
    }
    const auto sz = f.tellg();
    if (sz <= 0) {
        return {};
    }
    f.seekg(0, std::ios::beg);
    Bytes out(static_cast<std::size_t>(sz));
    if (!f.read(reinterpret_cast<char*>(out.data()), sz)) {
        return {};
    }
    return out;
}

void WriteBinaryFile(const fs::path& p, const Bytes& data) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    ASSERT_TRUE(static_cast<bool>(f)) << p.u8string();
    f.write(reinterpret_cast<const char*>(data.data()),
            static_cast<std::streamsize>(data.size()));
    ASSERT_TRUE(static_cast<bool>(f)) << p.u8string();
}

std::uint32_t ReadU32Le(const Bytes& b, std::size_t off) {
    return static_cast<std::uint32_t>(b[off]) |
           (static_cast<std::uint32_t>(b[off + 1u]) << 8) |
           (static_cast<std::uint32_t>(b[off + 2u]) << 16) |
           (static_cast<std::uint32_t>(b[off + 3u]) << 24);
}

std::uint32_t ReadU32Be(const Bytes& b, std::size_t off) {
    return (static_cast<std::uint32_t>(b[off]) << 24) |
           (static_cast<std::uint32_t>(b[off + 1u]) << 16) |
           (static_cast<std::uint32_t>(b[off + 2u]) << 8) |
           static_cast<std::uint32_t>(b[off + 3u]);
}

std::uint64_t ReadU64Le(const Bytes& b, std::size_t off) {
    std::uint64_t v = 0u;
    for (int i = 7; i >= 0; --i) {
        v = (v << 8) | b[off + static_cast<std::size_t>(i)];
    }
    return v;
}

void AppendU32Le(Bytes& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

std::uint32_t WireMurmur2(const Bytes& data) {
    constexpr std::uint32_t kM = 0x5BD1E995u;
    std::uint32_t h = static_cast<std::uint32_t>(data.size());
    std::size_t i = 0u;
    while (i + 4u <= data.size()) {
        std::uint32_t k = ReadU32Le(data, i);
        k *= kM;
        k ^= k >> 24;
        k *= kM;
        h *= kM;
        h ^= k;
        i += 4u;
    }
    const std::size_t rem = data.size() - i;
    if (rem == 3u) h ^= static_cast<std::uint32_t>(data[i + 2u]) << 16;
    if (rem >= 2u) h ^= static_cast<std::uint32_t>(data[i + 1u]) << 8;
    if (rem >= 1u) {
        h ^= static_cast<std::uint32_t>(data[i]);
        h *= kM;
    }
    h ^= h >> 13;
    h *= kM;
    h ^= h >> 15;
    return h;
}

Bytes WrapShsLiteral(const Bytes& raw) {
    Bytes out;
    out.reserve(5u + raw.size());
    out.push_back(0x1Fu);
    const auto n = static_cast<std::uint32_t>(raw.size());
    out.push_back(static_cast<std::uint8_t>((n >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((n >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((n >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(n & 0xFFu));
    out.insert(out.end(), raw.begin(), raw.end());
    return out;
}

Bytes BuildDdp2(const std::vector<Bytes>& entries) {
    Bytes out = {'D', 'D', 'P', '2'};
    AppendU32Le(out, static_cast<std::uint32_t>(entries.size()));
    out.resize(kDdp2HeaderSize, 0u);

    std::vector<Bytes> packed;
    packed.reserve(entries.size());
    for (const Bytes& e : entries) {
        packed.push_back(WrapShsLiteral(e));
    }

    std::uint32_t off =
        static_cast<std::uint32_t>(kDdp2HeaderSize + entries.size() * kDdp2EntrySize);
    for (std::size_t i = 0u; i < entries.size(); ++i) {
        AppendU32Le(out, off);
        AppendU32Le(out, static_cast<std::uint32_t>(entries[i].size()));
        AppendU32Le(out, static_cast<std::uint32_t>(packed[i].size()));
        AppendU32Le(out, 0u);
        off += static_cast<std::uint32_t>(packed[i].size());
    }
    for (const Bytes& p : packed) {
        out.insert(out.end(), p.begin(), p.end());
    }
    return out;
}

struct ShinPatchRecordSpec {
    std::uint32_t entry_index = 0u;
    Bytes orig_raw;
    Bytes repl_raw;
};

Bytes BuildShinMenuPatch(const Bytes& orig_sin,
                         std::uint32_t sin_total,
                         const std::vector<ShinPatchRecordSpec>& sin_recs,
                         const Bytes& orig_boot,
                         std::uint32_t boot_total,
                         const std::vector<ShinPatchRecordSpec>& boot_recs) {
    Bytes out = {'S', 'H', 'I', 'N', 'M', 'E', 'N', 'U'};
    AppendU32Le(out, 1u);
    AppendU32Le(out, sin_total);
    AppendU32Le(out, static_cast<std::uint32_t>(orig_sin.size()));
    AppendU32Le(out, static_cast<std::uint32_t>(sin_recs.size()));
    AppendU32Le(out, boot_total);
    AppendU32Le(out, static_cast<std::uint32_t>(orig_boot.size()));
    AppendU32Le(out, static_cast<std::uint32_t>(boot_recs.size()));

    auto emit = [&](std::uint32_t arc_id, const ShinPatchRecordSpec& rec) {
        const Bytes orig_stored = WrapShsLiteral(rec.orig_raw);
        const std::uint32_t orig_hash = WireMurmur2(orig_stored);
        const std::uint32_t new_hash = WireMurmur2(rec.repl_raw);
        AppendU32Le(out, arc_id);
        AppendU32Le(out, rec.entry_index);
        AppendU32Le(out, orig_hash);
        AppendU32Le(out, static_cast<std::uint32_t>(rec.repl_raw.size()));
        AppendU32Le(out, new_hash);
        for (std::size_t k = 0u; k < rec.repl_raw.size(); ++k) {
            const auto k32 = static_cast<std::uint32_t>(k);
            const auto hb = static_cast<std::uint8_t>((orig_hash >> ((k32 & 3u) * 8u)) & 0xFFu);
            const auto sb = static_cast<std::uint8_t>((k32 * 0x9Eu + 0x37u) & 0xFFu);
            const auto mask = static_cast<std::uint8_t>(
                orig_stored[k % orig_stored.size()] ^ hb ^ sb);
            out.push_back(static_cast<std::uint8_t>(rec.repl_raw[k] ^ mask));
        }
    };
    for (const auto& r : sin_recs) emit(0u, r);
    for (const auto& r : boot_recs) emit(1u, r);
    return out;
}

Bytes BuildSinglePairShinMenu(const Bytes& orig_sin,
                              const Bytes& orig_s0,
                              const Bytes& repl_s0,
                              const Bytes& orig_boot,
                              const Bytes& orig_b0,
                              const Bytes& repl_b0) {
    return BuildShinMenuPatch(
        orig_sin, 1u, {{0u, orig_s0, repl_s0}},
        orig_boot, 1u, {{0u, orig_b0, repl_b0}});
}

bool RunDriverExe(const fs::path& exe_path,
                  const fs::path& dll_path,
                  const fs::path& working_dir,
                  DWORD* out_exit_code,
                  bool simulate_protected_pe = false) {
    const std::wstring exe_w = exe_path.wstring();
    const std::wstring dll_w = dll_path.wstring();
    const std::wstring cwd_w = working_dir.wstring();

    std::wstring cmd_line = QuoteWindowsCommandArgW(exe_w);
    if (simulate_protected_pe) {
        cmd_line += L" --simulate-protected-pe";
    }
    cmd_line += L" " + QuoteWindowsCommandArgW(dll_w);
    std::vector<wchar_t> cmd_buf(cmd_line.begin(), cmd_line.end());
    cmd_buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe_w.c_str(),
                        cmd_buf.data(),
                        nullptr,
                        nullptr,
                        FALSE,
                        CREATE_NO_WINDOW,
                        nullptr,
                        cwd_w.c_str(),
                        &si,
                        &pi)) {
        return false;
    }
    ScopedHandle process_handle(pi.hProcess);
    ScopedHandle thread_handle(pi.hThread);

    const DWORD wait_rc = WaitForSingleObject(process_handle.get(), kDriverWaitTimeoutMs);
    if (wait_rc != WAIT_OBJECT_0) {
        TerminateProcess(process_handle.get(), kTimeoutTerminateExitCode);
        return false;
    }
    return GetExitCodeProcess(process_handle.get(), out_exit_code) != FALSE;
}

// 100%-entry DDP2 structural sweep on disk (clean-room-st Rule 2.3):
// validates header, full entry descriptor table, slice bounds, non-empty
// payloads, and 5-byte 0x1F SHS literal block framing across every entry.
void AssertValidDdp2StructureOnDisk(const fs::path& archive_path,
                                    std::uint32_t expected_entry_count) {
    const Bytes archive = ReadBinaryFile(archive_path);
    const std::size_t data_start =
        kDdp2HeaderSize + static_cast<std::size_t>(expected_entry_count) * kDdp2EntrySize;
    ASSERT_GE(archive.size(), data_start) << archive_path.u8string();
    ASSERT_EQ(std::memcmp(archive.data(), "DDP2", 4u), 0) << archive_path.u8string();
    ASSERT_EQ(ReadU32Le(archive, 4u), expected_entry_count) << archive_path.u8string();

    for (std::uint32_t i = 0u; i < expected_entry_count; ++i) {
        const std::size_t entry_off =
            kDdp2HeaderSize + static_cast<std::size_t>(i) * kDdp2EntrySize;
        const std::uint32_t offset = ReadU32Le(archive, entry_off);
        const std::uint32_t unpacked = ReadU32Le(archive, entry_off + 4u);
        const std::uint32_t packed = ReadU32Le(archive, entry_off + 8u);
        const std::uint32_t stored = (packed != 0u) ? packed : unpacked;

        ASSERT_GE(static_cast<std::size_t>(offset), data_start)
            << archive_path.u8string() << " entry #" << i;
        ASSERT_LE(static_cast<std::size_t>(offset), archive.size())
            << archive_path.u8string() << " entry #" << i;
        ASSERT_LE(static_cast<std::size_t>(stored),
                  archive.size() - static_cast<std::size_t>(offset))
            << archive_path.u8string() << " entry #" << i;
        if (unpacked > 0u) {
            ASSERT_GT(stored, 0u) << archive_path.u8string() << " entry #" << i;
        }
        if (packed == unpacked + 5u) {
            EXPECT_EQ(archive[offset], 0x1Fu)
                << archive_path.u8string() << " entry #" << i;
            EXPECT_EQ(ReadU32Be(archive, static_cast<std::size_t>(offset) + 1u), unpacked)
                << archive_path.u8string() << " entry #" << i;
        }
    }
}

}  // namespace

TEST(ProxyDllSystem, HermeticOutOfProcessLoadForwardingLogIsolationAndMenuAutoPatch) {
    ASSERT_STRNE(PROXY_DLL_PATH, "") << "PROXY_DLL_PATH must be set at build time";
    ASSERT_STRNE(DRIVER_EXE_PATH, "") << "DRIVER_EXE_PATH must be set at build time";
    ASSERT_STRNE(EXPECTED_BANNER, "") << "EXPECTED_BANNER must be set at build time";

    const fs::path built_dll = fs::u8path(PROXY_DLL_PATH);
    const fs::path driver_exe = fs::u8path(DRIVER_EXE_PATH);
    ASSERT_TRUE(fs::exists(built_dll)) << "Built winmm.dll missing: " << built_dll.u8string();
    ASSERT_TRUE(fs::exists(driver_exe)) << "Built driver missing: " << driver_exe.u8string();

    const ScopedTempDir sandbox("shin_st_hermetic");
    const fs::path launcher_cwd = sandbox.path() / "launcher_cwd";
    const fs::path game_data = sandbox.path() / "game_data";
    fs::create_directories(launcher_cwd);
    fs::create_directories(game_data / "Data");

    const fs::path staged_dll = game_data / "winmm.dll";
    fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing);

    const Bytes orig_s0 = {0x00u, 0x7Fu, 0x80u, 0xFFu, 'S', 'Y', 'S', 'D', '_', 'J', 'P'};
    const Bytes repl_s0 = {0x00u, 0x7Fu, 0x80u, 0xFFu, 'S', 'Y', 'S', 'D', '_', 'E', 'N', '!'};
    const Bytes orig_b0 = {'D', 'D', 'W', 'u', 'H', 'X', 'B', 0x00u, 'J', 'P'};
    const Bytes repl_b0 = {'D', 'D', 'W', 'u', 'H', 'X', 'B', 0x00u, 'E', 'N', '_', 'O', 'K'};

    const Bytes orig_sin = BuildDdp2({orig_s0});
    const Bytes orig_boot = BuildDdp2({orig_b0});
    const Bytes expected_sin = BuildDdp2({repl_s0});
    const Bytes expected_boot = BuildDdp2({repl_b0});
    const Bytes patch_blob = BuildSinglePairShinMenu(
        orig_sin, orig_s0, repl_s0, orig_boot, orig_b0, repl_b0);

    WriteBinaryFile(game_data / "Data" / "sin_sysd.dat", orig_sin);
    WriteBinaryFile(game_data / "Bootup.dat", orig_boot);
    WriteBinaryFile(game_data / "menu_patch.bin", patch_blob);

    // Launch 1: CWD is launcher_cwd != game_data (dll_dir).
    DWORD exit_code = kSentinelExitCode;
    ASSERT_TRUE(RunDriverExe(driver_exe, staged_dll, launcher_cwd, &exit_code))
        << "shingakkou_driver.exe failed to spawn or timed out (gle=" << GetLastError() << ")";
    EXPECT_EQ(exit_code, 0u) << "shingakkou_driver.exe returned non-zero exit code";

    const fs::path dll_log = game_data / "proxy_log.txt";
    const fs::path cwd_log = launcher_cwd / "proxy_log.txt";
    EXPECT_TRUE(fs::exists(dll_log)) << "Expected log in dll_dir: " << dll_log.u8string();
    EXPECT_FALSE(fs::exists(cwd_log)) << "Log must NOT pollute launcher CWD: " << cwd_log.u8string();

    const std::string log = ReadTextFile(dll_log);
    ASSERT_FALSE(log.empty());
    EXPECT_NE(log.find(EXPECTED_BANNER), std::string::npos) << log;
    EXPECT_NE(log.find("Proxy: loaded real winmm.dll"), std::string::npos) << log;
    EXPECT_NE(log.find("HookGate: EDITION ="), std::string::npos) << log;
    EXPECT_NE(log.find("HookGate: UNKNOWN EXE BUILD -- hooks NOT installed"), std::string::npos)
        << log;
    EXPECT_NE(log.find("=== Shingakkou Proxy DLL unloaded ==="), std::string::npos) << log;

    // Verify out-of-process first-launch menu auto-patching + 100%-entry DDP2 structure.
    EXPECT_EQ(ReadBinaryFile(game_data / "Data" / "sin_sysd.dat"), expected_sin);
    EXPECT_EQ(ReadBinaryFile(game_data / "Bootup.dat"), expected_boot);
    EXPECT_EQ(ReadBinaryFile(game_data / "Data" / "sin_sysd.dat.bak"), orig_sin);
    EXPECT_EQ(ReadBinaryFile(game_data / "Bootup.dat.bak"), orig_boot);
    AssertValidDdp2StructureOnDisk(game_data / "Data" / "sin_sysd.dat", 1u);
    AssertValidDdp2StructureOnDisk(game_data / "Bootup.dat", 1u);

    const Bytes sentinel = ReadBinaryFile(game_data / "menu_patch.applied");
    ASSERT_EQ(sentinel.size(), kSentinelFileBytes);
    EXPECT_EQ(std::memcmp(sentinel.data(), "SHINAPLD", 8u), 0);
    EXPECT_EQ(ReadU64Le(sentinel, 24u), patch_blob.size());
    EXPECT_EQ(ReadU64Le(sentinel, 32u), expected_sin.size());
    EXPECT_EQ(ReadU64Le(sentinel, 40u), expected_boot.size());

    // Launch 2: immediate replay hits sentinel fast-path with exit_code == 0.
    DWORD replay_exit_code = kSentinelExitCode;
    ASSERT_TRUE(RunDriverExe(driver_exe, staged_dll, launcher_cwd, &replay_exit_code));
    EXPECT_EQ(replay_exit_code, 0u);
    EXPECT_EQ(ReadBinaryFile(game_data / "Data" / "sin_sysd.dat"), expected_sin);
    EXPECT_EQ(ReadBinaryFile(game_data / "Bootup.dat"), expected_boot);
    EXPECT_FALSE(fs::exists(cwd_log));
}

TEST(ProxyDllSystem, TrackedMenuPatchBinPassesFull46RecordStructuralSweep) {
    ASSERT_STRNE(SHIN_MENU_PATCH_BIN_PATH, "")
        << "SHIN_MENU_PATCH_BIN_PATH must be set at build time";
    const fs::path tracked_patch = fs::u8path(SHIN_MENU_PATCH_BIN_PATH);
    ASSERT_TRUE(fs::exists(tracked_patch))
        << "Tracked repository menu_patch.bin missing: " << tracked_patch.u8string();

    const Bytes blob = ReadBinaryFile(tracked_patch);
    constexpr std::size_t kHeaderBytes = 36u;
    constexpr std::size_t kRecordHeaderBytes = 20u;
    ASSERT_GT(blob.size(), kHeaderBytes);

    ASSERT_EQ(std::memcmp(blob.data(), "SHINMENU", 8u), 0);
    EXPECT_EQ(ReadU32Le(blob, 8u), 1u);
    const std::uint32_t sin_total = ReadU32Le(blob, 12u);
    const std::uint32_t sin_orig_size = ReadU32Le(blob, 16u);
    const std::uint32_t sin_rec_count = ReadU32Le(blob, 20u);
    const std::uint32_t boot_total = ReadU32Le(blob, 24u);
    const std::uint32_t boot_orig_size = ReadU32Le(blob, 28u);
    const std::uint32_t boot_rec_count = ReadU32Le(blob, 32u);

    EXPECT_EQ(sin_total, 229u);
    EXPECT_EQ(sin_orig_size, 13486629u);
    EXPECT_EQ(sin_rec_count, 37u);
    EXPECT_EQ(boot_total, 18u);
    EXPECT_EQ(boot_orig_size, 48447u);
    EXPECT_EQ(boot_rec_count, 9u);

    const std::uint32_t total_records = sin_rec_count + boot_rec_count;
    ASSERT_EQ(total_records, 46u);

    std::size_t cursor = kHeaderBytes;
    std::uint32_t observed_sin_records = 0u;
    std::uint32_t observed_boot_records = 0u;
    std::set<std::pair<std::uint32_t, std::uint32_t>> unique_slots;

    for (std::uint32_t r = 0u; r < total_records; ++r) {
        ASSERT_LE(cursor + kRecordHeaderBytes, blob.size()) << "record #" << r;
        const std::uint32_t archive_id = ReadU32Le(blob, cursor);
        const std::uint32_t entry_index = ReadU32Le(blob, cursor + 4u);
        const std::uint32_t new_raw_size = ReadU32Le(blob, cursor + 12u);

        ASSERT_TRUE(archive_id == 0u || archive_id == 1u) << "record #" << r;
        if (archive_id == 0u) {
            EXPECT_LT(entry_index, sin_total) << "record #" << r;
            ++observed_sin_records;
        } else {
            EXPECT_LT(entry_index, boot_total) << "record #" << r;
            ++observed_boot_records;
        }

        const auto [it, inserted] = unique_slots.emplace(archive_id, entry_index);
        EXPECT_TRUE(inserted)
            << "Duplicate (archive_id=" << archive_id << ", entry_index=" << entry_index << ")";

        ASSERT_GT(new_raw_size, 0u) << "record #" << r;
        ASSERT_LE(static_cast<std::size_t>(new_raw_size),
                  blob.size() - (cursor + kRecordHeaderBytes))
            << "record #" << r;
        cursor += kRecordHeaderBytes + static_cast<std::size_t>(new_raw_size);
    }

    EXPECT_EQ(observed_sin_records, 37u);
    EXPECT_EQ(observed_boot_records, 9u);
    EXPECT_EQ(cursor, blob.size());
}

TEST(ProxyDllSystem, HermeticProtectedEditionOutOfProcessPatchesSinSysdOnlyAndDefersHooks) {
    ASSERT_STRNE(PROXY_DLL_PATH, "") << "PROXY_DLL_PATH must be set at build time";
    ASSERT_STRNE(DRIVER_EXE_PATH, "") << "DRIVER_EXE_PATH must be set at build time";
    ASSERT_STRNE(EXPECTED_BANNER, "") << "EXPECTED_BANNER must be set at build time";

    const fs::path built_dll = fs::u8path(PROXY_DLL_PATH);
    const fs::path driver_exe = fs::u8path(DRIVER_EXE_PATH);
    ASSERT_TRUE(fs::exists(built_dll)) << "Built winmm.dll missing: " << built_dll.u8string();
    ASSERT_TRUE(fs::exists(driver_exe)) << "Built driver missing: " << driver_exe.u8string();

    const ScopedTempDir sandbox("shin_st_protected");
    const fs::path launcher_cwd = sandbox.path() / "launcher_cwd";
    const fs::path game_data = sandbox.path() / "game_data";
    fs::create_directories(launcher_cwd);
    fs::create_directories(game_data / "Data");

    const fs::path staged_dll = game_data / "winmm.dll";
    fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing);

    // Entry #0 matches reference and is patched; entry #1 differs in DLsite and is
    // kept as shipped; Bootup.dat is expected in menu_patch.bin's header (1 record)
    // yet absent on disk (as in DLsite's Enigma VFS).
    const Bytes s0_orig = {0x00u, 0x02u, 0x7Fu, 0x80u, 0xFFu, 'T', 'G', 'A', '_', '0'};
    const Bytes s0_repl = {0x00u, 0x02u, 0x7Fu, 0x80u, 0xFFu, 'T', 'G', 'A', '_', 'E', 'N'};
    const Bytes s1_plain_ref = {'V', 'O', 'I', 'C', 'E', '_', 'P', 'L', 'A', 'T', 'E'};
    const Bytes s1_dlsite_orig = {'U', 'N', 'V', 'O', 'I', 'C', 'E', 'D', '_', 'D', 'L'};
    const Bytes s1_repl = {'V', 'O', 'I', 'C', 'E', '_', 'E', 'N'};
    const Bytes b0_orig = {'D', 'D', 'W', 'u', 'H', 'X', 'B', 0x00u, 'J', 'P'};
    const Bytes b0_repl = {'D', 'D', 'W', 'u', 'H', 'X', 'B', 0x00u, 'E', 'N'};

    const Bytes plain_ref_sin = BuildDdp2({s0_orig, s1_plain_ref});
    const Bytes dlsite_orig_sin = BuildDdp2({s0_orig, s1_dlsite_orig});
    const Bytes expected_dlsite_sin = BuildDdp2({s0_repl, s1_dlsite_orig});
    const Bytes orig_boot = BuildDdp2({b0_orig});

    const Bytes patch_blob = BuildShinMenuPatch(
        plain_ref_sin,
        2u,
        {{0u, s0_orig, s0_repl}, {1u, s1_plain_ref, s1_repl}},
        orig_boot,
        1u,
        {{0u, b0_orig, b0_repl}});

    WriteBinaryFile(game_data / "Data" / "sin_sysd.dat", dlsite_orig_sin);
    WriteBinaryFile(game_data / "menu_patch.bin", patch_blob);
    ASSERT_FALSE(fs::exists(game_data / "Bootup.dat"));

    DWORD exit_code = kSentinelExitCode;
    ASSERT_TRUE(RunDriverExe(
        driver_exe, staged_dll, launcher_cwd, &exit_code, /*simulate_protected_pe=*/true))
        << "shingakkou_driver.exe --simulate-protected-pe failed to spawn or timed out";
    EXPECT_EQ(exit_code, 0u);

    const fs::path dll_log = game_data / "proxy_log.txt";
    EXPECT_TRUE(fs::exists(dll_log));
    EXPECT_FALSE(fs::exists(launcher_cwd / "proxy_log.txt"));

    const std::string log = ReadTextFile(dll_log);
    ASSERT_FALSE(log.empty());
    EXPECT_NE(log.find(EXPECTED_BANNER), std::string::npos) << log;
    EXPECT_NE(log.find("Proxy: loaded real winmm.dll"), std::string::npos) << log;
    EXPECT_NE(log.find("HookGate: EDITION = protected"), std::string::npos) << log;
    EXPECT_NE(log.find("MenuAutoPatch: kept 1 entry as shipped"), std::string::npos) << log;
    EXPECT_NE(log.find("MenuAutoPatch: patched sin_sysd.dat"), std::string::npos) << log;
    EXPECT_NE(log.find("Bootup.dat skipped"), std::string::npos) << log;
    EXPECT_NE(log.find("HookGate: main module still packed -- deferring install"),
              std::string::npos)
        << log;
    EXPECT_NE(log.find("=== Shingakkou Proxy DLL unloaded ==="), std::string::npos) << log;

    EXPECT_FALSE(fs::exists(game_data / "Bootup.dat"));
    EXPECT_FALSE(fs::exists(game_data / "Bootup.dat.bak"));
    EXPECT_EQ(ReadBinaryFile(game_data / "Data" / "sin_sysd.dat.bak"), dlsite_orig_sin);
    EXPECT_EQ(ReadBinaryFile(game_data / "Data" / "sin_sysd.dat"), expected_dlsite_sin);
    AssertValidDdp2StructureOnDisk(game_data / "Data" / "sin_sysd.dat", 2u);

    const Bytes sentinel = ReadBinaryFile(game_data / "menu_patch.applied");
    ASSERT_EQ(sentinel.size(), kSentinelFileBytes);
    EXPECT_EQ(std::memcmp(sentinel.data(), "SHINAPLD", 8u), 0);
    EXPECT_EQ(ReadU64Le(sentinel, 24u), patch_blob.size());
    EXPECT_EQ(ReadU64Le(sentinel, 32u), expected_dlsite_sin.size());
    EXPECT_EQ(ReadU64Le(sentinel, 40u), 0u);

    // Launch 2 replay under --simulate-protected-pe hits the silent kAlreadyUpToDate
    // sentinel fast-path (second session logs loaded+unloaded with 0 re-patch lines).
    const std::size_t launch1_log_len = log.size();
    DWORD replay_exit = kSentinelExitCode;
    ASSERT_TRUE(RunDriverExe(
        driver_exe, staged_dll, launcher_cwd, &replay_exit, /*simulate_protected_pe=*/true));
    EXPECT_EQ(replay_exit, 0u);
    const std::string full_log = ReadTextFile(dll_log);
    ASSERT_GT(full_log.size(), launch1_log_len);
    const std::string session2_log = full_log.substr(launch1_log_len);
    EXPECT_NE(session2_log.find(EXPECTED_BANNER), std::string::npos) << session2_log;
    EXPECT_NE(session2_log.find("HookGate: EDITION = protected"), std::string::npos)
        << session2_log;
    EXPECT_EQ(session2_log.find("MenuAutoPatch: patched"), std::string::npos) << session2_log;
    EXPECT_NE(session2_log.find("=== Shingakkou Proxy DLL unloaded ==="), std::string::npos)
        << session2_log;
    EXPECT_EQ(ReadBinaryFile(game_data / "Data" / "sin_sysd.dat"), expected_dlsite_sin);
}

TEST(ProxyDllSystem, LiveArchiveOutOfProcessAutoPatchWhenGameDirConfigured) {
    ASSERT_STRNE(PROXY_DLL_PATH, "") << "PROXY_DLL_PATH must be set at build time";
    ASSERT_STRNE(DRIVER_EXE_PATH, "") << "DRIVER_EXE_PATH must be set at build time";
    ASSERT_STRNE(SHIN_MENU_PATCH_BIN_PATH, "")
        << "SHIN_MENU_PATCH_BIN_PATH must be set at build time";

    const fs::path built_dll = fs::u8path(PROXY_DLL_PATH);
    const fs::path driver_exe = fs::u8path(DRIVER_EXE_PATH);
    const fs::path tracked_patch = fs::u8path(SHIN_MENU_PATCH_BIN_PATH);

    // Tracked repository artifact: never GTEST_SKIP if missing.
    ASSERT_TRUE(fs::exists(built_dll)) << "Built winmm.dll missing: " << built_dll.u8string();
    ASSERT_TRUE(fs::exists(driver_exe)) << "Built driver missing: " << driver_exe.u8string();
    ASSERT_TRUE(fs::exists(tracked_patch))
        << "Tracked repository menu_patch.bin missing: " << tracked_patch.u8string();
    ASSERT_GT(fs::file_size(tracked_patch), 36u) << tracked_patch.u8string();

    const wchar_t* env_game_dir = _wgetenv(L"VN_GAME_DIR");
    if (env_game_dir == nullptr || env_game_dir[0] == L'\0') {
        GTEST_SKIP() << "Optional environment variable VN_GAME_DIR is not set";
    }

    const fs::path live_root(env_game_dir);
    ASSERT_TRUE(fs::exists(live_root))
        << "Configured VN_GAME_DIR does not exist: " << live_root.u8string();

    const fs::path sin_bak_src = live_root / "Data" / "sin_sysd.dat.bak";
    const fs::path boot_bak_src = live_root / "Bootup.dat.bak";
    if (!fs::exists(sin_bak_src)) {
        GTEST_SKIP() << "Optional live backup archive missing at: " << sin_bak_src.u8string();
    }

    const ScopedTempDir sandbox("shin_st_live_archive");
    const fs::path launcher_cwd = sandbox.path() / "launcher_cwd";
    const fs::path game_data = sandbox.path() / "game_data";
    fs::create_directories(launcher_cwd);
    fs::create_directories(game_data / "Data");

    const fs::path staged_dll = game_data / "winmm.dll";
    const fs::path staged_sin = game_data / "Data" / "sin_sysd.dat";
    const fs::path staged_boot = game_data / "Bootup.dat";

    fs::copy_file(built_dll, staged_dll, fs::copy_options::overwrite_existing);
    fs::copy_file(tracked_patch, game_data / "menu_patch.bin", fs::copy_options::overwrite_existing);
    fs::copy_file(sin_bak_src, staged_sin, fs::copy_options::overwrite_existing);

    const bool has_plain_bootup = fs::exists(boot_bak_src);
    if (has_plain_bootup) {
        fs::copy_file(boot_bak_src, staged_boot, fs::copy_options::overwrite_existing);
    } else {
        std::cout << "[ NOTE     ] Bootup.dat.bak absent at " << boot_bak_src.u8string()
                  << " (DLsite sin_sysd-only install); running protected-edition out-of-process "
                     "auto-patch verification\n";
    }

    const std::uintmax_t orig_sin_bytes = fs::file_size(sin_bak_src);
    const bool simulate_protected = !has_plain_bootup;

    DWORD exit_code = kSentinelExitCode;
    ASSERT_TRUE(RunDriverExe(driver_exe, staged_dll, launcher_cwd, &exit_code, simulate_protected))
        << "shingakkou_driver.exe failed to spawn or timed out";
    EXPECT_EQ(exit_code, 0u);

    const fs::path dll_log = game_data / "proxy_log.txt";
    EXPECT_TRUE(fs::exists(dll_log));
    EXPECT_FALSE(fs::exists(launcher_cwd / "proxy_log.txt"));

    const std::string log = ReadTextFile(dll_log);
    EXPECT_NE(log.find(EXPECTED_BANNER), std::string::npos) << log;
    EXPECT_NE(log.find("Proxy: loaded real winmm.dll"), std::string::npos) << log;
    EXPECT_NE(log.find("=== Shingakkou Proxy DLL unloaded ==="), std::string::npos) << log;

    if (has_plain_bootup) {
        EXPECT_NE(log.find("HookGate: UNKNOWN EXE BUILD -- hooks NOT installed"),
                  std::string::npos)
            << log;

        const std::uintmax_t orig_boot_bytes = fs::file_size(boot_bak_src);
        EXPECT_TRUE(fs::exists(game_data / "Data" / "sin_sysd.dat.bak"));
        EXPECT_TRUE(fs::exists(game_data / "Bootup.dat.bak"));
        EXPECT_EQ(fs::file_size(game_data / "Data" / "sin_sysd.dat.bak"), orig_sin_bytes);
        EXPECT_EQ(fs::file_size(game_data / "Bootup.dat.bak"), orig_boot_bytes);
        EXPECT_EQ(fs::file_size(staged_sin), 20928356u);
        EXPECT_EQ(fs::file_size(staged_boot), 58961u);
        AssertValidDdp2StructureOnDisk(staged_sin, 229u);
        AssertValidDdp2StructureOnDisk(staged_boot, 18u);

        const Bytes sentinel = ReadBinaryFile(game_data / "menu_patch.applied");
        ASSERT_EQ(sentinel.size(), kSentinelFileBytes);
        EXPECT_EQ(std::memcmp(sentinel.data(), "SHINAPLD", 8u), 0);
        EXPECT_EQ(ReadU64Le(sentinel, 32u), fs::file_size(staged_sin));
        EXPECT_EQ(ReadU64Le(sentinel, 40u), fs::file_size(staged_boot));
    } else {
        EXPECT_NE(log.find("HookGate: EDITION = protected"), std::string::npos) << log;
        EXPECT_NE(log.find("MenuAutoPatch: kept 7 entries as shipped"), std::string::npos) << log;
        EXPECT_NE(log.find("MenuAutoPatch: patched sin_sysd.dat"), std::string::npos) << log;
        EXPECT_NE(log.find("Bootup.dat skipped"), std::string::npos) << log;
        EXPECT_NE(log.find("HookGate: main module still packed -- deferring install"),
                  std::string::npos)
            << log;

        EXPECT_TRUE(fs::exists(game_data / "Data" / "sin_sysd.dat.bak"));
        EXPECT_EQ(fs::file_size(game_data / "Data" / "sin_sysd.dat.bak"), orig_sin_bytes);
        EXPECT_EQ(fs::file_size(staged_sin), 19973604u);
        EXPECT_GT(fs::file_size(staged_sin), orig_sin_bytes);
        EXPECT_FALSE(fs::exists(staged_boot));
        EXPECT_FALSE(fs::exists(game_data / "Bootup.dat.bak"));
        AssertValidDdp2StructureOnDisk(staged_sin, 229u);

        const Bytes sentinel = ReadBinaryFile(game_data / "menu_patch.applied");
        ASSERT_EQ(sentinel.size(), kSentinelFileBytes);
        EXPECT_EQ(std::memcmp(sentinel.data(), "SHINAPLD", 8u), 0);
        EXPECT_EQ(ReadU64Le(sentinel, 32u), fs::file_size(staged_sin));
        EXPECT_EQ(ReadU64Le(sentinel, 40u), 0u);
    }
}
