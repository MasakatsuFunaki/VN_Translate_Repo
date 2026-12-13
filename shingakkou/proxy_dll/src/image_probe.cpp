// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "image_probe.h"

#include <cstring>

namespace patcher_logic {

namespace {

// True iff [rva, rva + len) lies inside [0, size). Written so that no
// intermediate sum can wrap.
bool InBounds(std::size_t size, std::uint32_t rva, std::size_t len) noexcept {
    return static_cast<std::size_t>(rva) <= size &&
           len <= size - static_cast<std::size_t>(rva);
}

ProbeVerdict Fail(ProbeStatus status, bool is_pointer, std::size_t index) noexcept {
    return {status, is_pointer, index};
}

}  // namespace

ProbeVerdict VerifyImageProbes(const ImageView&    image,
                               const ByteProbe*    byte_probes,
                               std::size_t         byte_count,
                               const PointerProbe* pointer_probes,
                               std::size_t         pointer_count) noexcept {
    if ((image.size > 0 && image.data == nullptr) ||
        (byte_count > 0 && byte_probes == nullptr)) {
        return Fail(ProbeStatus::kOutOfBounds, false, 0);
    }

    for (std::size_t i = 0; i < byte_count; ++i) {
        const ByteProbe& p = byte_probes[i];
        if (p.bytes == nullptr || p.len == 0 || !InBounds(image.size, p.rva, p.len)) {
            return Fail(ProbeStatus::kOutOfBounds, false, i);
        }
        if (std::memcmp(image.data + p.rva, p.bytes, p.len) != 0) {
            return Fail(ProbeStatus::kMismatch, false, i);
        }
    }

    if (pointer_count > 0 && pointer_probes == nullptr) {
        return Fail(ProbeStatus::kOutOfBounds, true, 0);
    }

    for (std::size_t i = 0; i < pointer_count; ++i) {
        const PointerProbe& p = pointer_probes[i];
        if (p.lo_rva >= p.hi_rva || !InBounds(image.size, p.rva, sizeof(std::uint32_t))) {
            return Fail(ProbeStatus::kOutOfBounds, true, i);
        }
        const unsigned char* b = image.data + p.rva;
        const std::uint32_t value = static_cast<std::uint32_t>(b[0]) |
                                    (static_cast<std::uint32_t>(b[1]) << 8) |
                                    (static_cast<std::uint32_t>(b[2]) << 16) |
                                    (static_cast<std::uint32_t>(b[3]) << 24);
        if (value < image.load_address) {
            return Fail(ProbeStatus::kMismatch, true, i);
        }
        const std::uint32_t offset = value - image.load_address;
        if (offset < p.lo_rva || offset >= p.hi_rva) {
            return Fail(ProbeStatus::kMismatch, true, i);
        }
    }

    return {ProbeStatus::kMatch, false, 0};
}

ImageEdition ClassifyImageEdition(std::uint32_t      size_of_image,
                                  const SectionInfo* sections,
                                  std::size_t        count,
                                  std::uint32_t      reference_image_size) noexcept {
    if (sections == nullptr || count == 0) {
        return ImageEdition::kUnknown;
    }
    const SectionInfo& first = sections[0];
    static const char kText[8] = {'.', 't', 'e', 'x', 't', 0, 0, 0};
    static const char kUnnamed[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    if (size_of_image == reference_image_size &&
        std::memcmp(first.name, kText, sizeof(kText)) == 0) {
        return ImageEdition::kPlain;
    }
    if (size_of_image > reference_image_size &&
        std::memcmp(first.name, kUnnamed, sizeof(kUnnamed)) == 0 &&
        first.raw_size < first.virtual_size) {
        return ImageEdition::kProtected;
    }
    return ImageEdition::kUnknown;
}

}  // namespace patcher_logic
