// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room contract unit tests for TGA 24/32-bit RAW/RLE codec, MurmurHash2,
// SHINMENU v1 keyless XOR-delta codec (both plain kSinSysdAndBootup and DLsite
// kSinSysdOnly / kAuto modes), DDP2 slice completeness, pre-validation .bak/.tmp
// hygiene, and 48-byte SHINAPLD v1 menu_patch.applied sentinel emission.

#include "menu/menu_archive_patcher.h"

#include "common/util.h"
#include "ddp/ddp_archive.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace shin::menu {
namespace {

namespace fs = std::filesystem;

constexpr std::uint16_t kTestImageWidth = 8;
constexpr std::uint16_t kTestImageHeight = 4;
constexpr std::uint16_t kMismatchedWidth = 12;
constexpr std::uint16_t kRleCrossChunkWidth = 129;
constexpr std::uint16_t kSingleRowHeight = 1;
constexpr std::uint8_t kDescriptorBottomUp = 0x00U;
constexpr std::uint8_t kDescriptorTopDown = 0x20U;
constexpr std::uint8_t kAlphaEightBits = 0x08U;
constexpr std::size_t kBytesPerPixel24 = 3;
constexpr std::size_t kBytesPerPixel32 = 4;

constexpr std::size_t kDdp2HeaderBytes = 32;
constexpr std::size_t kDdp2EntryRecordBytes = 16;
constexpr std::size_t kFirstEntryOffsetInDdp2 = 32;
constexpr std::size_t kSyntheticSinSysdEntryCount = 3;
constexpr std::size_t kSyntheticBootupEntryCount = 2;
constexpr std::size_t kEntryIndexZero = 0;
constexpr std::size_t kEntryIndexOne = 1;
constexpr std::size_t kEntryIndexTwo = 2;
constexpr std::size_t kEntryIndexThree = 3;

constexpr std::uint8_t kSampleBlue = 0x12U;
constexpr std::uint8_t kSampleGreen = 0x34U;
constexpr std::uint8_t kSampleRed = 0x56U;
constexpr std::uint8_t kPatchedBlue = 0x9AU;
constexpr std::uint8_t kPatchedGreen = 0xBCU;
constexpr std::uint8_t kPatchedRed = 0xDEU;
constexpr std::size_t kRepeatedPixelBandEnd = 4;
constexpr std::uint8_t kColorStride = 7U;

constexpr std::size_t kByteOffset1 = 1;
constexpr std::size_t kByteOffset2 = 2;
constexpr std::size_t kByteOffset3 = 3;
constexpr std::size_t kWordBytes = 4;
constexpr std::size_t kByteShift8 = 8;
constexpr std::size_t kByteShift16 = 16;
constexpr std::size_t kByteShift24 = 24;
constexpr std::size_t kDwordShift32 = 32;
constexpr std::uint32_t kByteMask = 0xFFU;

constexpr std::size_t kHxbHeaderSize = 16;
constexpr std::size_t kHxbLengthHighIdx = 8;
constexpr std::size_t kHxbLengthMidIdx = 9;
constexpr std::size_t kHxbLengthLowIdx = 10;
constexpr std::uint8_t kHxbSampleOpcodeA = 0x46U;
constexpr std::uint8_t kHxbSampleOpcodeB = 0x80U;

constexpr std::size_t kPatchVersionOffset = 8;
constexpr std::size_t kPatchSinSysdTotalOffset = 12;
constexpr std::size_t kPatchSinSysdOrigSizeOffset = 16;
constexpr std::size_t kPatchSinSysdCountOffset = 20;
constexpr std::size_t kPatchBootupTotalOffset = 24;
constexpr std::size_t kPatchBootupOrigSizeOffset = 28;
constexpr std::size_t kPatchBootupCountOffset = 32;
constexpr std::uint8_t kTamperFlipMask = 0xFFU;

constexpr std::size_t kSentinelExpectedBytes = 48;
constexpr std::uint32_t kSentinelExpectedVersion = 1;
constexpr std::size_t kSentinelVersionOffset = 8;
constexpr std::size_t kSentinelMurmurOffset = 12;
constexpr std::size_t kSentinelFnv64Offset = 16;
constexpr std::size_t kSentinelPatchSizeOffset = 24;
constexpr std::size_t kSentinelSinSysdSizeOffset = 32;
constexpr std::size_t kSentinelBootupSizeOffset = 40;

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

Bytes BuildDdp2ArchiveFromPayloads(const std::vector<Bytes>& raw_payloads) {
    Bytes archive;
    archive.push_back(static_cast<std::uint8_t>('D'));
    archive.push_back(static_cast<std::uint8_t>('D'));
    archive.push_back(static_cast<std::uint8_t>('P'));
    archive.push_back(static_cast<std::uint8_t>('2'));
    AppendU32Le(archive, static_cast<std::uint32_t>(raw_payloads.size()));
    while (archive.size() < kDdp2HeaderBytes) {
        archive.push_back(0);
    }

    std::vector<Bytes> packed_payloads;
    packed_payloads.reserve(raw_payloads.size());
    for (const Bytes& raw : raw_payloads) {
        packed_payloads.push_back(ddp::shs_wrap(raw));
    }

    std::uint32_t current_offset = static_cast<std::uint32_t>(
        kDdp2HeaderBytes + raw_payloads.size() * kDdp2EntryRecordBytes);
    for (std::size_t i = 0; i < raw_payloads.size(); ++i) {
        AppendU32Le(archive, current_offset);
        AppendU32Le(archive, static_cast<std::uint32_t>(raw_payloads[i].size()));
        AppendU32Le(archive, static_cast<std::uint32_t>(packed_payloads[i].size()));
        AppendU32Le(archive, 0);
        current_offset += static_cast<std::uint32_t>(packed_payloads[i].size());
    }

    for (const Bytes& packed : packed_payloads) {
        archive.insert(archive.end(), packed.begin(), packed.end());
    }
    return archive;
}

Bytes BuildRawUncompressedDdp2SingleEntry(const Bytes& raw_payload) {
    Bytes archive;
    archive.push_back(static_cast<std::uint8_t>('D'));
    archive.push_back(static_cast<std::uint8_t>('D'));
    archive.push_back(static_cast<std::uint8_t>('P'));
    archive.push_back(static_cast<std::uint8_t>('2'));
    AppendU32Le(archive, 1U);
    while (archive.size() < kDdp2HeaderBytes) {
        archive.push_back(0);
    }
    const std::uint32_t data_offset =
        static_cast<std::uint32_t>(kDdp2HeaderBytes + kDdp2EntryRecordBytes);
    AppendU32Le(archive, data_offset);
    AppendU32Le(archive, static_cast<std::uint32_t>(raw_payload.size()));
    AppendU32Le(archive, 0U);
    AppendU32Le(archive, 0U);
    archive.insert(archive.end(), raw_payload.begin(), raw_payload.end());
    return archive;
}

Bytes MakeSyntheticPeExecutable(std::uint32_t size_of_image,
                                const std::array<char, kPeSectionNameBytes>& first_sec_name,
                                std::uint32_t first_virtual_size,
                                std::uint32_t first_raw_size) {
    Bytes pe(kPeNtHeaderOffset, 0);
    pe[0] = static_cast<std::uint8_t>('M');
    pe[kByteOffset1] = static_cast<std::uint8_t>('Z');
    WriteU32LeAt(pe, kPeDosLfanewOffset, kPeNtHeaderOffset);

    pe.push_back(static_cast<std::uint8_t>('P'));
    pe.push_back(static_cast<std::uint8_t>('E'));
    pe.push_back(0U);
    pe.push_back(0U);

    AppendU16Le(pe, kPeMachineI386);
    AppendU16Le(pe, 1U);
    AppendU32Le(pe, 0U);
    AppendU32Le(pe, 0U);
    AppendU32Le(pe, 0U);
    AppendU16Le(pe, kPeOptionalHeader32Size);
    AppendU16Le(pe, 0x0102U);

    Bytes opt(kPeOptionalHeader32Size, 0);
    opt[0] = static_cast<std::uint8_t>(kPeOptionalHeader32Magic & kByteMask);
    opt[kByteOffset1] =
        static_cast<std::uint8_t>((kPeOptionalHeader32Magic >> kByteShift8) & kByteMask);
    WriteU32LeAt(opt, kPeOptSizeOfImageOffset, size_of_image);
    pe.insert(pe.end(), opt.begin(), opt.end());

    Bytes sec(kPeSectionHeaderBytes, 0);
    for (std::size_t i = 0; i < kPeSectionNameBytes; ++i) {
        sec[i] = static_cast<std::uint8_t>(first_sec_name[i]);
    }
    WriteU32LeAt(sec, kPeSectionVirtualSizeOffset, first_virtual_size);
    WriteU32LeAt(sec, kPeSectionRawSizeOffset, first_raw_size);
    pe.insert(pe.end(), sec.begin(), sec.end());
    return pe;
}

Bytes MakeSamplePixels24(std::uint16_t width,
                         std::uint16_t height,
                         std::uint8_t base_blue,
                         std::uint8_t base_green,
                         std::uint8_t base_red) {
    Bytes pixels;
    pixels.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
                   kBytesPerPixel24);
    for (std::uint16_t y = 0; y < height; ++y) {
        for (std::uint16_t x = 0; x < width; ++x) {
            if (x < kRepeatedPixelBandEnd) {
                pixels.push_back(base_blue);
                pixels.push_back(base_green);
                pixels.push_back(base_red);
                continue;
            }
            const std::uint8_t delta = static_cast<std::uint8_t>((x + y) * kColorStride);
            pixels.push_back(static_cast<std::uint8_t>(base_blue + delta));
            pixels.push_back(static_cast<std::uint8_t>(base_green + delta));
            pixels.push_back(static_cast<std::uint8_t>(base_red + delta));
        }
    }
    return pixels;
}

