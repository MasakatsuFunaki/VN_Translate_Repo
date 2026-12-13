// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "menu/menu_archive_patcher.h"

#include "ddp/ddp_archive.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace shin::menu {

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kTgaIdLengthOffset = 0;
constexpr std::size_t kTgaColorMapTypeOffset = 1;
constexpr std::size_t kTgaImageTypeOffset = 2;
constexpr std::size_t kTgaColorMapFirstEntryOffset = 3;
constexpr std::size_t kTgaColorMapLengthOffset = 5;
constexpr std::size_t kTgaColorMapEntrySizeOffset = 7;
constexpr std::size_t kTgaXOriginOffset = 8;
constexpr std::size_t kTgaYOriginOffset = 10;
constexpr std::size_t kTgaWidthOffset = 12;
constexpr std::size_t kTgaHeightOffset = 14;
constexpr std::size_t kTgaBppOffset = 16;
constexpr std::size_t kTgaDescriptorOffset = 17;

constexpr std::size_t kTgaRlePacketMask = 0x80U;
constexpr std::uint8_t kTgaRleCountMask = 0x7FU;
constexpr std::size_t kTgaRleCountBias = 1;
constexpr std::size_t kTgaMaxRleRunLength = 128;
constexpr std::size_t kMinRunLengthForRlePacket = 2;
constexpr std::size_t kSinglePixelCount = 1;

constexpr std::size_t kHighByteOffsetInU16 = 1;
constexpr std::size_t kByteOffset1 = 1;
constexpr std::size_t kByteOffset2 = 2;
constexpr std::size_t kByteOffset3 = 3;
constexpr std::size_t kByteShift = 8;
constexpr std::size_t kTwoBytesShift = 16;
constexpr std::size_t kThreeBytesShift = 24;
constexpr std::size_t kFourBytesShift = 32;
constexpr std::uint32_t kLowByteMask = 0xFFU;
constexpr std::uint64_t kLowDwordMask = 0xFFFFFFFFULL;
constexpr std::size_t kDecimalRadix = 10;
constexpr std::size_t kWordBytes = 4;
constexpr std::size_t kRemThreeBytes = 3;
constexpr std::size_t kRemTwoBytes = 2;
constexpr std::size_t kRemOneByte = 1;

constexpr std::size_t kHxbMinHeaderBytes = 16;
constexpr std::size_t kHxbMagicLength = 7;
constexpr std::size_t kHxbLengthHighOffset = 8;
constexpr std::size_t kHxbLengthMidOffset = 9;
constexpr std::size_t kHxbLengthLowOffset = 10;

constexpr std::size_t kDdp2MagicByteCount = 4;
constexpr char kDdp2Magic[kDdp2MagicByteCount] = {'D', 'D', 'P', '2'};
constexpr std::size_t kDdp2HeaderByteCount = 32;
constexpr std::size_t kDdp2CountOffset = 4;
constexpr std::size_t kDdp2TailHeaderOffset = 8;
constexpr std::size_t kDdp2IndexEntryByteCount = 16;
constexpr std::size_t kDdp2EntryUnpackedOffset = 4;
constexpr std::size_t kDdp2EntryPackedOffset = 8;
constexpr std::size_t kShsWrapHeaderByteCount = 5;
constexpr std::uint8_t kShsLiteral32Opcode = 0x1FU;

constexpr char kXorMenuPatchMagic[kXorMenuPatchMagicSize] = {
    'S', 'H', 'I', 'N', 'M', 'E', 'N', 'U'};
constexpr std::size_t kPatchVersionOffset = 8;
constexpr std::size_t kPatchSinSysdTotalOffset = 12;
constexpr std::size_t kPatchSinSysdOrigSizeOffset = 16;
constexpr std::size_t kPatchSinSysdCountOffset = 20;
constexpr std::size_t kPatchBootupTotalOffset = 24;
constexpr std::size_t kPatchBootupOrigSizeOffset = 28;
constexpr std::size_t kPatchBootupCountOffset = 32;

constexpr std::size_t kRecordArchiveIdOffset = 0;
constexpr std::size_t kRecordEntryIndexOffset = 4;
constexpr std::size_t kRecordOrigHashOffset = 8;
constexpr std::size_t kRecordNewSizeOffset = 12;
constexpr std::size_t kRecordNewHashOffset = 16;

constexpr std::uint32_t kMurmurMultiplier = 0x5BD1E995U;
constexpr int kMurmurShiftR = 24;
constexpr int kMurmurFinalShift1 = 13;
constexpr int kMurmurFinalShift2 = 15;
constexpr std::uint32_t kXorStreamMultiplier = 0x9EU;
constexpr std::uint32_t kXorStreamAddend = 0x37U;
constexpr std::uint32_t kHashByteIndexMask = 3U;

constexpr std::size_t kSentinelMagicSize = 8;
constexpr char kSentinelMagic[kSentinelMagicSize] = {
    'S', 'H', 'I', 'N', 'A', 'P', 'L', 'D'};
constexpr std::uint32_t kSentinelVersion = 1;
constexpr std::size_t kSentinelSize = 48;
constexpr std::size_t kSentinelVersionOffset = 8;
constexpr std::size_t kSentinelMurmurOffset = 12;
constexpr std::size_t kSentinelFnv64Offset = 16;
constexpr std::size_t kSentinelPatchSizeOffset = 24;
constexpr std::size_t kSentinelSinSysdSizeOffset = 32;
constexpr std::size_t kSentinelBootupSizeOffset = 40;

constexpr std::uint64_t kFnv64OffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnv64Prime = 1099511628211ULL;

constexpr std::size_t kPeDosHeaderBytes = 64;
constexpr std::size_t kPeDosLfanewOffset = 60;
constexpr std::uint32_t kPeSignedSignBit = 0x80000000U;
constexpr std::size_t kPeNtFixedBytes = 24;
constexpr std::size_t kPeNumSectionsOffset = 6;
constexpr std::size_t kPeOptHeaderSizeOffset = 20;
constexpr std::size_t kPeMinOptHeaderBytesForSizeOfImage = 60;
constexpr std::size_t kPeOptSizeOfImageOffset = 56;
constexpr std::size_t kPeSectionHeaderBytes = 40;
constexpr std::size_t kPeSectionNameBytes = 8;
constexpr std::size_t kPeSectionVirtualSizeOffset = 8;
constexpr std::size_t kPeSectionRawSizeOffset = 16;
constexpr std::uint32_t kPlainReferenceSizeOfImage = 0x98000U;

#ifdef _WIN32
constexpr const wchar_t* kMenuPatchMutexName = L"Local\\ShingakkouMenuPatchMutex";
constexpr DWORD kMenuPatchMutexTimeoutMs = 10000U;
constexpr std::size_t kWinIoChunkBytes = 1U << 24;

class ScopedNamedMutex {
public:
    ScopedNamedMutex(const wchar_t* name, DWORD timeout_ms)
        : handle_(CreateMutexW(nullptr, FALSE, name)) {
        if (handle_ == nullptr) {
            const DWORD gle = GetLastError();
            throw std::runtime_error(
                "CreateMutexW failed for Local\\ShingakkouMenuPatchMutex (error " +
                std::to_string(gle) + ")");
        }
        const DWORD rc = WaitForSingleObject(handle_, timeout_ms);
        if (rc != WAIT_OBJECT_0 && rc != WAIT_ABANDONED) {
            CloseHandle(handle_);
            handle_ = nullptr;
            throw std::runtime_error(
                "Failed or timed out waiting for Local\\ShingakkouMenuPatchMutex (rc=" +
                std::to_string(rc) + ")");
        }
        acquired_ = true;
    }

    ScopedNamedMutex(const ScopedNamedMutex&) = delete;
    ScopedNamedMutex& operator=(const ScopedNamedMutex&) = delete;

    ~ScopedNamedMutex() {
        if (acquired_ && handle_ != nullptr) {
            ReleaseMutex(handle_);
        }
        if (handle_ != nullptr) {
            CloseHandle(handle_);
        }
    }

private:
    HANDLE handle_ = nullptr;
    bool acquired_ = false;
};

class ScopedWinFileHandle {
public:
    explicit ScopedWinFileHandle(HANDLE h) noexcept : handle_(h) {}
    ScopedWinFileHandle(const ScopedWinFileHandle&) = delete;
    ScopedWinFileHandle& operator=(const ScopedWinFileHandle&) = delete;
    ~ScopedWinFileHandle() { reset(); }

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

static void ClearReadOnlyAttributeIfPresent(const std::wstring& path) noexcept {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0U) {
        SetFileAttributesW(path.c_str(), attrs & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
    }
}
#endif

class ScopedStagedTempFiles {
public:
    ScopedStagedTempFiles() = default;
    ScopedStagedTempFiles(const ScopedStagedTempFiles&) = delete;
    ScopedStagedTempFiles& operator=(const ScopedStagedTempFiles&) = delete;

    ~ScopedStagedTempFiles() {
        for (const fs::path& p : paths_) {
#ifdef _WIN32
            ClearReadOnlyAttributeIfPresent(p.wstring());
            DeleteFileW(p.c_str());
#else
            std::error_code ec;
            fs::remove(p, ec);
#endif
        }
    }

    const fs::path& track(fs::path temp_path) {
        paths_.push_back(std::move(temp_path));
        return paths_.back();
    }

private:
    std::vector<fs::path> paths_;
};

enum class AssetTargetArchive {
    kSinSysd,
    kBootup,
};

enum class AssetPayloadKind {
    kTga,
    kCsv,
    kRaw,
    kDecryptedHxb,
};

struct DiscoveredAsset {
    AssetTargetArchive archive = AssetTargetArchive::kSinSysd;
    AssetPayloadKind kind = AssetPayloadKind::kRaw;
    std::size_t entry_index = 0;
    std::string file_path;
};

struct Ddp2EntryMeta {
    std::uint32_t offset = 0;
    std::uint32_t unpacked = 0;
    std::uint32_t packed = 0;
};

struct XorPatchHeader {
    std::uint32_t sin_sysd_total = 0;
    std::uint32_t sin_sysd_orig_size = 0;
    std::uint32_t sin_sysd_patch_count = 0;
    std::uint32_t bootup_total = 0;
    std::uint32_t bootup_orig_size = 0;
    std::uint32_t bootup_patch_count = 0;

    bool expects_bootup() const noexcept {
        return (bootup_total > 0) || (bootup_orig_size > 0) || (bootup_patch_count > 0);
    }
};

}  // namespace

static std::uint16_t ReadU16LePtr(const std::uint8_t* ptr) noexcept {
    return static_cast<std::uint16_t>(ptr[0]) |
           static_cast<std::uint16_t>(
               static_cast<std::uint16_t>(ptr[kHighByteOffsetInU16]) << kByteShift);
}

