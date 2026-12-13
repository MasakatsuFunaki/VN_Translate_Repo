// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// image_probe.h
//
// Pure (OS-independent) readiness check for a mapped PE image. The DLsite
// edition of the game ships an Enigma-protected exe whose code is
// encrypted on disk and only decrypted (and relocated) by the protector
// shortly before it jumps to the original entry point. The proxy must not
// patch anything until the bytes it is about to patch are the real ones,
// so it verifies a set of probes against the live image first:
//
//   * ByteProbe    -- `len` bytes at `rva` must equal `bytes` exactly
//                     (proves the code at a patch site is decrypted and is
//                     the build we know).
//   * PointerProbe -- the little-endian 32-bit value at `rva` must point
//                     into [load_address + lo_rva, load_address + hi_rva)
//                     (proves base relocations have been applied: a value
//                     still holding the preferred-base address, or still
//                     encrypted, falls outside the range).
//
// The caller supplies the image as a plain byte view, so the same code runs
// against the live module in-process and against synthetic buffers in UTs.

#include <cstddef>
#include <cstdint>

namespace patcher_logic {

struct ByteProbe {
    std::uint32_t        rva;
    const unsigned char* bytes;  // must be non-null
    std::size_t          len;    // must be > 0
};

struct PointerProbe {
    std::uint32_t rva;
    std::uint32_t lo_rva;  // inclusive
    std::uint32_t hi_rva;  // exclusive; lo_rva < hi_rva
};

// A mapped image: `size` readable bytes starting at `data`, loaded at
// virtual address `load_address` (the value relocated pointers are
// relative to). In-process, data == (const unsigned char*)load_address.
struct ImageView {
    const unsigned char* data;
    std::size_t          size;
    std::uint32_t        load_address;
};

enum class ProbeStatus {
    kMatch,        // every probe matched
    kOutOfBounds,  // a probe reads past image.size, or is malformed
                   // (null bytes / len == 0 / lo_rva >= hi_rva)
    kMismatch,     // a probe was in bounds but its bytes / pointer differ
};

struct ProbeVerdict {
    ProbeStatus status;
    // When status != kMatch: which probe failed first. Byte probes are
    // checked first, in order, then pointer probes, in order.
    bool        failed_is_pointer;
    std::size_t failed_index;
};

// Checks every byte probe in [0, byte_count), then every pointer probe in
// [0, pointer_count), stopping at the first failure.
//
// Contract (preconditions, rejection semantics, and postconditions):
//   * Never dereferences null pointers or reads outside
//     [image.data, image.data + image.size).
//   * Returns {kOutOfBounds, false, 0} if image.size > 0 && image.data == nullptr,
//     or if byte_count > 0 && byte_probes == nullptr.
//   * For each ByteProbe i in [0, byte_count):
//       - returns {kOutOfBounds, false, i} if bytes == nullptr, len == 0, or
//         [rva, rva + len) overflows or exceeds image.size;
//       - returns {kMismatch, false, i} if image.data[rva .. rva + len) != bytes.
//   * Returns {kOutOfBounds, true, 0} if pointer_count > 0 &&
//     pointer_probes == nullptr (after all byte probes succeed).
//   * For each PointerProbe i in [0, pointer_count):
//       - returns {kOutOfBounds, true, i} if lo_rva >= hi_rva or
//         [rva, rva + 4) overflows or exceeds image.size;
//       - reads the 32-bit little-endian value v at image.data + rva and
//         returns {kMismatch, true, i} if v < image.load_address (preventing
//         unsigned subtraction wraparound into [lo_rva, hi_rva)) or if
//         (v - image.load_address) is outside [lo_rva, hi_rva).
//   * Returns {kMatch, false, 0} iff every supplied probe matched (including
//     when byte_count == 0 && pointer_count == 0 on a valid ImageView).
ProbeVerdict VerifyImageProbes(const ImageView&    image,
                               const ByteProbe*    byte_probes,
                               std::size_t         byte_count,
                               const PointerProbe* pointer_probes,
                               std::size_t         pointer_count) noexcept;

// ── Edition classification (from the PE layout, not from probe results) ──

// One IMAGE_SECTION_HEADER, reduced to what the classifier needs.
struct SectionInfo {
    char          name[8];       // raw, not necessarily NUL-terminated
    std::uint32_t virtual_size;
    std::uint32_t raw_size;      // SizeOfRawData
};

enum class ImageEdition {
    kPlain,      // the unprotected build: SizeOfImage == reference size and
                 // the first section is named ".text"
    kProtected,  // an Enigma-style wrapped build: SizeOfImage larger than the
                 // reference, first section UNNAMED (all 8 name bytes zero)
                 // and stored compressed (raw_size < virtual_size)
    kUnknown,    // anything else (no sections, other layouts)
};

// Classifies a main-module PE layout structurally.
//
// Contract:
//   * Pure and total; never dereferences null. Reads only sections[0] when
//     sections != nullptr && count > 0.
//   * Returns ImageEdition::kUnknown when sections == nullptr || count == 0.
//   * Returns ImageEdition::kPlain iff size_of_image == reference_image_size
//     and all 8 bytes of sections[0].name equal {'.','t','e','x','t',0,0,0}.
//   * Returns ImageEdition::kProtected iff size_of_image > reference_image_size,
//     all 8 bytes of sections[0].name are 0, and
//     sections[0].raw_size < sections[0].virtual_size.
//   * Returns ImageEdition::kUnknown for all other combinations (including
//     raw_size >= virtual_size or size_of_image <= reference_image_size).
ImageEdition ClassifyImageEdition(std::uint32_t      size_of_image,
                                  const SectionInfo* sections,
                                  std::size_t        count,
                                  std::uint32_t      reference_image_size) noexcept;

}  // namespace patcher_logic
