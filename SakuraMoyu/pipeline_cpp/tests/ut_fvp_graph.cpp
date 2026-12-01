// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests for FVP hzc1/NVSG encoding/decoding, GraphArchive TOC
// parsing and repacking (with CP932 Japanese filenames), ImageCanvas pixel
// primitives, and Font rendering (fvp/fvp_graph.h, ui/ui_patcher.h).
#include "common/util.h"
#include "fvp/fvp_graph.h"
#include "ui/ui_patcher.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace fav;

namespace {

constexpr std::uint32_t kByteMask = 0xFFu;
constexpr unsigned int kOneByteShift = 8u;
constexpr unsigned int kTwoBytesShift = 16u;
constexpr unsigned int kThreeBytesShift = 24u;
constexpr std::size_t kMagicFourByteLen = 4u;
constexpr std::size_t kHeaderSizeOffset = 4u;
constexpr std::size_t kTocOffsetFieldOffset = 4u;
constexpr std::size_t kTocSizeFieldOffset = 8u;

// Verified retail FVP hzc1 + NVSG 44-byte header layout (from graph.bin).
constexpr std::size_t kHzc1UncompSizeOff = 4u;
constexpr std::size_t kHzc1HeaderLenOff = 8u;
constexpr std::size_t kNvsgMagicOff = 12u;
constexpr std::size_t kNvsgFormatOff = 18u;
constexpr std::size_t kNvsgWidthOff = 20u;
constexpr std::size_t kNvsgHeightOff = 22u;
constexpr std::size_t kNvsgOffsetXOff = 24u;
constexpr std::size_t kNvsgOffsetYOff = 26u;
constexpr std::size_t kNvsgFrameCountOff = 32u;

class ScopedTempDir {
public:
    explicit ScopedTempDir(const char* name)
        : path_(fs::temp_directory_path() / fs::u8path(name)) {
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

void write_u32_le(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v & kByteMask);
    p[1] = static_cast<std::uint8_t>((v >> kOneByteShift) & kByteMask);
    p[2] = static_cast<std::uint8_t>((v >> kTwoBytesShift) & kByteMask);
    p[3] = static_cast<std::uint8_t>((v >> kThreeBytesShift) & kByteMask);
}

std::uint16_t read_u16_le(const std::vector<std::uint8_t>& buf, std::size_t off) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(buf[off]) |
        (static_cast<std::uint16_t>(buf[off + 1u]) << kOneByteShift));
}

std::uint32_t read_u32_le(const std::vector<std::uint8_t>& buf, std::size_t off) noexcept {
    return static_cast<std::uint32_t>(buf[off]) |
           (static_cast<std::uint32_t>(buf[off + 1u]) << kOneByteShift) |
           (static_cast<std::uint32_t>(buf[off + 2u]) << kTwoBytesShift) |
           (static_cast<std::uint32_t>(buf[off + 3u]) << kThreeBytesShift);
}

struct SyntheticEntry {
    std::vector<std::uint8_t> raw_cp932_name;
    std::vector<std::uint8_t> payload;
};

