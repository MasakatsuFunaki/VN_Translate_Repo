// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room Component Tests (`CT`) validating:
//   1. Committed repository artifacts (`menu_patch.bin` digest/framing/parser
//      acceptance and synced `script_output/translated_text.json` golden TSV).
//   2. Multi-module `MenuArchivePatcher` Producer -> Consumer parity across
//      `FILE_ATTRIBUTE_READONLY` Plain sandboxes, `kAuto` DLsite sandboxes, and
//      downstream `shin::ddp` / TGA / HXB consumers, plus `{A, B} -> {A} -> {}`
//      shrinking-set replay and corrupt-upgrade atomic rollback hygiene.

#include "build_tsv/build_tsv.h"
#include "cache/glossary.h"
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

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace bt = shin::build_tsv;
using shin::Bytes;
using shin::json_parse_file;
using shin::read_file;
using shin::write_file;

constexpr int kExitOk = 0;
constexpr int kMemcmpEqual = 0;
constexpr std::uintmax_t kExpectedGoldenTsvBytes = 6864235U;
constexpr const char* kExpectedGoldenTsvSha256 =
    "a016754c834fe37580d0258cbfdaca9236f1e4c86e35215a0b7dee7880861549";

constexpr std::size_t kExpectedLivePatchBlobBytes = 10388396U;
constexpr std::uint32_t kExpectedLivePatchBlobMurmur32 = 0xE31F5CC1U;
constexpr const char* kExpectedLivePatchBlobSha256 =
    "e286d787ec87b08dbd4cc41e8b090376a38a6725450d83e46e2c7436675f80e6";

constexpr std::size_t kByteOffset1 = 1;
constexpr std::size_t kByteOffset2 = 2;
constexpr std::size_t kByteOffset3 = 3;
constexpr std::size_t kWordBytes = 4;
constexpr std::size_t kByteShift8 = 8;
constexpr std::size_t kByteShift16 = 16;
constexpr std::size_t kByteShift24 = 24;
constexpr std::size_t kDwordShift32 = 32;
constexpr std::uint32_t kByteMask = 0xFFU;
constexpr unsigned int kNibbleShift = 4;
constexpr unsigned int kLowNibbleMask = 0x0FU;

constexpr std::size_t kPatchVersionOffset = 8;
constexpr std::size_t kPatchSinSysdTotalOffset = 12;
constexpr std::size_t kPatchSinSysdOrigSizeOffset = 16;
constexpr std::size_t kPatchSinSysdCountOffset = 20;
constexpr std::size_t kPatchBootupTotalOffset = 24;
constexpr std::size_t kPatchBootupOrigSizeOffset = 28;
constexpr std::size_t kPatchBootupCountOffset = 32;

constexpr std::size_t kRecordArchiveIdOffset = 0;
constexpr std::size_t kRecordEntryIndexOffset = 4;
constexpr std::size_t kRecordNewSizeOffset = 12;

constexpr std::uint32_t kExpectedLiveSinSysdTotal = 229;
constexpr std::uint32_t kExpectedLiveSinSysdOrigSize = 13486629;
constexpr std::uint32_t kExpectedLiveSinSysdPatchCount = 37;
constexpr std::uint32_t kExpectedLiveBootupTotal = 18;
constexpr std::uint32_t kExpectedLiveBootupOrigSize = 48447;
constexpr std::uint32_t kExpectedLiveBootupPatchCount = 9;

constexpr std::size_t kDdp2HeaderBytes = 32;
constexpr std::size_t kDdp2EntryRecordBytes = 16;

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
constexpr std::size_t kSentinelPatchSizeOffset = 24;
constexpr std::size_t kSentinelSinSysdSizeOffset = 32;
constexpr std::size_t kSentinelBootupSizeOffset = 40;

constexpr std::size_t kHxbHeaderSize = 16;
constexpr std::size_t kHxbLengthHighIdx = 8;
constexpr std::size_t kHxbLengthMidIdx = 9;
constexpr std::size_t kHxbLengthLowIdx = 10;