static std::uint16_t ReadU16Le(const Bytes& data, std::size_t offset) {
    return ReadU16LePtr(data.data() + offset);
}

static void WriteU16Le(Bytes& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & kLowByteMask));
    out.push_back(static_cast<std::uint8_t>((value >> kByteShift) & kLowByteMask));
}

static std::uint32_t ReadU32LePtr(const std::uint8_t* ptr) noexcept {
    return static_cast<std::uint32_t>(ptr[0]) |
           (static_cast<std::uint32_t>(ptr[kByteOffset1]) << kByteShift) |
           (static_cast<std::uint32_t>(ptr[kByteOffset2]) << kTwoBytesShift) |
           (static_cast<std::uint32_t>(ptr[kByteOffset3]) << kThreeBytesShift);
}

static std::uint32_t ReadU32Le(const Bytes& data, std::size_t offset) {
    if (data.size() < kWordBytes || offset > data.size() - kWordBytes) {
        throw std::runtime_error("ReadU32Le past end of buffer");
    }
    return ReadU32LePtr(data.data() + offset);
}

static void WriteU32LePtr(std::uint8_t* ptr, std::uint32_t value) noexcept {
    ptr[0] = static_cast<std::uint8_t>(value & kLowByteMask);
    ptr[kByteOffset1] = static_cast<std::uint8_t>((value >> kByteShift) & kLowByteMask);
    ptr[kByteOffset2] = static_cast<std::uint8_t>((value >> kTwoBytesShift) & kLowByteMask);
    ptr[kByteOffset3] = static_cast<std::uint8_t>((value >> kThreeBytesShift) & kLowByteMask);
}

static void WriteU64LePtr(std::uint8_t* ptr, std::uint64_t value) noexcept {
    WriteU32LePtr(ptr, static_cast<std::uint32_t>(value & kLowDwordMask));
    WriteU32LePtr(ptr + kWordBytes,
                  static_cast<std::uint32_t>((value >> kFourBytesShift) & kLowDwordMask));
}

static void WriteU32Le(Bytes& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & kLowByteMask));
    out.push_back(static_cast<std::uint8_t>((value >> kByteShift) & kLowByteMask));
    out.push_back(static_cast<std::uint8_t>((value >> kTwoBytesShift) & kLowByteMask));
    out.push_back(static_cast<std::uint8_t>((value >> kThreeBytesShift) & kLowByteMask));
}

static std::uint64_t ComputeFnv1a64(const std::uint8_t* data, std::size_t len) noexcept {
    std::uint64_t fnv = kFnv64OffsetBasis;
    for (std::size_t i = 0; i < len; ++i) {
        fnv ^= static_cast<std::uint64_t>(data[i]);
        fnv *= kFnv64Prime;
    }
    return fnv;
}

static Bytes BuildSentinelBytes(const Bytes& patch_blob,
                                std::uint64_t sin_sysd_size,
                                std::uint64_t bootup_size) {
    if (static_cast<std::uint64_t>(patch_blob.size()) >
        static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) {
        throw std::runtime_error("menu_patch.bin exceeds 4 GiB sentinel digest limit");
    }
    const std::uint32_t patch_murmur32 =
        ComputeMenuMurmurHash2(patch_blob.data(), patch_blob.size());
    const std::uint64_t patch_fnv64 =
        ComputeFnv1a64(patch_blob.data(), patch_blob.size());

    Bytes buf(kSentinelSize, 0);
    std::memcpy(buf.data(), kSentinelMagic, kSentinelMagicSize);
    WriteU32LePtr(buf.data() + kSentinelVersionOffset, kSentinelVersion);
    WriteU32LePtr(buf.data() + kSentinelMurmurOffset, patch_murmur32);
    WriteU64LePtr(buf.data() + kSentinelFnv64Offset, patch_fnv64);
    WriteU64LePtr(buf.data() + kSentinelPatchSizeOffset,
                  static_cast<std::uint64_t>(patch_blob.size()));
    WriteU64LePtr(buf.data() + kSentinelSinSysdSizeOffset, sin_sysd_size);
    WriteU64LePtr(buf.data() + kSentinelBootupSizeOffset, bootup_size);
    return buf;
}

static void WriteAndFlushTempFile(const fs::path& temp_path, const Bytes& data) {
#ifdef _WIN32
    ClearReadOnlyAttributeIfPresent(temp_path.wstring());
    DeleteFileW(temp_path.c_str());
    ScopedWinFileHandle out(CreateFileW(temp_path.c_str(),
                                        GENERIC_WRITE,
                                        0,
                                        nullptr,
                                        CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL,
                                        nullptr));
    if (!out.valid()) {
        const DWORD gle = GetLastError();
        throw std::runtime_error("Failed to create temp file " + temp_path.u8string() +
                                 " (error " + std::to_string(gle) + ")");
    }
    std::size_t written_total = 0;
    while (written_total < data.size()) {
        const std::size_t rem = data.size() - written_total;
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(rem, kWinIoChunkBytes));
        DWORD put = 0;
        if (!WriteFile(out.get(), data.data() + written_total, chunk, &put, nullptr) ||
            put != chunk) {
            const DWORD gle = GetLastError();
            out.reset();
            DeleteFileW(temp_path.c_str());
            throw std::runtime_error("Failed to write temp file " + temp_path.u8string() +
                                     " (error " + std::to_string(gle) + ")");
        }
        written_total += put;
    }
    if (!FlushFileBuffers(out.get())) {
        const DWORD gle = GetLastError();
        out.reset();
        DeleteFileW(temp_path.c_str());
        throw std::runtime_error("Failed to flush temp file " + temp_path.u8string() +
                                 " (error " + std::to_string(gle) + ")");
    }
#else
    write_file(temp_path.u8string(), data);
#endif
}

static void CommitTempFileAtomically(const fs::path& temp_path, const fs::path& target_path) {
#ifdef _WIN32
    ClearReadOnlyAttributeIfPresent(temp_path.wstring());
    ClearReadOnlyAttributeIfPresent(target_path.wstring());
    if (!MoveFileExW(temp_path.c_str(),
                     target_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD gle = GetLastError();
        ClearReadOnlyAttributeIfPresent(temp_path.wstring());
        DeleteFileW(temp_path.c_str());
        throw std::runtime_error("Failed to atomically replace " + target_path.u8string() +
                                 " (error " + std::to_string(gle) + ")");
    }
#else
    std::error_code ec;
    fs::rename(temp_path, target_path, ec);
    if (!ec) {
        return;
    }
    fs::remove(target_path, ec);
    ec.clear();
    fs::rename(temp_path, target_path, ec);
    if (ec) {
        fs::remove(temp_path, ec);
        throw std::runtime_error("Failed to replace " + target_path.u8string());
    }
#endif
}

static void RemoveFileIfPresent(const fs::path& path) noexcept {
#ifdef _WIN32
    ClearReadOnlyAttributeIfPresent(path.wstring());
    DeleteFileW(path.c_str());
#else
    std::error_code ec;
    fs::remove(path, ec);
#endif
}

static bool IsProtectedGameExecutable(const fs::path& exe_path) noexcept {
    std::ifstream file(exe_path, std::ios::binary);
    if (!file) {
        return false;
    }

    std::array<std::uint8_t, kPeDosHeaderBytes> dos_buf{};
    if (!file.read(reinterpret_cast<char*>(dos_buf.data()),
                   static_cast<std::streamsize>(dos_buf.size()))) {
        return false;
    }
    if (dos_buf[0] != static_cast<std::uint8_t>('M') ||
        dos_buf[kByteOffset1] != static_cast<std::uint8_t>('Z')) {
        return false;
    }

    const std::uint32_t e_lfanew = ReadU32LePtr(dos_buf.data() + kPeDosLfanewOffset);
    if (e_lfanew < kPeDosHeaderBytes || (e_lfanew & kPeSignedSignBit) != 0U) {
        return false;
    }

    file.seekg(static_cast<std::streamoff>(e_lfanew), std::ios::beg);
    if (!file) {
        return false;
    }

    std::array<std::uint8_t, kPeNtFixedBytes> nt_fixed{};
    if (!file.read(reinterpret_cast<char*>(nt_fixed.data()),
                   static_cast<std::streamsize>(nt_fixed.size()))) {
        return false;
    }
    if (nt_fixed[0] != static_cast<std::uint8_t>('P') ||
        nt_fixed[kByteOffset1] != static_cast<std::uint8_t>('E') ||
        nt_fixed[kByteOffset2] != 0U ||
        nt_fixed[kByteOffset3] != 0U) {
        return false;
    }

    const std::uint16_t num_sections = ReadU16LePtr(nt_fixed.data() + kPeNumSectionsOffset);
    const std::uint16_t opt_header_size = ReadU16LePtr(nt_fixed.data() + kPeOptHeaderSizeOffset);
    if (num_sections < 1U || opt_header_size < kPeMinOptHeaderBytesForSizeOfImage) {
        return false;
    }

    Bytes opt_buf(opt_header_size);
    if (!file.read(reinterpret_cast<char*>(opt_buf.data()),
                   static_cast<std::streamsize>(opt_buf.size()))) {
        return false;
    }
    const std::uint32_t size_of_image =
        ReadU32LePtr(opt_buf.data() + kPeOptSizeOfImageOffset);

    std::array<std::uint8_t, kPeSectionHeaderBytes> first_sec{};
    if (!file.read(reinterpret_cast<char*>(first_sec.data()),
                   static_cast<std::streamsize>(first_sec.size()))) {
        return false;
    }

    for (std::size_t i = 0; i < kPeSectionNameBytes; ++i) {
        if (first_sec[i] != 0U) {
            return false;
        }
    }
    const std::uint32_t virtual_size =
        ReadU32LePtr(first_sec.data() + kPeSectionVirtualSizeOffset);
    const std::uint32_t raw_size =
        ReadU32LePtr(first_sec.data() + kPeSectionRawSizeOffset);

    return (size_of_image > kPlainReferenceSizeOfImage) && (raw_size < virtual_size);
}

static MenuArchiveSet ResolveArchiveSet(MenuArchiveSet requested,
                                        const fs::path& game_root,
                                        bool has_bootup_on_disk,
                                        bool patch_expects_bootup) {
    if (requested != MenuArchiveSet::kAuto) {
        return requested;
    }

    const fs::path jp_exe = game_root / fs::u8path("神学校.exe");
    std::error_code ec;
    if (fs::is_regular_file(jp_exe, ec)) {
        return IsProtectedGameExecutable(jp_exe) ? MenuArchiveSet::kSinSysdOnly
                                                 : MenuArchiveSet::kSinSysdAndBootup;
    }

    ec.clear();
    const fs::path en_exe = game_root / fs::u8path("Shingakkou.exe");
    if (fs::is_regular_file(en_exe, ec)) {
        return IsProtectedGameExecutable(en_exe) ? MenuArchiveSet::kSinSysdOnly
                                                 : MenuArchiveSet::kSinSysdAndBootup;
    }

    if (!has_bootup_on_disk && patch_expects_bootup) {
        return MenuArchiveSet::kSinSysdOnly;
    }
    return MenuArchiveSet::kSinSysdAndBootup;
}

static bool Ddp2SlicesComplete(const Bytes& archive,
                               const std::vector<Ddp2EntryMeta>& entries) noexcept {
    if (archive.size() < kDdp2HeaderByteCount ||
        entries.size() > (archive.size() - kDdp2HeaderByteCount) / kDdp2IndexEntryByteCount) {
        return false;
    }
    const std::size_t data_start =
        kDdp2HeaderByteCount + entries.size() * kDdp2IndexEntryByteCount;
    for (const Ddp2EntryMeta& entry : entries) {
        const std::size_t offset = static_cast<std::size_t>(entry.offset);
        const std::size_t stored =
            static_cast<std::size_t>((entry.packed != 0U) ? entry.packed : entry.unpacked);
        if (offset < data_start || offset > archive.size() || stored > archive.size() - offset) {
            return false;
        }
    }
    return true;
}

static std::vector<Ddp2EntryMeta> ParseDdp2EntriesFromBytes(const Bytes& archive,
                                                            const std::string& label) {
    if (archive.size() < kDdp2HeaderByteCount ||
        std::memcmp(archive.data(), kDdp2Magic, kDdp2MagicByteCount) != 0) {
        throw std::runtime_error("Not a valid DDP2 archive: " + label);
    }
    const std::uint32_t count = ReadU32Le(archive, kDdp2CountOffset);
    if (static_cast<std::size_t>(count) >
        (archive.size() - kDdp2HeaderByteCount) / kDdp2IndexEntryByteCount) {
        throw std::runtime_error("DDP2 index table truncated in " + label);
    }
    std::vector<Ddp2EntryMeta> entries;
    entries.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t off =
            kDdp2HeaderByteCount + static_cast<std::size_t>(i) * kDdp2IndexEntryByteCount;
        Ddp2EntryMeta entry;
        entry.offset = ReadU32Le(archive, off);
        entry.unpacked = ReadU32Le(archive, off + kDdp2EntryUnpackedOffset);
        entry.packed = ReadU32Le(archive, off + kDdp2EntryPackedOffset);
        entries.push_back(entry);
    }
    if (!Ddp2SlicesComplete(archive, entries)) {
        throw std::runtime_error("DDP2 entry slice truncated or overlaps header in " + label);
    }
    return entries;
}