void write_fvp_archive(const fs::path& dst, const std::vector<SyntheticEntry>& entries) {
    std::vector<std::uint8_t> name_pool;
    std::vector<std::uint32_t> name_offsets;
    name_offsets.reserve(entries.size());
    for (const auto& e : entries) {
        name_offsets.push_back(static_cast<std::uint32_t>(name_pool.size()));
        name_pool.insert(name_pool.end(), e.raw_cp932_name.begin(), e.raw_cp932_name.end());
        name_pool.push_back(0x00u);
    }

    const std::uint32_t count = static_cast<std::uint32_t>(entries.size());
    std::uint8_t hdr[fvp::kArchiveHeaderByteCount]{};
    write_u32_le(hdr, count);
    write_u32_le(hdr + kHeaderSizeOffset, static_cast<std::uint32_t>(name_pool.size()));

    std::uint32_t offset = static_cast<std::uint32_t>(
        fvp::kArchiveHeaderByteCount +
        static_cast<std::size_t>(count) * fvp::kTocEntryByteCount +
        name_pool.size());
    std::vector<std::uint8_t> toc(
        static_cast<std::size_t>(count) * fvp::kTocEntryByteCount, 0u);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint8_t* p = toc.data() + static_cast<std::size_t>(i) * fvp::kTocEntryByteCount;
        write_u32_le(p, name_offsets[i]);
        write_u32_le(p + kTocOffsetFieldOffset, offset);
        write_u32_le(p + kTocSizeFieldOffset,
                     static_cast<std::uint32_t>(entries[i].payload.size()));
        offset += static_cast<std::uint32_t>(entries[i].payload.size());
    }

    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    if (!toc.empty()) {
        out.write(reinterpret_cast<const char*>(toc.data()),
                  static_cast<std::streamsize>(toc.size()));
    }
    if (!name_pool.empty()) {
        out.write(reinterpret_cast<const char*>(name_pool.data()),
                  static_cast<std::streamsize>(name_pool.size()));
    }
    for (const auto& e : entries) {
        if (!e.payload.empty()) {
            out.write(reinterpret_cast<const char*>(e.payload.data()),
                      static_cast<std::streamsize>(e.payload.size()));
        }
    }
}

bool has_tmp_files(const fs::path& dir) {
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() == ".tmp") {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST(FvpGraph, NvsgEncodePinsRetailHeaderOffsetsAndRoundTripsBgrBgraAndMultiFrame) {
    struct NvsgCase {
        const char* name;
        std::uint16_t format;
        std::uint16_t width;
        std::uint16_t height;
        std::uint16_t offset_x;
        std::uint16_t offset_y;
        std::uint32_t frame_count;
        std::size_t expected_bpp;
    };

    static constexpr NvsgCase kCases[] = {
        {"bgr24_single_frame", fvp::kNvsgFormatBgr24, 32u, 16u, 5u, 7u, 1u,
         fvp::kBgr24BytesPerPixel},
        {"bgra32_single_frame", fvp::kNvsgFormatBgra32, 17u, 9u, 288u, 77u, 1u,
         fvp::kBgra32BytesPerPixel},
        {"bgra32_multi_frame", fvp::kNvsgFormatBgra32, 8u, 6u, 0u, 0u, 2u,
         fvp::kBgra32BytesPerPixel},
    };

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.name);
        fvp::NvsgImage src;
        src.format = tc.format;
        src.width = tc.width;
        src.height = tc.height;
        src.offset_x = tc.offset_x;
        src.offset_y = tc.offset_y;
        src.frame_count = tc.frame_count;

        ASSERT_EQ(src.bytes_per_pixel(), tc.expected_bpp);
        const std::size_t expected_bytes =
            static_cast<std::size_t>(tc.width) * tc.height * tc.expected_bpp * tc.frame_count;
        ASSERT_EQ(src.expected_byte_size(), expected_bytes);
        src.pixels.resize(expected_bytes);
        for (std::size_t i = 0; i < src.pixels.size(); ++i) {
            src.pixels[i] = static_cast<std::uint8_t>((i * 37u + 13u) & kByteMask);
        }

        EXPECT_TRUE(src.in_bounds(0, 0));
        EXPECT_TRUE(src.in_bounds(static_cast<int>(tc.width) - 1,
                                  static_cast<int>(tc.height) - 1));
        EXPECT_FALSE(src.in_bounds(-1, 0));
        EXPECT_FALSE(src.in_bounds(0, -1));
        EXPECT_FALSE(src.in_bounds(static_cast<int>(tc.width), 0));
        EXPECT_FALSE(src.in_bounds(0, static_cast<int>(tc.height)));

        const std::vector<std::uint8_t> encoded = fvp::encode_nvsg(src);
        ASSERT_GT(encoded.size(), fvp::kCompressedStreamHeaderByteCount);

        // Pin exact retail FVP 44-byte hzc1 + NVSG header layout (independent oracle).
        EXPECT_EQ(std::memcmp(encoded.data(), "hzc1", kMagicFourByteLen), 0);
        EXPECT_EQ(read_u32_le(encoded, kHzc1UncompSizeOff),
                  static_cast<std::uint32_t>(expected_bytes));
        EXPECT_EQ(read_u32_le(encoded, kHzc1HeaderLenOff),
                  static_cast<std::uint32_t>(fvp::kNvsgHeaderByteCount));
        EXPECT_EQ(std::memcmp(encoded.data() + kNvsgMagicOff, "NVSG", kMagicFourByteLen), 0);
        EXPECT_EQ(read_u16_le(encoded, kNvsgFormatOff), tc.format);
        EXPECT_EQ(read_u16_le(encoded, kNvsgWidthOff), tc.width);
        EXPECT_EQ(read_u16_le(encoded, kNvsgHeightOff), tc.height);
        EXPECT_EQ(read_u16_le(encoded, kNvsgOffsetXOff), tc.offset_x);
        EXPECT_EQ(read_u16_le(encoded, kNvsgOffsetYOff), tc.offset_y);
        EXPECT_EQ(read_u32_le(encoded, kNvsgFrameCountOff), tc.frame_count);

        const fvp::NvsgImage decoded = fvp::decode_nvsg(encoded);
        EXPECT_EQ(decoded.format, src.format);
        EXPECT_EQ(decoded.width, src.width);
        EXPECT_EQ(decoded.height, src.height);
        EXPECT_EQ(decoded.offset_x, src.offset_x);
        EXPECT_EQ(decoded.offset_y, src.offset_y);
        EXPECT_EQ(decoded.frame_count, src.frame_count);
        EXPECT_EQ(decoded.pixels, src.pixels);
    }
}