TgaHeaderInfo MakeTgaHeader(std::uint8_t image_type,
                            std::uint16_t width,
                            std::uint16_t height,
                            std::uint8_t bpp,
                            std::uint8_t descriptor) {
    TgaHeaderInfo header;
    header.image_type = image_type;
    header.width = width;
    header.height = height;
    header.bpp = bpp;
    header.descriptor = descriptor;
    return header;
}

Bytes MakeDecryptedHxbSample(std::uint8_t opcode_byte) {
    Bytes hxb(kHxbHeaderSize, 0);
    const char magic[] = "DDWuHXB";
    for (std::size_t i = 0; i < sizeof(magic) - 1; ++i) {
        hxb[i] = static_cast<std::uint8_t>(magic[i]);
    }
    hxb.push_back(opcode_byte);
    hxb.push_back(kHxbSampleOpcodeB);
    const std::size_t total_len = hxb.size();
    hxb[kHxbLengthHighIdx] = static_cast<std::uint8_t>((total_len >> kByteShift16) & kByteMask);
    hxb[kHxbLengthMidIdx] = static_cast<std::uint8_t>((total_len >> kByteShift8) & kByteMask);
    hxb[kHxbLengthLowIdx] = static_cast<std::uint8_t>(total_len & kByteMask);
    return hxb;
}

bool HasAnyBakOrTmpFile(const fs::path& root) {
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(root)) {
        const std::string ext = entry.path().extension().u8string();
        if (ext == ".bak" || ext == ".tmp") {
            return true;
        }
    }
    return false;
}

class TempTestDirectory {
public:
    explicit TempTestDirectory(const std::string& suffix)
        : path_(fs::temp_directory_path() / fs::u8path("shin_ut_menu_patcher_" + suffix)) {
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_);
    }

    TempTestDirectory(const TempTestDirectory&) = delete;
    TempTestDirectory& operator=(const TempTestDirectory&) = delete;

    ~TempTestDirectory() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

TEST(TgaCodecTest, RoundTrips24BitAnd32BitRawRleAndImageIdAndMaxRunSeams) {
    const Bytes expected_pixels_24 = MakeSamplePixels24(
        kTestImageWidth, kTestImageHeight, kSampleBlue, kSampleGreen, kSampleRed);

    const TgaHeaderInfo raw_24 = MakeTgaHeader(kTgaImageTypeUncompressedTrueColor,
                                               kTestImageWidth,
                                               kTestImageHeight,
                                               kTgaBitDepth24,
                                               kDescriptorBottomUp);
    const Bytes encoded_raw_24 = EncodeTga(raw_24, expected_pixels_24);
    const TgaHeaderInfo parsed_raw_24 = ReadTgaHeader(encoded_raw_24);
    EXPECT_EQ(parsed_raw_24.image_type, kTgaImageTypeUncompressedTrueColor);
    EXPECT_EQ(parsed_raw_24.width, kTestImageWidth);
    EXPECT_EQ(parsed_raw_24.height, kTestImageHeight);
    EXPECT_EQ(parsed_raw_24.bpp, kTgaBitDepth24);
    EXPECT_EQ(DecodeTgaPixels(encoded_raw_24), expected_pixels_24);

    // Non-zero id_length seam (5-byte image ID inserted between header and pixels).
    Bytes with_image_id = encoded_raw_24;
    with_image_id[0] = 5U;
    const std::array<std::uint8_t, 5> image_id = {'S', 'H', 'I', 'N', '!'};
    with_image_id.insert(
        with_image_id.begin() + static_cast<std::ptrdiff_t>(kTgaHeaderByteCount),
        image_id.begin(),
        image_id.end());
    EXPECT_EQ(ReadTgaHeader(with_image_id).id_length, 5U);
    EXPECT_EQ(DecodeTgaPixels(with_image_id), expected_pixels_24);

    const TgaHeaderInfo rle_24 = MakeTgaHeader(kTgaImageTypeRleTrueColor,
                                               kTestImageWidth,
                                               kTestImageHeight,
                                               kTgaBitDepth24,
                                               kDescriptorBottomUp);
    const Bytes encoded_rle_24 = EncodeTga(rle_24, expected_pixels_24);
    EXPECT_EQ(ReadTgaHeader(encoded_rle_24).image_type, kTgaImageTypeRleTrueColor);
    EXPECT_EQ(DecodeTgaPixels(encoded_rle_24), expected_pixels_24);

    // Pinned 2x2 uniform-color 24-bit RLE wire bytes (26 bytes): proves each
    // scanline emits its own [0x81, B, G, R] 2-pixel RLE packet rather than
    // merging runs across scanline boundaries into [0x83, B, G, R].
    const TgaHeaderInfo uniform_2x2_hdr =
        MakeTgaHeader(kTgaImageTypeRleTrueColor, 2U, 2U, kTgaBitDepth24, kDescriptorBottomUp);
    const Bytes uniform_2x2_pixels = {
        0x11U, 0x22U, 0x33U, 0x11U, 0x22U, 0x33U,
        0x11U, 0x22U, 0x33U, 0x11U, 0x22U, 0x33U,
    };
    const Bytes expected_uniform_2x2_rle = {
        0x00U, 0x00U, 0x0AU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x02U, 0x00U, 0x02U, 0x00U, 0x18U, 0x00U,
        0x81U, 0x11U, 0x22U, 0x33U,
        0x81U, 0x11U, 0x22U, 0x33U,
    };
    const Bytes encoded_uniform_2x2 = EncodeTga(uniform_2x2_hdr, uniform_2x2_pixels);
    EXPECT_EQ(encoded_uniform_2x2, expected_uniform_2x2_rle);
    EXPECT_EQ(DecodeTgaPixels(encoded_uniform_2x2), uniform_2x2_pixels);

    // Pinned 129x1 32-bit RLE wire bytes (28 bytes) across the 128-pixel packet
    // limit seam: 18B header + [0xFF, B, G, R, A] 128-run + [0x00, B, G, R, A] 1-literal.
    const std::uint8_t top_down_alpha_desc =
        static_cast<std::uint8_t>(kDescriptorTopDown | kAlphaEightBits);
    Bytes cross_chunk_pixels;
    cross_chunk_pixels.reserve(static_cast<std::size_t>(kRleCrossChunkWidth) * kBytesPerPixel32);
    for (std::uint16_t x = 0; x < kRleCrossChunkWidth; ++x) {
        cross_chunk_pixels.insert(cross_chunk_pixels.end(), {0x00U, 0x7FU, 0x80U, 0xFFU});
    }
    const TgaHeaderInfo rle_32 = MakeTgaHeader(kTgaImageTypeRleTrueColor,
                                               kRleCrossChunkWidth,
                                               kSingleRowHeight,
                                               kTgaBitDepth32,
                                               top_down_alpha_desc);
    const Bytes expected_129x1_rle = {
        0x00U, 0x00U, 0x0AU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x81U, 0x00U, 0x01U, 0x00U, 0x20U, top_down_alpha_desc,
        0xFFU, 0x00U, 0x7FU, 0x80U, 0xFFU,
        0x00U, 0x00U, 0x7FU, 0x80U, 0xFFU,
    };
    const Bytes encoded_rle_32 = EncodeTga(rle_32, cross_chunk_pixels);
    EXPECT_EQ(encoded_rle_32, expected_129x1_rle);
    const TgaHeaderInfo parsed_rle_32 = ReadTgaHeader(encoded_rle_32);
    EXPECT_EQ(parsed_rle_32.descriptor, top_down_alpha_desc);
    EXPECT_EQ(DecodeTgaPixels(encoded_rle_32), cross_chunk_pixels);
}

