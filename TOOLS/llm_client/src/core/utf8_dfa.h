// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Private branchless RFC 3629 UTF-8 DFA shared across `vn_llm_core` scanners.
// Never installed or exposed in `include/vn/llm/`.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace vn::llm::detail {

inline constexpr std::uint32_t kUtf8DfaAccept = 0U;
inline constexpr std::uint32_t kUtf8DfaReject = 12U;
inline constexpr std::size_t kUtf8ByteClassCount = 256U;
inline constexpr std::size_t kUtf8TransitionTableSize = 108U;
inline constexpr std::uint32_t kUtf8TrailMask = 0x3FU;
inline constexpr unsigned int kUtf8TrailShift = 6U;
inline constexpr std::uint32_t kUtf8LeadMaskSeed = 0xFFU;

// Bjoern Hoehrmann's branchless 12-class x 9-state UTF-8 DFA (RFC 3629:
// rejects overlongs, lone continuations, UTF-16 surrogates, and > U+10FFFF).
inline constexpr std::array<std::uint8_t, kUtf8ByteClassCount> kUtf8CharClasses = {
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
    9,  9,  9,  9,  9,  9,  9,  9,  9,  9,  9,  9,  9,  9,  9,  9,
    7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,
    7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,  7,
    8,  8,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,
    2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  2,
    10, 3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  4,  3,  3,
    11, 6,  6,  6,  5,  8,  8,  8,  8,  8,  8,  8,  8,  8,  8,  8,
};

inline constexpr std::array<std::uint8_t, kUtf8TransitionTableSize> kUtf8Transitions = {
    0,  12, 24, 36, 60, 96, 84, 12, 12, 12, 48, 72,
    12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
    12, 0,  12, 12, 12, 12, 12, 0,  12, 0,  12, 12,
    12, 24, 12, 12, 12, 12, 12, 24, 12, 24, 12, 12,
    12, 12, 12, 12, 12, 12, 12, 24, 12, 12, 12, 12,
    12, 24, 12, 12, 12, 12, 12, 12, 12, 24, 12, 12,
    12, 12, 12, 12, 12, 12, 12, 36, 12, 36, 12, 12,
    12, 36, 12, 12, 12, 12, 12, 36, 12, 36, 12, 12,
    12, 36, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12,
};

[[nodiscard]] constexpr std::uint32_t utf8_dfa_step(
    std::uint32_t& state,
    char32_t& codepoint,
    unsigned char byte) noexcept {
    const std::uint32_t type = kUtf8CharClasses[byte];
    codepoint = (state != kUtf8DfaAccept)
                    ? static_cast<char32_t>(
                          (byte & kUtf8TrailMask) |
                          (static_cast<std::uint32_t>(codepoint) << kUtf8TrailShift))
                    : static_cast<char32_t>((kUtf8LeadMaskSeed >> type) & byte);
    state = kUtf8Transitions[state + type];
    return state;
}

}  // namespace vn::llm::detail