static std::size_t ComputeStoredEntryLength(const Bytes& archive,
                                            const std::vector<Ddp2EntryMeta>& entries,
                                            const Ddp2EntryMeta& entry,
                                            const std::string& label) {
    const std::size_t data_start =
        kDdp2HeaderByteCount + entries.size() * kDdp2IndexEntryByteCount;
    const std::size_t offset = static_cast<std::size_t>(entry.offset);
    const std::size_t stored_len =
        static_cast<std::size_t>((entry.packed != 0U) ? entry.packed : entry.unpacked);
    if (offset < data_start || offset > archive.size() ||
        stored_len > archive.size() - offset) {
        throw std::runtime_error("DDP2 entry offset out of bounds in " + label);
    }
    if (stored_len == 0) {
        throw std::runtime_error("DDP2 entry has zero stored bytes in " + label);
    }
    return stored_len;
}

static std::uint8_t ComputeXorMaskByte(const std::uint8_t* orig_stored,
                                       std::size_t orig_stored_len,
                                       std::uint32_t orig_stored_hash,
                                       std::size_t byte_index) noexcept {
    const std::uint32_t idx32 = static_cast<std::uint32_t>(byte_index);
    const std::uint32_t shift =
        (idx32 & kHashByteIndexMask) * static_cast<std::uint32_t>(kBitsPerByte);
    const std::uint8_t hash_byte =
        static_cast<std::uint8_t>((orig_stored_hash >> shift) & kLowByteMask);
    const std::uint8_t stream_byte =
        static_cast<std::uint8_t>((idx32 * kXorStreamMultiplier + kXorStreamAddend) & kLowByteMask);
    return static_cast<std::uint8_t>(
        orig_stored[byte_index % orig_stored_len] ^ hash_byte ^ stream_byte);
}

static void AppendXorRecordsForArchive(const Bytes& orig_archive,
                                       const std::vector<Ddp2EntryMeta>& entries,
                                       std::uint32_t archive_id,
                                       const std::map<std::size_t, Bytes>& replacements,
                                       const std::string& label,
                                       Bytes& out_blob) {
    for (const auto& [entry_index, replacement] : replacements) {
        if (entry_index >= entries.size()) {
            throw std::runtime_error("Replacement index out of range for " + label + ": " +
                                     std::to_string(entry_index));
        }
        if (replacement.empty()) {
            throw std::runtime_error("Replacement payload is empty for " + label + " index " +
                                     std::to_string(entry_index));
        }
        const Ddp2EntryMeta& entry = entries[entry_index];
        const std::size_t stored_len =
            ComputeStoredEntryLength(orig_archive, entries, entry, label);
        const std::uint8_t* orig_stored_ptr = orig_archive.data() + entry.offset;
        const std::uint32_t orig_stored_hash =
            ComputeMenuMurmurHash2(orig_stored_ptr, stored_len);
        const std::uint32_t new_unpacked_size = static_cast<std::uint32_t>(replacement.size());
        const std::uint32_t new_unpacked_hash =
            ComputeMenuMurmurHash2(replacement.data(), replacement.size());

        WriteU32Le(out_blob, archive_id);
        WriteU32Le(out_blob, static_cast<std::uint32_t>(entry_index));
        WriteU32Le(out_blob, orig_stored_hash);
        WriteU32Le(out_blob, new_unpacked_size);
        WriteU32Le(out_blob, new_unpacked_hash);

        for (std::size_t k = 0; k < replacement.size(); ++k) {
            const std::uint8_t mask =
                ComputeXorMaskByte(orig_stored_ptr, stored_len, orig_stored_hash, k);
            out_blob.push_back(static_cast<std::uint8_t>(replacement[k] ^ mask));
        }
    }
}

static Bytes RebuildDdp2InMemory(const Bytes& orig_archive,
                                 const std::vector<Ddp2EntryMeta>& entries,
                                 const std::map<std::size_t, Bytes>& replacements) {
    struct EntryPlan {
        std::uint32_t offset = 0;
        std::uint32_t unpacked = 0;
        std::uint32_t packed = 0;
        std::uint32_t stored = 0;
        const Bytes* replacement = nullptr;
    };

    if (!Ddp2SlicesComplete(orig_archive, entries)) {
        throw std::runtime_error("Cannot rebuild DDP2 archive with incomplete or overlapping slices");
    }

    const std::size_t count = entries.size();
    const std::uint64_t data_start_u64 =
        static_cast<std::uint64_t>(kDdp2HeaderByteCount) +
        static_cast<std::uint64_t>(count) * static_cast<std::uint64_t>(kDdp2IndexEntryByteCount);
    if (data_start_u64 > static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) {
        throw std::runtime_error("DDP2 index table exceeds 32-bit offset limit");
    }

    std::vector<EntryPlan> plans;
    plans.reserve(count);
    std::uint64_t cursor_u64 = data_start_u64;
    for (std::size_t i = 0; i < count; ++i) {
        EntryPlan plan;
        plan.offset = static_cast<std::uint32_t>(cursor_u64);
        plan.unpacked = entries[i].unpacked;
        plan.packed = entries[i].packed;
        const auto rep_it = replacements.find(i);
        if (rep_it != replacements.end()) {
            if (rep_it->second.size() >
                static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()) -
                    kShsWrapHeaderByteCount) {
                throw std::runtime_error("DDP2 replacement entry exceeds 32-bit size limit");
            }
            plan.replacement = &rep_it->second;
            plan.unpacked = static_cast<std::uint32_t>(rep_it->second.size());
            plan.packed =
                static_cast<std::uint32_t>(rep_it->second.size() + kShsWrapHeaderByteCount);
            plan.stored = plan.packed;
        }
        if (rep_it == replacements.end()) {
            plan.stored = (entries[i].packed != 0U) ? entries[i].packed : entries[i].unpacked;
        }
        cursor_u64 += plan.stored;
        if (cursor_u64 > static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) {
            throw std::runtime_error("Rebuilt DDP2 archive exceeds 32-bit offset limit");
        }
        plans.push_back(plan);
    }

    Bytes out;
    out.reserve(static_cast<std::size_t>(cursor_u64));
    out.insert(out.end(),
               orig_archive.begin(),
               orig_archive.begin() + static_cast<std::ptrdiff_t>(kDdp2MagicByteCount));
    WriteU32Le(out, static_cast<std::uint32_t>(count));
    out.insert(out.end(),
               orig_archive.begin() + static_cast<std::ptrdiff_t>(kDdp2TailHeaderOffset),
               orig_archive.begin() + static_cast<std::ptrdiff_t>(kDdp2HeaderByteCount));

    for (const EntryPlan& plan : plans) {
        WriteU32Le(out, plan.offset);
        WriteU32Le(out, plan.unpacked);
        WriteU32Le(out, plan.packed);
        WriteU32Le(out, 0U);
    }

    for (std::size_t i = 0; i < count; ++i) {
        if (plans[i].replacement != nullptr) {
            const Bytes& rep = *plans[i].replacement;
            out.push_back(kShsLiteral32Opcode);
            const std::uint32_t n = static_cast<std::uint32_t>(rep.size());
            out.push_back(static_cast<std::uint8_t>((n >> kThreeBytesShift) & kLowByteMask));
            out.push_back(static_cast<std::uint8_t>((n >> kTwoBytesShift) & kLowByteMask));
            out.push_back(static_cast<std::uint8_t>((n >> kByteShift) & kLowByteMask));
            out.push_back(static_cast<std::uint8_t>(n & kLowByteMask));
            out.insert(out.end(), rep.begin(), rep.end());
            continue;
        }
        const std::size_t src_off = static_cast<std::size_t>(entries[i].offset);
        const std::size_t src_len = static_cast<std::size_t>(plans[i].stored);
        out.insert(out.end(),
                   orig_archive.begin() + static_cast<std::ptrdiff_t>(src_off),
                   orig_archive.begin() + static_cast<std::ptrdiff_t>(src_off + src_len));
    }

    return out;
}