TEST(TgaCodecTest, RejectsInvalidHeadersTruncatedStreamsAndMalformedEncodeRequests) {
    const TgaHeaderInfo valid_hdr = MakeTgaHeader(kTgaImageTypeUncompressedTrueColor,
                                                  2U,
                                                  1U,
                                                  kTgaBitDepth24,
                                                  kDescriptorBottomUp);
    const Bytes valid_pixels = {0x10U, 0x20U, 0x30U, 0x40U, 0x50U, 0x60U};
    const Bytes base_raw = EncodeTga(valid_hdr, valid_pixels);

    struct CorruptDecodeCase {
        const char* label;
        Bytes payload;
    };

    Bytes truncated_header(kTgaHeaderByteCount - 1, 0U);
    Bytes color_mapped = base_raw;
    color_mapped[1] = 1U;
    Bytes bad_image_type = base_raw;
    bad_image_type[2] = 3U;
    Bytes zero_width = base_raw;
    zero_width[12] = 0U;
    zero_width[13] = 0U;
    Bytes zero_height = base_raw;
    zero_height[14] = 0U;
    zero_height[15] = 0U;
    Bytes bad_bpp = base_raw;
    bad_bpp[16] = 16U;
    Bytes truncated_id(kTgaHeaderByteCount + 3U, 0U);
    truncated_id[0] = 4U;
    truncated_id[2] = kTgaImageTypeUncompressedTrueColor;
    truncated_id[12] = 1U;
    truncated_id[14] = 1U;
    truncated_id[16] = kTgaBitDepth24;
    Bytes truncated_raw_pixels = base_raw;
    truncated_raw_pixels.pop_back();

    const TgaHeaderInfo rle_hdr = MakeTgaHeader(
        kTgaImageTypeRleTrueColor, 2U, 1U, kTgaBitDepth24, kDescriptorBottomUp);
    Bytes rle_eof = EncodeTga(rle_hdr, valid_pixels);
    rle_eof.resize(kTgaHeaderByteCount);
    Bytes rle_overflow = rle_eof;
    rle_overflow.insert(rle_overflow.end(), {0x82U, 0x10U, 0x20U, 0x30U});
    Bytes rle_repeat_trunc = rle_eof;
    rle_repeat_trunc.insert(rle_repeat_trunc.end(), {0x81U, 0x10U, 0x20U});
    Bytes rle_literal_trunc = rle_eof;
    rle_literal_trunc.insert(rle_literal_trunc.end(), {0x01U, 0x10U, 0x20U, 0x30U});

    const std::vector<CorruptDecodeCase> cases = {
        {"header_17_bytes", truncated_header},
        {"color_map_type_1", color_mapped},
        {"unsupported_image_type_3", bad_image_type},
        {"zero_width", zero_width},
        {"zero_height", zero_height},
        {"unsupported_bpp_16", bad_bpp},
        {"truncated_image_id", truncated_id},
        {"truncated_raw_pixels", truncated_raw_pixels},
        {"rle_premature_eof", rle_eof},
        {"rle_run_overflows_image_capacity", rle_overflow},
        {"rle_repeat_packet_truncated", rle_repeat_trunc},
        {"rle_literal_packet_truncated", rle_literal_trunc},
    };
    for (const CorruptDecodeCase& tc : cases) {
        SCOPED_TRACE(tc.label);
        EXPECT_THROW(DecodeTgaPixels(tc.payload), std::runtime_error);
    }

    TgaHeaderInfo non_zero_id_hdr = valid_hdr;
    non_zero_id_hdr.id_length = 1U;
    EXPECT_THROW(EncodeTga(non_zero_id_hdr, valid_pixels), std::runtime_error);
    EXPECT_THROW(EncodeTga(valid_hdr, Bytes{0x10U, 0x20U, 0x30U}), std::runtime_error);
}

TEST(MurmurHash2Test, MatchesHandCalculatedCanonicalVectorsAcrossTailAndSignBitSeams) {
    // Independent hand-calculated MurmurHash2 (m = 0x5BD1E995, r = 24, seed = len)
    // vectors placing 0x80 at each tail remainder position (rem = 1, 2, 3) to
    // catch any signed char sign-extension or remainder fallthrough defect.
    EXPECT_EQ(ComputeMenuMurmurHash2(nullptr, 0U), 0x00000000U);

    const std::array<std::uint8_t, 1> kOneByteSignBit = {0x80U};
    EXPECT_EQ(ComputeMenuMurmurHash2(kOneByteSignBit.data(), kOneByteSignBit.size()),
              0x9B891BB0U);

    const std::array<std::uint8_t, 2> kTwoBytesSignBit = {0x00U, 0x80U};
    EXPECT_EQ(ComputeMenuMurmurHash2(kTwoBytesSignBit.data(), kTwoBytesSignBit.size()),
              0xA93A694EU);

    const std::array<std::uint8_t, 3> kThreeBytesSignBit = {0x00U, 0x00U, 0x80U};
    EXPECT_EQ(ComputeMenuMurmurHash2(kThreeBytesSignBit.data(), kThreeBytesSignBit.size()),
              0xDCED02A3U);

    const std::array<std::uint8_t, 4> kFourZeroBytes = {0x00U, 0x00U, 0x00U, 0x00U};
    EXPECT_EQ(ComputeMenuMurmurHash2(kFourZeroBytes.data(), kFourZeroBytes.size()),
              0xB469B2CCU);
}