void ClearReadOnlyTree(const fs::path& root) noexcept {
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return;
    }
    for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
        const std::wstring wide = entry.path().wstring();
        const DWORD attrs = GetFileAttributesW(wide.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0U) {
            SetFileAttributesW(wide.c_str(), attrs & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
        }
    }
}

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view name_utf8)
        : path_(fs::temp_directory_path() / fs::u8path(name_utf8)) {
        ClearReadOnlyTree(path_);
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_, ec);
    }

    ~ScopedTempDir() {
        ClearReadOnlyTree(path_);
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

std::string Sha256Bytes(const Bytes& raw) {
    unsigned char md[EVP_MAX_MD_SIZE] = {};
    unsigned int md_len = 0;
    EVP_Digest(raw.data(), raw.size(), md, &md_len, EVP_sha256(), nullptr);
    static constexpr const char* kHexDigits = "0123456789abcdef";
    std::string out;
    out.reserve(static_cast<std::size_t>(md_len) * kByteOffset2);
    for (unsigned int i = 0; i < md_len; ++i) {
        out += kHexDigits[md[i] >> kNibbleShift];
        out += kHexDigits[md[i] & kLowNibbleMask];
    }
    return out;
}

std::string Sha256File(const std::string& path) {
    return Sha256Bytes(read_file(path));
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

bool ContainsAsciiSubstr(const Bytes& haystack, const std::string& needle) {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end()) !=
           haystack.end();
}

Bytes MakeDdp2Archive(const std::vector<Bytes>& raw_payloads) {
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

Bytes MakePlaintextHxb(const Bytes& body) {
    Bytes hxb(kHxbHeaderSize, 0U);
    const char magic[] = "DDWuHXB";
    for (std::size_t i = 0; i < sizeof(magic) - 1U; ++i) {
        hxb[i] = static_cast<std::uint8_t>(magic[i]);
    }
    hxb.insert(hxb.end(), body.begin(), body.end());
    const std::size_t total_len = hxb.size();
    hxb[kHxbLengthHighIdx] = static_cast<std::uint8_t>((total_len >> kByteShift16) & kByteMask);
    hxb[kHxbLengthMidIdx] = static_cast<std::uint8_t>((total_len >> kByteShift8) & kByteMask);
    hxb[kHxbLengthLowIdx] = static_cast<std::uint8_t>(total_len & kByteMask);
    return hxb;
}

Bytes ExtractDdp2EntryThroughDdpConsumer(const fs::path& archive_path, std::size_t index) {
    const std::vector<shin::ddp::ArchiveEntry> entries =
        shin::ddp::list_ddp2(archive_path.u8string());
    if (index >= entries.size()) {
        throw std::runtime_error("DDP2 entry index out of range");
    }
    const Bytes raw_archive = read_file(archive_path.u8string());
    const shin::ddp::ArchiveEntry& entry = entries[index];
    const std::size_t stored = (entry.packed != 0U) ? entry.packed : entry.unpacked;
    const Bytes slice(raw_archive.begin() + static_cast<std::ptrdiff_t>(entry.offset),
                      raw_archive.begin() + static_cast<std::ptrdiff_t>(entry.offset + stored));
    return (entry.packed != 0U) ? shin::ddp::shs_decompress(slice, entry.unpacked) : slice;
}

bool HasAnyTempFiles(const fs::path& root) {
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.path().extension() == ".tmp") {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST(BuildTsv, golden_tsv_matches_reference_sha256) {
    const fs::path translated_path =
        fs::u8path(SHIN_PROJECT_DIR) / fs::u8path("script_output") /
        fs::u8path("translated_text.json");
    ASSERT_TRUE(fs::exists(translated_path))
        << "Missing translated corpus: " << translated_path.u8string();

    const ScopedTempDir scratch("shin_ct_golden");
    const fs::path out_path = scratch.path() / fs::u8path("shin_ct_golden.tsv");
    const std::string out = out_path.u8string();
    ASSERT_EQ(bt::run_build(translated_path.u8string(), out), kExitOk);
    EXPECT_EQ(fs::file_size(out_path), kExpectedGoldenTsvBytes);
    EXPECT_EQ(Sha256File(out), kExpectedGoldenTsvSha256);
}

TEST(Extract, story_order_matches_the_archive_scripts) {
    const fs::path translated_path =
        fs::u8path(SHIN_PROJECT_DIR) / fs::u8path("script_output") /
        fs::u8path("translated_text.json");
    ASSERT_TRUE(fs::exists(translated_path))
        << "Missing translated corpus: " << translated_path.u8string();

    const boost::json::value v = json_parse_file(translated_path.u8string());
    const auto& o = v.get_object();
    EXPECT_EQ(o.size(), shin::translate::story_order().size());
    for (const auto& f : shin::translate::story_order()) {
        EXPECT_TRUE(o.if_contains(f)) << "STORY_ORDER names a missing script: " << f;
    }
}

TEST(XorMenuPatchTest, CommittedMenuPatchBinHasValidHeaderAndZeroPlainHeaders) {
    const fs::path project_root = fs::u8path(SHIN_PROJECT_DIR);
    const fs::path tracked_patch_path = project_root / fs::u8path("menu_patch.bin");
    ASSERT_TRUE(fs::exists(tracked_patch_path));
    EXPECT_FALSE(fs::exists(project_root / fs::u8path("menu_assets")));

    const Bytes patch_blob = read_file(tracked_patch_path.u8string());
    ASSERT_EQ(patch_blob.size(), kExpectedLivePatchBlobBytes);
    EXPECT_EQ(shin::menu::ComputeMenuMurmurHash2(patch_blob.data(), patch_blob.size()),
              kExpectedLivePatchBlobMurmur32);
    EXPECT_EQ(Sha256Bytes(patch_blob), kExpectedLivePatchBlobSha256);

    EXPECT_EQ(
        std::memcmp(patch_blob.data(), "SHINMENU", shin::menu::kXorMenuPatchMagicSize),
        kMemcmpEqual);
    EXPECT_EQ(
        ReadU32LeAt(patch_blob, kPatchVersionOffset),
        shin::menu::kXorMenuPatchFormatVersion);
    EXPECT_EQ(ReadU32LeAt(patch_blob, kPatchSinSysdTotalOffset), kExpectedLiveSinSysdTotal);
    EXPECT_EQ(
        ReadU32LeAt(patch_blob, kPatchSinSysdOrigSizeOffset),
        kExpectedLiveSinSysdOrigSize);
    EXPECT_EQ(
        ReadU32LeAt(patch_blob, kPatchSinSysdCountOffset),
        kExpectedLiveSinSysdPatchCount);
    EXPECT_EQ(ReadU32LeAt(patch_blob, kPatchBootupTotalOffset), kExpectedLiveBootupTotal);
    EXPECT_EQ(
        ReadU32LeAt(patch_blob, kPatchBootupOrigSizeOffset),
        kExpectedLiveBootupOrigSize);
    EXPECT_EQ(
        ReadU32LeAt(patch_blob, kPatchBootupCountOffset),
        kExpectedLiveBootupPatchCount);

    EXPECT_FALSE(ContainsAsciiSubstr(patch_blob, "DDWuHXB"));
    EXPECT_FALSE(ContainsAsciiSubstr(patch_blob, "T:Shingakkou"));
    EXPECT_FALSE(ContainsAsciiSubstr(patch_blob, "rep_01_01"));

    std::size_t cursor = shin::menu::kXorMenuPatchHeaderSize;
    std::vector<std::uint32_t> sin_sysd_indices;
    std::vector<std::uint32_t> bootup_indices;
    const std::size_t total_records =
        static_cast<std::size_t>(kExpectedLiveSinSysdPatchCount) +
        static_cast<std::size_t>(kExpectedLiveBootupPatchCount);
    for (std::size_t rec = 0; rec < total_records; ++rec) {
        ASSERT_LE(shin::menu::kXorMenuPatchRecordHeaderSize, patch_blob.size() - cursor);
        const std::uint32_t archive_id = ReadU32LeAt(patch_blob, cursor + kRecordArchiveIdOffset);
        const std::uint32_t entry_index =
            ReadU32LeAt(patch_blob, cursor + kRecordEntryIndexOffset);
        const std::uint32_t new_raw_size = ReadU32LeAt(patch_blob, cursor + kRecordNewSizeOffset);
        cursor += shin::menu::kXorMenuPatchRecordHeaderSize;
        ASSERT_GT(new_raw_size, 0U);
        ASSERT_LE(static_cast<std::size_t>(new_raw_size), patch_blob.size() - cursor);
        cursor += new_raw_size;

        if (rec < kExpectedLiveSinSysdPatchCount) {
            EXPECT_EQ(archive_id, shin::menu::kXorMenuArchiveIdSinSysd);
            EXPECT_LT(entry_index, kExpectedLiveSinSysdTotal);
            sin_sysd_indices.push_back(entry_index);
        } else {
            EXPECT_EQ(archive_id, shin::menu::kXorMenuArchiveIdBootup);
            EXPECT_LT(entry_index, kExpectedLiveBootupTotal);
            bootup_indices.push_back(entry_index);
        }
    }
    EXPECT_EQ(cursor, patch_blob.size());

    const std::vector<std::uint32_t> kExpectedSinSysdIndices = {
        27, 28, 31, 36, 37, 39, 41, 42, 48, 55, 63, 64, 68, 77, 78, 79, 80, 81, 86,
        88, 89, 90, 91, 92, 93, 94, 95, 96, 103, 112, 116, 117, 119, 120, 121, 227, 228};
    const std::vector<std::uint32_t> kExpectedBootupIndices = {
        0, 1, 3, 9, 10, 12, 13, 14, 15};
    EXPECT_EQ(sin_sysd_indices, kExpectedSinSysdIndices);
    EXPECT_EQ(bootup_indices, kExpectedBootupIndices);

    // Feed committed menu_patch.bin through the production parser against a
    // 229-entry placeholder DDP2 under kSinSysdOnly: proves all 46 record headers,
    // archive_ids, unique entry_indexes, and exact EOF parse cleanly before the
    // post-EOF 0-matched-records guard fires.
    const std::vector<Bytes> placeholder_entries(kExpectedLiveSinSysdTotal, Bytes{'S', 'T', 'U', 'B'});
    const Bytes synthetic_229_ddp2 = MakeDdp2Archive(placeholder_entries);
    Bytes unused_sin_sysd;
    Bytes unused_bootup;
    try {
        shin::menu::ApplyXorMenuPatchBlobToDdp2(synthetic_229_ddp2,
                                                {},
                                                patch_blob,
                                                unused_sin_sysd,
                                                unused_bootup,
                                                shin::menu::MenuArchiveSet::kSinSysdOnly);
        FAIL() << "Expected 0-matched-records rejection after full 46-record parse";
    } catch (const std::runtime_error& ex) {
        EXPECT_NE(std::string(ex.what()).find("No sin_sysd records matched"), std::string::npos)
            << ex.what();
    }
}

TEST(MenuPatchComponentTest,
     ProducerToConsumerParityAcrossReadOnlyPlainAndAutoDlsiteSandboxes) {
    const ScopedTempDir sandbox("shin_ct_menu_producer_consumer");

    // Sparse 4-entry sin_sysd topology:
    //   [0: Untouched binary slice with edge bytes 0x00/0x7F/0x80/0xFF,
    //    1: 32-bpp RLE TGA with translucent alpha 0x00/0x80/0xFF,
    //    2: 24-bpp RLE TGA that differs in the unvoiced DLsite edition,
    //    3: Shift-JIS CP932 CSV table]
    const Bytes untouched_plain = {0x00U, 0x7FU, 0x80U, 0xFFU, 'R', 'A', 'W'};
    shin::menu::TgaHeaderInfo tga32_hdr;
    tga32_hdr.image_type = shin::menu::kTgaImageTypeRleTrueColor;
    tga32_hdr.width = 4U;
    tga32_hdr.height = 2U;
    tga32_hdr.bpp = shin::menu::kTgaBitDepth32;
    tga32_hdr.descriptor = static_cast<std::uint8_t>(shin::menu::kTgaDescriptorOriginMask | 0x08U);
    Bytes orig_tga32_pixels;
    for (std::size_t i = 0; i < 8U; ++i) {
        orig_tga32_pixels.insert(
            orig_tga32_pixels.end(),
            {0x10U, 0x20U, 0x30U, static_cast<std::uint8_t>((i & 1U) ? 0x80U : 0x00U)});
    }
    const Bytes orig_tga32 = shin::menu::EncodeTga(tga32_hdr, orig_tga32_pixels);

    shin::menu::TgaHeaderInfo tga24_hdr;
    tga24_hdr.image_type = shin::menu::kTgaImageTypeRleTrueColor;
    tga24_hdr.width = 4U;
    tga24_hdr.height = 2U;
    tga24_hdr.bpp = shin::menu::kTgaBitDepth24;
    tga24_hdr.descriptor = 0x00U;
    Bytes orig_voice_pixels;
    for (std::size_t i = 0; i < 8U; ++i) {
        orig_voice_pixels.insert(orig_voice_pixels.end(), {0x44U, 0x55U, 0x66U});
    }
    const Bytes orig_voice_tga24 = shin::menu::EncodeTga(tga24_hdr, orig_voice_pixels);
    const Bytes orig_csv = {'1', ',', '"', 'J', 'P', '_', 'T', 'R', 'A', 'C', 'K', '"', '\r', '\n'};
    const Bytes plain_orig_sin_sysd =
        MakeDdp2Archive({untouched_plain, orig_tga32, orig_voice_tga24, orig_csv});

    const Bytes orig_hxb_plain = MakePlaintextHxb({0x01U, 0x36U, 0xFFU, 0x01U, 0x80U, 0x00U, 0x00U});
    const Bytes orig_boot_bin = {'I', 'N', 'I', 'T', '_', 'J', 'P', 0x00U};
    const Bytes plain_orig_bootup =
        MakeDdp2Archive({shin::ddp::decrypt_hxb(orig_hxb_plain), orig_boot_bin});

    // Patched assets staged into Producer's assets_dir.
    Bytes patched_tga32_pixels;
    for (std::size_t i = 0; i < 8U; ++i) {
        patched_tga32_pixels.insert(
            patched_tga32_pixels.end(),
            {0xAAU, 0xBBU, 0xCCU, static_cast<std::uint8_t>((i == 3U) ? 0xFFU : 0x80U)});
    }
    const Bytes patched_tga32 = shin::menu::EncodeTga(tga32_hdr, patched_tga32_pixels);

    Bytes patched_voice_pixels;
    for (std::size_t i = 0; i < 8U; ++i) {
        patched_voice_pixels.insert(patched_voice_pixels.end(), {0x77U, 0x88U, 0x99U});
    }
    const Bytes patched_voice_tga24 = shin::menu::EncodeTga(tga24_hdr, patched_voice_pixels);
    const Bytes patched_csv = {
        '1', ',', '"', 'E', 'N', '_', 'T', 'R', 'A', 'C', 'K', '"', '\r', '\n'};
    const Bytes patched_hxb_plain =
        MakePlaintextHxb({0x02U, 0x36U, 0xFFU, 0x01U, 0x80U, 'E', 0x00U, 'N', 0x00U, 0x00U, 0x00U});
    const Bytes patched_boot_bin = {'I', 'N', 'I', 'T', '_', 'E', 'N', 0x00U};

    const fs::path producer_game = sandbox.path() / "producer_game";
    const fs::path producer_assets = sandbox.path() / "producer_assets";
    const fs::path built_patch_path = sandbox.path() / "built_menu_patch.bin";
    fs::create_directories(producer_game / "Data");
    fs::create_directories(producer_assets);
    write_file((producer_game / "Data" / "sin_sysd.dat").u8string(), plain_orig_sin_sysd);
    write_file((producer_game / "Bootup.dat").u8string(), plain_orig_bootup);
    write_file((producer_assets / "sin_sysd_00001.tga").u8string(), patched_tga32);
    write_file((producer_assets / "sin_sysd_00002.tga").u8string(), patched_voice_tga24);
    write_file((producer_assets / "sin_sysd_00003.csv").u8string(), patched_csv);
    write_file((producer_assets / "bootup_00000.hxb").u8string(), patched_hxb_plain);
    write_file((producer_assets / "bootup_00001.bin").u8string(), patched_boot_bin);

    shin::menu::MenuPatchOptions prod_opts;
    prod_opts.game_dir = producer_game.u8string();
    prod_opts.assets_dir = producer_assets.u8string();
    prod_opts.build_patch_out = built_patch_path.u8string();
    prod_opts.verify = true;
    const shin::menu::MenuPatchStats prod_stats =
        shin::menu::MenuArchivePatcher(prod_opts).PatchArchives();
    EXPECT_TRUE(prod_stats.verified);
    ASSERT_TRUE(fs::is_regular_file(built_patch_path));
    const Bytes built_blob = read_file(built_patch_path.u8string());

    // Consumer B1a: Plain retail sandbox where Data\sin_sysd.dat and Bootup.dat
    // carry FILE_ATTRIBUTE_READONLY (ISO/DVD install seam).
    const fs::path plain_consumer = sandbox.path() / "consumer_plain";
    fs::create_directories(plain_consumer / "Data");
    const fs::path plain_sin_path = plain_consumer / "Data" / "sin_sysd.dat";
    const fs::path plain_boot_path = plain_consumer / "Bootup.dat";
    write_file((plain_consumer / fs::u8path("神学校.exe")).u8string(),
               MakeSyntheticPeExecutable(kPlainSizeOfImage,
                                         {'.', 't', 'e', 'x', 't', 0, 0, 0},
                                         kPlainSectionSize,
                                         kPlainSectionSize));
    write_file(plain_sin_path.u8string(), plain_orig_sin_sysd);
    write_file(plain_boot_path.u8string(), plain_orig_bootup);
    ASSERT_TRUE(SetFileAttributesW(plain_sin_path.wstring().c_str(), FILE_ATTRIBUTE_READONLY));
    ASSERT_TRUE(SetFileAttributesW(plain_boot_path.wstring().c_str(), FILE_ATTRIBUTE_READONLY));

    shin::menu::MenuPatchOptions plain_cons_opts;
    plain_cons_opts.game_dir = plain_consumer.u8string();
    plain_cons_opts.patch_file = built_patch_path.u8string();
    plain_cons_opts.archive_set = shin::menu::MenuArchiveSet::kAuto;
    plain_cons_opts.verify = true;

    const shin::menu::MenuPatchStats plain_stats =
        shin::menu::MenuArchivePatcher(plain_cons_opts).PatchArchives();
    EXPECT_EQ(plain_stats.sin_sysd_patched_tga_count, 2U);
    EXPECT_EQ(plain_stats.sin_sysd_patched_csv_count, 1U);
    EXPECT_EQ(plain_stats.sin_sysd_skipped_count, 0U);
    EXPECT_FALSE(plain_stats.bootup_skipped);
    EXPECT_EQ(plain_stats.bootup_patched_count, 2U);
    EXPECT_TRUE(plain_stats.verified);
    EXPECT_FALSE(HasAnyTempFiles(plain_consumer));

    // Re-apply when live files and existing sentinel are marked FILE_ATTRIBUTE_READONLY.
    const fs::path plain_sentinel_path = plain_consumer / "menu_patch.applied";
    ASSERT_TRUE(SetFileAttributesW(plain_sin_path.wstring().c_str(), FILE_ATTRIBUTE_READONLY));
    ASSERT_TRUE(SetFileAttributesW(plain_boot_path.wstring().c_str(), FILE_ATTRIBUTE_READONLY));
    ASSERT_TRUE(SetFileAttributesW(plain_sentinel_path.wstring().c_str(), FILE_ATTRIBUTE_READONLY));
    EXPECT_TRUE(shin::menu::MenuArchivePatcher(plain_cons_opts).PatchArchives().verified);
    EXPECT_FALSE(HasAnyTempFiles(plain_consumer));

    // Consumer B2 checks on Plain output via shin::ddp + TGA + HXB readers.
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(plain_sin_path, 0U), untouched_plain);
    const Bytes consumer_tga32 = ExtractDdp2EntryThroughDdpConsumer(plain_sin_path, 1U);
    EXPECT_EQ(shin::menu::ReadTgaHeader(consumer_tga32).bpp, shin::menu::kTgaBitDepth32);
    EXPECT_EQ(shin::menu::DecodeTgaPixels(consumer_tga32), patched_tga32_pixels);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(plain_sin_path, 2U), patched_voice_tga24);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(plain_sin_path, 3U), patched_csv);
    EXPECT_EQ(shin::ddp::decrypt_hxb(ExtractDdp2EntryThroughDdpConsumer(plain_boot_path, 0U)),
              patched_hxb_plain);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(plain_boot_path, 1U), patched_boot_bin);

    // Consumer B1b: DLsite kAuto sandbox (protected PE, differing entry 2, different
    // untouched entry 0 length, read-only sin_sysd.dat, and no Bootup.dat).
    const fs::path dlsite_consumer = sandbox.path() / "consumer_dlsite";
    fs::create_directories(dlsite_consumer / "Data");
    const Bytes untouched_dlsite = {0x00U, 0x7FU, 0x80U, 0xFFU, 'D', 'L', '_', 'R', 'A', 'W'};
    Bytes unvoiced_dlsite_pixels;
    for (std::size_t i = 0; i < 8U; ++i) {
        unvoiced_dlsite_pixels.insert(unvoiced_dlsite_pixels.end(), {0xFEU, 0xDCU, 0xBAU});
    }
    const Bytes unvoiced_dlsite_tga24 = shin::menu::EncodeTga(tga24_hdr, unvoiced_dlsite_pixels);
    const Bytes dlsite_orig_sin_sysd =
        MakeDdp2Archive({untouched_dlsite, orig_tga32, unvoiced_dlsite_tga24, orig_csv});

    const fs::path dlsite_sin_path = dlsite_consumer / "Data" / "sin_sysd.dat";
    write_file((dlsite_consumer / fs::u8path("神学校.exe")).u8string(),
               MakeSyntheticPeExecutable(kProtectedSizeOfImage,
                                         {0, 0, 0, 0, 0, 0, 0, 0},
                                         kProtectedSectionVirtualSize,
                                         kProtectedSectionRawSize));
    write_file(dlsite_sin_path.u8string(), dlsite_orig_sin_sysd);
    ASSERT_TRUE(SetFileAttributesW(dlsite_sin_path.wstring().c_str(), FILE_ATTRIBUTE_READONLY));

    shin::menu::MenuPatchOptions dlsite_cons_opts;
    dlsite_cons_opts.game_dir = dlsite_consumer.u8string();
    dlsite_cons_opts.patch_file = built_patch_path.u8string();
    dlsite_cons_opts.archive_set = shin::menu::MenuArchiveSet::kAuto;
    dlsite_cons_opts.verify = true;

    const shin::menu::MenuPatchStats dlsite_stats =
        shin::menu::MenuArchivePatcher(dlsite_cons_opts).PatchArchives();
    EXPECT_EQ(dlsite_stats.sin_sysd_patched_tga_count, 1U);
    EXPECT_EQ(dlsite_stats.sin_sysd_patched_csv_count, 1U);
    EXPECT_EQ(dlsite_stats.sin_sysd_skipped_count, 1U);
    EXPECT_TRUE(dlsite_stats.bootup_skipped);
    EXPECT_TRUE(dlsite_stats.verified);
    EXPECT_FALSE(fs::exists(dlsite_consumer / "Bootup.dat"));
    EXPECT_FALSE(fs::exists(dlsite_consumer / "Bootup.dat.bak"));
    EXPECT_FALSE(HasAnyTempFiles(dlsite_consumer));

    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(dlsite_sin_path, 0U), untouched_dlsite);
    EXPECT_EQ(shin::menu::DecodeTgaPixels(ExtractDdp2EntryThroughDdpConsumer(dlsite_sin_path, 1U)),
              patched_tga32_pixels);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(dlsite_sin_path, 2U), unvoiced_dlsite_tga24);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(dlsite_sin_path, 3U), patched_csv);

    const Bytes dlsite_sentinel = read_file((dlsite_consumer / "menu_patch.applied").u8string());
    ASSERT_EQ(dlsite_sentinel.size(), kSentinelExpectedBytes);
    EXPECT_EQ(std::memcmp(dlsite_sentinel.data(), "SHINAPLD", 8), 0);
    EXPECT_EQ(ReadU32LeAt(dlsite_sentinel, kSentinelVersionOffset), kSentinelExpectedVersion);
    EXPECT_EQ(ReadU32LeAt(dlsite_sentinel, kSentinelMurmurOffset),
              shin::menu::ComputeMenuMurmurHash2(built_blob.data(), built_blob.size()));
    EXPECT_EQ(ReadU64LeAt(dlsite_sentinel, kSentinelPatchSizeOffset), built_blob.size());
    EXPECT_EQ(ReadU64LeAt(dlsite_sentinel, kSentinelSinSysdSizeOffset),
              fs::file_size(dlsite_sin_path));
    EXPECT_EQ(ReadU64LeAt(dlsite_sentinel, kSentinelBootupSizeOffset), 0ULL);
}