TEST(FvpGraph, NvsgDecodeRejectsTruncatedBadMagicUnknownFormatAndCorruptZlib) {
    fvp::NvsgImage valid;
    valid.format = fvp::kNvsgFormatBgra32;
    valid.width = 4u;
    valid.height = 4u;
    valid.pixels.assign(valid.expected_byte_size(), 0x5Au);
    const std::vector<std::uint8_t> good = fvp::encode_nvsg(valid);

    // 1. Truncated below 44-byte header
    EXPECT_THROW((void)fvp::decode_nvsg(std::vector<std::uint8_t>(good.begin(), good.begin() + 43)),
                 std::exception);

    // 2. Bad hzc1 magic
    {
        auto bad = good;
        bad[0] = 'X';
        EXPECT_THROW((void)fvp::decode_nvsg(bad), std::exception);
    }

    // 3. Bad NVSG magic
    {
        auto bad = good;
        bad[kNvsgMagicOff] = 'Z';
        EXPECT_THROW((void)fvp::decode_nvsg(bad), std::exception);
    }

    // 4. Unknown pixel format
    {
        auto bad = good;
        bad[kNvsgFormatOff] = 99u;
        bad[kNvsgFormatOff + 1u] = 0u;
        EXPECT_THROW((void)fvp::decode_nvsg(bad), std::exception);
    }

    // 5. Corrupted zlib payload
    {
        auto bad = good;
        bad[fvp::kCompressedStreamHeaderByteCount] ^= 0xFFu;
        bad.back() ^= 0xAAu;
        EXPECT_THROW((void)fvp::decode_nvsg(bad), std::exception);
    }
}

