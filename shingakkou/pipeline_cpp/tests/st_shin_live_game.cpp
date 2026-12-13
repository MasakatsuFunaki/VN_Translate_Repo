// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Out-of-process System Tests (`ST`) driving every shipped pipeline executable
// (`00_run_all.exe`, `01_extract.exe`, `02_build_tsv.exe`,
// `03_find_narrative_cg.exe`, and `04_patch_menus.exe`) via `CreateProcessW` +
// `WaitForSingleObject`:
//   1. Always-on offline out-of-process CLI journeys for `04_patch_menus.exe`
//      (both Plain and DLsite layouts, including default project/release-bundle
//      `menu_patch.bin` discovery), `02_build_tsv.exe --rebuild-table` (with a
//      100%-row BOM/CRLF/delimiter sweep across the full translated corpus),
//      `00_run_all.exe` (extract -> speaker gate -> cached build_tsv -> deploy
//      with 0 API calls), and `03_find_narrative_cg.exe --repack`.
//   2. Live `VN_GAME_DIR` extraction and menu-patching STs supporting both the
//      Plain voiced edition and the DLsite unvoiced edition without modifying
//      any files inside `VN_GAME_DIR`.

#include "cache/glossary.h"
#include "cg/image.h"
#include "common/util.h"
#include "ddp/ddp_archive.h"
#include "menu/menu_archive_patcher.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <boost/json.hpp>
#include <gtest/gtest.h>
#include <openssl/evp.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

namespace bj = boost::json;
namespace fs = std::filesystem;
using shin::Bytes;
using shin::read_file;
using shin::write_file;

constexpr DWORD kProcessWaitTimeoutMs = 120000U;
constexpr int kExitOk = 0;
constexpr std::size_t kHexCharsPerByte = 2;
constexpr unsigned int kNibbleShift = 4;
constexpr unsigned int kLowNibbleMask = 0x0FU;

constexpr std::size_t kByteOffset1 = 1;
constexpr std::size_t kByteOffset2 = 2;
constexpr std::size_t kByteOffset3 = 3;
constexpr std::size_t kWordBytes = 4;
constexpr std::size_t kByteShift8 = 8;
constexpr std::size_t kByteShift16 = 16;
constexpr std::size_t kByteShift24 = 24;
constexpr std::size_t kDwordShift32 = 32;
constexpr std::uint32_t kByteMask = 0xFFU;

constexpr std::size_t kDdp2HeaderBytes = 32;
constexpr std::size_t kDdp2EntryRecordBytes = 16;
constexpr std::uint32_t kDdp3SingleSectionCount = 1;
constexpr std::uint32_t kDdp3SectionTableEnd = 0x28U;
constexpr std::size_t kDdp3EntryFixedHeaderBytes = 17;

constexpr std::size_t kHxbHeaderBytes = 16;
constexpr std::size_t kHxbLengthHighOffset = 8;
constexpr std::size_t kHxbLengthMidOffset = 9;
constexpr std::size_t kHxbLengthLowOffset = 10;
constexpr std::uint8_t kHxbDialoguePreByte = 0x36U;
constexpr std::uint8_t kHxbChoicePreByte = 0x01U;

constexpr std::size_t kPeDosLfanewOffset = 60;
constexpr std::uint32_t kPeNtHeaderOffset = 128;
constexpr std::uint16_t kPeMachineI386 = 0x014CU;
constexpr std::uint16_t kPeOptionalHeader32Size = 224;
constexpr std::uint16_t kPeOptionalHeader32Magic = 0x010BU;
constexpr std::size_t kPeOptSizeOfImageOffset = 56;
constexpr std::size_t kPeSectionHeaderBytes = 40;
constexpr std::size_t kPeSectionNameBytes = 8;
constexpr std::size_t kPeSectionVirtualSizeOffset = 8;
constexpr std::size_t kPeSectionRawSizeOffset = 16;
constexpr std::uint32_t kPlainSizeOfImage = 0x00098000U;
constexpr std::uint32_t kProtectedSizeOfImage = 0x00120000U;
constexpr std::uint32_t kPlainSectionSize = 0x00040000U;
constexpr std::uint32_t kProtectedSectionVirtualSize = 0x00040000U;
constexpr std::uint32_t kProtectedSectionRawSize = 0x00001000U;

constexpr std::size_t kSentinelExpectedBytes = 48;
constexpr std::uint32_t kSentinelExpectedVersion = 1;
constexpr std::size_t kSentinelVersionOffset = 8;
constexpr std::size_t kSentinelMurmurOffset = 12;
constexpr std::size_t kSentinelFnv64Offset = 16;
constexpr std::size_t kSentinelPatchSizeOffset = 24;
constexpr std::size_t kSentinelSinSysdSizeOffset = 32;
constexpr std::size_t kSentinelBootupSizeOffset = 40;

constexpr std::size_t kUtf8BomBytes = 3;
constexpr std::uint8_t kUtf8Bom0 = 0xEFU;
constexpr std::uint8_t kUtf8Bom1 = 0xBBU;
constexpr std::uint8_t kUtf8Bom2 = 0xBFU;

constexpr std::uintmax_t kExpectedGoldenTsvBytes = 6864235U;
constexpr const char* kExpectedGoldenTsvSha256 =
    "a016754c834fe37580d0258cbfdaca9236f1e4c86e35215a0b7dee7880861549";
constexpr std::size_t kExpectedGoldenTsvMinRows = 40000U;

constexpr std::uintmax_t kExpectedGoldenExtractBytes = 9474419U;
constexpr const char* kExpectedGoldenExtractSha256 =
    "423a35d7079104e10af1332b92f34e29281dc2d8fc184d3fd06e5dec2d933d5f";

constexpr std::uint32_t kExpectedCommittedPatchMurmur32 = 0xE31F5CC1U;
constexpr std::uint64_t kExpectedCommittedPatchFnv64 = 0x394C6DEFBE6C03AFULL;
constexpr std::uint64_t kExpectedCommittedPatchBytes = 10388396ULL;

constexpr std::size_t kExpectedLivePlainSinSysdPatchedSize = 20928356;
constexpr std::size_t kExpectedLivePlainBootupPatchedSize = 58961;
constexpr const char* kExpectedLivePlainSinSysdSha256 =
    "ba84988290db3c5341dcfb2fc70e1087b4947c75b807ef3a629d1ea4e4587417";
constexpr const char* kExpectedLivePlainBootupSha256 =
    "3810178413ab31c8d1355d2b9d84b6e3ecaf69a81924bcda1dd65a671e2a4977";

constexpr std::size_t kExpectedLiveDlsiteSinSysdPatchedSize = 19973604;
constexpr const char* kExpectedLiveDlsiteSinSysdSha256 =
    "57d613011ab2f204f95dfb1f8376e33000381910f3c02ef7301908ca338dd54d";

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view name_utf8)
        : path_(fs::temp_directory_path() / fs::u8path(name_utf8)) {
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

class ScopedWinHandle {
public:
    explicit ScopedWinHandle(HANDLE h) noexcept : handle_(h) {}
    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
    ~ScopedWinHandle() { reset(); }

    bool valid() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }
    HANDLE get() const noexcept { return handle_; }

    void reset() noexcept {
        if (valid()) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
    }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

struct ProcessRunResult {
    int exit_code = -1;
    std::string stdout_text;
    std::string stderr_text;
};

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        throw std::runtime_error("MultiByteToWideChar failed");
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    const int written = MultiByteToWideChar(CP_UTF8,
                                            MB_ERR_INVALID_CHARS,
                                            utf8.data(),
                                            static_cast<int>(utf8.size()),
                                            wide.data(),
                                            needed);
    if (written <= 0) {
        throw std::runtime_error("MultiByteToWideChar failed");
    }
    return wide;
}