TEST(XorMenuPatchTest, MatchesHandConstructedWireFrameAndRoundTripsMultiArchiveBlob) {
    // Hand-constructed 57-byte SHINMENU v1 blob for a 1-entry raw DDP2 archive
    // whose stored slice is {0x80} (hash 0x9B891BB0) replaced by {0x80}
    // (mask byte 0 = 0x80 ^ 0xB0 ^ 0x37 = 0x07 -> xor byte = 0x87).
    const Bytes raw_single_ddp2 = BuildRawUncompressedDdp2SingleEntry({0x80U});
    ASSERT_EQ(raw_single_ddp2.size(), 49U);
    const Bytes hand_expected_blob = {
        'S',   'H',   'I',   'N',   'M',   'E',   'N',   'U',
        0x01U, 0x00U, 0x00U, 0x00U,  // version = 1
        0x01U, 0x00U, 0x00U, 0x00U,  // sin_sysd_total = 1
        0x31U, 0x00U, 0x00U, 0x00U,  // sin_sysd_orig_size = 49
        0x01U, 0x00U, 0x00U, 0x00U,  // sin_sysd_record_count = 1
        0x00U, 0x00U, 0x00U, 0x00U,  // bootup_total = 0
        0x00U, 0x00U, 0x00U, 0x00U,  // bootup_orig_size = 0
        0x00U, 0x00U, 0x00U, 0x00U,  // bootup_record_count = 0
        0x00U, 0x00U, 0x00U, 0x00U,  // archive_id = 0
        0x00U, 0x00U, 0x00U, 0x00U,  // entry_index = 0
        0xB0U, 0x1BU, 0x89U, 0x9BU,  // orig_slice_hash = 0x9B891BB0
        0x01U, 0x00U, 0x00U, 0x00U,  // new_raw_size = 1
        0xB0U, 0x1BU, 0x89U, 0x9BU,  // new_raw_hash = 0x9B891BB0
        0x87U,                       // masked payload byte
    };
    EXPECT_EQ(BuildXorMenuPatchBlob(raw_single_ddp2, {{0U, {0x80U}}}, {}, {}),
              hand_expected_blob);

    EXPECT_THROW(BuildXorMenuPatchBlob(raw_single_ddp2, {{1U, {0x80U}}}, {}, {}),
                 std::runtime_error);
    EXPECT_THROW(BuildXorMenuPatchBlob(raw_single_ddp2, {{0U, {}}}, {}, {}),
                 std::runtime_error);
    EXPECT_THROW(BuildXorMenuPatchBlob(raw_single_ddp2, {}, {}, {{0U, {0x80U}}}),
                 std::runtime_error);

    const TgaHeaderInfo tga_header = MakeTgaHeader(kTgaImageTypeRleTrueColor,
                                                   kTestImageWidth,
                                                   kTestImageHeight,
                                                   kTgaBitDepth24,
                                                   kDescriptorBottomUp);
    const Bytes orig_tga = EncodeTga(
        tga_header,
        MakeSamplePixels24(
            kTestImageWidth, kTestImageHeight, kSampleBlue, kSampleGreen, kSampleRed));
    const Bytes untouched_entry = {'B', 'M', 'U', 'N', 'T', 'O', 'U', 'C', 'H', 'E', 'D'};
    const Bytes orig_csv = {'1', ',', '"', 'J', 'P', '"', '\r', '\n'};
    const Bytes orig_sin_sysd =
        BuildDdp2ArchiveFromPayloads({orig_tga, untouched_entry, orig_csv});

    const Bytes orig_bootup_hxb = ddp::decrypt_hxb(MakeDecryptedHxbSample(kHxbSampleOpcodeA));
    const Bytes orig_bootup_cfg = {'T', ':', 'O', 'R', 'I', 'G', '\r', '\n'};
    const Bytes orig_bootup =
        BuildDdp2ArchiveFromPayloads({orig_bootup_hxb, orig_bootup_cfg});

    const Bytes repl_tga = EncodeTga(
        tga_header,
        MakeSamplePixels24(
            kTestImageWidth, kTestImageHeight, kPatchedBlue, kPatchedGreen, kPatchedRed));
    const Bytes repl_csv = {'r', 'e', 'p', '_', '0', '1', '_', '0', '1', '\r', '\n'};
    const Bytes repl_bootup_hxb = ddp::decrypt_hxb(MakeDecryptedHxbSample(kHxbSampleOpcodeB));
    const Bytes repl_bootup_cfg = {
        'T', ':', 'S', 'h', 'i', 'n', 'g', 'a', 'k', 'k', 'o', 'u', '\r', '\n'};

    const std::map<std::size_t, Bytes> sin_sysd_replacements = {
        {kEntryIndexZero, repl_tga},
        {kEntryIndexTwo, repl_csv},
    };
    const std::map<std::size_t, Bytes> bootup_replacements = {
        {kEntryIndexZero, repl_bootup_hxb},
        {kEntryIndexOne, repl_bootup_cfg},
    };

    const Bytes patch_blob = BuildXorMenuPatchBlob(
        orig_sin_sysd, sin_sysd_replacements, orig_bootup, bootup_replacements);
    ASSERT_GE(patch_blob.size(), kXorMenuPatchHeaderSize);
    EXPECT_EQ(std::memcmp(patch_blob.data(), "SHINMENU", kXorMenuPatchMagicSize), 0);
    EXPECT_EQ(ReadU32LeAt(patch_blob, kPatchVersionOffset), kXorMenuPatchFormatVersion);
    EXPECT_EQ(ReadU32LeAt(patch_blob, kPatchSinSysdTotalOffset), kSyntheticSinSysdEntryCount);
    EXPECT_EQ(ReadU32LeAt(patch_blob, kPatchSinSysdOrigSizeOffset), orig_sin_sysd.size());
    EXPECT_EQ(ReadU32LeAt(patch_blob, kPatchSinSysdCountOffset), sin_sysd_replacements.size());
    EXPECT_EQ(ReadU32LeAt(patch_blob, kPatchBootupTotalOffset), kSyntheticBootupEntryCount);
    EXPECT_EQ(ReadU32LeAt(patch_blob, kPatchBootupOrigSizeOffset), orig_bootup.size());
    EXPECT_EQ(ReadU32LeAt(patch_blob, kPatchBootupCountOffset), bootup_replacements.size());

    EXPECT_FALSE(ContainsAsciiSubstr(patch_blob, "DDWuHXB"));
    EXPECT_FALSE(ContainsAsciiSubstr(patch_blob, "T:Shingakkou"));
    EXPECT_FALSE(ContainsAsciiSubstr(patch_blob, "rep_01_01"));

    Bytes patched_sin_sysd;
    Bytes patched_bootup;
    ApplyXorMenuPatchBlobToDdp2(
        orig_sin_sysd, orig_bootup, patch_blob, patched_sin_sysd, patched_bootup);

    EXPECT_EQ(patched_sin_sysd,
              BuildDdp2ArchiveFromPayloads({repl_tga, untouched_entry, repl_csv}));
    EXPECT_EQ(patched_bootup,
              BuildDdp2ArchiveFromPayloads({repl_bootup_hxb, repl_bootup_cfg}));
}