TEST(FvpGraph, GraphArchiveReadsAndRepacksCp932JapaneseFilenamesPreservingExactTocOrder) {
    const ScopedTempDir tmp_dir("fav_ut_graph_cp932_repack");
    const fs::path src_bin = tmp_dir.path() / "graph_bs.bin";
    const fs::path dst_bin = tmp_dir.path() / "graph_bs_repacked.bin";

    fvp::NvsgImage sprite_img;
    sprite_img.format = fvp::kNvsgFormatBgra32;
    sprite_img.width = 6u;
    sprite_img.height = 4u;
    sprite_img.pixels.assign(sprite_img.expected_byte_size(), 0x44u);
    const std::vector<std::uint8_t> encoded_sprite = fvp::encode_nvsg(sprite_img);

    fvp::NvsgImage ui_img;
    ui_img.format = fvp::kNvsgFormatBgr24;
    ui_img.width = 4u;
    ui_img.height = 4u;
    ui_img.pixels.assign(ui_img.expected_byte_size(), 0x22u);
    const std::vector<std::uint8_t> encoded_ui = fvp::encode_nvsg(ui_img);

    const std::vector<std::uint8_t> raw_kuro_u = {
        0x43u, 0x48u, 0x52u, 0x5Fu, 0x83u, 0x4Eu, 0x83u, 0x8Du, 0x5Fu,
        0x8Au, 0xEEu, 0x5Fu, 0x8Eu, 0x84u, 0x95u, 0x9Eu, 0x83u, 0x6Cu,
        0x83u, 0x52u, 0x55u};  // "CHR_クロ_基_私服ネコU"
    const std::vector<std::uint8_t> raw_nuguu_so = {
        0x90u, 0x40u, 0x83u, 0x5Cu};  // "拭ソ" (0x40 & 0x5C CP932 trail bytes)
    const std::vector<std::uint8_t> raw_opt = {'o', 'p', 't', '_', '0', '1'};
    const std::vector<std::uint8_t> raw_extra = {0x11u, 0x22u, 0x33u, 0x44u};

    write_fvp_archive(src_bin, {
        {raw_kuro_u, encoded_sprite},
        {raw_opt, encoded_ui},
        {raw_nuguu_so, raw_extra},
    });
    const Bytes original_src_bytes = read_file(src_bin.u8string());

    fvp::GraphArchive archive(src_bin.u8string());
    EXPECT_EQ(archive.path(), src_bin.u8string());
    ASSERT_EQ(archive.header().file_count, 3u);
    EXPECT_EQ(archive.header().entries[0].name, "CHR_クロ_基_私服ネコU");
    EXPECT_EQ(archive.header().entries[1].name, "opt_01");
    EXPECT_EQ(archive.header().entries[2].name, "拭ソ");

    EXPECT_TRUE(archive.contains("CHR_クロ_基_私服ネコU"));
    EXPECT_TRUE(archive.contains("拭ソ"));
    EXPECT_FALSE(archive.contains("nonexistent"));
    EXPECT_EQ(archive.find_entry("nonexistent"), nullptr);
    EXPECT_THROW((void)archive.extract_raw("nonexistent"), std::exception);

    const fvp::NvsgImage loaded_sprite = archive.load_image("CHR_クロ_基_私服ネコU");
    EXPECT_EQ(loaded_sprite.width, 6u);
    EXPECT_EQ(loaded_sprite.height, 4u);
    EXPECT_EQ(loaded_sprite.pixels, sprite_img.pixels);

    // Replace middle entry ("opt_01") with a larger payload and repack.
    fvp::NvsgImage replaced_ui = ui_img;
    std::fill(replaced_ui.pixels.begin(), replaced_ui.pixels.end(), 0xCCu);
    const std::vector<std::uint8_t> encoded_replaced_ui = fvp::encode_nvsg(replaced_ui);

    std::unordered_map<std::string, std::vector<std::uint8_t>> repl;
    repl["opt_01"] = encoded_replaced_ui;
    archive.repack_to(dst_bin.u8string(), repl);

    // Source archive must remain byte-for-byte untouched and zero .tmp files left.
    EXPECT_EQ(read_file(src_bin.u8string()), original_src_bytes);
    EXPECT_FALSE(has_tmp_files(tmp_dir.path()));

    const fvp::GraphArchive repacked(dst_bin.u8string());
    ASSERT_EQ(repacked.header().file_count, 3u);
    EXPECT_EQ(repacked.header().raw_name_pool, archive.header().raw_name_pool);
    EXPECT_EQ(repacked.header().entries[0].name, "CHR_クロ_基_私服ネコU");
    EXPECT_EQ(repacked.header().entries[1].name, "opt_01");
    EXPECT_EQ(repacked.header().entries[2].name, "拭ソ");

    // Contiguous offset layout and untouched entries byte-for-byte identical.
    EXPECT_EQ(repacked.header().entries[1].data_offset,
              repacked.header().entries[0].data_offset + repacked.header().entries[0].data_size);
    EXPECT_EQ(repacked.header().entries[2].data_offset,
              repacked.header().entries[1].data_offset + repacked.header().entries[1].data_size);
    EXPECT_EQ(repacked.extract_raw("CHR_クロ_基_私服ネコU"), encoded_sprite);
    EXPECT_EQ(repacked.load_image("opt_01").pixels, replaced_ui.pixels);
    EXPECT_EQ(repacked.extract_raw("拭ソ"), raw_extra);
}