static XorPatchHeader ParseXorPatchHeader(const Bytes& patch_blob) {
    if (patch_blob.size() < kXorMenuPatchHeaderSize ||
        std::memcmp(patch_blob.data(), kXorMenuPatchMagic, kXorMenuPatchMagicSize) != 0) {
        throw std::runtime_error("Invalid SHINMENU patch magic or header size");
    }

    const std::uint32_t format_version = ReadU32Le(patch_blob, kPatchVersionOffset);
    if (format_version != kXorMenuPatchFormatVersion) {
        throw std::runtime_error("Unsupported SHINMENU patch format version: " +
                                 std::to_string(format_version));
    }

    XorPatchHeader header;
    header.sin_sysd_total = ReadU32Le(patch_blob, kPatchSinSysdTotalOffset);
    header.sin_sysd_orig_size = ReadU32Le(patch_blob, kPatchSinSysdOrigSizeOffset);
    header.sin_sysd_patch_count = ReadU32Le(patch_blob, kPatchSinSysdCountOffset);
    header.bootup_total = ReadU32Le(patch_blob, kPatchBootupTotalOffset);
    header.bootup_orig_size = ReadU32Le(patch_blob, kPatchBootupOrigSizeOffset);
    header.bootup_patch_count = ReadU32Le(patch_blob, kPatchBootupCountOffset);
    if (header.sin_sysd_total == 0U) {
        throw std::runtime_error("SHINMENU header specifies zero sin_sysd entries");
    }
    return header;
}

static void UnmaskAndCollectXorRecords(
    const Bytes& orig_sin_sysd,
    const std::vector<Ddp2EntryMeta>& sin_sysd_entries,
    const Bytes& orig_bootup,
    const std::vector<Ddp2EntryMeta>& bootup_entries,
    const Bytes& patch_blob,
    const XorPatchHeader& header,
    MenuArchiveSet resolved_set,
    std::map<std::size_t, Bytes>& out_sin_sysd_replacements,
    std::map<std::size_t, Bytes>& out_bootup_replacements,
    std::size_t& out_skipped_records) {
    out_sin_sysd_replacements.clear();
    out_bootup_replacements.clear();
    out_skipped_records = 0;

    if (sin_sysd_entries.size() != header.sin_sysd_total ||
        !Ddp2SlicesComplete(orig_sin_sysd, sin_sysd_entries)) {
        throw std::runtime_error("sin_sysd.dat metadata or slice bounds mismatch against SHINMENU");
    }

    const bool apply_bootup =
        header.expects_bootup() && (resolved_set == MenuArchiveSet::kSinSysdAndBootup);
    if (apply_bootup) {
        if (header.bootup_total == 0U ||
            bootup_entries.size() != header.bootup_total ||
            !Ddp2SlicesComplete(orig_bootup, bootup_entries)) {
            throw std::runtime_error(
                "Bootup.dat metadata or slice bounds mismatch against SHINMENU");
        }
    }

    const std::uint64_t total_records_u64 =
        static_cast<std::uint64_t>(header.sin_sysd_patch_count) +
        static_cast<std::uint64_t>(header.bootup_patch_count);
    const std::size_t max_records =
        (patch_blob.size() - kXorMenuPatchHeaderSize) / kXorMenuPatchRecordHeaderSize;
    if (total_records_u64 > static_cast<std::uint64_t>(max_records)) {
        throw std::runtime_error("SHINMENU record count exceeds patch blob size");
    }

    const std::size_t total_records = static_cast<std::size_t>(total_records_u64);
    std::size_t cursor = kXorMenuPatchHeaderSize;
    std::set<std::uint32_t> seen_sin_sysd_indices;
    std::set<std::uint32_t> seen_bootup_indices;
    std::size_t skipped_records = 0;

    for (std::size_t rec = 0; rec < total_records; ++rec) {
        if (patch_blob.size() - cursor < kXorMenuPatchRecordHeaderSize) {
            throw std::runtime_error("Truncated SHINMENU record header");
        }
        const std::uint32_t archive_id = ReadU32Le(patch_blob, cursor + kRecordArchiveIdOffset);
        const std::uint32_t entry_index = ReadU32Le(patch_blob, cursor + kRecordEntryIndexOffset);
        const std::uint32_t orig_stored_hash =
            ReadU32Le(patch_blob, cursor + kRecordOrigHashOffset);
        const std::uint32_t new_unpacked_size =
            ReadU32Le(patch_blob, cursor + kRecordNewSizeOffset);
        const std::uint32_t new_unpacked_hash =
            ReadU32Le(patch_blob, cursor + kRecordNewHashOffset);
        cursor += kXorMenuPatchRecordHeaderSize;

        if (new_unpacked_size == 0U ||
            static_cast<std::size_t>(new_unpacked_size) > patch_blob.size() - cursor) {
            throw std::runtime_error("Invalid or truncated SHINMENU record payload");
        }

        const bool is_sin_sysd_slot = (rec < header.sin_sysd_patch_count);
        const std::uint32_t expected_archive_id =
            is_sin_sysd_slot ? kXorMenuArchiveIdSinSysd : kXorMenuArchiveIdBootup;
        if (archive_id != expected_archive_id) {
            throw std::runtime_error("Unexpected archive_id in SHINMENU record");
        }

        std::set<std::uint32_t>& seen_indices =
            is_sin_sysd_slot ? seen_sin_sysd_indices : seen_bootup_indices;
        if (!seen_indices.insert(entry_index).second) {
            throw std::runtime_error("Duplicate entry_index in SHINMENU patch blob");
        }

        if (!is_sin_sysd_slot && !apply_bootup) {
            cursor += new_unpacked_size;
            continue;
        }

        const Bytes& target_orig_archive = is_sin_sysd_slot ? orig_sin_sysd : orig_bootup;
        const std::vector<Ddp2EntryMeta>& target_entries =
            is_sin_sysd_slot ? sin_sysd_entries : bootup_entries;
        std::map<std::size_t, Bytes>& target_map =
            is_sin_sysd_slot ? out_sin_sysd_replacements : out_bootup_replacements;

        if (entry_index >= target_entries.size()) {
            throw std::runtime_error("SHINMENU entry_index out of bounds");
        }

        const Ddp2EntryMeta& entry = target_entries[entry_index];
        const std::size_t stored_len =
            ComputeStoredEntryLength(target_orig_archive, target_entries, entry, "SHINMENU target");
        const std::uint8_t* orig_stored_ptr = target_orig_archive.data() + entry.offset;
        const std::uint32_t actual_orig_hash =
            ComputeMenuMurmurHash2(orig_stored_ptr, stored_len);
        if (actual_orig_hash != orig_stored_hash) {
            if (resolved_set == MenuArchiveSet::kSinSysdOnly) {
                ++skipped_records;
                cursor += new_unpacked_size;
                continue;
            }
            throw std::runtime_error("Original entry MurmurHash2 mismatch at index " +
                                     std::to_string(entry_index));
        }

        Bytes unmasked(new_unpacked_size);
        for (std::size_t k = 0; k < new_unpacked_size; ++k) {
            const std::uint8_t mask =
                ComputeXorMaskByte(orig_stored_ptr, stored_len, orig_stored_hash, k);
            unmasked[k] = static_cast<std::uint8_t>(patch_blob[cursor + k] ^ mask);
        }
        cursor += new_unpacked_size;

        const std::uint32_t actual_new_hash =
            ComputeMenuMurmurHash2(unmasked.data(), unmasked.size());
        if (actual_new_hash != new_unpacked_hash) {
            throw std::runtime_error("Unmasked replacement MurmurHash2 mismatch at index " +
                                     std::to_string(entry_index));
        }

        target_map.emplace(static_cast<std::size_t>(entry_index), std::move(unmasked));
    }

    if (cursor != patch_blob.size()) {
        throw std::runtime_error("Trailing bytes at end of SHINMENU patch blob");
    }
    if (header.sin_sysd_patch_count > 0U && out_sin_sysd_replacements.empty()) {
        throw std::runtime_error("No sin_sysd records matched archive in SHINMENU patch blob");
    }

    out_skipped_records = skipped_records;
}

static void ValidateTgaHeaderFields(const TgaHeaderInfo& header) {
    if (header.color_map_type != 0) {
        throw std::runtime_error("TGA color map is not supported for menu sprites");
    }
    const bool valid_image_type =
        (header.image_type == kTgaImageTypeUncompressedTrueColor) ||
        (header.image_type == kTgaImageTypeRleTrueColor);
    if (!valid_image_type) {
        throw std::runtime_error("Unsupported TGA image_type: " +
                                 std::to_string(header.image_type));
    }
    const bool valid_bpp = (header.bpp == kTgaBitDepth24) || (header.bpp == kTgaBitDepth32);
    if (!valid_bpp) {
        throw std::runtime_error("Unsupported TGA bit depth: " + std::to_string(header.bpp));
    }
    if (header.width == 0 || header.height == 0) {
        throw std::runtime_error("TGA dimensions must be non-zero");
    }
}

static bool IsValidTgaPayload(const Bytes& payload) {
    if (payload.size() < kTgaHeaderByteCount) {
        return false;
    }
    const std::uint8_t color_map_type = payload[kTgaColorMapTypeOffset];
    const std::uint8_t image_type = payload[kTgaImageTypeOffset];
    const std::uint8_t bpp = payload[kTgaBppOffset];
    const std::uint16_t width = ReadU16Le(payload, kTgaWidthOffset);
    const std::uint16_t height = ReadU16Le(payload, kTgaHeightOffset);
    if (color_map_type != 0 || width == 0 || height == 0) {
        return false;
    }
    const bool valid_image_type =
        (image_type == kTgaImageTypeUncompressedTrueColor) ||
        (image_type == kTgaImageTypeRleTrueColor);
    const bool valid_bpp = (bpp == kTgaBitDepth24) || (bpp == kTgaBitDepth32);
    return valid_image_type && valid_bpp;
}

static bool PixelsEqualAt(const Bytes& pixels,
                          std::size_t first_pixel_offset,
                          std::size_t second_pixel_offset,
                          std::size_t bytes_per_pixel) {
    return std::memcmp(pixels.data() + first_pixel_offset,
                       pixels.data() + second_pixel_offset,
                       bytes_per_pixel) == 0;
}

static std::size_t MeasureIdenticalRun(const Bytes& pixels,
                                       std::size_t row_start_pixel,
                                       std::size_t current_pixel,
                                       std::size_t row_width,
                                       std::size_t bytes_per_pixel) {
    const std::size_t max_pixels =
        std::min(kTgaMaxRleRunLength, row_width - (current_pixel - row_start_pixel));
    const std::size_t base_offset = current_pixel * bytes_per_pixel;
    std::size_t run_length = kSinglePixelCount;
    while (run_length < max_pixels) {
        const std::size_t next_offset = (current_pixel + run_length) * bytes_per_pixel;
        if (!PixelsEqualAt(pixels, base_offset, next_offset, bytes_per_pixel)) {
            break;
        }
        ++run_length;
    }
    return run_length;
}

