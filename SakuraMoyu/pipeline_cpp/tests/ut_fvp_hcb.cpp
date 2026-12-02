// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests for the FVP .hcb bytecode walker in fvp/fvp_hcb.h.
#include "common/util.h"
#include "fvp/fvp_hcb.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

using namespace fav;

namespace {

constexpr std::uint32_t kByteMask = 0xFFu;
constexpr unsigned int kOneByteShift = 8u;
constexpr unsigned int kTwoBytesShift = 16u;
constexpr unsigned int kThreeBytesShift = 24u;
constexpr std::size_t kScriptHeaderByteCount = 4u;
constexpr std::size_t kNulTerminatorByteCount = 1u;
constexpr std::uint8_t kNulByte = 0x00u;

constexpr std::uint8_t kFuncHeaderOpcode = 0x01u;  // BB
constexpr std::uint8_t kCallOpcode = 0x02u;        // D
constexpr std::uint8_t kShortArgOpcode = 0x03u;    // W
constexpr std::uint8_t kReturnOpcode = 0x04u;      // no args
constexpr std::uint8_t kPushStringOpcode = 0x0Eu;  // S
constexpr std::uint8_t kFaceGraphicOpcode = 0x10u; // B
constexpr std::uint8_t kUnknownHole0D = 0x0Du;
constexpr std::uint8_t kUnknownHole13 = 0x13u;
constexpr std::uint8_t kUnknownAboveTableOpcode = 0x28u;
constexpr std::uint8_t kUnknownFFOpcode = 0xFFu;

void put_u32(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v & kByteMask));
    b.push_back(static_cast<std::uint8_t>((v >> kOneByteShift) & kByteMask));
    b.push_back(static_cast<std::uint8_t>((v >> kTwoBytesShift) & kByteMask));
    b.push_back(static_cast<std::uint8_t>((v >> kThreeBytesShift) & kByteMask));
}

// 0x0E <LEN> <BYTES> 0x00, where LEN = payload.size() + 1.
void put_string_push(Bytes& b, const Bytes& payload) {
    b.push_back(kPushStringOpcode);
    b.push_back(static_cast<std::uint8_t>(payload.size() + kNulTerminatorByteCount));
    b.insert(b.end(), payload.begin(), payload.end());
    b.push_back(kNulByte);
}

Bytes make_hcb(const Bytes& body, const Bytes& trailing_extra = {}) {
    Bytes out;
    put_u32(out, static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size()));
    out.insert(out.end(), body.begin(), body.end());
    out.insert(out.end(), trailing_extra.begin(), trailing_extra.end());
    return out;
}

}  // namespace

TEST(FvpHcb, WalksAllOperandWidthsSkipsEmbedded0x0EAndStopsAtScriptLen) {
    Bytes body;
    // 0x01 (BB) carrying 0x0E bytes inside operands
    body.push_back(kFuncHeaderOpcode);
    body.push_back(kPushStringOpcode);
    body.push_back(kPushStringOpcode);
    // 0x02 (D) carrying 0x0E bytes inside operand
    body.push_back(kCallOpcode);
    body.insert(body.end(), {kPushStringOpcode, kPushStringOpcode,
                             kPushStringOpcode, kPushStringOpcode});
    // 0x03 (W) carrying 0x0E bytes inside operand
    body.push_back(kShortArgOpcode);
    body.insert(body.end(), {kPushStringOpcode, kPushStringOpcode});
    // 0x10 (B) carrying 0x0E byte inside operand
    body.push_back(kFaceGraphicOpcode);
    body.push_back(kPushStringOpcode);
    // 0x04 (0-arg)
    body.push_back(kReturnOpcode);

    const std::uint32_t off0 =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    // Pinned CP932 bytes for "拭" (0x90 0x40, trail-byte 0x40 seam)
    const Bytes raw_nuguu{0x90u, 0x40u};
    put_string_push(body, raw_nuguu);

    const std::uint32_t off1 =
        static_cast<std::uint32_t>(kScriptHeaderByteCount + body.size());
    const Bytes raw_ascii{'o', 'k'};
    put_string_push(body, raw_ascii);

    // Extra binary tail after script_len containing a fake 0x0E push must be ignored.
    Bytes tail;
    put_string_push(tail, Bytes{'t', 'a', 'i', 'l'});

    const auto items = fvp::extract_strings(make_hcb(body, tail));
    ASSERT_EQ(items.size(), 2u);
    EXPECT_EQ(items[0].offset, off0);
    EXPECT_EQ(items[0].raw, raw_nuguu);
    EXPECT_EQ(items[0].decoded, "拭");
    EXPECT_EQ(items[1].offset, off1);
    EXPECT_EQ(items[1].raw, raw_ascii);
    EXPECT_EQ(items[1].decoded, "ok");
}