void AppendQuotedWindowsArg(std::wstring& out, std::wstring_view arg) {
    bool needs_quotes = arg.empty();
    for (const wchar_t ch : arg) {
        if (ch == L' ' || ch == L'\t' || ch == L'\n' || ch == L'\v' || ch == L'"') {
            needs_quotes = true;
            break;
        }
    }
    if (!needs_quotes) {
        out.append(arg);
        return;
    }

    out.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            out.append(backslashes * 2U + 1U, L'\\');
            out.push_back(L'"');
            backslashes = 0;
            continue;
        }
        out.append(backslashes, L'\\');
        backslashes = 0;
        out.push_back(ch);
    }
    out.append(backslashes * 2U, L'\\');
    out.push_back(L'"');
}

ProcessRunResult RunProcessOutOfProcess(const fs::path& exe_path,
                                        const std::vector<std::string>& utf8_args,
                                        const fs::path& log_dir,
                                        std::string_view log_prefix) {
    const fs::path stdout_path = log_dir / fs::u8path(std::string(log_prefix) + "_stdout.log");
    const fs::path stderr_path = log_dir / fs::u8path(std::string(log_prefix) + "_stderr.log");

    SECURITY_ATTRIBUTES inheritable_sa{};
    inheritable_sa.nLength = sizeof(inheritable_sa);
    inheritable_sa.bInheritHandle = TRUE;

    ScopedWinHandle stdout_handle(CreateFileW(stdout_path.c_str(),
                                              GENERIC_WRITE,
                                              FILE_SHARE_READ | FILE_SHARE_WRITE,
                                              &inheritable_sa,
                                              CREATE_ALWAYS,
                                              FILE_ATTRIBUTE_NORMAL,
                                              nullptr));
    ScopedWinHandle stderr_handle(CreateFileW(stderr_path.c_str(),
                                              GENERIC_WRITE,
                                              FILE_SHARE_READ | FILE_SHARE_WRITE,
                                              &inheritable_sa,
                                              CREATE_ALWAYS,
                                              FILE_ATTRIBUTE_NORMAL,
                                              nullptr));
    if (!stdout_handle.valid() || !stderr_handle.valid()) {
        throw std::runtime_error("Failed to create redirected log files for child process");
    }

    const std::wstring exe_w = exe_path.wstring();
    std::wstring cmd_w;
    AppendQuotedWindowsArg(cmd_w, exe_w);
    for (const std::string& arg : utf8_args) {
        cmd_w.push_back(L' ');
        AppendQuotedWindowsArg(cmd_w, Utf8ToWide(arg));
    }

    STARTUPINFOW startup_info{};
    startup_info.cb = sizeof(startup_info);
    startup_info.dwFlags = STARTF_USESTDHANDLES;
    startup_info.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup_info.hStdOutput = stdout_handle.get();
    startup_info.hStdError = stderr_handle.get();

    PROCESS_INFORMATION proc_info{};
    const BOOL created = CreateProcessW(exe_w.c_str(),
                                        cmd_w.data(),
                                        nullptr,
                                        nullptr,
                                        TRUE,
                                        0,
                                        nullptr,
                                        nullptr,
                                        &startup_info,
                                        &proc_info);
    stdout_handle.reset();
    stderr_handle.reset();
    if (!created) {
        const DWORD err = GetLastError();
        throw std::runtime_error("CreateProcessW failed for " + exe_path.u8string() +
                                 " (error " + std::to_string(err) + ")");
    }

    ScopedWinHandle process_handle(proc_info.hProcess);
    ScopedWinHandle thread_handle(proc_info.hThread);

    const DWORD wait_rc = WaitForSingleObject(process_handle.get(), kProcessWaitTimeoutMs);
    if (wait_rc != WAIT_OBJECT_0) {
        TerminateProcess(process_handle.get(), 1U);
        throw std::runtime_error("WaitForSingleObject timed out or failed for " +
                                 exe_path.u8string() + " (rc=" + std::to_string(wait_rc) + ")");
    }

    DWORD raw_exit_code = 0;
    if (!GetExitCodeProcess(process_handle.get(), &raw_exit_code)) {
        throw std::runtime_error("GetExitCodeProcess failed for " + exe_path.u8string());
    }

    const Bytes stdout_bytes = read_file(stdout_path.u8string());
    const Bytes stderr_bytes = read_file(stderr_path.u8string());
    ProcessRunResult res;
    res.exit_code = static_cast<int>(raw_exit_code);
    res.stdout_text.assign(reinterpret_cast<const char*>(stdout_bytes.data()),
                           stdout_bytes.size());
    res.stderr_text.assign(reinterpret_cast<const char*>(stderr_bytes.data()),
                           stderr_bytes.size());
    return res;
}

std::string ComputeSha256Hex(const Bytes& raw) {
    unsigned char md[EVP_MAX_MD_SIZE] = {};
    unsigned int md_len = 0;
    EVP_Digest(raw.data(), raw.size(), md, &md_len, EVP_sha256(), nullptr);
    static constexpr const char* kHexDigits = "0123456789abcdef";
    std::string out;
    out.reserve(static_cast<std::size_t>(md_len) * kHexCharsPerByte);
    for (unsigned int i = 0; i < md_len; ++i) {
        out += kHexDigits[md[i] >> kNibbleShift];
        out += kHexDigits[md[i] & kLowNibbleMask];
    }
    return out;
}

void AppendU16Le(Bytes& dst, std::uint16_t value) {
    dst.push_back(static_cast<std::uint8_t>(value & kByteMask));
    dst.push_back(static_cast<std::uint8_t>((value >> kByteShift8) & kByteMask));
}

void AppendU32Le(Bytes& dst, std::uint32_t value) {
    dst.push_back(static_cast<std::uint8_t>(value & kByteMask));
    dst.push_back(static_cast<std::uint8_t>((value >> kByteShift8) & kByteMask));
    dst.push_back(static_cast<std::uint8_t>((value >> kByteShift16) & kByteMask));
    dst.push_back(static_cast<std::uint8_t>((value >> kByteShift24) & kByteMask));
}

void WriteU32LeAt(Bytes& dst, std::size_t offset, std::uint32_t value) {
    dst[offset] = static_cast<std::uint8_t>(value & kByteMask);
    dst[offset + kByteOffset1] = static_cast<std::uint8_t>((value >> kByteShift8) & kByteMask);
    dst[offset + kByteOffset2] = static_cast<std::uint8_t>((value >> kByteShift16) & kByteMask);
    dst[offset + kByteOffset3] = static_cast<std::uint8_t>((value >> kByteShift24) & kByteMask);
}

std::uint32_t ReadU32LeAt(const Bytes& data, std::size_t offset) {
    return static_cast<std::uint32_t>(data[offset]) |
           (static_cast<std::uint32_t>(data[offset + kByteOffset1]) << kByteShift8) |
           (static_cast<std::uint32_t>(data[offset + kByteOffset2]) << kByteShift16) |
           (static_cast<std::uint32_t>(data[offset + kByteOffset3]) << kByteShift24);
}