TEST(MenuPatchComponentTest, ShrinkingSetReplayAndCorruptV2UpgradeRollback) {
    const ScopedTempDir sandbox("shin_ct_menu_shrinking_and_rollback");
    const fs::path game_dir = sandbox.path() / "game";
    const fs::path data_dir = game_dir / "Data";
    const fs::path empty_assets = sandbox.path() / "empty_assets";
    fs::create_directories(data_dir);
    fs::create_directories(empty_assets);

    const Bytes orig0 = {'E', 'N', 'T', 'R', 'Y', '_', '0', '_', 'O', 'R', 'I', 'G'};
    const Bytes orig1 = {'E', 'N', 'T', 'R', 'Y', '_', '1', '_', 'O', 'R', 'I', 'G'};
    const Bytes orig2 = {'E', 'N', 'T', 'R', 'Y', '_', '2', '_', 'O', 'R', 'I', 'G'};
    const Bytes orig3 = {'E', 'N', 'T', 'R', 'Y', '_', '3', '_', 'O', 'R', 'I', 'G'};
    const Bytes orig_sin_sysd = MakeDdp2Archive({orig0, orig1, orig2, orig3});

    const Bytes orig_boot0 = {'B', 'O', 'O', 'T', '_', '0', '_', 'O', 'R', 'I', 'G'};
    const Bytes orig_bootup = MakeDdp2Archive({orig_boot0});

    const Bytes v1_entry0 = {'E', 'N', 'T', 'R', 'Y', '_', '0', '_', 'V', '1'};
    const Bytes v1_entry3 = {'E', 'N', 'T', 'R', 'Y', '_', '3', '_', 'V', '1'};
    const Bytes v1_boot0 = {'B', 'O', 'O', 'T', '_', '0', '_', 'V', '1'};
    const Bytes v1_blob = shin::menu::BuildXorMenuPatchBlob(
        orig_sin_sysd,
        {{0U, v1_entry0}, {3U, v1_entry3}},
        orig_bootup,
        {{0U, v1_boot0}});

    const Bytes v2_entry0 = {'E', 'N', 'T', 'R', 'Y', '_', '0', '_', 'V', '2', '!'};
    const Bytes v2_blob = shin::menu::BuildXorMenuPatchBlob(
        orig_sin_sysd,
        {{0U, v2_entry0}},
        orig_bootup,
        {});

    const fs::path sin_path = data_dir / "sin_sysd.dat";
    const fs::path sin_bak_path = data_dir / "sin_sysd.dat.bak";
    const fs::path boot_path = game_dir / "Bootup.dat";
    const fs::path boot_bak_path = game_dir / "Bootup.dat.bak";
    const fs::path sentinel_path = game_dir / "menu_patch.applied";
    const fs::path v1_patch_path = sandbox.path() / "v1_menu_patch.bin";
    const fs::path v2_patch_path = sandbox.path() / "v2_menu_patch.bin";
    const fs::path corrupt_v3_path = sandbox.path() / "corrupt_v3_menu_patch.bin";

    write_file(sin_path.u8string(), orig_sin_sysd);
    write_file(boot_path.u8string(), orig_bootup);
    write_file(v1_patch_path.u8string(), v1_blob);
    write_file(v2_patch_path.u8string(), v2_blob);

    // Pass 1: apply v1 {0, 3} + Bootup {0}.
    shin::menu::MenuPatchOptions v1_opts;
    v1_opts.game_dir = game_dir.u8string();
    v1_opts.patch_file = v1_patch_path.u8string();
    v1_opts.verify = true;
    ASSERT_TRUE(shin::menu::MenuArchivePatcher(v1_opts).PatchArchives().verified);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(sin_path, 0U), v1_entry0);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(sin_path, 3U), v1_entry3);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(boot_path, 0U), v1_boot0);

    // Pass 2: shrinking-set replay {0, 3} -> {0} restores entry 3 and Bootup 0 from .bak!
    shin::menu::MenuPatchOptions v2_opts;
    v2_opts.game_dir = game_dir.u8string();
    v2_opts.patch_file = v2_patch_path.u8string();
    v2_opts.verify = true;
    ASSERT_TRUE(shin::menu::MenuArchivePatcher(v2_opts).PatchArchives().verified);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(sin_path, 0U), v2_entry0);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(sin_path, 1U), orig1);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(sin_path, 2U), orig2);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(sin_path, 3U), orig3);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(boot_path, 0U), orig_boot0);
    EXPECT_EQ(read_file(sin_bak_path.u8string()), orig_sin_sysd);
    EXPECT_EQ(read_file(boot_bak_path.u8string()), orig_bootup);

    const Bytes v2_live_sin = read_file(sin_path.u8string());
    const Bytes v2_live_boot = read_file(boot_path.u8string());
    const Bytes v2_sentinel = read_file(sentinel_path.u8string());
    EXPECT_EQ(ReadU32LeAt(v2_sentinel, kSentinelMurmurOffset),
              shin::menu::ComputeMenuMurmurHash2(v2_blob.data(), v2_blob.size()));

    // Mid-upgrade corrupt v3 rollback: tampering v2 payload must leave v2 live
    // archives, v2 sentinel, and .bak backups byte-for-byte untouched with 0 .tmp files.
    Bytes corrupt_v3 = v2_blob;
    corrupt_v3.back() ^= 0xFFU;
    write_file(corrupt_v3_path.u8string(), corrupt_v3);

    shin::menu::MenuPatchOptions v3_opts;
    v3_opts.game_dir = game_dir.u8string();
    v3_opts.patch_file = corrupt_v3_path.u8string();
    v3_opts.verify = true;
    EXPECT_THROW(shin::menu::MenuArchivePatcher(v3_opts).PatchArchives(), std::runtime_error);
    EXPECT_EQ(read_file(sin_path.u8string()), v2_live_sin);
    EXPECT_EQ(read_file(boot_path.u8string()), v2_live_boot);
    EXPECT_EQ(read_file(sentinel_path.u8string()), v2_sentinel);
    EXPECT_EQ(read_file(sin_bak_path.u8string()), orig_sin_sysd);
    EXPECT_EQ(read_file(boot_bak_path.u8string()), orig_bootup);
    EXPECT_FALSE(HasAnyTempFiles(game_dir));

    // Pass 3: shrinking-set replay {0} -> {} restores every entry from .bak.
    shin::menu::MenuPatchOptions empty_opts;
    empty_opts.game_dir = game_dir.u8string();
    empty_opts.assets_dir = empty_assets.u8string();
    empty_opts.verify = true;
    ASSERT_TRUE(shin::menu::MenuArchivePatcher(empty_opts).PatchArchives().verified);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(sin_path, 0U), orig0);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(sin_path, 3U), orig3);
    EXPECT_EQ(ExtractDdp2EntryThroughDdpConsumer(boot_path, 0U), orig_boot0);
    EXPECT_FALSE(HasAnyTempFiles(game_dir));
}