static std::size_t MeasureLiteralRun(const Bytes& pixels,
                                     std::size_t row_start_pixel,
                                     std::size_t current_pixel,
                                     std::size_t row_width,
                                     std::size_t bytes_per_pixel) {
    const std::size_t max_pixels =
        std::min(kTgaMaxRleRunLength, row_width - (current_pixel - row_start_pixel));
    std::size_t literal_length = kSinglePixelCount;
    while (literal_length < max_pixels) {
        const std::size_t idx = current_pixel + literal_length;
        const bool has_following_pixel = (idx + kSinglePixelCount) < (row_start_pixel + row_width);
        if (has_following_pixel &&
            PixelsEqualAt(pixels,
                          idx * bytes_per_pixel,
                          (idx + kSinglePixelCount) * bytes_per_pixel,
                          bytes_per_pixel)) {
            break;
        }
        ++literal_length;
    }
    return literal_length;
}

static void EncodeTgaScanlineRle(const Bytes& pixels,
                                 std::size_t row_start_pixel,
                                 std::size_t row_width,
                                 std::size_t bytes_per_pixel,
                                 Bytes& out) {
    std::size_t pixel_cursor = row_start_pixel;
    const std::size_t row_end_pixel = row_start_pixel + row_width;
    while (pixel_cursor < row_end_pixel) {
        const std::size_t identical_run = MeasureIdenticalRun(
            pixels, row_start_pixel, pixel_cursor, row_width, bytes_per_pixel);
        if (identical_run >= kMinRunLengthForRlePacket) {
            const std::uint8_t packet_header = static_cast<std::uint8_t>(
                kTgaRlePacketMask | static_cast<std::uint8_t>(identical_run - kTgaRleCountBias));
            out.push_back(packet_header);
            const std::size_t byte_offset = pixel_cursor * bytes_per_pixel;
            out.insert(out.end(),
                       pixels.begin() + static_cast<std::ptrdiff_t>(byte_offset),
                       pixels.begin() + static_cast<std::ptrdiff_t>(byte_offset + bytes_per_pixel));
            pixel_cursor += identical_run;
            continue;
        }

        const std::size_t literal_run = MeasureLiteralRun(
            pixels, row_start_pixel, pixel_cursor, row_width, bytes_per_pixel);
        const std::uint8_t packet_header =
            static_cast<std::uint8_t>((literal_run - kTgaRleCountBias) & kTgaRleCountMask);
        out.push_back(packet_header);
        const std::size_t byte_offset = pixel_cursor * bytes_per_pixel;
        const std::size_t byte_count = literal_run * bytes_per_pixel;
        out.insert(out.end(),
                   pixels.begin() + static_cast<std::ptrdiff_t>(byte_offset),
                   pixels.begin() + static_cast<std::ptrdiff_t>(byte_offset + byte_count));
        pixel_cursor += literal_run;
    }
}

static std::string ToLowerAscii(std::string text) {
    for (char& ch : text) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return text;
}

static bool StartsWith(const std::string& text, const std::string& prefix) {
    if (text.size() < prefix.size()) {
        return false;
    }
    return text.compare(0, prefix.size(), prefix) == 0;
}

static std::optional<std::size_t> ParseDigitsOnly(const std::string& digits) {
    if (digits.empty()) {
        return std::nullopt;
    }
    std::size_t value = 0;
    for (char ch : digits) {
        if (!std::isdigit(static_cast<unsigned char>(ch))) {
            return std::nullopt;
        }
        const std::size_t digit = static_cast<std::size_t>(ch - '0');
        if (value > (std::numeric_limits<std::size_t>::max() - digit) / kDecimalRadix) {
            return std::nullopt;
        }
        value = value * kDecimalRadix + digit;
    }
    return value;
}

static std::optional<DiscoveredAsset> TryClassifyAssetFile(const fs::path& file_path) {
    const std::string stem_lower = ToLowerAscii(file_path.stem().u8string());
    const std::string ext_lower = ToLowerAscii(file_path.extension().u8string());

    if (StartsWith(stem_lower, "sin_sysd_") || StartsWith(stem_lower, "sin_sysd#")) {
        const std::string index_part = stem_lower.substr(std::strlen("sin_sysd_"));
        const std::optional<std::size_t> parsed_index = ParseDigitsOnly(index_part);
        if (!parsed_index.has_value()) {
            return std::nullopt;
        }
        if (ext_lower == ".tga") {
            return DiscoveredAsset{AssetTargetArchive::kSinSysd,
                                   AssetPayloadKind::kTga,
                                   *parsed_index,
                                   file_path.u8string()};
        }
        if (ext_lower == ".csv") {
            return DiscoveredAsset{AssetTargetArchive::kSinSysd,
                                   AssetPayloadKind::kCsv,
                                   *parsed_index,
                                   file_path.u8string()};
        }
        if (ext_lower == ".bin" || ext_lower == ".bmp" || ext_lower == ".raw") {
            return DiscoveredAsset{AssetTargetArchive::kSinSysd,
                                   AssetPayloadKind::kRaw,
                                   *parsed_index,
                                   file_path.u8string()};
        }
        return std::nullopt;
    }

    if (StartsWith(stem_lower, "bootup_") || StartsWith(stem_lower, "bootup#")) {
        const std::string index_part = stem_lower.substr(std::strlen("bootup_"));
        const std::optional<std::size_t> parsed_index = ParseDigitsOnly(index_part);
        if (!parsed_index.has_value()) {
            return std::nullopt;
        }
        if (ext_lower == ".hxb") {
            return DiscoveredAsset{AssetTargetArchive::kBootup,
                                   AssetPayloadKind::kDecryptedHxb,
                                   *parsed_index,
                                   file_path.u8string()};
        }
        if (ext_lower == ".bin" || ext_lower == ".txt" || ext_lower == ".raw") {
            return DiscoveredAsset{AssetTargetArchive::kBootup,
                                   AssetPayloadKind::kRaw,
                                   *parsed_index,
                                   file_path.u8string()};
        }
        return std::nullopt;
    }

    return std::nullopt;
}

static std::vector<DiscoveredAsset> DiscoverAssetsInDirectory(const std::string& assets_dir) {
    std::vector<DiscoveredAsset> assets;
    if (assets_dir.empty()) {
        return assets;
    }
    const fs::path root_path = fs::u8path(assets_dir);
    if (!fs::exists(root_path)) {
        return assets;
    }

    std::vector<fs::path> candidate_files;
    for (const fs::directory_entry& dir_entry : fs::recursive_directory_iterator(root_path)) {
        if (dir_entry.is_regular_file()) {
            candidate_files.push_back(dir_entry.path());
        }
    }
    std::sort(candidate_files.begin(), candidate_files.end());

    for (const fs::path& file_path : candidate_files) {
        const std::optional<DiscoveredAsset> classified = TryClassifyAssetFile(file_path);
        if (classified.has_value()) {
            assets.push_back(*classified);
        }
    }
    return assets;
}

static Bytes DecompressDdp2EntryFromBytes(const Bytes& archive,
                                          const Ddp2EntryMeta& entry,
                                          const std::string& entry_label) {
    const std::size_t offset = static_cast<std::size_t>(entry.offset);
    const std::size_t stored_bytes =
        static_cast<std::size_t>((entry.packed != 0U) ? entry.packed : entry.unpacked);
    if (offset > archive.size() || stored_bytes > archive.size() - offset) {
        throw std::runtime_error("Truncated DDP2 slice for " + entry_label);
    }
    Bytes slice(archive.begin() + static_cast<std::ptrdiff_t>(offset),
                archive.begin() + static_cast<std::ptrdiff_t>(offset + stored_bytes));
    if (entry.packed != 0U) {
        Bytes decompressed = ddp::shs_decompress(slice, entry.unpacked);
        if (decompressed.size() != static_cast<std::size_t>(entry.unpacked)) {
            throw std::runtime_error("SHS decompressed length mismatch for " + entry_label);
        }
        return decompressed;
    }
    return slice;
}

static void ValidateReplacementTgaAgainstOriginal(const Bytes& original_bytes,
                                                  const Bytes& replacement_bytes,
                                                  const std::string& entry_label) {
    const TgaHeaderInfo original_header = ReadTgaHeader(original_bytes);
    const TgaHeaderInfo replacement_header = ReadTgaHeader(replacement_bytes);

    if (replacement_header.width != original_header.width ||
        replacement_header.height != original_header.height) {
        throw std::runtime_error(
            "TGA dimension mismatch for " + entry_label + ": expected " +
            std::to_string(original_header.width) + "x" + std::to_string(original_header.height) +
            ", got " + std::to_string(replacement_header.width) + "x" +
            std::to_string(replacement_header.height));
    }
    if (replacement_header.bpp != original_header.bpp) {
        throw std::runtime_error("TGA bit-depth mismatch for " + entry_label + ": expected " +
                                 std::to_string(original_header.bpp) + ", got " +
                                 std::to_string(replacement_header.bpp));
    }
    if (replacement_header.descriptor != original_header.descriptor) {
        throw std::runtime_error("TGA descriptor mismatch for " + entry_label + ": expected " +
                                 std::to_string(original_header.descriptor) + ", got " +
                                 std::to_string(replacement_header.descriptor));
    }

    const Bytes decoded_pixels = DecodeTgaPixels(replacement_bytes);
    const std::size_t expected_pixel_bytes =
        static_cast<std::size_t>(original_header.width) *
        static_cast<std::size_t>(original_header.height) *
        (static_cast<std::size_t>(original_header.bpp) / kBitsPerByte);
    if (decoded_pixels.size() != expected_pixel_bytes) {
        throw std::runtime_error("Decoded TGA pixel buffer size mismatch for " + entry_label);
    }
}

static Bytes PrepareBootupReplacementPayload(const DiscoveredAsset& asset) {
    Bytes payload = read_file(asset.file_path);
    if (payload.empty()) {
        throw std::runtime_error("Replacement Bootup asset is empty: " + asset.file_path);
    }
    if (asset.kind != AssetPayloadKind::kDecryptedHxb) {
        return payload;
    }
    if (payload.size() < kHxbMinHeaderBytes ||
        std::memcmp(payload.data(), "DDWuHXB", kHxbMagicLength) != 0) {
        throw std::runtime_error("Invalid DDWuHXB header in " + asset.file_path);
    }
    const std::size_t total_len = payload.size();
    payload[kHxbLengthHighOffset] =
        static_cast<std::uint8_t>((total_len >> kTwoBytesShift) & kLowByteMask);
    payload[kHxbLengthMidOffset] =
        static_cast<std::uint8_t>((total_len >> kByteShift) & kLowByteMask);
    payload[kHxbLengthLowOffset] = static_cast<std::uint8_t>(total_len & kLowByteMask);
    return ddp::decrypt_hxb(payload);
}