TEST(XorMenuPatchTest, SinSysdOnlyAppliesMatchingSkipsDifferingPreservesUntouchedAndIgnoresBootup) {
    // Sparse 4-entry topology: [Apply(0), Untouched-Differing-Len(1), Skip-Differing(2), Apply(3)]
    const Bytes ref_entry0 = {'O', 'R', 'I', 'G', '_', '0'};
    const Bytes ref_entry1 = {'U', 'N', 'T', 'O', 'U', 'C', 'H', 'E', 'D'};
    const Bytes ref_entry2 = {'V', 'O', 'I', 'C', 'E', '_', 'T', 'A', 'B', '_', 'J', 'P'};
    const Bytes ref_entry3 = {'C', 'S', 'V', '_', 'J', 'P'};
    const Bytes ref_sin_sysd =
        BuildDdp2ArchiveFromPayloads({ref_entry0, ref_entry1, ref_entry2, ref_entry3});
    const Bytes ref_bootup = BuildDdp2ArchiveFromPayloads({{'B', 'O', 'O', 'T', '0'}});

    const Bytes repl_entry0 = {'P', 'A', 'T', 'C', 'H', '_', '0', '!'};
    const Bytes repl_entry2 = {'V', 'O', 'I', 'C', 'E', '_', 'T', 'A', 'B', '_', 'E', 'N'};
    const Bytes repl_entry3 = {'C', 'S', 'V', '_', 'E', 'N'};
    const Bytes repl_bootup = {'B', 'O', 'O', 'T', '_', 'E', 'N'};

    const Bytes patch_blob = BuildXorMenuPatchBlob(
        ref_sin_sysd,
        {{kEntryIndexZero, repl_entry0},
         {kEntryIndexTwo, repl_entry2},
         {kEntryIndexThree, repl_entry3}},
        ref_bootup,
        {{kEntryIndexZero, repl_bootup}});

    // DLsite edition differs in untouched entry 1's length (so archive total byte
    // size differs from header's reference size) and in entry 2's slice hash.
    const Bytes dlsite_entry1 = {'D', 'L', '_', 'U', 'N', 'T', 'O', 'U', 'C', 'H', 'E', 'D', '_', 'X'};
    const Bytes dlsite_entry2 = {'N', 'O', '_', 'V', 'O', 'I', 'C', 'E', '_', 'P', 'L', 'A', 'T', 'E'};
    const Bytes dlsite_sin_sysd =
        BuildDdp2ArchiveFromPayloads({ref_entry0, dlsite_entry1, dlsite_entry2, ref_entry3});
    ASSERT_NE(dlsite_sin_sysd.size(), ref_sin_sysd.size());

    // Under kSinSysdAndBootup, the differing slice at entry 2 is rejected.
    Bytes patched_sin_sysd;
    Bytes patched_bootup;
    EXPECT_THROW(ApplyXorMenuPatchBlobToDdp2(dlsite_sin_sysd,
                                             ref_bootup,
                                             patch_blob,
                                             patched_sin_sysd,
                                             patched_bootup,
                                             MenuArchiveSet::kSinSysdAndBootup),
                 std::runtime_error);

    // Under kSinSysdOnly, entry 0 and 3 apply, entry 2 is skipped and kept as
    // shipped, entry 1 stays verbatim, and empty orig_bootup is ignored.
    std::size_t skipped_records = 0;
    ApplyXorMenuPatchBlobToDdp2(dlsite_sin_sysd,
                                Bytes{'N', 'O', 'T', '_', 'D', 'D', 'P', '2'},
                                patch_blob,
                                patched_sin_sysd,
                                patched_bootup,
                                MenuArchiveSet::kSinSysdOnly,
                                &skipped_records);
    EXPECT_EQ(skipped_records, 1U);
    EXPECT_TRUE(patched_bootup.empty());
    const Bytes expected_dlsite_patched = BuildDdp2ArchiveFromPayloads(
        {repl_entry0, dlsite_entry1, dlsite_entry2, repl_entry3});
    EXPECT_EQ(patched_sin_sysd, expected_dlsite_patched);

    // In-memory kAuto with empty orig_bootup resolves to kSinSysdOnly.
    Bytes auto_sin_sysd;
    Bytes auto_bootup;
    std::size_t auto_skipped = 0;
    ApplyXorMenuPatchBlobToDdp2(dlsite_sin_sysd,
                                {},
                                patch_blob,
                                auto_sin_sysd,
                                auto_bootup,
                                MenuArchiveSet::kAuto,
                                &auto_skipped);
    EXPECT_EQ(auto_skipped, 1U);
    EXPECT_TRUE(auto_bootup.empty());
    EXPECT_EQ(auto_sin_sysd, expected_dlsite_patched);
}

TEST(XorMenuPatchTest, RejectsPoisonRecordsZeroAppliedAndResetsSkippedCountOnFailure) {
    const Bytes entry0 = {'A', '0', '0', '0'};
    const Bytes entry1 = {'B', '1', '1', '1'};
    const Bytes orig_sin_sysd = BuildDdp2ArchiveFromPayloads({entry0, entry1});
    const Bytes orig_bootup = BuildDdp2ArchiveFromPayloads({{'C', '2', '2', '2'}});

    const Bytes repl0 = {'X', '0', '0', '0'};
    const Bytes repl1 = {'Y', '1', '1', '1'};
    const Bytes repl_boot = {'Z', '2', '2', '2'};
    const Bytes valid_blob = BuildXorMenuPatchBlob(
        orig_sin_sysd,
        {{kEntryIndexZero, repl0}, {kEntryIndexOne, repl1}},
        orig_bootup,
        {{kEntryIndexZero, repl_boot}});

    const std::size_t rec0_off = kXorMenuPatchHeaderSize;
    const std::size_t rec1_off = rec0_off + kXorMenuPatchRecordHeaderSize + repl0.size();
    const std::size_t boot_rec_off = rec1_off + kXorMenuPatchRecordHeaderSize + repl1.size();

    Bytes out_sin_sysd;
    Bytes out_bootup;

    // 1. 0 applied sin_sysd records under kSinSysdOnly must fail and zero *out_skipped_records.
    const Bytes completely_different_sin_sysd =
        BuildDdp2ArchiveFromPayloads({{'D', 'I', 'F', '0'}, {'D', 'I', 'F', '1'}});
    std::size_t skipped = 42U;
    EXPECT_THROW(ApplyXorMenuPatchBlobToDdp2(completely_different_sin_sysd,
                                             {},
                                             valid_blob,
                                             out_sin_sysd,
                                             out_bootup,
                                             MenuArchiveSet::kSinSysdOnly,
                                             &skipped),
                 std::runtime_error);
    EXPECT_EQ(skipped, 0U);

    // 2. new_raw_hash corruption on applied record under kSinSysdOnly (with 1 skipped).
    const Bytes partial_sin_sysd = BuildDdp2ArchiveFromPayloads({{'D', 'I', 'F', '0'}, entry1});
    Bytes corrupted_new_payload = valid_blob;
    corrupted_new_payload[rec1_off + kXorMenuPatchRecordHeaderSize] ^= kTamperFlipMask;
    skipped = 42U;
    EXPECT_THROW(ApplyXorMenuPatchBlobToDdp2(partial_sin_sysd,
                                             {},
                                             corrupted_new_payload,
                                             out_sin_sysd,
                                             out_bootup,
                                             MenuArchiveSet::kSinSysdOnly,
                                             &skipped),
                 std::runtime_error);
    EXPECT_EQ(skipped, 0U);

    // 3. Bootup record archive_id poison under kSinSysdOnly (framing/archive_id still checked!).
    Bytes poisoned_bootup_id = valid_blob;
    WriteU32LeAt(poisoned_bootup_id, boot_rec_off, kXorMenuArchiveIdSinSysd);
    EXPECT_THROW(ApplyXorMenuPatchBlobToDdp2(partial_sin_sysd,
                                             {},
                                             poisoned_bootup_id,
                                             out_sin_sysd,
                                             out_bootup,
                                             MenuArchiveSet::kSinSysdOnly),
                 std::runtime_error);

    // 4. Bootup record payload truncation by 1 byte under kSinSysdOnly.
    Bytes truncated_bootup_rec = valid_blob;
    truncated_bootup_rec.pop_back();
    EXPECT_THROW(ApplyXorMenuPatchBlobToDdp2(partial_sin_sysd,
                                             {},
                                             truncated_bootup_rec,
                                             out_sin_sysd,
                                             out_bootup,
                                             MenuArchiveSet::kSinSysdOnly),
                 std::runtime_error);

    // 5. Duplicate entry_index within sin_sysd records (even when first is skipped).
    Bytes duplicate_entry_idx = valid_blob;
    WriteU32LeAt(duplicate_entry_idx, rec1_off + kWordBytes, 0U);
    EXPECT_THROW(ApplyXorMenuPatchBlobToDdp2(partial_sin_sysd,
                                             {},
                                             duplicate_entry_idx,
                                             out_sin_sysd,
                                             out_bootup,
                                             MenuArchiveSet::kSinSysdOnly),
                 std::runtime_error);

    // 6. Trailing unparsed byte at EOF.
    Bytes trailing_byte = valid_blob;
    trailing_byte.push_back(0x00U);
    EXPECT_THROW(ApplyXorMenuPatchBlobToDdp2(orig_sin_sysd,
                                             orig_bootup,
                                             trailing_byte,
                                             out_sin_sysd,
                                             out_bootup,
                                             MenuArchiveSet::kSinSysdAndBootup),
                 std::runtime_error);

    // 7. 32-bit uint32_t record-count wraparound: 0xFFFFFFFFU + 2U wraps to 1 in u32.
    Bytes wrapped_record_counts = valid_blob;
    WriteU32LeAt(wrapped_record_counts, kPatchSinSysdCountOffset, 0xFFFFFFFFU);
    WriteU32LeAt(wrapped_record_counts, kPatchBootupCountOffset, 2U);
    EXPECT_THROW(ApplyXorMenuPatchBlobToDdp2(orig_sin_sysd,
                                             orig_bootup,
                                             wrapped_record_counts,
                                             out_sin_sysd,
                                             out_bootup,
                                             MenuArchiveSet::kSinSysdAndBootup),
                 std::runtime_error);

    // 8. 32-bit uint32_t DDP2 slice offset+length wraparound: offset=0xFFFFFFFCU, packed=8U.
    Bytes wrapped_ddp2_slice = orig_sin_sysd;
    WriteU32LeAt(wrapped_ddp2_slice, kFirstEntryOffsetInDdp2, 0xFFFFFFFCU);
    WriteU32LeAt(wrapped_ddp2_slice, kFirstEntryOffsetInDdp2 + 8U, 8U);
    EXPECT_THROW(BuildXorMenuPatchBlob(wrapped_ddp2_slice, {{kEntryIndexZero, repl0}}, {}, {}),
                 std::runtime_error);
    EXPECT_THROW(ApplyXorMenuPatchBlobToDdp2(wrapped_ddp2_slice,
                                             orig_bootup,
                                             valid_blob,
                                             out_sin_sysd,
                                             out_bootup,
                                             MenuArchiveSet::kSinSysdAndBootup),
                 std::runtime_error);
}