TEST(FvpHcb, ExtractsLengthSignBitSeamsEmptyAndInvalidCp932Replacement) {
    constexpr std::size_t kLen127Payload = 126u;  // LEN_BYTE = 0x7F
    constexpr std::size_t kLen128Payload = 127u;  // LEN_BYTE = 0x80 (signed char seam!)
    constexpr std::size_t kLen255Payload = 254u;  // LEN_BYTE = 0xFF (uint8 max!)

    const std::string s127(kLen127Payload, 'a');
    const std::string s128(kLen128Payload, 'b');
    const std::string s255(kLen255Payload, 'c');

    Bytes body;
    put_string_push(body, Bytes{});
    put_string_push(body, Bytes(s127.begin(), s127.end()));
    put_string_push(body, Bytes(s128.begin(), s128.end()));
    put_string_push(body, Bytes(s255.begin(), s255.end()));
    put_string_push(body, Bytes{0x86u, 0x3Au});

    const auto items = fvp::extract_strings(make_hcb(body));
    ASSERT_EQ(items.size(), 5u);
    EXPECT_EQ(items[0].decoded, "");
    EXPECT_TRUE(items[0].raw.empty());
    EXPECT_EQ(items[1].decoded, s127);
    EXPECT_EQ(items[2].decoded, s128);
    EXPECT_EQ(items[3].decoded, s255);
    EXPECT_EQ(items[4].raw, (Bytes{0x86u, 0x3Au}));
    EXPECT_EQ(items[4].decoded, "\uFFFD:");
}

TEST(FvpHcb, ExtractStringsThrowsOnUnknownOpcodesAndMalformedHeaders) {
    struct BadHcbCase {
        const char* name;
        Bytes data;
    };

    const std::vector<BadHcbCase> cases = {
        {"empty_buffer", Bytes{}},
        {"too_small_header", Bytes{0x01u, 0x02u, 0x03u}},
        {"unknown_hole_0x0d", make_hcb(Bytes{kUnknownHole0D})},
        {"unknown_hole_0x13", make_hcb(Bytes{kUnknownHole13})},
        {"unknown_above_table_0x28", make_hcb(Bytes{kUnknownAboveTableOpcode})},
        {"unknown_0xff", make_hcb(Bytes{kUnknownFFOpcode})},
    };

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        EXPECT_THROW((void)fvp::extract_strings(tc.data), std::runtime_error);
    }

    // Empty bytecode body (script_len == 4) is valid and yields 0 strings.
    const auto empty_items = fvp::extract_strings(make_hcb(Bytes{}));
    EXPECT_TRUE(empty_items.empty());
}

TEST(FvpHcb, WalkEventsStopsCleanlyAtUnknownOpcodeAndHandlesBadCp932Payload) {
    Bytes body;
    body.push_back(kFaceGraphicOpcode);
    body.push_back(0x01u);
    put_string_push(body, Bytes{'n', 'a', 'm', 'e'});
    put_string_push(body, Bytes{0x86u, 0x3Au});  // invalid CP932 -> empty optional
    body.push_back(kUnknownFFOpcode);
    put_string_push(body, Bytes{'a', 'f', 't', 'e', 'r'});

    const auto events = fvp::walk_events(make_hcb(body));
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[0].op, kFaceGraphicOpcode);
    EXPECT_FALSE(events[0].payload.has_value());
    EXPECT_EQ(events[1].op, kPushStringOpcode);
    ASSERT_TRUE(events[1].payload.has_value());
    EXPECT_EQ(*events[1].payload, "name");
    EXPECT_EQ(events[2].op, kPushStringOpcode);
    EXPECT_FALSE(events[2].payload.has_value());
}

TEST(FvpHcb, TruncatedTrailingPushStringAndOperandBytesNeverReadPastBufferEnd) {
    // 1. Bare 0x0E at the very last byte of the buffer (no length byte present).
    {
        const Bytes truncated_push = make_hcb(Bytes{kPushStringOpcode});
        const auto items = fvp::extract_strings(truncated_push);
        ASSERT_EQ(items.size(), 1u);
        EXPECT_EQ(items[0].offset, kScriptHeaderByteCount);
        EXPECT_TRUE(items[0].raw.empty());
        EXPECT_EQ(items[0].decoded, "");

        const auto events = fvp::walk_events(truncated_push);
        ASSERT_EQ(events.size(), 1u);
        EXPECT_EQ(events[0].op, kPushStringOpcode);
        ASSERT_TRUE(events[0].payload.has_value());
        EXPECT_EQ(*events[0].payload, "");
    }

    // 2. 0x0E claiming length 10 when only 2 payload bytes exist before EOF.
    {
        const Bytes short_payload = make_hcb(Bytes{kPushStringOpcode, 10u, 'h', 'i'});
        const auto items = fvp::extract_strings(short_payload);
        ASSERT_EQ(items.size(), 1u);
        EXPECT_EQ(items[0].decoded, "hi");

        const auto events = fvp::walk_events(short_payload);
        ASSERT_EQ(events.size(), 1u);
        ASSERT_TRUE(events[0].payload.has_value());
        EXPECT_EQ(*events[0].payload, "hi");
    }

    // 3. Truncated fixed-width operands (0x02 expecting 4-byte D arg at EOF) stop cleanly.
    {
        const Bytes truncated_call = make_hcb(Bytes{kCallOpcode, 0x01u});
        EXPECT_TRUE(fvp::extract_strings(truncated_call).empty());
        ASSERT_EQ(fvp::walk_events(truncated_call).size(), 1u);
    }
}