static void VerifyDdp2ArchiveInMemory(const Bytes& orig_archive,
                                      const std::vector<Ddp2EntryMeta>& orig_entries,
                                      const Bytes& repacked_archive,
                                      const std::map<std::size_t, Bytes>& patched_by_index,
                                      const std::map<std::size_t, AssetPayloadKind>& kind_by_index,
                                      const std::string& archive_label) {
    const std::vector<Ddp2EntryMeta> repacked_entries =
        ParseDdp2EntriesFromBytes(repacked_archive, archive_label);
    if (orig_entries.size() != repacked_entries.size()) {
        throw std::runtime_error("Entry count mismatch after repacking " + archive_label);
    }

    for (std::size_t i = 0; i < repacked_entries.size(); ++i) {
        const std::string entry_label = archive_label + "#" + std::to_string(i);
        const Bytes actual_payload =
            DecompressDdp2EntryFromBytes(repacked_archive, repacked_entries[i], entry_label);
        const auto patched_it = patched_by_index.find(i);
        if (patched_it != patched_by_index.end()) {
            if (actual_payload != patched_it->second) {
                throw std::runtime_error("Patched payload mismatch at entry index " +
                                         std::to_string(i) + " in " + archive_label);
            }
            const auto kind_it = kind_by_index.find(i);
            if (kind_it != kind_by_index.end() && kind_it->second == AssetPayloadKind::kTga) {
                const Bytes orig_payload =
                    DecompressDdp2EntryFromBytes(orig_archive, orig_entries[i], entry_label);
                ValidateReplacementTgaAgainstOriginal(orig_payload, actual_payload, entry_label);
            }
            continue;
        }

        const Bytes expected_unpatched =
            DecompressDdp2EntryFromBytes(orig_archive, orig_entries[i], entry_label);
        if (actual_payload != expected_unpatched) {
            throw std::runtime_error("Untouched entry corrupted at index " + std::to_string(i) +
                                     " in " + archive_label);
        }
    }
}

static fs::path ResolveSinSysdPath(const fs::path& game_root) {
    const fs::path data_subdir_path = game_root / "Data" / "sin_sysd.dat";
    const fs::path data_subdir_bak = game_root / "Data" / "sin_sysd.dat.bak";
    if (fs::exists(data_subdir_path) || fs::exists(data_subdir_bak)) {
        return data_subdir_path;
    }
    const fs::path direct_path = game_root / "sin_sysd.dat";
    const fs::path direct_bak = game_root / "sin_sysd.dat.bak";
    if (fs::exists(direct_path) || fs::exists(direct_bak)) {
        return direct_path;
    }
    return data_subdir_path;
}

static Bytes ReadOriginalArchiveBytes(const fs::path& live_path,
                                      const fs::path& backup_path,
                                      bool& out_has_backup) {
    out_has_backup = fs::exists(backup_path);
    if (out_has_backup) {
        return read_file(backup_path.u8string());
    }
    if (!fs::exists(live_path)) {
        throw std::runtime_error("Archive not found: " + live_path.u8string());
    }
    return read_file(live_path.u8string());
}

static void StageAndCommitArchivesAtomically(
    const fs::path& game_root,
    const fs::path& sin_sysd_path,
    const fs::path& sin_sysd_bak_path,
    bool has_sin_sysd_bak,
    const Bytes& orig_sin_sysd,
    const Bytes& patched_sin_sysd,
    bool touch_bootup,
    const fs::path& bootup_path,
    const fs::path& bootup_bak_path,
    bool has_bootup_bak,
    const Bytes& orig_bootup,
    const Bytes& patched_bootup,
    const std::string& build_patch_out,
    const Bytes* built_patch_blob,
    const Bytes* sentinel_bytes) {
    ScopedStagedTempFiles staged;
    const bool need_sin_sysd_bak = !has_sin_sysd_bak;
    const bool need_bootup_bak = touch_bootup && !has_bootup_bak;

    const fs::path sin_sysd_bak_tmp =
        staged.track(fs::u8path(sin_sysd_bak_path.u8string() + ".tmp"));
    const fs::path bootup_bak_tmp =
        staged.track(fs::u8path(bootup_bak_path.u8string() + ".tmp"));
    const fs::path sin_sysd_tmp =
        staged.track(fs::u8path(sin_sysd_path.u8string() + ".tmp"));
    const fs::path bootup_tmp =
        staged.track(fs::u8path(bootup_path.u8string() + ".tmp"));

    if (need_sin_sysd_bak) {
        WriteAndFlushTempFile(sin_sysd_bak_tmp, orig_sin_sysd);
    }
    if (need_bootup_bak) {
        WriteAndFlushTempFile(bootup_bak_tmp, orig_bootup);
    }
    WriteAndFlushTempFile(sin_sysd_tmp, patched_sin_sysd);
    if (touch_bootup) {
        WriteAndFlushTempFile(bootup_tmp, patched_bootup);
    }

    fs::path build_patch_target;
    fs::path build_patch_tmp;
    if (!build_patch_out.empty() && built_patch_blob != nullptr) {
        build_patch_target = fs::u8path(build_patch_out);
        build_patch_tmp = staged.track(fs::u8path(build_patch_out + ".tmp"));
        WriteAndFlushTempFile(build_patch_tmp, *built_patch_blob);
    }

    const fs::path sentinel_path = game_root / "menu_patch.applied";
    fs::path sentinel_tmp;
    if (sentinel_bytes != nullptr) {
        sentinel_tmp = staged.track(fs::u8path(sentinel_path.u8string() + ".tmp"));
        WriteAndFlushTempFile(sentinel_tmp, *sentinel_bytes);
    }

    if (need_sin_sysd_bak) {
        CommitTempFileAtomically(sin_sysd_bak_tmp, sin_sysd_bak_path);
    }
    if (need_bootup_bak) {
        CommitTempFileAtomically(bootup_bak_tmp, bootup_bak_path);
    }

    RemoveFileIfPresent(sentinel_path);

    CommitTempFileAtomically(sin_sysd_tmp, sin_sysd_path);
    if (touch_bootup) {
        CommitTempFileAtomically(bootup_tmp, bootup_path);
    }
    if (!build_patch_out.empty() && built_patch_blob != nullptr) {
        CommitTempFileAtomically(build_patch_tmp, build_patch_target);
    }
    if (sentinel_bytes != nullptr) {
        CommitTempFileAtomically(sentinel_tmp, sentinel_path);
    }
}

TgaHeaderInfo ReadTgaHeader(const Bytes& data) {
    if (data.size() < kTgaHeaderByteCount) {
        throw std::runtime_error("TGA buffer shorter than 18-byte header");
    }
    TgaHeaderInfo header;
    header.id_length = data[kTgaIdLengthOffset];
    header.color_map_type = data[kTgaColorMapTypeOffset];
    header.image_type = data[kTgaImageTypeOffset];
    header.color_map_first_entry = ReadU16Le(data, kTgaColorMapFirstEntryOffset);
    header.color_map_length = ReadU16Le(data, kTgaColorMapLengthOffset);
    header.color_map_entry_size = data[kTgaColorMapEntrySizeOffset];
    header.x_origin = ReadU16Le(data, kTgaXOriginOffset);
    header.y_origin = ReadU16Le(data, kTgaYOriginOffset);
    header.width = ReadU16Le(data, kTgaWidthOffset);
    header.height = ReadU16Le(data, kTgaHeightOffset);
    header.bpp = data[kTgaBppOffset];
    header.descriptor = data[kTgaDescriptorOffset];

    ValidateTgaHeaderFields(header);
    const std::size_t pixel_data_offset =
        kTgaHeaderByteCount + static_cast<std::size_t>(header.id_length);
    if (data.size() < pixel_data_offset) {
        throw std::runtime_error("TGA buffer truncated inside image ID field");
    }
    return header;
}

Bytes DecodeTgaPixels(const Bytes& data) {
    const TgaHeaderInfo header = ReadTgaHeader(data);
    const std::size_t bytes_per_pixel = static_cast<std::size_t>(header.bpp) / kBitsPerByte;
    const std::size_t total_pixels =
        static_cast<std::size_t>(header.width) * static_cast<std::size_t>(header.height);
    const std::size_t expected_pixel_bytes = total_pixels * bytes_per_pixel;
    std::size_t cursor = kTgaHeaderByteCount + static_cast<std::size_t>(header.id_length);

    if (header.image_type == kTgaImageTypeUncompressedTrueColor) {
        if (expected_pixel_bytes > data.size() - cursor) {
            throw std::runtime_error("Uncompressed TGA pixel data is truncated");
        }
        return Bytes(data.begin() + static_cast<std::ptrdiff_t>(cursor),
                     data.begin() + static_cast<std::ptrdiff_t>(cursor + expected_pixel_bytes));
    }

    Bytes decoded;
    decoded.reserve(expected_pixel_bytes);
    while (decoded.size() < expected_pixel_bytes) {
        if (cursor >= data.size()) {
            throw std::runtime_error("RLE TGA stream ended before all pixels were decoded");
        }
        const std::uint8_t packet_header = data[cursor];
        ++cursor;
        const std::size_t run_length =
            static_cast<std::size_t>(packet_header & kTgaRleCountMask) + kTgaRleCountBias;
        const std::size_t run_byte_count = run_length * bytes_per_pixel;
        if (run_byte_count > expected_pixel_bytes - decoded.size()) {
            throw std::runtime_error("RLE TGA packet overflows image pixel capacity");
        }

        const bool is_rle_packet = (packet_header & kTgaRlePacketMask) != 0;
        if (is_rle_packet) {
            if (bytes_per_pixel > data.size() - cursor) {
                throw std::runtime_error("RLE TGA repeat packet truncated");
            }
            for (std::size_t i = 0; i < run_length; ++i) {
                decoded.insert(decoded.end(),
                               data.begin() + static_cast<std::ptrdiff_t>(cursor),
                               data.begin() +
                                   static_cast<std::ptrdiff_t>(cursor + bytes_per_pixel));
            }
            cursor += bytes_per_pixel;
            continue;
        }

        if (run_byte_count > data.size() - cursor) {
            throw std::runtime_error("RLE TGA literal packet truncated");
        }
        decoded.insert(decoded.end(),
                       data.begin() + static_cast<std::ptrdiff_t>(cursor),
                       data.begin() + static_cast<std::ptrdiff_t>(cursor + run_byte_count));
        cursor += run_byte_count;
    }

    return decoded;
}