std::uint64_t ReadU64LeAt(const Bytes& data, std::size_t offset) {
    return static_cast<std::uint64_t>(ReadU32LeAt(data, offset)) |
           (static_cast<std::uint64_t>(ReadU32LeAt(data, offset + kWordBytes)) << kDwordShift32);
}

Bytes BuildDdp2ArchiveFromPayloads(const std::vector<Bytes>& raw_payloads) {
    Bytes archive;
    archive.insert(archive.end(), {'D', 'D', 'P', '2'});
    AppendU32Le(archive, static_cast<std::uint32_t>(raw_payloads.size()));
    while (archive.size() < kDdp2HeaderBytes) {
        archive.push_back(0U);
    }

    std::vector<Bytes> packed_payloads;
    packed_payloads.reserve(raw_payloads.size());
    for (const Bytes& raw : raw_payloads) {
        packed_payloads.push_back(shin::ddp::shs_wrap(raw));
    }

    std::uint32_t current_offset = static_cast<std::uint32_t>(
        kDdp2HeaderBytes + raw_payloads.size() * kDdp2EntryRecordBytes);
    for (std::size_t i = 0; i < raw_payloads.size(); ++i) {
        AppendU32Le(archive, current_offset);
        AppendU32Le(archive, static_cast<std::uint32_t>(raw_payloads[i].size()));
        AppendU32Le(archive, static_cast<std::uint32_t>(packed_payloads[i].size()));
        AppendU32Le(archive, 0U);
        current_offset += static_cast<std::uint32_t>(packed_payloads[i].size());
    }
    for (const Bytes& packed : packed_payloads) {
        archive.insert(archive.end(), packed.begin(), packed.end());
    }
    return archive;
}

Bytes BuildDdp3ArchiveFromNamedPayloads(
    const std::vector<std::pair<std::string, Bytes>>& named_raw_entries) {
    std::vector<Bytes> utf16_names;
    std::vector<Bytes> wrapped_payloads;
    std::uint32_t section_block_bytes = 0U;
    for (const auto& [name, raw] : named_raw_entries) {
        Bytes name_bytes;
        for (char ch : name) {
            name_bytes.push_back(static_cast<std::uint8_t>(ch));
            name_bytes.push_back(0U);
        }
        utf16_names.push_back(std::move(name_bytes));
        wrapped_payloads.push_back(shin::ddp::shs_wrap(raw));
        section_block_bytes +=
            static_cast<std::uint32_t>(kDdp3EntryFixedHeaderBytes + utf16_names.back().size());
    }

    const std::uint32_t data_start = kDdp3SectionTableEnd + section_block_bytes + 0x40U;
    Bytes out = {'D', 'D', 'P', '3'};
    AppendU32Le(out, kDdp3SingleSectionCount);
    AppendU32Le(out, data_start);
    out.resize(kDdp2HeaderBytes, 0U);
    AppendU32Le(out, section_block_bytes);
    AppendU32Le(out, kDdp3SectionTableEnd);

    std::uint32_t cursor = data_start;
    for (std::size_t i = 0; i < named_raw_entries.size(); ++i) {
        out.push_back(
            static_cast<std::uint8_t>(kDdp3EntryFixedHeaderBytes + utf16_names[i].size()));
        AppendU32Le(out, cursor);
        AppendU32Le(out, static_cast<std::uint32_t>(named_raw_entries[i].second.size()));
        AppendU32Le(out, static_cast<std::uint32_t>(wrapped_payloads[i].size()));
        AppendU32Le(out, 0U);
        out.insert(out.end(), utf16_names[i].begin(), utf16_names[i].end());
        cursor += static_cast<std::uint32_t>(wrapped_payloads[i].size());
    }
    out.resize(data_start, 0U);
    for (const Bytes& wrapped : wrapped_payloads) {
        out.insert(out.end(), wrapped.begin(), wrapped.end());
    }
    return out;
}

void AppendHxbUtf16Record(Bytes& hxb_body, std::uint8_t pre_byte, std::string_view utf8_text) {
    hxb_body.push_back(pre_byte);
    hxb_body.insert(hxb_body.end(), {0xFFU, 0x01U, 0x80U});
    const std::wstring wide = Utf8ToWide(utf8_text);
    for (wchar_t ch : wide) {
        AppendU16Le(hxb_body, static_cast<std::uint16_t>(ch));
    }
    AppendU16Le(hxb_body, 0U);
}

Bytes BuildEncryptedHxbScript(const Bytes& body) {
    Bytes plain(kHxbHeaderBytes, 0U);
    const char magic[] = "DDWuHXB";
    for (std::size_t i = 0; i < sizeof(magic) - 1U; ++i) {
        plain[i] = static_cast<std::uint8_t>(magic[i]);
    }
    plain.insert(plain.end(), body.begin(), body.end());
    const std::size_t total_len = plain.size();
    plain[kHxbLengthHighOffset] = static_cast<std::uint8_t>((total_len >> kByteShift16) & kByteMask);
    plain[kHxbLengthMidOffset] = static_cast<std::uint8_t>((total_len >> kByteShift8) & kByteMask);
    plain[kHxbLengthLowOffset] = static_cast<std::uint8_t>(total_len & kByteMask);
    return shin::ddp::decrypt_hxb(plain);
}

Bytes MakeSyntheticPeExecutable(std::uint32_t size_of_image,
                                const std::array<char, kPeSectionNameBytes>& first_sec_name,
                                std::uint32_t first_virtual_size,
                                std::uint32_t first_raw_size) {
    Bytes pe(kPeNtHeaderOffset, 0U);
    pe[0] = static_cast<std::uint8_t>('M');
    pe[kByteOffset1] = static_cast<std::uint8_t>('Z');
    WriteU32LeAt(pe, kPeDosLfanewOffset, kPeNtHeaderOffset);

    pe.insert(pe.end(), {'P', 'E', 0U, 0U});
    AppendU16Le(pe, kPeMachineI386);
    AppendU16Le(pe, 1U);
    AppendU32Le(pe, 0U);
    AppendU32Le(pe, 0U);
    AppendU32Le(pe, 0U);
    AppendU16Le(pe, kPeOptionalHeader32Size);
    AppendU16Le(pe, 0x0102U);

    Bytes opt(kPeOptionalHeader32Size, 0U);
    opt[0] = static_cast<std::uint8_t>(kPeOptionalHeader32Magic & kByteMask);
    opt[kByteOffset1] =
        static_cast<std::uint8_t>((kPeOptionalHeader32Magic >> kByteShift8) & kByteMask);
    WriteU32LeAt(opt, kPeOptSizeOfImageOffset, size_of_image);
    pe.insert(pe.end(), opt.begin(), opt.end());

    Bytes sec(kPeSectionHeaderBytes, 0U);
    for (std::size_t i = 0; i < kPeSectionNameBytes; ++i) {
        sec[i] = static_cast<std::uint8_t>(first_sec_name[i]);
    }
    WriteU32LeAt(sec, kPeSectionVirtualSizeOffset, first_virtual_size);
    WriteU32LeAt(sec, kPeSectionRawSizeOffset, first_raw_size);
    pe.insert(pe.end(), sec.begin(), sec.end());
    return pe;
}

