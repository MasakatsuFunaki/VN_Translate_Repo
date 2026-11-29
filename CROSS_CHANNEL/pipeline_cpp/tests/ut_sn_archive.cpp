// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// LZSS decoder tests.  The format parameters (4096-byte ring pre-filled with
// 0x20, start 0xFEE, 12-bit offset, length + 3) are load-bearing -- an
// off-by-one anywhere shifts every string offset in extracted_text.json.
#include "willplus/sn_archive.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

using crc::Bytes;
using crc::willplus::lzss_decompress;
using crc::willplus::sn_expected_size;

namespace {

Bytes with_header(std::uint32_t expected, const Bytes& stream) {
    Bytes out{static_cast<std::uint8_t>(expected & 0xFF),
              static_cast<std::uint8_t>((expected >> 8) & 0xFF),
              static_cast<std::uint8_t>((expected >> 16) & 0xFF),
              static_cast<std::uint8_t>((expected >> 24) & 0xFF)};
    out.insert(out.end(), stream.begin(), stream.end());
    return out;
}

// Encodes raw payload bytes as flag-0xFF literal groups (8 literals per group).
Bytes encode_all_literals(const Bytes& payload) {
    Bytes out;
    for (std::size_t i = 0; i < payload.size(); i += 8) {
        out.push_back(0xFF);
        for (std::size_t j = i; j < i + 8 && j < payload.size(); ++j) {
            out.push_back(payload[j]);
        }
    }
    return out;
}

}  // namespace

TEST(SnArchive, LzssAllLiteralRoundTripsWithSignBitAndBlockTailSeams) {
    // Empty stream after 4-byte header yields empty output.
    EXPECT_TRUE(lzss_decompress(with_header(0, {})).empty());

    // Block-tail seams around the 8-bit flag group boundary (7, 8, 9 bytes)
    // carrying sign-bit edge bytes (0x00, 0x7F, 0x80, 0xFF).
    const Bytes seam_bytes = {0x00, 0x41, 0x7F, 0x80, 0xFE, 0xFF, 0x20, 0x5A, 0xA0};
    for (const std::size_t len : {std::size_t{7}, std::size_t{8}, std::size_t{9}}) {
        SCOPED_TRACE(len);
        const Bytes slice(seam_bytes.begin(),
                          seam_bytes.begin() + static_cast<std::ptrdiff_t>(len));
        EXPECT_EQ(lzss_decompress(with_header(static_cast<std::uint32_t>(len),
                                              encode_all_literals(slice))),
                  slice);
    }
}

TEST(SnArchive, LzssBackReferenceUsesRingWrapsAndSupportsSelfOverlap) {
    // Flag 0x00 => slot 0 is a back-reference into untouched ring space,
    // which must read back the 0x20 pre-fill.  b2 == 0x00 means length 0 + 3.
    const Bytes fill = lzss_decompress(with_header(0, Bytes{0x00, 0x00, 0x00}));
    EXPECT_EQ(fill, (Bytes{0x20, 0x20, 0x20}));

    // ref_off = b1 | ((b2 & 0xF0) << 4): high nibble supplies bits 8..11.
    // Group 1 writes ABCDEFGH at ring[0xFEE..0xFF5]; group 2's reference
    // (b1 = 0xEE, b2 = 0xF5 -> off 0xFEE, len 5 + 3 = 8) copies it back.
    const Bytes copy_stream{0xFF, 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 0x00, 0xEE, 0xF5};
    const Bytes copied = lzss_decompress(with_header(0, copy_stream));
    EXPECT_EQ(std::string(copied.begin(), copied.end()), "ABCDEFGHABCDEFGH");

    // Distinct-byte ring wraparound across 0xFFF -> 0x000:
    // 21 literals written starting at 0xFEE land at 0xFEE..0xFFF (18 bytes) and
    // wrap to 0x000..0x002 (3 bytes).  A back-reference at off=0xFFE, len=5
    // (b1 = 0xFE, b2 = 0xF2) must read the exact 5 distinct bytes across the seam.
    Bytes wrap_stream;
    wrap_stream.push_back(0xFF);
    for (std::uint8_t b = 0x10; b < 0x18; ++b) {
        wrap_stream.push_back(b);  // 0xFEE..0xFF5
    }
    wrap_stream.push_back(0xFF);
    for (std::uint8_t b = 0x18; b < 0x20; ++b) {
        wrap_stream.push_back(b);  // 0xFF6..0xFFD
    }
    // Group 3: 5 literals (bits 0..4 = 1) + 1 back-ref (bit 5 = 0) => flag 0x1F.
    wrap_stream.insert(wrap_stream.end(),
                       {0x1F, 0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xFE, 0xF2});
    Bytes expected_wrapped;
    for (std::uint8_t b = 0x10; b < 0x20; ++b) {
        expected_wrapped.push_back(b);
    }
    expected_wrapped.insert(expected_wrapped.end(),
                            {0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE0, 0xE1, 0xE2, 0xE3, 0xE4});
    EXPECT_EQ(lzss_decompress(with_header(0, wrap_stream)), expected_wrapped);

    // Overlapping RLE self-copy: write "XY" at 0xFEE..0xFEF, then copy 6 bytes
    // from 0xFEE (b1 = 0xEE, b2 = 0xF3 -> len 3 + 3 = 6) yielding "XYXYXYXY".
    const Bytes rle_stream{0x03, 'X', 'Y', 0xEE, 0xF3};
    const Bytes rle_got = lzss_decompress(with_header(0, rle_stream));
    EXPECT_EQ(std::string(rle_got.begin(), rle_got.end()), "XYXYXYXY");
}

TEST(SnArchive, LzssHandlesTruncatedStreamsAndShortHeaders) {
    // Flag says 8 literals but only 3 bytes follow: returns partial output.
    const Bytes stream{0xFF, 'a', 'b', 'c'};
    EXPECT_EQ(lzss_decompress(with_header(999, stream)), (Bytes{'a', 'b', 'c'}));

    // A 2-byte reference with only 1 byte left bails out cleanly.
    const Bytes stream2{0x01, 'a', 0x00};
    EXPECT_EQ(lzss_decompress(with_header(0, stream2)), (Bytes{'a'}));

    // Buffers shorter than the 4-byte LE32 header are rejected.
    EXPECT_THROW((void)sn_expected_size(Bytes{}), std::runtime_error);
    EXPECT_THROW((void)lzss_decompress(Bytes{0x01, 0x02, 0x03}), std::runtime_error);
}

TEST(SnArchive, HeaderSizeIsLittleEndianAndAdvisoryOnly) {
    // Distinct bytes verify little-endian decoding order (0x04030201).
    EXPECT_EQ(sn_expected_size(Bytes{0x01, 0x02, 0x03, 0x04}), 0x04030201u);

    // Header claims 5,000,000 bytes; output is neither padded nor truncated to it.
    const Bytes payload{'x', 'y', 'z'};
    EXPECT_EQ(lzss_decompress(with_header(5000000, encode_all_literals(payload))), payload);
    EXPECT_EQ(sn_expected_size(with_header(5000000, {})), 5000000u);
}