Bytes EncodeTga(const TgaHeaderInfo& header, const Bytes& pixels) {
    ValidateTgaHeaderFields(header);
    if (header.id_length != 0) {
        throw std::runtime_error("EncodeTga requires id_length == 0");
    }
    const std::size_t bytes_per_pixel = static_cast<std::size_t>(header.bpp) / kBitsPerByte;
    const std::size_t expected_pixel_bytes =
        static_cast<std::size_t>(header.width) * static_cast<std::size_t>(header.height) *
        bytes_per_pixel;
    if (pixels.size() != expected_pixel_bytes) {
        throw std::runtime_error("EncodeTga pixel buffer size does not match header dimensions");
    }

    Bytes out;
    out.reserve(kTgaHeaderByteCount + expected_pixel_bytes);
    out.push_back(header.id_length);
    out.push_back(header.color_map_type);
    out.push_back(header.image_type);
    WriteU16Le(out, header.color_map_first_entry);
    WriteU16Le(out, header.color_map_length);
    out.push_back(header.color_map_entry_size);
    WriteU16Le(out, header.x_origin);
    WriteU16Le(out, header.y_origin);
    WriteU16Le(out, header.width);
    WriteU16Le(out, header.height);
    out.push_back(header.bpp);
    out.push_back(header.descriptor);

    if (header.image_type == kTgaImageTypeUncompressedTrueColor) {
        out.insert(out.end(), pixels.begin(), pixels.end());
        return out;
    }

    const std::size_t width = static_cast<std::size_t>(header.width);
    const std::size_t height = static_cast<std::size_t>(header.height);
    for (std::size_t row = 0; row < height; ++row) {
        EncodeTgaScanlineRle(pixels, row * width, width, bytes_per_pixel, out);
    }
    return out;
}

std::uint32_t ComputeMenuMurmurHash2(const std::uint8_t* data, std::size_t len) {
    std::uint32_t h = static_cast<std::uint32_t>(len);
    std::size_t i = 0;
    while (len - i >= kWordBytes) {
        std::uint32_t k = ReadU32LePtr(data + i);
        k *= kMurmurMultiplier;
        k ^= k >> kMurmurShiftR;
        k *= kMurmurMultiplier;
        h *= kMurmurMultiplier;
        h ^= k;
        i += kWordBytes;
    }
    const std::size_t rem = len - i;
    if (rem == kRemThreeBytes) {
        h ^= static_cast<std::uint32_t>(data[i + kByteOffset2]) << kTwoBytesShift;
    }
    if (rem >= kRemTwoBytes) {
        h ^= static_cast<std::uint32_t>(data[i + kByteOffset1]) << kByteShift;
    }
    if (rem >= kRemOneByte) {
        h ^= static_cast<std::uint32_t>(data[i]);
        h *= kMurmurMultiplier;
    }
    h ^= h >> kMurmurFinalShift1;
    h *= kMurmurMultiplier;
    h ^= h >> kMurmurFinalShift2;
    return h;
}

Bytes BuildXorMenuPatchBlob(const Bytes& orig_sin_sysd,
                            const std::map<std::size_t, Bytes>& sin_sysd_replacements,
                            const Bytes& orig_bootup,
                            const std::map<std::size_t, Bytes>& bootup_replacements) {
    const std::vector<Ddp2EntryMeta> sin_sysd_entries =
        ParseDdp2EntriesFromBytes(orig_sin_sysd, "sin_sysd.dat");
    std::vector<Ddp2EntryMeta> bootup_entries;
    if (!orig_bootup.empty()) {
        bootup_entries = ParseDdp2EntriesFromBytes(orig_bootup, "Bootup.dat");
    }
    if (orig_bootup.empty() && !bootup_replacements.empty()) {
        throw std::runtime_error("Cannot build Bootup XOR records when orig_bootup is empty");
    }

    Bytes blob;
    blob.insert(blob.end(), kXorMenuPatchMagic, kXorMenuPatchMagic + kXorMenuPatchMagicSize);
    WriteU32Le(blob, kXorMenuPatchFormatVersion);
    WriteU32Le(blob, static_cast<std::uint32_t>(sin_sysd_entries.size()));
    WriteU32Le(blob, static_cast<std::uint32_t>(orig_sin_sysd.size()));
    WriteU32Le(blob, static_cast<std::uint32_t>(sin_sysd_replacements.size()));
    WriteU32Le(blob, static_cast<std::uint32_t>(bootup_entries.size()));
    WriteU32Le(blob, static_cast<std::uint32_t>(orig_bootup.size()));
    WriteU32Le(blob, static_cast<std::uint32_t>(bootup_replacements.size()));

    AppendXorRecordsForArchive(orig_sin_sysd,
                               sin_sysd_entries,
                               kXorMenuArchiveIdSinSysd,
                               sin_sysd_replacements,
                               "sin_sysd.dat",
                               blob);
    if (!orig_bootup.empty()) {
        AppendXorRecordsForArchive(orig_bootup,
                                   bootup_entries,
                                   kXorMenuArchiveIdBootup,
                                   bootup_replacements,
                                   "Bootup.dat",
                                   blob);
    }

    return blob;
}

void ApplyXorMenuPatchBlobToDdp2(const Bytes& orig_sin_sysd,
                                 const Bytes& orig_bootup,
                                 const Bytes& patch_blob,
                                 Bytes& out_patched_sin_sysd,
                                 Bytes& out_patched_bootup,
                                 MenuArchiveSet set,
                                 std::size_t* out_skipped_records) {
    out_patched_sin_sysd.clear();
    out_patched_bootup.clear();
    if (out_skipped_records != nullptr) {
        *out_skipped_records = 0;
    }

    const XorPatchHeader header = ParseXorPatchHeader(patch_blob);
    MenuArchiveSet resolved_set = set;
    if (resolved_set == MenuArchiveSet::kAuto) {
        resolved_set = (header.expects_bootup() && orig_bootup.empty())
                           ? MenuArchiveSet::kSinSysdOnly
                           : MenuArchiveSet::kSinSysdAndBootup;
    }

    const std::vector<Ddp2EntryMeta> sin_sysd_entries =
        ParseDdp2EntriesFromBytes(orig_sin_sysd, "sin_sysd.dat");
    const bool apply_bootup =
        header.expects_bootup() && (resolved_set == MenuArchiveSet::kSinSysdAndBootup);
    std::vector<Ddp2EntryMeta> bootup_entries;
    if (apply_bootup) {
        bootup_entries = ParseDdp2EntriesFromBytes(orig_bootup, "Bootup.dat");
    }

    std::map<std::size_t, Bytes> sin_sysd_replacements;
    std::map<std::size_t, Bytes> bootup_replacements;
    std::size_t skipped_records = 0;
    UnmaskAndCollectXorRecords(orig_sin_sysd,
                               sin_sysd_entries,
                               orig_bootup,
                               bootup_entries,
                               patch_blob,
                               header,
                               resolved_set,
                               sin_sysd_replacements,
                               bootup_replacements,
                               skipped_records);

    Bytes rebuilt_sin_sysd =
        RebuildDdp2InMemory(orig_sin_sysd, sin_sysd_entries, sin_sysd_replacements);
    Bytes rebuilt_bootup;
    if (apply_bootup) {
        rebuilt_bootup =
            RebuildDdp2InMemory(orig_bootup, bootup_entries, bootup_replacements);
    }

    out_patched_sin_sysd = std::move(rebuilt_sin_sysd);
    out_patched_bootup = std::move(rebuilt_bootup);
    if (out_skipped_records != nullptr) {
        *out_skipped_records = skipped_records;
    }
}

struct MenuArchivePatcher::Impl {
    MenuPatchOptions options;

    explicit Impl(MenuPatchOptions opts) : options(std::move(opts)) {}

    MenuPatchStats ExecuteFromPatchFile(const fs::path& game_root,
                                        const fs::path& sin_sysd_path,
                                        const fs::path& sin_sysd_bak_path,
                                        const fs::path& bootup_path,
                                        const fs::path& bootup_bak_path,
                                        bool has_bootup_on_disk) {
        const Bytes patch_blob = read_file(options.patch_file);
        const XorPatchHeader header = ParseXorPatchHeader(patch_blob);
        const MenuArchiveSet resolved_set = ResolveArchiveSet(
            options.archive_set, game_root, has_bootup_on_disk, header.expects_bootup());
        const bool apply_bootup =
            header.expects_bootup() && (resolved_set == MenuArchiveSet::kSinSysdAndBootup);

        bool has_sin_sysd_bak = false;
        const Bytes orig_sin_sysd =
            ReadOriginalArchiveBytes(sin_sysd_path, sin_sysd_bak_path, has_sin_sysd_bak);
        const std::vector<Ddp2EntryMeta> sin_sysd_entries =
            ParseDdp2EntriesFromBytes(orig_sin_sysd, sin_sysd_path.u8string());

        bool has_bootup_bak = false;
        Bytes orig_bootup;
        std::vector<Ddp2EntryMeta> bootup_entries;
        if (apply_bootup) {
            orig_bootup =
                ReadOriginalArchiveBytes(bootup_path, bootup_bak_path, has_bootup_bak);
            bootup_entries = ParseDdp2EntriesFromBytes(orig_bootup, bootup_path.u8string());
        }

        std::map<std::size_t, Bytes> sin_sysd_payloads;
        std::map<std::size_t, Bytes> bootup_payloads;
        std::size_t skipped_records = 0;
        UnmaskAndCollectXorRecords(orig_sin_sysd,
                                   sin_sysd_entries,
                                   orig_bootup,
                                   bootup_entries,
                                   patch_blob,
                                   header,
                                   resolved_set,
                                   sin_sysd_payloads,
                                   bootup_payloads,
                                   skipped_records);

        const Bytes patched_sin_sysd =
            RebuildDdp2InMemory(orig_sin_sysd, sin_sysd_entries, sin_sysd_payloads);
        Bytes patched_bootup;
        if (apply_bootup) {
            patched_bootup =
                RebuildDdp2InMemory(orig_bootup, bootup_entries, bootup_payloads);
        }

        MenuPatchStats stats;
        stats.sin_sysd_total_entries = sin_sysd_entries.size();
        stats.sin_sysd_skipped_count = skipped_records;
        stats.bootup_skipped = (resolved_set == MenuArchiveSet::kSinSysdOnly);
        if (apply_bootup) {
            stats.bootup_total_entries = bootup_entries.size();
            stats.bootup_patched_count = bootup_payloads.size();
        }

        std::map<std::size_t, AssetPayloadKind> sin_sysd_kinds;
        std::map<std::size_t, AssetPayloadKind> bootup_kinds;
        for (const auto& [entry_index, payload] : sin_sysd_payloads) {
            if (IsValidTgaPayload(payload)) {
                ++stats.sin_sysd_patched_tga_count;
                sin_sysd_kinds.emplace(entry_index, AssetPayloadKind::kTga);
                continue;
            }
            ++stats.sin_sysd_patched_csv_count;
            sin_sysd_kinds.emplace(entry_index, AssetPayloadKind::kCsv);
        }
        for (const auto& [entry_index, payload] : bootup_payloads) {
            (void)payload;
            bootup_kinds.emplace(entry_index, AssetPayloadKind::kRaw);
        }

        if (options.verify) {
            VerifyDdp2ArchiveInMemory(orig_sin_sysd,
                                      sin_sysd_entries,
                                      patched_sin_sysd,
                                      sin_sysd_payloads,
                                      sin_sysd_kinds,
                                      sin_sysd_path.u8string());
            if (apply_bootup) {
                VerifyDdp2ArchiveInMemory(orig_bootup,
                                          bootup_entries,
                                          patched_bootup,
                                          bootup_payloads,
                                          bootup_kinds,
                                          bootup_path.u8string());
            }
            stats.verified = true;
        }

        const std::uint64_t sentinel_bootup_size =
            apply_bootup ? static_cast<std::uint64_t>(patched_bootup.size()) : 0ULL;
        const Bytes sentinel_bytes = BuildSentinelBytes(
            patch_blob,
            static_cast<std::uint64_t>(patched_sin_sysd.size()),
            sentinel_bootup_size);

        StageAndCommitArchivesAtomically(game_root,
                                         sin_sysd_path,
                                         sin_sysd_bak_path,
                                         has_sin_sysd_bak,
                                         orig_sin_sysd,
                                         patched_sin_sysd,
                                         apply_bootup,
                                         bootup_path,
                                         bootup_bak_path,
                                         has_bootup_bak,
                                         orig_bootup,
                                         patched_bootup,
                                         {},
                                         nullptr,
                                         &sentinel_bytes);
        return stats;
    }