Bytes MakeMinimalValidTga24(std::uint8_t blue, std::uint8_t green, std::uint8_t red) {
    shin::menu::TgaHeaderInfo hdr;
    hdr.image_type = shin::menu::kTgaImageTypeRleTrueColor;
    hdr.width = 4U;
    hdr.height = 2U;
    hdr.bpp = shin::menu::kTgaBitDepth24;
    hdr.descriptor = 0x00U;
    Bytes pixels;
    for (std::size_t i = 0; i < 8U; ++i) {
        pixels.insert(pixels.end(), {blue, green, red});
    }
    return shin::menu::EncodeTga(hdr, pixels);
}

// Scans 100% of bytes and rows in a runtime translation_table.tsv without
// early-break sampling: verifies UTF-8 BOM, zero NUL bytes, strict CRLF line
// endings, exact 1 tab separator per row, and non-empty JP and EN columns.
std::size_t ValidateFullTsvWireInvariants(const Bytes& tsv_bytes) {
    if (tsv_bytes.size() <= kUtf8BomBytes ||
        tsv_bytes[0] != kUtf8Bom0 ||
        tsv_bytes[1] != kUtf8Bom1 ||
        tsv_bytes[2] != kUtf8Bom2) {
        ADD_FAILURE() << "TSV missing UTF-8 BOM";
        return 0;
    }

    std::size_t row_count = 0;
    std::size_t row_start = kUtf8BomBytes;
    std::size_t tab_count = 0;
    std::size_t first_tab_pos = 0;

    for (std::size_t i = kUtf8BomBytes; i < tsv_bytes.size(); ++i) {
        const std::uint8_t b = tsv_bytes[i];
        if (b == 0U) {
            ADD_FAILURE() << "Unexpected NUL byte in TSV at offset " << i;
            return 0;
        }
        if (b == static_cast<std::uint8_t>('\t')) {
            if (tab_count == 0U) {
                first_tab_pos = i;
            }
            ++tab_count;
            continue;
        }
        if (b == static_cast<std::uint8_t>('\r')) {
            if (i + 1U >= tsv_bytes.size() ||
                tsv_bytes[i + 1U] != static_cast<std::uint8_t>('\n')) {
                ADD_FAILURE() << "Bare CR without LF in TSV at offset " << i;
                return 0;
            }
            if (tab_count != 1U) {
                ADD_FAILURE() << "Row " << row_count << " has " << tab_count
                              << " tabs (expected 1)";
                return 0;
            }
            if (first_tab_pos == row_start || first_tab_pos + 1U == i) {
                ADD_FAILURE() << "Row " << row_count << " has empty JP or EN column";
                return 0;
            }
            ++row_count;
            ++i;
            row_start = i + 1U;
            tab_count = 0U;
            continue;
        }
        if (b == static_cast<std::uint8_t>('\n')) {
            ADD_FAILURE() << "Bare LF without CR in TSV at offset " << i;
            return 0;
        }
    }

    if (row_start != tsv_bytes.size()) {
        ADD_FAILURE() << "Trailing unterminated TSV row without CRLF";
        return 0;
    }
    return row_count;
}

}  // namespace