TEST(MenuArchivePatcherTest, CreatesBackupsPatchesEntriesPreservesUntouchedAndIsIdempotent) {
    TempTestDirectory temp_dir("patch_and_idempotency");
    const fs::path game_dir = temp_dir.path() / "game";
    const fs::path data_dir = game_dir / "Data";
    const fs::path assets_dir = temp_dir.path() / "staged_assets";
    const fs::path built_patch_path = temp_dir.path() / "built_menu_patch.bin";
    fs::create_directories(data_dir);
    fs::create_directories(assets_dir / "02a_config");
    fs::create_directories(assets_dir / "02d_tables_and_bootup");

    const TgaHeaderInfo tga_header = MakeTgaHeader(kTgaImageTypeRleTrueColor,
                                                   kTestImageWidth,
                                                   kTestImageHeight,
                                                   kTgaBitDepth24,
                                                   kDescriptorBottomUp);
    const Bytes orig_tga = EncodeTga(
        tga_header,
        MakeSamplePixels24(
            kTestImageWidth, kTestImageHeight, kSampleBlue, kSampleGreen, kSampleRed));
    const Bytes untouched_entry = {'B', 'M', 'U', 'N', 'T', 'O', 'U', 'C', 'H', 'E', 'D'};
    const Bytes orig_csv = {'1', ',', '"', 'J', 'P', '"', '\r', '\n'};

    const fs::path sin_sysd_path = data_dir / "sin_sysd.dat";
    const Bytes orig_sin_sysd_archive =
        BuildDdp2ArchiveFromPayloads({orig_tga, untouched_entry, orig_csv});
    write_file(sin_sysd_path.u8string(), orig_sin_sysd_archive);

    const Bytes orig_bootup_hxb = ddp::decrypt_hxb(MakeDecryptedHxbSample(kHxbSampleOpcodeA));
    const Bytes orig_bootup_cfg = {'T', ':', 'O', 'R', 'I', 'G', '\r', '\n'};
    const fs::path bootup_path = game_dir / "Bootup.dat";
    const Bytes orig_bootup_archive =
        BuildDdp2ArchiveFromPayloads({orig_bootup_hxb, orig_bootup_cfg});
    write_file(bootup_path.u8string(), orig_bootup_archive);

    const Bytes replacement_tga = EncodeTga(
        tga_header,
        MakeSamplePixels24(
            kTestImageWidth, kTestImageHeight, kPatchedBlue, kPatchedGreen, kPatchedRed));
    const Bytes replacement_csv = {'1', ',', '"', 'E', 'N', '"', '\r', '\n'};
    const Bytes replacement_bootup_hxb_plain = MakeDecryptedHxbSample(kHxbSampleOpcodeB);
    const Bytes replacement_bootup_cfg = {'T', ':', 'E', 'N', 'G', '\r', '\n'};

    write_file((assets_dir / "02a_config" / "sin_sysd_00000.tga").u8string(), replacement_tga);
    write_file((assets_dir / "02d_tables_and_bootup" / "sin_sysd_00002.csv").u8string(),
               replacement_csv);
    write_file((assets_dir / "02d_tables_and_bootup" / "bootup_00000.hxb").u8string(),
               replacement_bootup_hxb_plain);
    write_file((assets_dir / "02d_tables_and_bootup" / "bootup_00001.bin").u8string(),
               replacement_bootup_cfg);

    MenuPatchOptions opts;
    opts.game_dir = game_dir.u8string();
    opts.assets_dir = assets_dir.u8string();
    opts.build_patch_out = built_patch_path.u8string();
    opts.verify = true;

    MenuArchivePatcher patcher_run_one(opts);
    EXPECT_EQ(patcher_run_one.options().game_dir, opts.game_dir);
    MenuArchivePatcher moved_patcher(std::move(patcher_run_one));
    MenuArchivePatcher assigned_patcher(MenuPatchOptions{});
    assigned_patcher = std::move(moved_patcher);

    const MenuPatchStats stats_one = assigned_patcher.PatchArchives();
    EXPECT_EQ(stats_one.sin_sysd_total_entries, kSyntheticSinSysdEntryCount);
    EXPECT_EQ(stats_one.sin_sysd_patched_tga_count, kEntryIndexOne);
    EXPECT_EQ(stats_one.sin_sysd_patched_csv_count, kEntryIndexOne);
    EXPECT_EQ(stats_one.sin_sysd_skipped_count, 0U);
    EXPECT_EQ(stats_one.bootup_total_entries, kSyntheticBootupEntryCount);
    EXPECT_EQ(stats_one.bootup_patched_count, kSyntheticBootupEntryCount);
    EXPECT_FALSE(stats_one.bootup_skipped);
    EXPECT_TRUE(stats_one.verified);
    EXPECT_TRUE(fs::is_regular_file(built_patch_path));

    const fs::path sin_sysd_bak_path = data_dir / "sin_sysd.dat.bak";
    const fs::path bootup_bak_path = game_dir / "Bootup.dat.bak";
    ASSERT_TRUE(fs::exists(sin_sysd_bak_path));
    ASSERT_TRUE(fs::exists(bootup_bak_path));
    EXPECT_EQ(read_file(sin_sysd_bak_path.u8string()), orig_sin_sysd_archive);
    EXPECT_EQ(read_file(bootup_bak_path.u8string()), orig_bootup_archive);

    const Bytes sin_sysd_after_run_one = read_file(sin_sysd_path.u8string());
    const Bytes bootup_after_run_one = read_file(bootup_path.u8string());

    MenuArchivePatcher patcher_run_two(opts);
    const MenuPatchStats stats_two = patcher_run_two.PatchArchives();
    EXPECT_TRUE(stats_two.verified);
    EXPECT_EQ(read_file(sin_sysd_path.u8string()), sin_sysd_after_run_one);
    EXPECT_EQ(read_file(bootup_path.u8string()), bootup_after_run_one);
}