    MenuPatchStats ExecuteFromLooseAssets(const fs::path& game_root,
                                          const fs::path& sin_sysd_path,
                                          const fs::path& sin_sysd_bak_path,
                                          const fs::path& bootup_path,
                                          const fs::path& bootup_bak_path,
                                          bool has_bootup_on_disk) {
        const std::vector<DiscoveredAsset> discovered =
            DiscoverAssetsInDirectory(options.assets_dir);
        const bool has_bootup_assets = std::any_of(
            discovered.begin(), discovered.end(), [](const DiscoveredAsset& asset) {
                return asset.archive == AssetTargetArchive::kBootup;
            });

        const MenuArchiveSet resolved_set = ResolveArchiveSet(
            options.archive_set, game_root, has_bootup_on_disk, has_bootup_assets);
        const bool skip_bootup = (resolved_set == MenuArchiveSet::kSinSysdOnly);
        const bool touch_bootup = !skip_bootup && has_bootup_on_disk;

        bool has_sin_sysd_bak = false;
        const Bytes orig_sin_sysd =
            ReadOriginalArchiveBytes(sin_sysd_path, sin_sysd_bak_path, has_sin_sysd_bak);
        const std::vector<Ddp2EntryMeta> sin_sysd_entries =
            ParseDdp2EntriesFromBytes(orig_sin_sysd, sin_sysd_path.u8string());

        bool has_bootup_bak = false;
        Bytes orig_bootup;
        std::vector<Ddp2EntryMeta> bootup_entries;
        if (touch_bootup) {
            orig_bootup =
                ReadOriginalArchiveBytes(bootup_path, bootup_bak_path, has_bootup_bak);
            bootup_entries = ParseDdp2EntriesFromBytes(orig_bootup, bootup_path.u8string());
        }

        std::map<std::size_t, Bytes> sin_sysd_payloads;
        std::map<std::size_t, AssetPayloadKind> sin_sysd_kinds;
        std::map<std::size_t, Bytes> bootup_payloads;
        std::map<std::size_t, AssetPayloadKind> bootup_kinds;

        MenuPatchStats stats;
        stats.sin_sysd_total_entries = sin_sysd_entries.size();
        stats.bootup_skipped = skip_bootup;
        if (touch_bootup) {
            stats.bootup_total_entries = bootup_entries.size();
        }

        for (const DiscoveredAsset& asset : discovered) {
            if (asset.archive == AssetTargetArchive::kSinSysd) {
                if (asset.entry_index >= sin_sysd_entries.size()) {
                    throw std::runtime_error("sin_sysd replacement index out of range: " +
                                             std::to_string(asset.entry_index));
                }
                if (sin_sysd_payloads.count(asset.entry_index) != 0) {
                    throw std::runtime_error("Duplicate replacement for sin_sysd index " +
                                             std::to_string(asset.entry_index));
                }
                Bytes replacement_bytes = read_file(asset.file_path);
                if (replacement_bytes.empty()) {
                    throw std::runtime_error("Replacement sin_sysd asset is empty: " +
                                             asset.file_path);
                }
                if (asset.kind == AssetPayloadKind::kTga) {
                    const Bytes orig_bytes = DecompressDdp2EntryFromBytes(
                        orig_sin_sysd,
                        sin_sysd_entries[asset.entry_index],
                        sin_sysd_path.u8string() + "#" + std::to_string(asset.entry_index));
                    ValidateReplacementTgaAgainstOriginal(
                        orig_bytes, replacement_bytes, asset.file_path);
                    ++stats.sin_sysd_patched_tga_count;
                }
                if (asset.kind == AssetPayloadKind::kCsv) {
                    ++stats.sin_sysd_patched_csv_count;
                }
                if (asset.kind == AssetPayloadKind::kRaw) {
                    ++stats.sin_sysd_patched_raw_count;
                }
                sin_sysd_payloads.emplace(asset.entry_index, std::move(replacement_bytes));
                sin_sysd_kinds.emplace(asset.entry_index, asset.kind);
                continue;
            }

            if (skip_bootup) {
                continue;
            }
            if (!touch_bootup) {
                throw std::runtime_error(
                    "Found Bootup replacement asset, but Bootup.dat does not exist in " +
                    options.game_dir);
            }
            if (asset.entry_index >= bootup_entries.size()) {
                throw std::runtime_error("Bootup replacement index out of range: " +
                                         std::to_string(asset.entry_index));
            }
            if (bootup_payloads.count(asset.entry_index) != 0) {
                throw std::runtime_error("Duplicate replacement for Bootup index " +
                                         std::to_string(asset.entry_index));
            }
            Bytes bootup_bytes = PrepareBootupReplacementPayload(asset);
            bootup_payloads.emplace(asset.entry_index, std::move(bootup_bytes));
            bootup_kinds.emplace(asset.entry_index, asset.kind);
            ++stats.bootup_patched_count;
        }

        std::optional<Bytes> built_patch_blob;
        if (!options.build_patch_out.empty()) {
            built_patch_blob = BuildXorMenuPatchBlob(
                orig_sin_sysd, sin_sysd_payloads, orig_bootup, bootup_payloads);
            Bytes verify_sin_sysd;
            Bytes verify_bootup;
            ApplyXorMenuPatchBlobToDdp2(orig_sin_sysd,
                                        orig_bootup,
                                        *built_patch_blob,
                                        verify_sin_sysd,
                                        verify_bootup,
                                        resolved_set);
        }

        const Bytes patched_sin_sysd =
            RebuildDdp2InMemory(orig_sin_sysd, sin_sysd_entries, sin_sysd_payloads);
        Bytes patched_bootup;
        if (touch_bootup) {
            patched_bootup =
                RebuildDdp2InMemory(orig_bootup, bootup_entries, bootup_payloads);
        }

        if (options.verify) {
            VerifyDdp2ArchiveInMemory(orig_sin_sysd,
                                      sin_sysd_entries,
                                      patched_sin_sysd,
                                      sin_sysd_payloads,
                                      sin_sysd_kinds,
                                      sin_sysd_path.u8string());
            if (touch_bootup) {
                VerifyDdp2ArchiveInMemory(orig_bootup,
                                          bootup_entries,
                                          patched_bootup,
                                          bootup_payloads,
                                          bootup_kinds,
                                          bootup_path.u8string());
            }
            stats.verified = true;
        }

        StageAndCommitArchivesAtomically(
            game_root,
            sin_sysd_path,
            sin_sysd_bak_path,
            has_sin_sysd_bak,
            orig_sin_sysd,
            patched_sin_sysd,
            touch_bootup,
            bootup_path,
            bootup_bak_path,
            has_bootup_bak,
            orig_bootup,
            patched_bootup,
            options.build_patch_out,
            built_patch_blob.has_value() ? &(*built_patch_blob) : nullptr,
            nullptr);
        return stats;
    }

    MenuPatchStats Execute() {
        if (options.game_dir.empty()) {
            throw std::runtime_error("game_dir must not be empty");
        }
#ifdef _WIN32
        ScopedNamedMutex mutex_guard(kMenuPatchMutexName, kMenuPatchMutexTimeoutMs);
#endif
        const fs::path game_root = fs::u8path(options.game_dir);
        const fs::path sin_sysd_path = ResolveSinSysdPath(game_root);
        const fs::path sin_sysd_bak_path = fs::u8path(sin_sysd_path.u8string() + ".bak");
        const fs::path bootup_path = game_root / "Bootup.dat";
        const fs::path bootup_bak_path = game_root / "Bootup.dat.bak";
        const bool has_bootup_on_disk = fs::exists(bootup_path) || fs::exists(bootup_bak_path);

        const bool has_assets_dir =
            !options.assets_dir.empty() && fs::exists(fs::u8path(options.assets_dir));
        if (options.build_patch_out.empty() && !has_assets_dir && !options.patch_file.empty()) {
            if (!fs::exists(fs::u8path(options.patch_file))) {
                throw std::runtime_error("Menu patch file not found: " + options.patch_file);
            }
            return ExecuteFromPatchFile(game_root,
                                        sin_sysd_path,
                                        sin_sysd_bak_path,
                                        bootup_path,
                                        bootup_bak_path,
                                        has_bootup_on_disk);
        }

        return ExecuteFromLooseAssets(game_root,
                                      sin_sysd_path,
                                      sin_sysd_bak_path,
                                      bootup_path,
                                      bootup_bak_path,
                                      has_bootup_on_disk);
    }
};

MenuArchivePatcher::MenuArchivePatcher(MenuPatchOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

MenuArchivePatcher::MenuArchivePatcher(MenuArchivePatcher&& other) noexcept = default;

MenuArchivePatcher& MenuArchivePatcher::operator=(MenuArchivePatcher&& other) noexcept = default;

MenuArchivePatcher::~MenuArchivePatcher() = default;

MenuPatchStats MenuArchivePatcher::PatchArchives() {
    if (!impl_) {
        throw std::runtime_error("MenuArchivePatcher used after move");
    }
    return impl_->Execute();
}

const MenuPatchOptions& MenuArchivePatcher::options() const noexcept {
    return impl_->options;
}

}  // namespace shin::menu