TEST(PatchMenusCli, PatchMenusCliOfflinePlainAndDlsiteLayouts) {
    const fs::path patch_menus_exe = fs::u8path(SHIN_PATCH_MENUS_EXE_PATH);
    ASSERT_TRUE(fs::is_regular_file(patch_menus_exe))
        << "Missing built 04_patch_menus.exe at: " << patch_menus_exe.u8string();

    const ScopedTempDir scratch("shin_st_offline_cli");
    const fs::path log_dir = scratch.path() / "logs";
    fs::create_directories(log_dir);

    const Bytes orig_tga = MakeMinimalValidTga24(0x10U, 0x20U, 0x30U);
    const Bytes untouched_plain = {'U', 'N', 'T', 'O', 'U', 'C', 'H', 'E', 'D'};
    const Bytes orig_voice_csv = {'V', 'O', 'I', 'C', 'E', ',', '"', 'J', 'P', '"', '\r', '\n'};
    const Bytes plain_orig_sin_sysd =
        BuildDdp2ArchiveFromPayloads({orig_tga, untouched_plain, orig_voice_csv});

    const Bytes orig_boot0 = {'B', 'O', 'O', 'T', '_', '0', '_', 'J', 'P'};
    const Bytes orig_boot1 = {'B', 'O', 'O', 'T', '_', '1', '_', 'J', 'P'};
    const Bytes plain_orig_bootup = BuildDdp2ArchiveFromPayloads({orig_boot0, orig_boot1});

    const Bytes repl_tga = MakeMinimalValidTga24(0xAAU, 0xBBU, 0xCCU);
    const Bytes repl_voice_csv = {'V', 'O', 'I', 'C', 'E', ',', '"', 'E', 'N', '"', '\r', '\n'};
    const Bytes repl_boot0 = {'B', 'O', 'O', 'T', '_', '0', '_', 'E', 'N'};
    const Bytes repl_boot1 = {'B', 'O', 'O', 'T', '_', '1', '_', 'E', 'N'};

    const Bytes shared_patch_blob = shin::menu::BuildXorMenuPatchBlob(
        plain_orig_sin_sysd,
        {{0U, repl_tga}, {2U, repl_voice_csv}},
        plain_orig_bootup,
        {{0U, repl_boot0}, {1U, repl_boot1}});

    // 1. Plain layout out-of-process CLI run with deployed <game_dir>/menu_patch.bin.
    const fs::path plain_dir = scratch.path() / "plain_install";
    fs::create_directories(plain_dir / "Data");
    write_file((plain_dir / fs::u8path("神学校.exe")).u8string(),
               MakeSyntheticPeExecutable(kPlainSizeOfImage,
                                         {'.', 't', 'e', 'x', 't', 0, 0, 0},
                                         kPlainSectionSize,
                                         kPlainSectionSize));
    write_file((plain_dir / "Data" / "sin_sysd.dat").u8string(), plain_orig_sin_sysd);
    write_file((plain_dir / "Bootup.dat").u8string(), plain_orig_bootup);
    write_file((plain_dir / "menu_patch.bin").u8string(), shared_patch_blob);

    const ProcessRunResult plain_run = RunProcessOutOfProcess(
        patch_menus_exe,
        {"--game-dir", plain_dir.u8string(), "--verify"},
        log_dir,
        "offline_plain");
    ASSERT_EQ(plain_run.exit_code, kExitOk)
        << "stdout:\n" << plain_run.stdout_text << "\nstderr:\n" << plain_run.stderr_text;
    EXPECT_TRUE(plain_run.stderr_text.empty()) << plain_run.stderr_text;
    EXPECT_NE(plain_run.stdout_text.find(
                  "Patched sin_sysd.dat (1 TGAs, 1 CSVs, 0 raw of 3 entries) and Bootup.dat (2 of "
                  "2 entries) [VERIFIED]"),
              std::string::npos)
        << plain_run.stdout_text;

    const Bytes expected_plain_sin_sysd =
        BuildDdp2ArchiveFromPayloads({repl_tga, untouched_plain, repl_voice_csv});
    const Bytes expected_plain_bootup = BuildDdp2ArchiveFromPayloads({repl_boot0, repl_boot1});
    EXPECT_EQ(read_file((plain_dir / "Data" / "sin_sysd.dat.bak").u8string()), plain_orig_sin_sysd);
    EXPECT_EQ(read_file((plain_dir / "Bootup.dat.bak").u8string()), plain_orig_bootup);
    EXPECT_EQ(read_file((plain_dir / "Data" / "sin_sysd.dat").u8string()), expected_plain_sin_sysd);
    EXPECT_EQ(read_file((plain_dir / "Bootup.dat").u8string()), expected_plain_bootup);

    const Bytes plain_sentinel = read_file((plain_dir / "menu_patch.applied").u8string());
    ASSERT_EQ(plain_sentinel.size(), kSentinelExpectedBytes);
    EXPECT_EQ(std::memcmp(plain_sentinel.data(), "SHINAPLD", 8), 0);
    EXPECT_EQ(ReadU32LeAt(plain_sentinel, kSentinelVersionOffset), kSentinelExpectedVersion);
    EXPECT_EQ(ReadU64LeAt(plain_sentinel, kSentinelPatchSizeOffset), shared_patch_blob.size());
    EXPECT_EQ(ReadU64LeAt(plain_sentinel, kSentinelSinSysdSizeOffset),
              expected_plain_sin_sysd.size());
    EXPECT_EQ(ReadU64LeAt(plain_sentinel, kSentinelBootupSizeOffset),
              expected_plain_bootup.size());

    // 2. DLsite layout out-of-process CLI run from a staged release bundle
    //    (bin/04_patch_menus.exe + game/menu_patch.bin) WITHOUT menu_patch.bin
    //    pre-copied into <dlsite_dir>, exercising ResolveDefaultPatchFile's
    //    project/bundle discovery alongside protected-PE auto-detection.
    const fs::path release_bundle = scratch.path() / "release_bundle";
    const fs::path bundled_patch_menus_exe = release_bundle / "bin" / "04_patch_menus.exe";
    fs::create_directories(release_bundle / "bin");
    fs::create_directories(release_bundle / "game");
    fs::copy_file(patch_menus_exe, bundled_patch_menus_exe);
    write_file((release_bundle / "game" / "menu_patch.bin").u8string(), shared_patch_blob);

    const fs::path dlsite_dir = scratch.path() / fs::u8path("神学校_DL_data");
    fs::create_directories(dlsite_dir / "Data");
    const Bytes untouched_dlsite = {'U', 'N', 'T', 'O', 'U', 'C', 'H', 'E', 'D', '_', 'D', 'L'};
    const Bytes differing_dlsite_entry2 = {'U', 'N', 'V', 'O', 'I', 'C', 'E', 'D', '_', 'P', 'L'};
    const Bytes dlsite_orig_sin_sysd =
        BuildDdp2ArchiveFromPayloads({orig_tga, untouched_dlsite, differing_dlsite_entry2});

    write_file((dlsite_dir / fs::u8path("神学校.exe")).u8string(),
               MakeSyntheticPeExecutable(kProtectedSizeOfImage,
                                         {0, 0, 0, 0, 0, 0, 0, 0},
                                         kProtectedSectionVirtualSize,
                                         kProtectedSectionRawSize));
    write_file((dlsite_dir / "Data" / "sin_sysd.dat").u8string(), dlsite_orig_sin_sysd);
    ASSERT_FALSE(fs::exists(dlsite_dir / "menu_patch.bin"));

    const ProcessRunResult dlsite_auto_run = RunProcessOutOfProcess(
        bundled_patch_menus_exe,
        {"--game-dir", dlsite_dir.u8string(), "--verify"},
        log_dir,
        "offline_dlsite_auto_bundled_discovery");
    ASSERT_EQ(dlsite_auto_run.exit_code, kExitOk)
        << "stdout:\n" << dlsite_auto_run.stdout_text << "\nstderr:\n"
        << dlsite_auto_run.stderr_text;
    EXPECT_TRUE(dlsite_auto_run.stderr_text.empty()) << dlsite_auto_run.stderr_text;
    EXPECT_NE(dlsite_auto_run.stdout_text.find(
                  "Patched sin_sysd.dat (1 TGAs, 0 CSVs, 0 raw, 1 skipped as shipped of 3 "
                  "entries); Bootup.dat skipped (sin_sysd-only edition) [VERIFIED]"),
              std::string::npos)
        << dlsite_auto_run.stdout_text;

    const Bytes expected_dlsite_sin_sysd =
        BuildDdp2ArchiveFromPayloads({repl_tga, untouched_dlsite, differing_dlsite_entry2});
    EXPECT_EQ(read_file((dlsite_dir / "Data" / "sin_sysd.dat.bak").u8string()),
              dlsite_orig_sin_sysd);
    EXPECT_EQ(read_file((dlsite_dir / "Data" / "sin_sysd.dat").u8string()),
              expected_dlsite_sin_sysd);
    EXPECT_FALSE(fs::exists(dlsite_dir / "Bootup.dat"));
    EXPECT_FALSE(fs::exists(dlsite_dir / "Bootup.dat.bak"));

    const Bytes dlsite_sentinel = read_file((dlsite_dir / "menu_patch.applied").u8string());
    ASSERT_EQ(dlsite_sentinel.size(), kSentinelExpectedBytes);
    EXPECT_EQ(std::memcmp(dlsite_sentinel.data(), "SHINAPLD", 8), 0);
    EXPECT_EQ(ReadU32LeAt(dlsite_sentinel, kSentinelVersionOffset), kSentinelExpectedVersion);
    EXPECT_EQ(ReadU32LeAt(dlsite_sentinel, kSentinelMurmurOffset),
              ReadU32LeAt(plain_sentinel, kSentinelMurmurOffset));
    EXPECT_EQ(ReadU64LeAt(dlsite_sentinel, kSentinelFnv64Offset),
              ReadU64LeAt(plain_sentinel, kSentinelFnv64Offset));
    EXPECT_EQ(ReadU64LeAt(dlsite_sentinel, kSentinelPatchSizeOffset), shared_patch_blob.size());
    EXPECT_EQ(ReadU64LeAt(dlsite_sentinel, kSentinelSinSysdSizeOffset),
              expected_dlsite_sin_sysd.size());
    EXPECT_EQ(ReadU64LeAt(dlsite_sentinel, kSentinelBootupSizeOffset), 0ULL);

    // Explicit --sin-sysd-only replay idempotency from .bak.
    const ProcessRunResult dlsite_flag_replay = RunProcessOutOfProcess(
        bundled_patch_menus_exe,
        {"--game-dir", dlsite_dir.u8string(), "--sin-sysd-only", "--verify"},
        log_dir,
        "offline_dlsite_explicit_flag");
    ASSERT_EQ(dlsite_flag_replay.exit_code, kExitOk);
    EXPECT_EQ(read_file((dlsite_dir / "Data" / "sin_sysd.dat.bak").u8string()),
              dlsite_orig_sin_sysd);
    EXPECT_EQ(read_file((dlsite_dir / "Data" / "sin_sysd.dat").u8string()),
              expected_dlsite_sin_sysd);
    EXPECT_EQ(read_file((dlsite_dir / "menu_patch.applied").u8string()), dlsite_sentinel);
}