TEST(FvpGraph, ReadArchiveTocRejectsTruncatedAndMalformedHeaders) {
    const ScopedTempDir tmp_dir("fav_ut_graph_corrupt_toc");

    const fs::path trunc_bin = tmp_dir.path() / "trunc.bin";
    write_file(trunc_bin.u8string(), Bytes{0x01u, 0x00u, 0x00u});
    EXPECT_THROW((void)fvp::read_archive_toc(trunc_bin.u8string()), std::exception);

    // 1 entry declaring name_offset (99) past name_pool_size (4)
    const fs::path bad_name_off = tmp_dir.path() / "bad_name_off.bin";
    {
        std::vector<std::uint8_t> raw(fvp::kArchiveHeaderByteCount +
                                      fvp::kTocEntryByteCount + 4u, 0u);
        write_u32_le(raw.data(), 1u);
        write_u32_le(raw.data() + kHeaderSizeOffset, 4u);
        write_u32_le(raw.data() + fvp::kArchiveHeaderByteCount, 99u);
        write_file(bad_name_off.u8string(), raw);
    }
    EXPECT_THROW((void)fvp::read_archive_toc(bad_name_off.u8string()), std::exception);

    // Missing archive file throws cleanly
    EXPECT_THROW((void)fvp::read_archive_toc((tmp_dir.path() / "missing.bin").u8string()),
                 std::exception);
}

TEST(FvpGraph, ImageCanvasProducesExactPixelsForFillCopyBlendClipAndInterpolation) {
    fvp::NvsgImage bgra;
    bgra.format = fvp::kNvsgFormatBgra32;
    bgra.width = 10u;
    bgra.height = 10u;
    bgra.pixels.assign(bgra.expected_byte_size(), 0u);

    ui::ImageCanvas canvas(bgra);
    EXPECT_EQ(canvas.width(), 10);
    EXPECT_EQ(canvas.height(), 10);

    // Fill with out-of-bounds clipping (-1..3 in x, 3..5 in y)
    canvas.fill_rect(ui::Rect{-1, 3, 4, 2}, ui::Color{200, 100, 50, 255});
    const std::uint8_t* p_in = bgra.pixel_ptr(2, 4);
    EXPECT_EQ(p_in[0], 50u);
    EXPECT_EQ(p_in[1], 100u);
    EXPECT_EQ(p_in[2], 200u);
    EXPECT_EQ(p_in[3], 255u);
    EXPECT_EQ(bgra.pixel_ptr(3, 4)[3], 0u);  // outside filled rect stays 0

    // Copy rows 3..4 down by +3 into rows 6..7
    canvas.copy_vertical_offset(ui::Rect{0, 6, 3, 2}, -3);
    const std::uint8_t* p_copied = bgra.pixel_ptr(2, 7);
    EXPECT_EQ(p_copied[0], 50u);
    EXPECT_EQ(p_copied[1], 100u);
    EXPECT_EQ(p_copied[2], 200u);
    EXPECT_EQ(p_copied[3], 255u);

    // Blend with coverage 0 (no-op) vs 255 (opaque overwrite) + out-of-bounds safety
    canvas.blend_pixel(0, 0, ui::Color{255, 128, 64, 255}, 0u);
    EXPECT_EQ(bgra.pixel_ptr(0, 0)[3], 0u);
    canvas.blend_pixel(0, 0, ui::Color{255, 128, 64, 255}, 255u);
    EXPECT_EQ(bgra.pixel_ptr(0, 0)[0], 64u);
    EXPECT_EQ(bgra.pixel_ptr(0, 0)[1], 128u);
    EXPECT_EQ(bgra.pixel_ptr(0, 0)[2], 255u);
    EXPECT_EQ(bgra.pixel_ptr(0, 0)[3], 255u);
    canvas.blend_pixel(-5, 99, ui::Color{255, 255, 255, 255}, 255u);

    // clear_top_rows clears y < 5 and preserves y >= 5
    canvas.clear_top_rows(5);
    EXPECT_EQ(bgra.pixel_ptr(2, 4)[3], 0u);
    EXPECT_EQ(bgra.pixel_ptr(2, 7)[3], 255u);

    // clear_transparent zeroes entire canvas
    canvas.clear_transparent();
    EXPECT_TRUE(std::all_of(bgra.pixels.begin(), bgra.pixels.end(),
                            [](std::uint8_t v) { return v == 0u; }));

    // Horizontal linear interpolation across a 5-pixel span [2..6] between x=1 (B=30)
    // and x=7 (B=90): exact midpoint x=4 has t = 3/6 = 0.5 -> B = 60, G = 70, R = 80.
    fvp::NvsgImage bgr;
    bgr.format = fvp::kNvsgFormatBgr24;
    bgr.width = 10u;
    bgr.height = 4u;
    bgr.pixels.assign(bgr.expected_byte_size(), 0u);
    ui::ImageCanvas bgr_canvas(bgr);
    bgr_canvas.fill_rect(ui::Rect{0, 0, 2, 4}, ui::Color{50, 40, 30, 255});
    bgr_canvas.fill_rect(ui::Rect{7, 0, 3, 4}, ui::Color{110, 100, 90, 255});
    bgr_canvas.interpolate_horizontal(ui::Rect{2, 0, 5, 4});
    const std::uint8_t* mid = bgr.pixel_ptr(4, 2);
    EXPECT_EQ(mid[0], 60u);
    EXPECT_EQ(mid[1], 70u);
    EXPECT_EQ(mid[2], 80u);
}