TEST(MenuArchivePatcherTest, RejectsTruncatedOverlappingOrMismatchedInputsWithZeroBakOrTmpPollution) {
    TempTestDirectory temp_dir("zero_bak_tmp_pollution");
    const fs::path game_dir = temp_dir.path() / "game";
    const fs::path data_dir = game_dir / "Data";
    const fs::path assets_dir = temp_dir.path() / "staged_assets";
    fs::create_directories(data_dir);
    fs::create_directories(assets_dir);

    const TgaHeaderInfo orig_header = MakeTgaHeader(kTgaImageTypeUncompressedTrueColor,
                                                    kTestImageWidth,
                                                    kTestImageHeight,
                                                    kTgaBitDepth24,
                                                    kDescriptorBottomUp);
    const Bytes orig_tga = EncodeTga(
        orig_header,
        MakeSamplePixels24(
            kTestImageWidth, kTestImageHeight, kSampleBlue, kSampleGreen, kSampleRed));
    const Bytes untouched_tail = {'T', 'A', 'I', 'L', '_', 'S', 'L', 'I', 'C', 'E'};
    const Bytes valid_sin_sysd = BuildDdp2ArchiveFromPayloads({orig_tga, untouched_tail});
    const Bytes repl_tga = EncodeTga(
        orig_header,
        MakeSamplePixels24(
            kTestImageWidth, kTestImageHeight, kPatchedBlue, kPatchedGreen, kPatchedRed));
    const Bytes valid_patch =
        BuildXorMenuPatchBlob(valid_sin_sysd, {{kEntryIndexZero, repl_tga}}, {}, {});

    const fs::path sin_sysd_path = data_dir / "sin_sysd.dat";
    const fs::path patch_path = temp_dir.path() / "menu_patch.bin";
    write_file(patch_path.u8string(), valid_patch);

    // 1. Ddp2SlicesComplete truncation seam: archive.size() - 1 on untouched tail entry.
    Bytes truncated_sin_sysd = valid_sin_sysd;
    truncated_sin_sysd.pop_back();
    write_file(sin_sysd_path.u8string(), truncated_sin_sysd);

    MenuPatchOptions patch_opts;
    patch_opts.game_dir = game_dir.u8string();
    patch_opts.patch_file = patch_path.u8string();
    patch_opts.verify = true;

    EXPECT_THROW(MenuArchivePatcher(patch_opts).PatchArchives(), std::runtime_error);
    EXPECT_FALSE(HasAnyBakOrTmpFile(game_dir));
    EXPECT_FALSE(fs::exists(game_dir / "menu_patch.applied"));
    EXPECT_EQ(read_file(sin_sysd_path.u8string()), truncated_sin_sysd);

    // 2. Ddp2SlicesComplete header-overlap poison: entry 0 offset = data_start - 1.
    const std::uint32_t data_start =
        static_cast<std::uint32_t>(kDdp2HeaderBytes + 2U * kDdp2EntryRecordBytes);
    Bytes overlapping_sin_sysd = valid_sin_sysd;
    WriteU32LeAt(overlapping_sin_sysd, kFirstEntryOffsetInDdp2, data_start - 1U);
    write_file(sin_sysd_path.u8string(), overlapping_sin_sysd);

    EXPECT_THROW(MenuArchivePatcher(patch_opts).PatchArchives(), std::runtime_error);
    EXPECT_FALSE(HasAnyBakOrTmpFile(game_dir));
    EXPECT_FALSE(fs::exists(game_dir / "menu_patch.applied"));

    // 3. Loose-asset TGA width/bpp mismatch also leaves zero .bak/.tmp pollution.
    write_file(sin_sysd_path.u8string(), valid_sin_sysd);
    const TgaHeaderInfo wrong_width_header = MakeTgaHeader(kTgaImageTypeUncompressedTrueColor,
                                                           kMismatchedWidth,
                                                           kTestImageHeight,
                                                           kTgaBitDepth24,
                                                           kDescriptorBottomUp);
    const Bytes wrong_width_tga = EncodeTga(
        wrong_width_header,
        MakeSamplePixels24(
            kMismatchedWidth, kTestImageHeight, kPatchedBlue, kPatchedGreen, kPatchedRed));
    write_file((assets_dir / "sin_sysd_00000.tga").u8string(), wrong_width_tga);

    MenuPatchOptions asset_opts;
    asset_opts.game_dir = game_dir.u8string();
    asset_opts.assets_dir = assets_dir.u8string();
    asset_opts.verify = true;
    EXPECT_THROW(MenuArchivePatcher(asset_opts).PatchArchives(), std::runtime_error);
    EXPECT_FALSE(HasAnyBakOrTmpFile(game_dir));
    EXPECT_EQ(read_file(sin_sysd_path.u8string()), valid_sin_sysd);

    // 4. Valid -> Failing -> Valid seam: subsequent valid run succeeds cleanly.
    const MenuPatchStats ok_stats = MenuArchivePatcher(patch_opts).PatchArchives();
    EXPECT_TRUE(ok_stats.verified);
    EXPECT_TRUE(fs::is_regular_file(data_dir / "sin_sysd.dat.bak"));
    EXPECT_TRUE(fs::is_regular_file(game_dir / "menu_patch.applied"));
}