TEST(BuildTsvCli, RebuildTableEmitsValidFullDatasetTsvOutOfProcess) {
    const fs::path build_tsv_exe = fs::u8path(SHIN_BUILD_TSV_EXE_PATH);
    ASSERT_TRUE(fs::is_regular_file(build_tsv_exe))
        << "Missing built 02_build_tsv.exe at: " << build_tsv_exe.u8string();

    const ScopedTempDir scratch("shin_st_build_tsv_cli");
    const fs::path sandbox_game = scratch.path() / "game";
    const fs::path out_tsv = sandbox_game / "translation_table.tsv";
    const fs::path log_dir = scratch.path() / "logs";
    fs::create_directories(sandbox_game);
    fs::create_directories(log_dir);

    const fs::path project_root = fs::u8path(SHIN_PROJECT_DIR);
    const fs::path real_translated = project_root / "script_output" / "translated_text.json";
    ASSERT_TRUE(fs::is_regular_file(real_translated))
        << "Missing synced translated corpus: " << real_translated.u8string();

    const ProcessRunResult run_res = RunProcessOutOfProcess(
        build_tsv_exe,
        {"--rebuild-table",
         "--dir",
         project_root.u8string(),
         "--game-dir",
         sandbox_game.u8string(),
         "--out",
         out_tsv.u8string()},
        log_dir,
        "build_tsv_rebuild");
    ASSERT_EQ(run_res.exit_code, kExitOk)
        << "stdout:\n" << run_res.stdout_text << "\nstderr:\n" << run_res.stderr_text;
    EXPECT_TRUE(run_res.stderr_text.empty()) << run_res.stderr_text;
    ASSERT_TRUE(fs::is_regular_file(out_tsv));

    const Bytes tsv_bytes = read_file(out_tsv.u8string());
    const std::size_t valid_rows = ValidateFullTsvWireInvariants(tsv_bytes);
    EXPECT_GE(valid_rows, kExpectedGoldenTsvMinRows);
    EXPECT_EQ(fs::file_size(out_tsv), kExpectedGoldenTsvBytes);
    EXPECT_EQ(ComputeSha256Hex(tsv_bytes), kExpectedGoldenTsvSha256);
}

TEST(RunAllCli, EndToEndExtractBuildTsvAndDeployOutOfProcessWithZeroApiCalls) {
    const fs::path run_all_exe = fs::u8path(SHIN_RUN_ALL_EXE_PATH);
    const fs::path extract_exe = fs::u8path(SHIN_EXTRACT_EXE_PATH);
    const fs::path build_tsv_exe = fs::u8path(SHIN_BUILD_TSV_EXE_PATH);
    ASSERT_TRUE(fs::is_regular_file(run_all_exe))
        << "Missing built 00_run_all.exe at: " << run_all_exe.u8string();
    ASSERT_TRUE(fs::is_regular_file(extract_exe))
        << "Missing built 01_extract.exe at: " << extract_exe.u8string();
    ASSERT_TRUE(fs::is_regular_file(build_tsv_exe))
        << "Missing built 02_build_tsv.exe at: " << build_tsv_exe.u8string();

    const ScopedTempDir scratch("shin_st_run_all_cli");
    const fs::path sandbox_project = scratch.path() / "project";
    const fs::path sandbox_game = scratch.path() / "game";
    const fs::path log_dir = scratch.path() / "logs";
    fs::create_directories(sandbox_project / "build" / "proxy" / "Release");
    fs::create_directories(sandbox_project / "script_output");
    fs::create_directories(sandbox_game / "Data");
    fs::create_directories(log_dir);

    // Stage synthetic winmm.dll and menu_patch.bin inside sandbox_project so
    // 00_run_all's deploy stage runs hermetically without touching build/proxy/.
    const Bytes staged_dll_bytes = MakeSyntheticPeExecutable(
        kPlainSizeOfImage, {'.', 't', 'e', 'x', 't', 0, 0, 0}, kPlainSectionSize, kPlainSectionSize);
    const Bytes staged_menu_patch = {'S', 'H', 'I', 'N', 'M', 'E', 'N', 'U', 1U, 0U, 0U, 0U};
    write_file((sandbox_project / "build" / "proxy" / "Release" / "winmm.dll").u8string(),
               staged_dll_bytes);
    write_file((sandbox_project / "menu_patch.bin").u8string(), staged_menu_patch);

    // Build a 1-script DDP3 Data\sin_text.dat covering 100% of glossary speakers
    // (satisfying all 5 bidirectional speaker_gate checks) plus 1 narration and
    // 1 choice, with every unique JP line pre-seeded in translation_cache_anthropic.json.
    const std::string jp_dialogue = "「礼拝堂へ急ごう」";
    const std::string en_dialogue = "\"Let's hurry to the chapel.\"";
    const std::string jp_narration = "夜の回廊は静まり返っていた。";
    const std::string en_narration = "The night corridor had fallen silent.";
    const std::string jp_choice = "扉を開ける";
    const std::string en_choice = "Open the door";

    Bytes hxb_body;
    const auto& ordered_speakers = shin::translate::name_translations_ordered();
    ASSERT_GE(ordered_speakers.size(), 10U);
    for (const auto& [jp_speaker, en_speaker] : ordered_speakers) {
        (void)en_speaker;
        AppendHxbUtf16Record(hxb_body, kHxbDialoguePreByte, jp_speaker + "\\n" + jp_dialogue);
    }
    AppendHxbUtf16Record(hxb_body, kHxbDialoguePreByte, "\\n" + jp_narration);
    AppendHxbUtf16Record(hxb_body, kHxbChoicePreByte, jp_choice);

    const Bytes sin_text_ddp3 =
        BuildDdp3ArchiveFromNamedPayloads({{"main01", BuildEncryptedHxbScript(hxb_body)}});
    write_file((sandbox_game / "Data" / "sin_text.dat").u8string(), sin_text_ddp3);

    bj::object cache_obj;
    cache_obj[jp_dialogue] = en_dialogue;
    cache_obj[jp_narration] = en_narration;
    cache_obj[jp_choice] = en_choice;
    shin::write_file_text(
        (sandbox_project / "script_output" / "translation_cache_anthropic.json").u8string(),
        shin::json_pretty(bj::value(std::move(cache_obj)), 2));

    const ProcessRunResult run_res = RunProcessOutOfProcess(
        run_all_exe,
        {"--dir", sandbox_project.u8string(), "--game-dir", sandbox_game.u8string()},
        log_dir,
        "run_all_offline");
    ASSERT_EQ(run_res.exit_code, kExitOk)
        << "stdout:\n" << run_res.stdout_text << "\nstderr:\n" << run_res.stderr_text;
    EXPECT_TRUE(run_res.stderr_text.empty()) << run_res.stderr_text;
    EXPECT_NE(run_res.stdout_text.find("TRANSLATION COMPLETE!"), std::string::npos)
        << run_res.stdout_text;

    EXPECT_TRUE(fs::is_regular_file(sandbox_project / "script_output" / "extracted_text.json"));
    EXPECT_TRUE(fs::is_regular_file(sandbox_project / "script_output" / "translated_text.json"));
    ASSERT_TRUE(fs::is_regular_file(sandbox_game / "winmm.dll"));
    ASSERT_TRUE(fs::is_regular_file(sandbox_game / "menu_patch.bin"));
    ASSERT_TRUE(fs::is_regular_file(sandbox_game / "translation_table.tsv"));

    EXPECT_EQ(read_file((sandbox_game / "winmm.dll").u8string()), staged_dll_bytes);
    EXPECT_EQ(read_file((sandbox_game / "menu_patch.bin").u8string()), staged_menu_patch);

    const Bytes deployed_tsv = read_file((sandbox_game / "translation_table.tsv").u8string());
    const std::size_t emitted_rows = ValidateFullTsvWireInvariants(deployed_tsv);
    EXPECT_EQ(emitted_rows, ordered_speakers.size() + 2U);
}

