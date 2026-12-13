// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// UT for image_probe.h (VerifyImageProbes) and the declarative probe tables
// in engine_layout.h. Expected values are hand-worked from the header
// contracts; no production arithmetic is re-implemented here.

#include "engine_layout.h"
#include "image_probe.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <iterator>
#include <set>
#include <vector>

namespace {

using patcher_logic::ByteProbe;
using patcher_logic::ImageView;
using patcher_logic::PointerProbe;
using patcher_logic::ProbeStatus;
using patcher_logic::ProbeVerdict;
using patcher_logic::VerifyImageProbes;

// 16-byte synthetic image. Bytes 0..3 cover the sign-bit / byte extremes;
// bytes 8..11 hold the little-endian dword 0x00E71234 (a pointer 0x1234
// past a load address of 0x00E70000); bytes 12..15 hold 0x00401234 (the
// same pointer still at the 0x00400000 preferred base, i.e. unrelocated).
const std::vector<unsigned char> kImage = {
    0x00, 0x7F, 0x80, 0xFF, 0x55, 0x8B, 0xEC, 0x51,
    0x34, 0x12, 0xE7, 0x00, 0x34, 0x12, 0x40, 0x00,
};
constexpr std::uint32_t kLoad = 0x00E70000;

ImageView View() { return {kImage.data(), kImage.size(), kLoad}; }

ProbeVerdict One(const ByteProbe& p) { return VerifyImageProbes(View(), &p, 1, nullptr, 0); }
ProbeVerdict One(const PointerProbe& p) { return VerifyImageProbes(View(), nullptr, 0, &p, 1); }

struct ByteCase {
    const char*               label;
    std::uint32_t             rva;
    std::vector<unsigned char> bytes;
    std::size_t               len;   // may differ from bytes.size() to probe len==0
    ProbeStatus               want;
};

TEST(VerifyImageProbes, BytePartitionsAndSeams) {
    const std::vector<ByteCase> cases = {
        {"extremes at rva 0", 0, {0x00, 0x7F, 0x80, 0xFF}, 4, ProbeStatus::kMatch},
        {"last byte differs", 0, {0x00, 0x7F, 0x80, 0xFE}, 4, ProbeStatus::kMismatch},
        {"first byte differs", 4, {0x54, 0x8B, 0xEC, 0x51}, 4, ProbeStatus::kMismatch},
        {"ends exactly at size", 12, {0x34, 0x12, 0x40, 0x00}, 4, ProbeStatus::kMatch},
        {"ends one past size", 13, {0x12, 0x40, 0x00, 0x00}, 4, ProbeStatus::kOutOfBounds},
        {"rva == size", 16, {0x00}, 1, ProbeStatus::kOutOfBounds},
        {"rva+len wraps 32 bits", 0xFFFFFFFFu, {0x00, 0x00}, 2, ProbeStatus::kOutOfBounds},
        {"len == 0 is malformed", 0, {0x00}, 0, ProbeStatus::kOutOfBounds},
    };
    ASSERT_EQ(cases.size(), 8u);
    for (const ByteCase& c : cases) {
        const ByteProbe p{c.rva, c.bytes.data(), c.len};
        const ProbeVerdict v = One(p);
        EXPECT_EQ(v.status, c.want) << c.label;
        if (c.want != ProbeStatus::kMatch) {
            EXPECT_FALSE(v.failed_is_pointer) << c.label;
            EXPECT_EQ(v.failed_index, 0u) << c.label;
        }
    }
    const ByteProbe null_bytes{0, nullptr, 1};
    EXPECT_EQ(One(null_bytes).status, ProbeStatus::kOutOfBounds);
}

struct PointerCase {
    const char*   label;
    PointerProbe  probe;
    ProbeStatus   want;
};

TEST(VerifyImageProbes, PointerRangeSeams) {
    // The dword at rva 8 is 0x00E71234 => offset 0x1234 from kLoad.
    const std::vector<PointerCase> cases = {
        {"exact target (lo inclusive)", {8, 0x1234, 0x1235}, ProbeStatus::kMatch},
        {"last slot of range", {8, 0x1000, 0x1235}, ProbeStatus::kMatch},
        {"equals hi (exclusive)", {8, 0x1000, 0x1234}, ProbeStatus::kMismatch},
        {"one below lo", {8, 0x1235, 0x2000}, ProbeStatus::kMismatch},
        {"unrelocated preferred-base value", {12, 0x1234, 0x1235}, ProbeStatus::kMismatch},
        // dword at rva 0 is 0xFF807F00: far above any in-image offset.
        {"garbage (encrypted) dword", {0, 0x1000, 0x41000}, ProbeStatus::kMismatch},
        {"dword ends exactly at size", {12, 0x0, 0x7FFFFFFF}, ProbeStatus::kMismatch},
        {"dword one past size", {13, 0x0, 0xFFFFFFFF}, ProbeStatus::kOutOfBounds},
        {"empty range lo == hi", {8, 0x1234, 0x1234}, ProbeStatus::kOutOfBounds},
    };
    ASSERT_EQ(cases.size(), 9u);
    for (const PointerCase& c : cases) {
        const ProbeVerdict v = One(c.probe);
        EXPECT_EQ(v.status, c.want) << c.label;
        if (c.want != ProbeStatus::kMatch) {
            EXPECT_TRUE(v.failed_is_pointer) << c.label;
        }
    }
}

TEST(VerifyImageProbes, ValueBelowLoadAddressDoesNotWrapIntoRange) {
    // Load address 0x00E80000 sits just above the stored value 0x00E71234:
    // the value is 0xEDCC bytes BELOW the image, so it must not satisfy an
    // in-image range that 0xEDCC itself would fall into -- nor wrap via
    // unsigned subtraction (0xFFFF1234 < 0xFFFFFFFF) into a wide [0, MAX) range.
    const ImageView high{kImage.data(), kImage.size(), 0x00E80000};
    const PointerProbe in_text{8, 0x1000, 0x41000};
    const ProbeVerdict v1 = VerifyImageProbes(high, nullptr, 0, &in_text, 1);
    EXPECT_EQ(v1.status, ProbeStatus::kMismatch);
    EXPECT_TRUE(v1.failed_is_pointer);
    EXPECT_EQ(v1.failed_index, 0u);

    const PointerProbe max_hi{8, 0x0u, 0xFFFFFFFFu};
    const ProbeVerdict v2 = VerifyImageProbes(high, nullptr, 0, &max_hi, 1);
    EXPECT_EQ(v2.status, ProbeStatus::kMismatch);
    EXPECT_TRUE(v2.failed_is_pointer);
    EXPECT_EQ(v2.failed_index, 0u);

    // Exact 1-below seam: stored value at rva 0 is 0xFF807F00, load_address is +1
    // (0xFF807F01) and +2 (0xFF807F02, which wraps to 0xFFFFFFFE < 0xFFFFFFFF).
    const PointerProbe max_at_zero{0, 0x0u, 0xFFFFFFFFu};
    EXPECT_EQ(
        VerifyImageProbes({kImage.data(), kImage.size(), 0xFF807F01u}, nullptr, 0, &max_at_zero, 1)
            .status,
        ProbeStatus::kMismatch);
    EXPECT_EQ(
        VerifyImageProbes({kImage.data(), kImage.size(), 0xFF807F02u}, nullptr, 0, &max_at_zero, 1)
            .status,
        ProbeStatus::kMismatch);
}

TEST(VerifyImageProbes, ReportsFirstFailureBytesBeforePointers) {
    const unsigned char ok[] = {0x55, 0x8B};
    const unsigned char bad[] = {0x90};
    const ByteProbe bytes_ok_then_bad[] = {{4, ok, 2}, {4, bad, 1}};
    const PointerProbe ptr_ok_then_bad[] = {{8, 0x1234, 0x1235}, {12, 0x1234, 0x1235}};

    const ProbeVerdict byte_first =
        VerifyImageProbes(View(), bytes_ok_then_bad, 2, ptr_ok_then_bad, 2);
    EXPECT_EQ(byte_first.status, ProbeStatus::kMismatch);
    EXPECT_FALSE(byte_first.failed_is_pointer);
    EXPECT_EQ(byte_first.failed_index, 1u);

    const ProbeVerdict ptr_second =
        VerifyImageProbes(View(), bytes_ok_then_bad, 1, ptr_ok_then_bad, 2);
    EXPECT_EQ(ptr_second.status, ProbeStatus::kMismatch);
    EXPECT_TRUE(ptr_second.failed_is_pointer);
    EXPECT_EQ(ptr_second.failed_index, 1u);

    EXPECT_EQ(VerifyImageProbes(View(), bytes_ok_then_bad, 1, ptr_ok_then_bad, 1).status,
              ProbeStatus::kMatch);
}

TEST(VerifyImageProbes, NoProbesMatchesAndEmptyOrNullInputsRejectSafely) {
    EXPECT_EQ(VerifyImageProbes(View(), nullptr, 0, nullptr, 0).status, ProbeStatus::kMatch);

    const ImageView empty{nullptr, 0, kLoad};
    EXPECT_EQ(VerifyImageProbes(empty, nullptr, 0, nullptr, 0).status, ProbeStatus::kMatch);

    const unsigned char b[] = {0x00};
    const ByteProbe bp{0, b, 1};
    const PointerProbe pp{0, 0, 1};
    EXPECT_EQ(VerifyImageProbes(empty, &bp, 1, nullptr, 0).status, ProbeStatus::kOutOfBounds);
    EXPECT_EQ(VerifyImageProbes(empty, nullptr, 0, &pp, 1).status, ProbeStatus::kOutOfBounds);

    // Null image.data with size > 0 must fail cleanly without dereferencing null.
    const ImageView null_nonempty{nullptr, 16u, kLoad};
    const ProbeVerdict bad_img0 = VerifyImageProbes(null_nonempty, nullptr, 0, nullptr, 0);
    EXPECT_EQ(bad_img0.status, ProbeStatus::kOutOfBounds);
    EXPECT_FALSE(bad_img0.failed_is_pointer);
    EXPECT_EQ(bad_img0.failed_index, 0u);
    EXPECT_EQ(VerifyImageProbes(null_nonempty, &bp, 1, nullptr, 0).status,
              ProbeStatus::kOutOfBounds);

    // Null byte_probes with byte_count > 0.
    const ProbeVerdict null_bp = VerifyImageProbes(View(), nullptr, 1u, nullptr, 0u);
    EXPECT_EQ(null_bp.status, ProbeStatus::kOutOfBounds);
    EXPECT_FALSE(null_bp.failed_is_pointer);
    EXPECT_EQ(null_bp.failed_index, 0u);

    // Null pointer_probes with pointer_count > 0 (both standalone and after valid byte probe).
    const ProbeVerdict null_pp = VerifyImageProbes(View(), nullptr, 0u, nullptr, 1u);
    EXPECT_EQ(null_pp.status, ProbeStatus::kOutOfBounds);
    EXPECT_TRUE(null_pp.failed_is_pointer);
    EXPECT_EQ(null_pp.failed_index, 0u);

    const ProbeVerdict null_pp_after_bp = VerifyImageProbes(View(), &bp, 1u, nullptr, 1u);
    EXPECT_EQ(null_pp_after_bp.status, ProbeStatus::kOutOfBounds);
    EXPECT_TRUE(null_pp_after_bp.failed_is_pointer);
    EXPECT_EQ(null_pp_after_bp.failed_index, 0u);
}

// ── ClassifyImageEdition ──────────────────────────────────────────────────
// Calibrated against the two real builds' PE headers: the plain exe
// (SizeOfImage 0x98000, first section ".text" VSz 0x3F5D7 / raw 0x3F600) and
// the DLsite data\ exe (SizeOfImage 0x8FF000, first section unnamed,
// VSz 0x40000 / raw 0x21800).
TEST(ClassifyImageEdition, LayoutPartitions) {
    using patcher_logic::ClassifyImageEdition;
    using patcher_logic::ImageEdition;
    using patcher_logic::SectionInfo;
    constexpr std::uint32_t kRef = 0x98000;
    const SectionInfo text{{'.', 't', 'e', 'x', 't', 0, 0, 0}, 0x3F5D7, 0x3F600};
    const SectionInfo textbss{{'.', 't', 'e', 'x', 't', 'b', 's', 's'}, 0x3F5D7, 0x3F600};
    const SectionInfo unnamed_packed{{0, 0, 0, 0, 0, 0, 0, 0}, 0x40000, 0x21800};
    const SectionInfo unnamed_edge_packed{{0, 0, 0, 0, 0, 0, 0, 0}, 0x40000, 0x3FFFF};
    const SectionInfo unnamed_full{{0, 0, 0, 0, 0, 0, 0, 0}, 0x40000, 0x40000};
    const SectionInfo unnamed_over_raw{{0, 0, 0, 0, 0, 0, 0, 0}, 0x40000, 0x40001};

    struct Case { const char* label; std::uint32_t soi; const SectionInfo* s; std::size_t n;
                  ImageEdition want; };
    const std::vector<Case> cases = {
        {"plain build", kRef, &text, 1, ImageEdition::kPlain},
        {"DLsite Enigma build", 0x8FF000, &unnamed_packed, 1, ImageEdition::kProtected},
        {"protected needs larger image (== ref)", kRef, &unnamed_packed, 1, ImageEdition::kUnknown},
        {"protected needs larger image (ref+1)", kRef + 1, &unnamed_packed, 1,
         ImageEdition::kProtected},
        {"unnamed raw == virtual - 1 seam", kRef + 1, &unnamed_edge_packed, 1,
         ImageEdition::kProtected},
        {"unnamed raw == virtual seam (not packed)", 0x8FF000, &unnamed_full, 1,
         ImageEdition::kUnknown},
        {"unnamed raw > virtual seam", 0x8FF000, &unnamed_over_raw, 1,
         ImageEdition::kUnknown},
        {".text in a larger image", 0x8FF000, &text, 1, ImageEdition::kUnknown},
        {".text in a smaller image", kRef - 1, &text, 1, ImageEdition::kUnknown},
        {"8-char name sharing the .text prefix", kRef, &textbss, 1, ImageEdition::kUnknown},
        {"no sections", kRef, &text, 0, ImageEdition::kUnknown},
        {"null sections", kRef, nullptr, 1, ImageEdition::kUnknown},
    };
    ASSERT_EQ(cases.size(), 12u);
    for (const Case& c : cases) {
        EXPECT_EQ(ClassifyImageEdition(c.soi, c.s, c.n, kRef), c.want) << c.label;
    }
}

// ── engine_layout declarative tables: whole-table invariants ─────────────

TEST(EngineLayoutTables, EveryProbeIsWellFormedInsideTheOriginalImage) {
    using namespace engine_layout;
    ASSERT_EQ(std::size(kReadinessBytes), 5u);
    ASSERT_EQ(std::size(kReadinessPointers), 8u);
    std::set<std::uint32_t> rvas;
    for (const ByteProbe& p : kReadinessBytes) {
        EXPECT_NE(p.bytes, nullptr);
        EXPECT_GT(p.len, 0u);
        EXPECT_GE(p.rva, kTextStart) << std::hex << p.rva;           // code sites
        EXPECT_LE(p.rva + p.len, kTextEnd) << std::hex << p.rva;
        EXPECT_TRUE(rvas.insert(p.rva).second) << "duplicate rva " << std::hex << p.rva;
    }
    for (const PointerProbe& p : kReadinessPointers) {
        EXPECT_LT(p.lo_rva, p.hi_rva);
        EXPECT_LE(p.hi_rva, kOriginalImageSize);
        EXPECT_LE(p.rva + 4u, kOriginalImageSize) << std::hex << p.rva;
        EXPECT_TRUE(rvas.insert(p.rva).second) << "duplicate rva " << std::hex << p.rva;
    }
    // Every jump-hook dispatch entry is probed for relocation.
    for (unsigned char op : kJumpOpcodes) {
        bool probed = false;
        for (const PointerProbe& p : kReadinessPointers) {
            probed = probed || p.rva == DispatchEntryRva(op);
        }
        EXPECT_TRUE(probed) << "opcode 0x" << std::hex << int(op);
    }

    // Every named .text patch-site RVA constant is present in kReadinessBytes
    // with its exact patch/prologue byte width.
    struct PatchSiteExpectation {
        std::uint32_t rva;
        std::size_t   len;
    };
    const PatchSiteExpectation kNamedPatchSites[] = {
        {kRenderAdvanceRva, sizeof(kRenderAdvanceOrig)},
        {kMeasureHalfRva,   sizeof(kMeasureHalfOrig)},
        {kLoopAdvanceRva,   sizeof(kLoopAdvanceOrig)},
        {kDecryptHxbRva,    sizeof(kDecryptHxbProlog)},
        {kWideSprintfRva,   sizeof(kWideSprintfProlog)},
    };
    for (const PatchSiteExpectation& expected_site : kNamedPatchSites) {
        bool found = false;
        for (const ByteProbe& p : kReadinessBytes) {
            if (p.rva == expected_site.rva && p.len == expected_site.len) {
                found = true;
                break;
            }
        }
        EXPECT_TRUE(found) << "missing kReadinessBytes entry for RVA 0x"
                           << std::hex << expected_site.rva;
    }
}

// Builds an image of the original size with every byte probe's bytes in
// place and every pointer probe's dword set to `pointer_base + lo_rva`.
std::vector<unsigned char> BuildImage(std::uint32_t pointer_base) {
    using namespace engine_layout;
    std::vector<unsigned char> img(kOriginalImageSize, 0xCC);
    for (const ByteProbe& p : kReadinessBytes) {
        for (std::size_t k = 0; k < p.len; ++k) img[p.rva + k] = p.bytes[k];
    }
    for (const PointerProbe& p : kReadinessPointers) {
        const std::uint32_t v = pointer_base + p.lo_rva;
        img[p.rva + 0] = static_cast<unsigned char>(v);
        img[p.rva + 1] = static_cast<unsigned char>(v >> 8);
        img[p.rva + 2] = static_cast<unsigned char>(v >> 16);
        img[p.rva + 3] = static_cast<unsigned char>(v >> 24);
    }
    return img;
}

ProbeVerdict CheckLayout(const std::vector<unsigned char>& img, std::uint32_t load) {
    using namespace engine_layout;
    return VerifyImageProbes({img.data(), img.size(), load},
                             kReadinessBytes, std::size(kReadinessBytes),
                             kReadinessPointers, std::size(kReadinessPointers));
}

TEST(EngineLayoutTables, ReadyOnlyOnceDecryptedAndRelocated) {
    constexpr std::uint32_t kAslrLoad = 0x00E70000;   // observed DLsite load address
    constexpr std::uint32_t kPreferred = 0x00400000;

    // Decrypted and relocated to where it is loaded: ready.
    EXPECT_EQ(CheckLayout(BuildImage(kAslrLoad), kAslrLoad).status, ProbeStatus::kMatch);

    // Decrypted but relocations not yet applied: the first pointer probe fails.
    const ProbeVerdict unrelocated = CheckLayout(BuildImage(kPreferred), kAslrLoad);
    EXPECT_EQ(unrelocated.status, ProbeStatus::kMismatch);
    EXPECT_TRUE(unrelocated.failed_is_pointer);
    EXPECT_EQ(unrelocated.failed_index, 0u);

    // Still encrypted at a patch site (observed DLsite bytes at 0x178C before
    // unpacking: C4 A7 23): the first byte probe fails.
    std::vector<unsigned char> packed = BuildImage(kAslrLoad);
    packed[0x178C] = 0xC4; packed[0x178D] = 0xA7; packed[0x178E] = 0x23;
    const ProbeVerdict v = CheckLayout(packed, kAslrLoad);
    EXPECT_EQ(v.status, ProbeStatus::kMismatch);
    EXPECT_FALSE(v.failed_is_pointer);
    EXPECT_EQ(v.failed_index, 0u);

    // Truncated view (e.g. a module smaller than the original build): rejected
    // as out of bounds rather than read past the end.
    std::vector<unsigned char> small = BuildImage(kAslrLoad);
    small.resize(0x2000);
    EXPECT_EQ(CheckLayout(small, kAslrLoad).status, ProbeStatus::kOutOfBounds);
}

}  // namespace