TEST(MenuArchivePatcherTest, AutoDetectsProtectedPePlainPeAndMissingBootupAndEmitsExactSentinel) {
    const TgaHeaderInfo tga_header = MakeTgaHeader(kTgaImageTypeRleTrueColor,
                                                   kTestImageWidth,
                                                   kTestImageHeight,
                                                   kTgaBitDepth24,
                                                   kDescriptorBottomUp);
    const Bytes orig_tga = EncodeTga(
        tga_header,
        MakeSamplePixels24(
            kTestImageWidth, kTestImageHeight, kSampleBlue, kSampleGreen, kSampleRed));
    const Bytes orig_voice_plate = {'V', 'O', 'I', 'C', 'E', '_', 'J', 'P'};
    const Bytes orig_csv = {'1', ',', '"', 'J', 'P', '"', '\r', '\n'};
    const Bytes plain_sin_sysd =
        BuildDdp2ArchiveFromPayloads({orig_tga, orig_voice_plate, orig_csv});

    const Bytes orig_bootup = BuildDdp2ArchiveFromPayloads({{'B', 'O', 'O', 'T', '_', 'J', 'P'}});

    const Bytes repl_tga = EncodeTga(
        tga_header,
        MakeSamplePixels24(
            kTestImageWidth, kTestImageHeight, kPatchedBlue, kPatchedGreen, kPatchedRed));
    const Bytes repl_voice_plate = {'V', 'O', 'I', 'C', 'E', '_', 'E', 'N'};
    const Bytes repl_csv = {'1', ',', '"', 'E', 'N', '"', '\r', '\n'};
    const Bytes repl_bootup = {'B', 'O', 'O', 'T', '_', 'E', 'N'};

    const Bytes patch_blob = BuildXorMenuPatchBlob(
        plain_sin_sysd,
        {{kEntryIndexZero, repl_tga},
         {kEntryIndexOne, repl_voice_plate},
         {kEntryIndexTwo, repl_csv}},
        orig_bootup,
        {{kEntryIndexZero, repl_bootup}});

    // Case 1: Protected PE 神学校.exe -> kAuto selects kSinSysdOnly, skips differing
    // entry 1, ignores incompatible Bootup.dat on disk, verifies all 3 sin_sysd
    // entries, and writes 48B SHINAPLD sentinel with bootup_size == 0.
    {
        TempTestDirectory temp_dir("auto_protected_pe");
        const fs::path game_dir = temp_dir.path() / "game";
        const fs::path data_dir = game_dir / "Data";
        fs::create_directories(data_dir);

        const Bytes dlsite_voice_plate = {'U', 'N', 'V', 'O', 'I', 'C', 'E', 'D', '_', 'D', 'L'};
        const Bytes dlsite_sin_sysd =
            BuildDdp2ArchiveFromPayloads({orig_tga, dlsite_voice_plate, orig_csv});
        const Bytes incompatible_bootup = {'V', 'F', 'S', '_', 'S', 'T', 'U', 'B'};

        write_file((game_dir / fs::u8path("神学校.exe")).u8string(),
                   MakeSyntheticPeExecutable(kProtectedSizeOfImage,
                                             {0, 0, 0, 0, 0, 0, 0, 0},
                                             kProtectedSectionVirtualSize,
                                             kProtectedSectionRawSize));
        write_file((data_dir / "sin_sysd.dat").u8string(), dlsite_sin_sysd);
        write_file((game_dir / "Bootup.dat").u8string(), incompatible_bootup);
        const fs::path patch_path = game_dir / "menu_patch.bin";
        write_file(patch_path.u8string(), patch_blob);

        MenuPatchOptions opts;
        opts.game_dir = game_dir.u8string();
        opts.patch_file = patch_path.u8string();
        opts.archive_set = MenuArchiveSet::kAuto;
        opts.verify = true;

        const MenuPatchStats stats = MenuArchivePatcher(opts).PatchArchives();
        EXPECT_EQ(stats.sin_sysd_total_entries, 3U);
        EXPECT_EQ(stats.sin_sysd_patched_tga_count, 1U);
        EXPECT_EQ(stats.sin_sysd_patched_csv_count, 1U);
        EXPECT_EQ(stats.sin_sysd_skipped_count, 1U);
        EXPECT_TRUE(stats.bootup_skipped);
        EXPECT_EQ(stats.bootup_total_entries, 0U);
        EXPECT_EQ(stats.bootup_patched_count, 0U);
        EXPECT_TRUE(stats.verified);

        const Bytes expected_dlsite_patched =
            BuildDdp2ArchiveFromPayloads({repl_tga, dlsite_voice_plate, repl_csv});
        EXPECT_EQ(read_file((data_dir / "sin_sysd.dat").u8string()), expected_dlsite_patched);
        EXPECT_EQ(read_file((game_dir / "Bootup.dat").u8string()), incompatible_bootup);
        EXPECT_FALSE(fs::exists(game_dir / "Bootup.dat.bak"));

        const Bytes sentinel = read_file((game_dir / "menu_patch.applied").u8string());
        ASSERT_EQ(sentinel.size(), kSentinelExpectedBytes);
        EXPECT_EQ(std::memcmp(sentinel.data(), "SHINAPLD", 8), 0);
        EXPECT_EQ(ReadU32LeAt(sentinel, kSentinelVersionOffset), kSentinelExpectedVersion);
        EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelPatchSizeOffset), patch_blob.size());
        EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelSinSysdSizeOffset),
                  expected_dlsite_patched.size());
        EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelBootupSizeOffset), 0ULL);
    }

    // Case 2: Plain PE 神学校.exe -> kAuto selects kSinSysdAndBootup (fails if
    // Bootup.dat is absent with zero .bak pollution, then succeeds when present).
    {
        TempTestDirectory temp_dir("auto_plain_pe");
        const fs::path game_dir = temp_dir.path() / "game";
        const fs::path data_dir = game_dir / "Data";
        fs::create_directories(data_dir);

        write_file((game_dir / fs::u8path("神学校.exe")).u8string(),
                   MakeSyntheticPeExecutable(kPlainSizeOfImage,
                                             {'.', 't', 'e', 'x', 't', 0, 0, 0},
                                             kPlainSectionSize,
                                             kPlainSectionSize));
        write_file((data_dir / "sin_sysd.dat").u8string(), plain_sin_sysd);
        const fs::path patch_path = game_dir / "menu_patch.bin";
        write_file(patch_path.u8string(), patch_blob);

        MenuPatchOptions opts;
        opts.game_dir = game_dir.u8string();
        opts.patch_file = patch_path.u8string();
        opts.archive_set = MenuArchiveSet::kAuto;
        opts.verify = true;

        EXPECT_THROW(MenuArchivePatcher(opts).PatchArchives(), std::runtime_error);
        EXPECT_FALSE(HasAnyBakOrTmpFile(game_dir));

        write_file((game_dir / "Bootup.dat").u8string(), orig_bootup);
        const MenuPatchStats stats = MenuArchivePatcher(opts).PatchArchives();
        EXPECT_FALSE(stats.bootup_skipped);
        EXPECT_EQ(stats.sin_sysd_skipped_count, 0U);
        EXPECT_EQ(stats.bootup_patched_count, 1U);
        EXPECT_TRUE(stats.verified);

        const Bytes expected_plain_sin_sysd =
            BuildDdp2ArchiveFromPayloads({repl_tga, repl_voice_plate, repl_csv});
        const Bytes expected_plain_bootup = BuildDdp2ArchiveFromPayloads({repl_bootup});
        const Bytes sentinel = read_file((game_dir / "menu_patch.applied").u8string());
        ASSERT_EQ(sentinel.size(), kSentinelExpectedBytes);
        EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelSinSysdSizeOffset),
                  expected_plain_sin_sysd.size());
        EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelBootupSizeOffset),
                  expected_plain_bootup.size());
    }

    // Case 3: No executable and no Bootup.dat(.bak) on disk -> kAuto selects kSinSysdOnly.
    {
        TempTestDirectory temp_dir("auto_no_exe_no_bootup");
        const fs::path game_dir = temp_dir.path() / "game";
        const fs::path data_dir = game_dir / "Data";
        fs::create_directories(data_dir);

        const Bytes dlsite_sin_sysd =
            BuildDdp2ArchiveFromPayloads({orig_tga, {'N', 'O', '_', 'V', 'O', 'X'}, orig_csv});
        write_file((data_dir / "sin_sysd.dat").u8string(), dlsite_sin_sysd);
        const fs::path patch_path = game_dir / "menu_patch.bin";
        write_file(patch_path.u8string(), patch_blob);

        MenuPatchOptions opts;
        opts.game_dir = game_dir.u8string();
        opts.patch_file = patch_path.u8string();
        opts.archive_set = MenuArchiveSet::kAuto;
        opts.verify = true;

        const MenuPatchStats stats = MenuArchivePatcher(opts).PatchArchives();
        EXPECT_TRUE(stats.bootup_skipped);
        EXPECT_EQ(stats.sin_sysd_skipped_count, 1U);
        EXPECT_TRUE(stats.verified);
    }
}

TEST(MenuArchivePatcherTest, SentinelEmbedsPinnedMurmur32AndFnv1a64Digests) {
    TempTestDirectory temp_dir("sentinel_pinned_digests");
    const fs::path game_dir = temp_dir.path() / "game";
    const fs::path data_dir = game_dir / "Data";
    fs::create_directories(data_dir);

    const Bytes orig_sin_sysd = BuildRawUncompressedDdp2SingleEntry({0x80U});
    // Exact 57-byte SHINMENU v1 blob from MatchesHandConstructedWireFrame:
    //   MurmurHash2(57B) = 0x2D638B7EU
    //   FNV-1a-64(57B)   = 0x3EA27EBA40F945E0ULL
    const Bytes patch_blob = {
        'S',   'H',   'I',   'N',   'M',   'E',   'N',   'U',
        0x01U, 0x00U, 0x00U, 0x00U,
        0x01U, 0x00U, 0x00U, 0x00U,
        0x31U, 0x00U, 0x00U, 0x00U,
        0x01U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U,
        0xB0U, 0x1BU, 0x89U, 0x9BU,
        0x01U, 0x00U, 0x00U, 0x00U,
        0xB0U, 0x1BU, 0x89U, 0x9BU,
        0x87U,
    };

    write_file((data_dir / "sin_sysd.dat").u8string(), orig_sin_sysd);
    const fs::path patch_path = game_dir / "menu_patch.bin";
    write_file(patch_path.u8string(), patch_blob);

    MenuPatchOptions opts;
    opts.game_dir = game_dir.u8string();
    opts.patch_file = patch_path.u8string();
    opts.verify = true;

    const MenuPatchStats stats = MenuArchivePatcher(opts).PatchArchives();
    EXPECT_TRUE(stats.verified);

    const Bytes sentinel = read_file((game_dir / "menu_patch.applied").u8string());
    ASSERT_EQ(sentinel.size(), kSentinelExpectedBytes);
    EXPECT_EQ(std::memcmp(sentinel.data(), "SHINAPLD", 8), 0);
    EXPECT_EQ(ReadU32LeAt(sentinel, kSentinelVersionOffset), kSentinelExpectedVersion);
    EXPECT_EQ(ReadU32LeAt(sentinel, kSentinelMurmurOffset), 0x2D638B7EU);
    EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelFnv64Offset), 0x3EA27EBA40F945E0ULL);
    EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelPatchSizeOffset), 57ULL);
    EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelSinSysdSizeOffset), 54ULL);
    EXPECT_EQ(ReadU64LeAt(sentinel, kSentinelBootupSizeOffset), 0ULL);
}

}  // namespace
}  // namespace shin::menu