TEST(FindNarrativeCgCli, RepackEntryPointRunsOutOfProcessWithZeroApiCalls) {
    const fs::path find_cg_exe = fs::u8path(SHIN_FIND_CG_EXE_PATH);
    ASSERT_TRUE(fs::is_regular_file(find_cg_exe))
        << "Missing built 03_find_narrative_cg.exe at: " << find_cg_exe.u8string();

    const ScopedTempDir scratch("shin_st_find_cg_cli");
    const fs::path sandbox_project = scratch.path() / "project";
    const fs::path sandbox_game = scratch.path() / "game";
    const fs::path patched_dir = sandbox_project / "script_output" / "narrative_patched";
    const fs::path log_dir = scratch.path() / "logs";
    fs::create_directories(sandbox_game / "data");
    fs::create_directories(patched_dir);
    fs::create_directories(log_dir);

    shin::cg::Image orig_img;
    orig_img.width = 8;
    orig_img.height = 8;
    orig_img.channels = 3;
    orig_img.px.assign(8U * 8U * 3U, 0x20U);
    const Bytes orig_bmp = shin::cg::encode_bmp(orig_img);

    shin::cg::Image patched_img = orig_img;
    patched_img.px.assign(8U * 8U * 3U, 0xCCU);
    const Bytes patched_bmp = shin::cg::encode_bmp(patched_img);

    const Bytes orig_cgev = BuildDdp3ArchiveFromNamedPayloads({{"ev01", orig_bmp}});
    const fs::path cgev_path = sandbox_game / "data" / "sin_cgev.dat";
    const fs::path patched_bmp_path = patched_dir / "ev01.bmp";
    write_file(cgev_path.u8string(), orig_cgev);
    write_file(patched_bmp_path.u8string(), patched_bmp);

    shin::write_file_text(
        (sandbox_project / "script_output" / "narrative_candidates.json").u8string(),
        shin::json_pretty(
            bj::value(bj::array{
                bj::object{{"arc", "sin_cgev.dat"},
                           {"entry", "ev01"},
                           {"patched_bmp", patched_bmp_path.u8string()}},
            }),
            2));

    const ProcessRunResult run_res = RunProcessOutOfProcess(
        find_cg_exe,
        {"--dir", sandbox_project.u8string(), "--game-dir", sandbox_game.u8string(), "--repack"},
        log_dir,
        "find_cg_repack");
    ASSERT_EQ(run_res.exit_code, kExitOk)
        << "stdout:\n" << run_res.stdout_text << "\nstderr:\n" << run_res.stderr_text;
    EXPECT_TRUE(run_res.stderr_text.empty()) << run_res.stderr_text;

    ASSERT_TRUE(fs::is_regular_file(sandbox_game / "data" / "sin_cgev.dat.backup"));
    EXPECT_EQ(read_file((sandbox_game / "data" / "sin_cgev.dat.backup").u8string()), orig_cgev);

    const auto entries = shin::ddp::list_ddp3(cgev_path.u8string());
    ASSERT_EQ(entries.size(), 1U);
    const Bytes repacked_raw = read_file(cgev_path.u8string());
    const Bytes slice(
        repacked_raw.begin() + static_cast<std::ptrdiff_t>(entries[0].offset),
        repacked_raw.begin() + static_cast<std::ptrdiff_t>(entries[0].offset + entries[0].packed));
    EXPECT_EQ(shin::ddp::shs_decompress(slice, entries[0].unpacked), patched_bmp);
}

TEST(Extract, golden_extract_is_pinned_by_sha256) {
    const fs::path extract_exe = fs::u8path(SHIN_EXTRACT_EXE_PATH);
    ASSERT_TRUE(fs::is_regular_file(extract_exe))
        << "Missing built 01_extract.exe at: " << extract_exe.u8string();

    const wchar_t* env_game_dir = _wgetenv(L"VN_GAME_DIR");
    if (env_game_dir == nullptr || env_game_dir[0] == L'\0') {
        GTEST_SKIP()
            << "VN_GAME_DIR environment variable is unset; skipping live 01_extract.exe ST";
    }

    const fs::path live_game_root(env_game_dir);
    ASSERT_TRUE(fs::is_directory(live_game_root))
        << "Configured VN_GAME_DIR does not exist: " << live_game_root.u8string();

    fs::path sin_text_path = live_game_root / "Data" / "sin_text.dat";
    if (!fs::is_regular_file(sin_text_path)) {
        sin_text_path = live_game_root / "sin_text.dat";
    }
    ASSERT_TRUE(fs::is_regular_file(sin_text_path))
        << "Missing Data/sin_text.dat under configured VN_GAME_DIR: " << live_game_root.u8string();

    const ScopedTempDir scratch("shin_st_extract_cli");
    const fs::path project_sandbox = scratch.path() / "project_sandbox";
    const fs::path log_dir = scratch.path() / "logs";
    fs::create_directories(project_sandbox);
    fs::create_directories(log_dir);

    const ProcessRunResult run_res = RunProcessOutOfProcess(
        extract_exe,
        {"--dir", project_sandbox.u8string(), "--game-dir", live_game_root.u8string()},
        log_dir,
        "live_extract");
    ASSERT_EQ(run_res.exit_code, kExitOk)
        << "stdout:\n" << run_res.stdout_text << "\nstderr:\n" << run_res.stderr_text;
    EXPECT_TRUE(run_res.stderr_text.empty()) << run_res.stderr_text;

    const fs::path out_path = project_sandbox / "script_output" / "extracted_text.json";
    ASSERT_TRUE(fs::is_regular_file(out_path))
        << "01_extract.exe did not emit " << out_path.u8string();
    EXPECT_EQ(fs::file_size(out_path), kExpectedGoldenExtractBytes);
    EXPECT_EQ(ComputeSha256Hex(read_file(out_path.u8string())), kExpectedGoldenExtractSha256);
}