TEST(FvpGraph, FontRendersInsideBoxPreservesOutsideMarginAndHandlesEmptyText) {
    ui::Font font;
    EXPECT_EQ(font.measure_width("", 15, true), 0);
    const int width_settings = font.measure_width("Settings", 15, true);
    EXPECT_GT(width_settings, 20);
    EXPECT_GT(font.measure_width("Settings Panel", 15, true), width_settings);

    fvp::NvsgImage bgra;
    bgra.format = fvp::kNvsgFormatBgra32;
    bgra.width = 140u;
    bgra.height = 40u;
    bgra.pixels.assign(bgra.expected_byte_size(), 0u);
    ui::ImageCanvas canvas(bgra);

    // Drawing empty text must leave every pixel untouched.
    font.draw_left(canvas, ui::Rect{10, 8, 120, 24}, "",
                   ui::TextStyle{14, true, ui::Color::white(), {25, 15, 10, 200}, 1});
    EXPECT_TRUE(std::all_of(bgra.pixels.begin(), bgra.pixels.end(),
                            [](std::uint8_t v) { return v == 0u; }));

    // Drawing inside [10..130, 8..32] modifies pixels inside the box while leaving
    // the top/bottom/left/right margins completely untouched.
    const ui::Rect box{10, 8, 120, 24};
    font.draw_centered(canvas, box, "Option",
                       ui::TextStyle{14, true, ui::Color::white(), {25, 15, 10, 200}, 1});

    std::size_t inside_lit = 0u;
    std::size_t outside_lit = 0u;
    for (int y = 0; y < static_cast<int>(bgra.height); ++y) {
        for (int x = 0; x < static_cast<int>(bgra.width); ++x) {
            const bool lit = bgra.pixel_ptr(x, y)[3] > 0u;
            const bool inside = (x >= box.x - 2 && x < box.right() + 2 &&
                                 y >= box.y - 2 && y < box.bottom() + 2);
            if (inside && lit) {
                ++inside_lit;
            } else if (!inside && lit) {
                ++outside_lit;
            }
        }
    }
    EXPECT_GT(inside_lit, 20u);
    EXPECT_EQ(outside_lit, 0u);
}