TEST(XorMenuPatchTest, LiveMenuPatchBinReconstructsBitExactArchives) {
    const fs::path patch_menus_exe = fs::u8path(SHIN_PATCH_MENUS_EXE_PATH);
    ASSERT_TRUE(fs::is_regular_file(patch_menus_exe))
        << "Missing built 04_patch_menus.exe at: " << patch_menus_exe.u8string();

    const fs::path tracked_patch_path =
        fs::u8path(SHIN_PROJECT_DIR) / fs::u8path("menu_patch.bin");
    ASSERT_TRUE(fs::is_regular_file(tracked_patch_path))
        << "Missing tracked menu_patch.bin at: " << tracked_patch_path.u8string();

    const wchar_t* env_game_dir = _wgetenv(L"VN_GAME_DIR");
    if (env_game_dir == nullptr || env_game_dir[0] == L'\0') {
        GTEST_SKIP()
            << "VN_GAME_DIR environment variable is unset; skipping live 04_patch_menus.exe ST";
    }

    const fs::path live_game_root(env_game_dir);
    ASSERT_TRUE(fs::is_directory(live_game_root))
        << "Configured VN_GAME_DIR does not exist: " << live_game_root.u8string();

    const fs::path live_sin_sysd_bak = live_game_root / "Data" / "sin_sysd.dat.bak";
    const fs::path live_sin_sysd_dat = live_game_root / "Data" / "sin_sysd.dat";
    const fs::path sin_sysd_source =
        fs::is_regular_file(live_sin_sysd_bak) ? live_sin_sysd_bak : live_sin_sysd_dat;
    ASSERT_TRUE(fs::is_regular_file(sin_sysd_source))
        << "Missing Data/sin_sysd.dat(.bak) under configured VN_GAME_DIR: "
        << live_game_root.u8string();

    const fs::path live_bootup_bak = live_game_root / "Bootup.dat.bak";
    const fs::path live_bootup_dat = live_game_root / "Bootup.dat";
    const bool has_bootup =
        fs::is_regular_file(live_bootup_bak) || fs::is_regular_file(live_bootup_dat);
    const fs::path bootup_source =
        fs::is_regular_file(live_bootup_bak) ? live_bootup_bak : live_bootup_dat;

    const ScopedTempDir scratch("shin_st_live_patch_menus");
    const fs::path sandbox = scratch.path() / "game_sandbox";
    const fs::path sandbox_data = sandbox / "Data";
    const fs::path log_dir = scratch.path() / "logs";
    fs::create_directories(sandbox_data);
    fs::create_directories(log_dir);

    // Do NOT pre-copy menu_patch.bin into <sandbox> so 04_patch_menus.exe exercises
    // default_project_dir() / "menu_patch.bin" checkout discovery out-of-process.
    const std::uintmax_t orig_sin_sysd_bytes = fs::file_size(sin_sysd_source);
    fs::copy_file(sin_sysd_source, sandbox_data / "sin_sysd.dat");

    std::uintmax_t orig_bootup_bytes = 0;
    if (has_bootup) {
        orig_bootup_bytes = fs::file_size(bootup_source);
        fs::copy_file(bootup_source, sandbox / "Bootup.dat");
    }

    const fs::path live_jp_exe = live_game_root / fs::u8path("神学校.exe");
    if (fs::is_regular_file(live_jp_exe)) {
        fs::copy_file(live_jp_exe, sandbox / fs::u8path("神学校.exe"));
    }

    const ProcessRunResult first_run = RunProcessOutOfProcess(
        patch_menus_exe,
        {"--game-dir", sandbox.u8string(), "--verify"},
        log_dir,
        "live_patch_first");
    ASSERT_EQ(first_run.exit_code, kExitOk)
        << "stdout:\n" << first_run.stdout_text << "\nstderr:\n" << first_run.stderr_text;
    EXPECT_TRUE(first_run.stderr_text.empty()) << first_run.stderr_text;
    EXPECT_NE(first_run.stdout_text.find("[VERIFIED]"), std::string::npos)
        << first_run.stdout_text;

    ASSERT_TRUE(fs::is_regular_file(sandbox_data / "sin_sysd.dat.bak"));
    EXPECT_EQ(fs::file_size(sandbox_data / "sin_sysd.dat.bak"), orig_sin_sysd_bytes);

    const Bytes patched_sin_sysd = read_file((sandbox_data / "sin_sysd.dat").u8string());
    const Bytes sentinel = read_file((sandbox / "menu_patch.applied").u8string());
    ASSERT_EQ(sentinel.size(), kSentinelExpectedBytes);
    EXPECT_EQ(std::memcmp(sentinel.data(), "SHINAPLD", 8), 0);
    EXPECT_EQ(ReadU32LeAt(sentinel, kSentinelVersionOffset), kSentinelExpectedVersion);
    EXPECT_EQ(ReadU32LeAt(sentinel, kSentinelMurmurOffset), kExpectedCommittedPatchMurmur32);
    EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelFnv64Offset), kExpectedCommittedPatchFnv64);
    EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelPatchSizeOffset), kExpectedCommittedPatchBytes);

    if (has_bootup) {
        EXPECT_NE(first_run.stdout_text.find(
                      "Patched sin_sysd.dat (34 TGAs, 3 CSVs, 0 raw of 229 entries) and "
                      "Bootup.dat (9 of 18 entries) [VERIFIED]"),
                  std::string::npos)
            << first_run.stdout_text;
        EXPECT_EQ(patched_sin_sysd.size(), kExpectedLivePlainSinSysdPatchedSize);
        EXPECT_EQ(ComputeSha256Hex(patched_sin_sysd), kExpectedLivePlainSinSysdSha256);

        ASSERT_TRUE(fs::is_regular_file(sandbox / "Bootup.dat.bak"));
        EXPECT_EQ(fs::file_size(sandbox / "Bootup.dat.bak"), orig_bootup_bytes);
        const Bytes patched_bootup = read_file((sandbox / "Bootup.dat").u8string());
        EXPECT_EQ(patched_bootup.size(), kExpectedLivePlainBootupPatchedSize);
        EXPECT_EQ(ComputeSha256Hex(patched_bootup), kExpectedLivePlainBootupSha256);

        EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelSinSysdSizeOffset),
                  static_cast<std::uint64_t>(kExpectedLivePlainSinSysdPatchedSize));
        EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelBootupSizeOffset),
                  static_cast<std::uint64_t>(kExpectedLivePlainBootupPatchedSize));
    }
    if (!has_bootup) {
        EXPECT_NE(first_run.stdout_text.find(
                      "Patched sin_sysd.dat (27 TGAs, 3 CSVs, 0 raw, 7 skipped as shipped of 229 "
                      "entries); Bootup.dat skipped (sin_sysd-only edition) [VERIFIED]"),
                  std::string::npos)
            << first_run.stdout_text;
        EXPECT_EQ(patched_sin_sysd.size(), kExpectedLiveDlsiteSinSysdPatchedSize);
        EXPECT_EQ(ComputeSha256Hex(patched_sin_sysd), kExpectedLiveDlsiteSinSysdSha256);
        EXPECT_FALSE(fs::exists(sandbox / "Bootup.dat"));
        EXPECT_FALSE(fs::exists(sandbox / "Bootup.dat.bak"));

        EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelSinSysdSizeOffset),
                  static_cast<std::uint64_t>(kExpectedLiveDlsiteSinSysdPatchedSize));
        EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelBootupSizeOffset), 0ULL);
    }

    // 2nd-pass replay idempotency: re-running on already-patched sandbox preserves .bak
    // and emits identical live archive(s) and sentinel.
    const ProcessRunResult second_run = RunProcessOutOfProcess(
        patch_menus_exe,
        {"--game-dir", sandbox.u8string(), "--verify"},
        log_dir,
        "live_patch_replay");
    ASSERT_EQ(second_run.exit_code, kExitOk)
        << "stdout:\n" << second_run.stdout_text << "\nstderr:\n" << second_run.stderr_text;
    EXPECT_EQ(fs::file_size(sandbox_data / "sin_sysd.dat.bak"), orig_sin_sysd_bytes);
    EXPECT_EQ(read_file((sandbox_data / "sin_sysd.dat").u8string()), patched_sin_sysd);
    EXPECT_EQ(read_file((sandbox / "menu_patch.applied").u8string()), sentinel);
}
