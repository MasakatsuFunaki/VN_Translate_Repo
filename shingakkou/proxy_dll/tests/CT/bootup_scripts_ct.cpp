// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Component test verifying parity between SHINMENU v1 Bootup.dat XOR-delta
// patching (menu_autopatch) and runtime HXB script translation + jump
// relocation (translator_logic) across all eight system scripts.
#include "menu_autopatch.h"
#include "translator_logic.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

using translator_logic::HxbTranslationResult;
using translator_logic::PopulateSystemTranslations;
using translator_logic::TranslateHxbScript;
using translator_logic::Utf8ToUtf16Le;
using translator_logic::Utf8TranslationMap;
using translator_logic::VerifyBytecodeJumps;

using Bytes = std::vector<std::uint8_t>;

constexpr int kDisableDialogueWordWrap        = 0;
constexpr std::size_t kUtf16CodeUnitBytes     = 2;
constexpr unsigned int kByteShift8            = 8;
constexpr unsigned int kByteShift16           = 16;
constexpr unsigned int kByteShift24           = 24;
constexpr unsigned int kByteMask              = 0xFF;

constexpr std::size_t kBootupIndex00          = 0;
constexpr std::size_t kBootupIndex03          = 3;
constexpr std::size_t kBootupIndex09          = 9;
constexpr std::size_t kBootupIndex10          = 10;
constexpr std::size_t kBootupIndex12          = 12;
constexpr std::size_t kBootupIndex13          = 13;
constexpr std::size_t kBootupIndex14          = 14;
constexpr std::size_t kBootupIndex15          = 15;

constexpr int kExpectedStringsBootup00        = 1;
constexpr int kExpectedStringsBootup03        = 1;
constexpr int kExpectedStringsBootup09        = 1;
constexpr int kExpectedStringsBootup10        = 14;
constexpr int kExpectedStringsBootup12        = 5;
constexpr int kExpectedStringsBootup13        = 5;
constexpr int kExpectedStringsBootup14        = 2;
constexpr int kExpectedStringsBootup15        = 2;

constexpr int kExpectedJumpsBootup00          = 28;
constexpr int kExpectedJumpsBootup03          = 62;
constexpr int kExpectedJumpsBootup09          = 58;
constexpr int kExpectedJumpsBootup10          = 59;
constexpr int kExpectedJumpsBootup12          = 226;
constexpr int kExpectedJumpsBootup13          = 145;
constexpr int kExpectedJumpsBootup14          = 45;
constexpr int kExpectedJumpsBootup15          = 168;

constexpr std::size_t kDdp2HeaderSize         = 32;
constexpr std::size_t kDdp2EntrySize          = 16;
constexpr std::size_t kDdp2UnpackedOff        = 4;
constexpr std::size_t kDdp2PackedOff          = 8;
constexpr std::uint8_t kShsLiteral32Opcode    = 0x1FU;
constexpr std::size_t kWordBytes              = 4;
constexpr std::size_t kByteOffset1            = 1;
constexpr std::size_t kByteOffset2            = 2;
constexpr std::size_t kByteOffset3            = 3;

constexpr std::size_t kHxbMinEncryptedBytes   = 0x11;
constexpr std::size_t kHxbBodyOffset          = 0x10;
constexpr std::size_t kHxbLenHighIdx          = 8;
constexpr std::size_t kHxbLenMidIdx           = 9;
constexpr std::size_t kHxbLenLowIdx           = 10;
constexpr int kHxbKeyShift                    = 5;
constexpr std::uint32_t kHxbKeyXorA           = 0xA5U;
constexpr std::uint32_t kHxbKeyAddB           = 0x6F349U;
constexpr std::uint32_t kHxbKeyXorC           = 0x34A9B129U;
constexpr std::size_t kKeyByteCount           = 4;

constexpr std::uint8_t kShsLiteralLimit       = 32;
constexpr std::uint8_t kShsLiteral1D          = 0x1DU;
constexpr std::uint8_t kShsLiteral1E          = 0x1EU;
constexpr std::int64_t kShsBias1D             = 0x1E;
constexpr std::int64_t kShsBias1E             = 0x11E;
constexpr std::uint8_t kShsHighBit            = 0x80U;
constexpr std::uint8_t kShsModeMask           = 0x60U;
constexpr std::uint8_t kShsMode20             = 0x20U;
constexpr std::uint8_t kShsMode40             = 0x40U;
constexpr std::uint8_t kShsCountMask3         = 3U;
constexpr std::uint8_t kShsOffsetMask7        = 7U;
constexpr std::uint8_t kShsMask1F             = 0x1FU;
constexpr std::uint8_t kShsExtFE              = 0xFEU;
constexpr std::uint8_t kShsExtFF              = 0xFFU;
constexpr std::int64_t kShsBias102            = 0x102;
constexpr std::int64_t kShsBackrefBias4       = 4;
constexpr std::int64_t kShsBackrefMinCount    = 3;
constexpr std::int64_t kShsBackrefMinOffset   = 1;
constexpr std::int64_t kShsOneByteAdvance     = 1;
constexpr std::int64_t kShsTwoByteAdvance     = 2;
constexpr int kShsShift2                      = 2;
constexpr int kShsShift5                      = 5;

std::uint32_t ReadU32Le(const Bytes& b, std::size_t off)
{
    return static_cast<std::uint32_t>(b[off]) |
           (static_cast<std::uint32_t>(b[off + kByteOffset1]) << kByteShift8) |
           (static_cast<std::uint32_t>(b[off + kByteOffset2]) << kByteShift16) |
           (static_cast<std::uint32_t>(b[off + kByteOffset3]) << kByteShift24);
}

std::int64_t DecodeShsLiteralCount(const Bytes& src, std::uint8_t ctl, std::int64_t& si)
{
    if (ctl == kShsLiteral1D) {
        const std::int64_t count = src[static_cast<std::size_t>(si)] + kShsBias1D;
        si += kShsOneByteAdvance;
        return count;
    }
    if (ctl == kShsLiteral1E) {
        const std::int64_t count =
            ((src[static_cast<std::size_t>(si)] << kByteShift8) |
             src[static_cast<std::size_t>(si) + kByteOffset1]) +
            kShsBias1E;
        si += kShsTwoByteAdvance;
        return count;
    }
    if (ctl == kShsLiteral32Opcode) {
        const std::int64_t count =
            (static_cast<std::int64_t>(src[static_cast<std::size_t>(si)]) << kByteShift24) |
            (static_cast<std::int64_t>(src[static_cast<std::size_t>(si) + kByteOffset1]) << kByteShift16) |
            (static_cast<std::int64_t>(src[static_cast<std::size_t>(si) + kByteOffset2]) << kByteShift8) |
            static_cast<std::int64_t>(src[static_cast<std::size_t>(si) + kByteOffset3]);
        si += static_cast<std::int64_t>(kWordBytes);
        return count;
    }
    return ctl + kShsOneByteAdvance;
}

void DecodeShsBackref(const Bytes& src,
                      std::uint8_t ctl,
                      std::int64_t& si,
                      std::int64_t& offset,
                      std::int64_t& count)
{
    if ((ctl & kShsHighBit) != 0) {
        count = (ctl >> kShsShift5) & kShsCountMask3;
        offset = (static_cast<std::int64_t>(ctl & kShsMask1F) << kByteShift8) |
                 src[static_cast<std::size_t>(si)];
        si += kShsOneByteAdvance;
        return;
    }
    if ((ctl & kShsModeMask) == kShsMode20) {
        offset = (ctl >> kShsShift2) & kShsOffsetMask7;
        count = ctl & kShsCountMask3;
        return;
    }
    if ((ctl & kShsModeMask) == kShsMode40) {
        offset = src[static_cast<std::size_t>(si)];
        si += kShsOneByteAdvance;
        count = (ctl & kShsMask1F) + kShsBackrefBias4;
        return;
    }

    offset = src[static_cast<std::size_t>(si)];
    si += kShsOneByteAdvance;
    offset |= static_cast<std::int64_t>(ctl & kShsMask1F) << kByteShift8;
    const std::uint8_t ctl2 = src[static_cast<std::size_t>(si)];
    si += kShsOneByteAdvance;
    if (ctl2 == kShsExtFE) {
        count = ((src[static_cast<std::size_t>(si)] << kByteShift8) |
                 src[static_cast<std::size_t>(si) + kByteOffset1]) +
                kShsBias102;
        si += kShsTwoByteAdvance;
        return;
    }
    if (ctl2 == kShsExtFF) {
        count =
            (static_cast<std::int64_t>(src[static_cast<std::size_t>(si)]) << kByteShift24) |
            (static_cast<std::int64_t>(src[static_cast<std::size_t>(si) + kByteOffset1]) << kByteShift16) |
            (static_cast<std::int64_t>(src[static_cast<std::size_t>(si) + kByteOffset2]) << kByteShift8) |
            static_cast<std::int64_t>(src[static_cast<std::size_t>(si) + kByteOffset3]);
        si += static_cast<std::int64_t>(kWordBytes);
        return;
    }
    count = ctl2 + kShsBackrefBias4;
}

Bytes ShsDecompress(const Bytes& src, std::uint32_t decomp_size)
{
    Bytes output(decomp_size, 0);
    const auto out_size = static_cast<std::int64_t>(decomp_size);
    const auto src_size = static_cast<std::int64_t>(src.size());
    std::int64_t dst = 0;
    std::int64_t si = 0;

    while (dst < out_size && si < src_size) {
        const std::uint8_t ctl = src[static_cast<std::size_t>(si)];
        ++si;

        if (ctl < kShsLiteralLimit) {
            const std::int64_t count =
                std::min(DecodeShsLiteralCount(src, ctl, si), out_size - dst);
            for (std::int64_t i = 0; i < count; ++i) {
                output[static_cast<std::size_t>(dst + i)] =
                    src[static_cast<std::size_t>(si + i)];
            }
            si += count;
            dst += count;
            continue;
        }

        std::int64_t offset = 0;
        std::int64_t count = 0;
        DecodeShsBackref(src, ctl, si, offset, count);

        count += kShsBackrefMinCount;
        offset += kShsBackrefMinOffset;
        count = std::min(count, out_size - dst);
        const std::int64_t src_pos = dst - offset;
        for (std::int64_t i = 0; i < count; ++i) {
            output[static_cast<std::size_t>(dst + i)] =
                output[static_cast<std::size_t>(src_pos + i)];
        }
        dst += count;
    }

    output.resize(static_cast<std::size_t>(dst));
    return output;
}

Bytes DecryptHxb(const Bytes& data)
{
    if (data.size() < kHxbMinEncryptedBytes) {
        return data;
    }
    const std::uint32_t length =
        (static_cast<std::uint32_t>(data[kHxbLenHighIdx]) << kByteShift16) |
        (static_cast<std::uint32_t>(data[kHxbLenMidIdx]) << kByteShift8) |
        static_cast<std::uint32_t>(data[kHxbLenLowIdx]);
    const std::uint32_t key =
        (((length << kHxbKeyShift) ^ kHxbKeyXorA) * (length + kHxbKeyAddB)) ^
        kHxbKeyXorC;
    const std::uint8_t kb[kKeyByteCount] = {
        static_cast<std::uint8_t>(key & kByteMask),
        static_cast<std::uint8_t>((key >> kByteShift8) & kByteMask),
        static_cast<std::uint8_t>((key >> kByteShift16) & kByteMask),
        static_cast<std::uint8_t>((key >> kByteShift24) & kByteMask)};

    Bytes dec = data;
    for (std::size_t i = kHxbBodyOffset; i < dec.size(); ++i) {
        dec[i] ^= kb[i & (kKeyByteCount - 1)];
    }
    return dec;
}

Bytes ExtractDdp2EntryDecompressed(const Bytes& ddp2, std::size_t entry_index)
{
    const std::size_t meta_off = kDdp2HeaderSize + entry_index * kDdp2EntrySize;
    const std::uint32_t offset = ReadU32Le(ddp2, meta_off);
    const std::uint32_t unpacked = ReadU32Le(ddp2, meta_off + kDdp2UnpackedOff);
    const std::uint32_t packed = ReadU32Le(ddp2, meta_off + kDdp2PackedOff);
    const std::uint32_t stored = (packed != 0) ? packed : unpacked;
    const Bytes slice(ddp2.begin() + static_cast<std::ptrdiff_t>(offset),
                      ddp2.begin() + static_cast<std::ptrdiff_t>(offset + stored));
    if (packed != 0) {
        return ShsDecompress(slice, unpacked);
    }
    return slice;
}

Bytes LoadBinaryFile(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return {};
    const std::streamsize size = in.tellg();
    if (size <= 0) return {};
    in.seekg(0, std::ios::beg);
    Bytes buf(static_cast<std::size_t>(size));
    if (!in.read(reinterpret_cast<char*>(buf.data()), size)) return {};
    return buf;
}

bool ContainsUtf16LeSubstring(const std::vector<unsigned char>& haystack,
                              const std::string& utf8Needle)
{
    const std::u16string needle16 = Utf8ToUtf16Le(utf8Needle);
    if (needle16.empty()) return false;
    std::vector<unsigned char> needleBytes;
    needleBytes.reserve(needle16.size() * kUtf16CodeUnitBytes);
    for (const char16_t ch : needle16) {
        const auto v = static_cast<std::uint16_t>(ch);
        needleBytes.push_back(static_cast<unsigned char>(v & kByteMask));
        needleBytes.push_back(
            static_cast<unsigned char>((v >> kByteShift8) & kByteMask));
    }
    if (haystack.size() < needleBytes.size()) return false;
    for (std::size_t i = 0; i + needleBytes.size() <= haystack.size(); i++) {
        bool match = true;
        for (std::size_t k = 0; k < needleBytes.size(); k++) {
            if (haystack[i + k] != needleBytes[k]) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

}  // namespace

TEST(BootupScriptsTranslationCt, TranslatesAllEightBootupScriptsWithValidRelocatedJumps)
{
    struct BootupExpectation {
        std::size_t entry_index;
        const char* label;
        int expected_strings;
        int expected_jumps;
        const char* expected_english_snippet;
    };

    const BootupExpectation kCases[] = {
        {kBootupIndex00, "bootup_00000.hxb", kExpectedStringsBootup00, kExpectedJumpsBootup00,
         "Please insert [Disc 1] of/Shingakkou -Noli me tangere-."},
        {kBootupIndex03, "bootup_00003.hxb", kExpectedStringsBootup03, kExpectedJumpsBootup03,
         "Quick load the latest save?/Are you sure?"},
        {kBootupIndex09, "bootup_00009.hxb", kExpectedStringsBootup09, kExpectedJumpsBootup09,
         "[Choice]"},
        {kBootupIndex10, "bootup_00010.hxb", kExpectedStringsBootup10, kExpectedJumpsBootup10,
         "Return to Previous Choice"},
        {kBootupIndex12, "bootup_00012.hxb", kExpectedStringsBootup12, kExpectedJumpsBootup12,
         "Is this text display speed\\ncomfortable for reading?"},
        {kBootupIndex13, "bootup_00013.hxb", kExpectedStringsBootup13, kExpectedJumpsBootup13,
         "Save data already exists in this slot./Overwrite it?"},
        {kBootupIndex14, "bootup_00014.hxb", kExpectedStringsBootup14, kExpectedJumpsBootup14,
         " already has a saved voice clip./Overwrite it?"},
        {kBootupIndex15, "bootup_00015.hxb", kExpectedStringsBootup15, kExpectedJumpsBootup15,
         " will be deleted./Are you sure?"}
    };

    // Tracked repository artifact: must NEVER silently skip when missing.
    const fs::path patchBinPath = fs::u8path(SHIN_MENU_PATCH_BIN_PATH);
    ASSERT_TRUE(fs::exists(patchBinPath))
        << "Tracked repository menu_patch.bin missing at: " << patchBinPath.u8string();
    const Bytes patchBlob = LoadBinaryFile(patchBinPath);
    ASSERT_FALSE(patchBlob.empty())
        << "Tracked repository menu_patch.bin is empty: " << patchBinPath.u8string();

    const wchar_t* envGameDir = _wgetenv(L"VN_GAME_DIR");
    if (envGameDir == nullptr || envGameDir[0] == L'\0') {
        GTEST_SKIP() << "Optional environment variable VN_GAME_DIR is not set";
    }

    const fs::path liveGameRoot(envGameDir);
    ASSERT_TRUE(fs::exists(liveGameRoot))
        << "Configured VN_GAME_DIR does not exist: " << liveGameRoot.u8string();
    const fs::path sinSysdBakPath = liveGameRoot / "Data" / "sin_sysd.dat.bak";
    const fs::path bootupBakPath = liveGameRoot / "Bootup.dat.bak";

    if (!fs::exists(sinSysdBakPath)) {
        GTEST_SKIP() << "Optional live backup archive missing at: "
                     << sinSysdBakPath.u8string();
    }
    if (!fs::exists(bootupBakPath)) {
        GTEST_SKIP() << "Optional plain-edition Bootup.dat.bak missing at: "
                     << bootupBakPath.u8string()
                     << " (expected on DLsite sin_sysd-only installs)";
    }

    const Bytes origSinSysd = LoadBinaryFile(sinSysdBakPath);
    const Bytes origBootup = LoadBinaryFile(bootupBakPath);
    ASSERT_FALSE(origSinSysd.empty());
    ASSERT_FALSE(origBootup.empty());

    Bytes patchedSinSysd;
    Bytes patchedBootup;
    ASSERT_TRUE(menu_autopatch::ApplyXorMenuPatchInMemory(
        origSinSysd, origBootup, patchBlob, patchedSinSysd, patchedBootup));

    Utf8TranslationMap map;
    PopulateSystemTranslations(map);

    for (const auto& tc : kCases) {
        SCOPED_TRACE(tc.label);
        const Bytes origPlainHxb =
            DecryptHxb(ExtractDdp2EntryDecompressed(origBootup, tc.entry_index));
        const Bytes patchedPlainHxb =
            DecryptHxb(ExtractDdp2EntryDecompressed(patchedBootup, tc.entry_index));
        ASSERT_FALSE(origPlainHxb.empty());
        ASSERT_FALSE(patchedPlainHxb.empty());

        int origJumpCount = 0;
        EXPECT_TRUE(VerifyBytecodeJumps(origPlainHxb.data(), origPlainHxb.size(), origJumpCount));
        EXPECT_EQ(origJumpCount, tc.expected_jumps);

        const HxbTranslationResult res = TranslateHxbScript(
            origPlainHxb.data(), origPlainHxb.size(), map, kDisableDialogueWordWrap);

        EXPECT_EQ(res.strings_replaced, tc.expected_strings);
        EXPECT_EQ(res.bytecode_jumps_relocated, tc.expected_jumps);

        int relocatedJumpCount = 0;
        EXPECT_TRUE(VerifyBytecodeJumps(
            res.data.data(), res.data.size(), relocatedJumpCount));
        EXPECT_EQ(relocatedJumpCount, tc.expected_jumps);
        EXPECT_TRUE(ContainsUtf16LeSubstring(res.data, tc.expected_english_snippet));

        for (const auto& kv : map) {
            EXPECT_FALSE(ContainsUtf16LeSubstring(res.data, kv.first));
        }

        EXPECT_EQ(patchedPlainHxb, res.data);
    }
}

namespace {

void AppendU32Le(Bytes& out, std::uint32_t v)
{
    out.push_back(static_cast<std::uint8_t>(v & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kByteShift8) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kByteShift16) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kByteShift24) & kByteMask));
}

void WriteBe24At(Bytes& buf, std::size_t off, std::size_t val)
{
    buf[off] = static_cast<std::uint8_t>((val >> kByteShift16) & kByteMask);
    buf[off + 1u] = static_cast<std::uint8_t>((val >> kByteShift8) & kByteMask);
    buf[off + 2u] = static_cast<std::uint8_t>(val & kByteMask);
}

std::uint32_t ReadBe24At(const Bytes& buf, std::size_t off)
{
    return (static_cast<std::uint32_t>(buf[off]) << kByteShift16) |
           (static_cast<std::uint32_t>(buf[off + 1u]) << kByteShift8) |
           static_cast<std::uint32_t>(buf[off + 2u]);
}

void AppendConfirmTextStatement(Bytes& code, const std::string& utf8Text)
{
    // Opcode 0x01 (2 fixed expressions):
    //   expr 0: 01 FF
    //   expr 1: 01 80 <UTF-16LE NUL-terminated> FF
    // Forms recognized preByte=0x01 ('01 FF 01 80') confirm/choice marker.
    code.push_back(0x01u);
    code.push_back(0x01u);
    code.push_back(0xFFu);
    code.push_back(0x01u);
    code.push_back(0x80u);
    const std::u16string u16 = Utf8ToUtf16Le(utf8Text);
    for (const char16_t ch : u16) {
        const auto v = static_cast<std::uint16_t>(ch);
        code.push_back(static_cast<std::uint8_t>(v & kByteMask));
        code.push_back(static_cast<std::uint8_t>((v >> kByteShift8) & kByteMask));
    }
    code.push_back(0x00u);
    code.push_back(0x00u);
    code.push_back(0xFFu);
}

Bytes WrapShsLiteral32(const Bytes& raw)
{
    Bytes out;
    out.reserve(5u + raw.size());
    out.push_back(kShsLiteral32Opcode);
    const auto n = static_cast<std::uint32_t>(raw.size());
    out.push_back(static_cast<std::uint8_t>((n >> kByteShift24) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((n >> kByteShift16) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((n >> kByteShift8) & kByteMask));
    out.push_back(static_cast<std::uint8_t>(n & kByteMask));
    out.insert(out.end(), raw.begin(), raw.end());
    return out;
}

Bytes BuildLiteralDdp2Archive(const std::vector<Bytes>& rawEntries)
{
    Bytes out = {'D', 'D', 'P', '2'};
    AppendU32Le(out, static_cast<std::uint32_t>(rawEntries.size()));
    out.resize(kDdp2HeaderSize, 0u);

    std::vector<Bytes> wrapped;
    wrapped.reserve(rawEntries.size());
    for (const Bytes& e : rawEntries) {
        wrapped.push_back(WrapShsLiteral32(e));
    }

    std::uint32_t off =
        static_cast<std::uint32_t>(kDdp2HeaderSize + rawEntries.size() * kDdp2EntrySize);
    for (std::size_t i = 0u; i < rawEntries.size(); ++i) {
        AppendU32Le(out, off);
        AppendU32Le(out, static_cast<std::uint32_t>(rawEntries[i].size()));
        AppendU32Le(out, static_cast<std::uint32_t>(wrapped[i].size()));
        AppendU32Le(out, 0u);
        off += static_cast<std::uint32_t>(wrapped[i].size());
    }
    for (const Bytes& w : wrapped) {
        out.insert(out.end(), w.begin(), w.end());
    }
    return out;
}

std::uint32_t ComputeShinMenuMurmur2(const Bytes& data)
{
    constexpr std::uint32_t kM = 0x5BD1E995u;
    std::uint32_t h = static_cast<std::uint32_t>(data.size());
    std::size_t i = 0u;
    while (i + 4u <= data.size()) {
        std::uint32_t k = ReadU32Le(data, i);
        k *= kM;
        k ^= k >> 24;
        k *= kM;
        h *= kM;
        h ^= k;
        i += 4u;
    }
    const std::size_t rem = data.size() - i;
    if (rem == 3u) h ^= static_cast<std::uint32_t>(data[i + 2u]) << 16;
    if (rem >= 2u) h ^= static_cast<std::uint32_t>(data[i + 1u]) << 8;
    if (rem >= 1u) {
        h ^= static_cast<std::uint32_t>(data[i]);
        h *= kM;
    }
    h ^= h >> 13;
    h *= kM;
    h ^= h >> 15;
    return h;
}

Bytes BuildBootupShinMenuPatch(const Bytes& origSinSysd,
                               std::uint32_t sinTotalEntries,
                               const Bytes& origSinEntry0,
                               const Bytes& replSinEntry0,
                               const Bytes& origBootup,
                               std::uint32_t bootTotalEntries,
                               const Bytes& origBootEntry0,
                               const Bytes& replBootEntry0)
{
    Bytes out = {'S', 'H', 'I', 'N', 'M', 'E', 'N', 'U'};
    AppendU32Le(out, 1u);
    AppendU32Le(out, sinTotalEntries);
    AppendU32Le(out, static_cast<std::uint32_t>(origSinSysd.size()));
    AppendU32Le(out, 1u);
    AppendU32Le(out, bootTotalEntries);
    AppendU32Le(out, static_cast<std::uint32_t>(origBootup.size()));
    AppendU32Le(out, 1u);

    auto emitRecord = [&](std::uint32_t archiveId,
                          std::uint32_t entryIdx,
                          const Bytes& origRaw,
                          const Bytes& replRaw) {
        const Bytes origStored = WrapShsLiteral32(origRaw);
        const std::uint32_t origHash = ComputeShinMenuMurmur2(origStored);
        const std::uint32_t newHash = ComputeShinMenuMurmur2(replRaw);
        AppendU32Le(out, archiveId);
        AppendU32Le(out, entryIdx);
        AppendU32Le(out, origHash);
        AppendU32Le(out, static_cast<std::uint32_t>(replRaw.size()));
        AppendU32Le(out, newHash);
        for (std::size_t k = 0u; k < replRaw.size(); ++k) {
            const auto k32 = static_cast<std::uint32_t>(k);
            const auto hb =
                static_cast<std::uint8_t>((origHash >> ((k32 & 3u) * 8u)) & kByteMask);
            const auto sb = static_cast<std::uint8_t>((k32 * 0x9Eu + 0x37u) & kByteMask);
            const auto mask = static_cast<std::uint8_t>(
                origStored[k % origStored.size()] ^ hb ^ sb);
            out.push_back(static_cast<std::uint8_t>(replRaw[k] ^ mask));
        }
    };

    emitRecord(0u, 0u, origSinEntry0, replSinEntry0);
    emitRecord(1u, 0u, origBootEntry0, replBootEntry0);
    return out;
}

}  // namespace

TEST(BootupScriptsTranslationCt,
     OfflineMultiBranchBootupXorPatchMatchesRuntimeTranslateHxbAndRelocatesAllJumpFamilies)
{
    const std::string kJpQuickLoad = "クイックロードします。/よろしいですか？";
    const std::string kEnQuickLoad = "Quick load the latest save?/Are you sure?";
    const std::string kJpReturnTitle = "タイトル画面に戻ります。/よろしいですか？";
    const std::string kEnReturnTitle =
        "Return to the title screen?/Unsaved progress will be lost.";
    const std::string kJpOverwrite =
        "既にデータが記録されています。/上書きしてもよろしいですか？";
    const std::string kEnOverwrite =
        "Save data already exists in this slot./Overwrite it?";

    // Build a table-less DDWuHXB system script exercising all 5 jump opcode
    // families (0x02 GOSUB, 0x26 JZ, 0x27 JNZ, 0x28 two-way branch, 0x29 JMP)
    // interleaved with three variable-length system strings.
    Bytes origPlainHxb = {
        'D', 'D', 'W', 'u', 'H', 'X', 'B', 0x00u,
        0x00u, 0x00u, 0x00u,  // BE24 total byte length (filled below)
        0x00u,                // line-number flag = 0
        0x00u, 0x01u, 0x00u, 0x00u,
    };

    // stmt0: 0x02 GOSUB (0 fixed exprs + 0x00 varargs end + BE24 target -> stmt3)
    const std::size_t stmt0 = origPlainHxb.size();
    origPlainHxb.insert(origPlainHxb.end(), {0x02u, 0x00u, 0u, 0u, 0u});
    const std::size_t gosubTargetOff = stmt0 + 2u;

    // stmt1: confirm text #1 (+42-byte UTF-16LE growth)
    const std::size_t stmt1 = origPlainHxb.size();
    AppendConfirmTextStatement(origPlainHxb, kJpQuickLoad);

    // stmt2: 0x26 JZ (1 fixed expr '01 FF' + BE24 target -> stmt5)
    const std::size_t stmt2 = origPlainHxb.size();
    origPlainHxb.insert(origPlainHxb.end(), {0x26u, 0x01u, 0xFFu, 0u, 0u, 0u});
    const std::size_t jzTargetOff = stmt2 + 3u;

    // stmt3: confirm text #2 (+74-byte UTF-16LE growth; cumulative +116)
    const std::size_t stmt3 = origPlainHxb.size();
    AppendConfirmTextStatement(origPlainHxb, kJpReturnTitle);

    // stmt4: 0x27 JNZ (1 fixed expr '01 FF' + BE24 target -> stmt7)
    const std::size_t stmt4 = origPlainHxb.size();
    origPlainHxb.insert(origPlainHxb.end(), {0x27u, 0x01u, 0xFFu, 0u, 0u, 0u});
    const std::size_t jnzTargetOff = stmt4 + 3u;

    // stmt5: 0x28 two-way branch (1 fixed expr '01 FF' + backward target stmt1 + forward stmt8)
    const std::size_t stmt5 = origPlainHxb.size();
    origPlainHxb.insert(origPlainHxb.end(), {0x28u, 0x01u, 0xFFu, 0u, 0u, 0u, 0u, 0u, 0u});
    const std::size_t branchBackOff = stmt5 + 3u;
    const std::size_t branchFwdOff = stmt5 + 6u;

    // stmt6: confirm text #3 (+44-byte UTF-16LE growth; cumulative +160)
    AppendConfirmTextStatement(origPlainHxb, kJpOverwrite);

    // stmt7: 0x29 JMP (0 fixed exprs + BE24 target -> stmt8)
    const std::size_t stmt7 = origPlainHxb.size();
    origPlainHxb.insert(origPlainHxb.end(), {0x29u, 0u, 0u, 0u});
    const std::size_t jmpTargetOff = stmt7 + 1u;

    // stmt8: 0x39 NOP (0 fixed exprs; non-0xFF tail keeps FindOffsetTable empty)
    const std::size_t stmt8 = origPlainHxb.size();
    origPlainHxb.push_back(0x39u);

    WriteBe24At(origPlainHxb, kHxbLenHighIdx, origPlainHxb.size());
    WriteBe24At(origPlainHxb, gosubTargetOff, stmt3);
    WriteBe24At(origPlainHxb, jzTargetOff, stmt5);
    WriteBe24At(origPlainHxb, jnzTargetOff, stmt7);
    WriteBe24At(origPlainHxb, branchBackOff, stmt1);
    WriteBe24At(origPlainHxb, branchFwdOff, stmt8);
    WriteBe24At(origPlainHxb, jmpTargetOff, stmt8);

    int origJumpCount = 0;
    ASSERT_TRUE(VerifyBytecodeJumps(origPlainHxb.data(), origPlainHxb.size(), origJumpCount));
    ASSERT_EQ(origJumpCount, 6);

    Utf8TranslationMap systemMap;
    ASSERT_GT(PopulateSystemTranslations(systemMap), 0);

    const HxbTranslationResult translated = TranslateHxbScript(
        origPlainHxb.data(), origPlainHxb.size(), systemMap, kDisableDialogueWordWrap);
    ASSERT_EQ(translated.strings_replaced, 3);
    ASSERT_EQ(translated.bytecode_jumps_relocated, 6);
    ASSERT_EQ(translated.cumulative.size(), 3u);

    const int deltaAfterStr1 = translated.cumulative[0].cum_delta;
    const int deltaAfterStr2 = translated.cumulative[1].cum_delta;
    const int deltaAfterStr3 = translated.cumulative[2].cum_delta;
    EXPECT_EQ(deltaAfterStr1, 42);
    EXPECT_EQ(deltaAfterStr2, 116);
    EXPECT_EQ(deltaAfterStr3, 160);

    int relocatedJumpCount = 0;
    EXPECT_TRUE(VerifyBytecodeJumps(
        translated.data.data(), translated.data.size(), relocatedJumpCount));
    EXPECT_EQ(relocatedJumpCount, 6);

    // Check exact relocated BE24 jump operands across backward & forward targets.
    EXPECT_EQ(ReadBe24At(translated.data, gosubTargetOff),
              static_cast<std::uint32_t>(static_cast<int>(stmt3) + deltaAfterStr1));
    EXPECT_EQ(ReadBe24At(translated.data,
                         static_cast<std::size_t>(static_cast<int>(jzTargetOff) + deltaAfterStr1)),
              static_cast<std::uint32_t>(static_cast<int>(stmt5) + deltaAfterStr2));
    EXPECT_EQ(ReadBe24At(translated.data,
                         static_cast<std::size_t>(static_cast<int>(jnzTargetOff) + deltaAfterStr2)),
              static_cast<std::uint32_t>(static_cast<int>(stmt7) + deltaAfterStr3));
    EXPECT_EQ(ReadBe24At(translated.data,
                         static_cast<std::size_t>(static_cast<int>(branchBackOff) + deltaAfterStr2)),
              static_cast<std::uint32_t>(stmt1));
    EXPECT_EQ(ReadBe24At(translated.data,
                         static_cast<std::size_t>(static_cast<int>(branchFwdOff) + deltaAfterStr2)),
              static_cast<std::uint32_t>(static_cast<int>(stmt8) + deltaAfterStr3));
    EXPECT_EQ(ReadBe24At(translated.data,
                         static_cast<std::size_t>(static_cast<int>(jmpTargetOff) + deltaAfterStr3)),
              static_cast<std::uint32_t>(static_cast<int>(stmt8) + deltaAfterStr3));

    EXPECT_TRUE(ContainsUtf16LeSubstring(translated.data, kEnQuickLoad));
    EXPECT_TRUE(ContainsUtf16LeSubstring(translated.data, kEnReturnTitle));
    EXPECT_TRUE(ContainsUtf16LeSubstring(translated.data, kEnOverwrite));
    EXPECT_FALSE(ContainsUtf16LeSubstring(translated.data, kJpQuickLoad));
    EXPECT_FALSE(ContainsUtf16LeSubstring(translated.data, kJpReturnTitle));
    EXPECT_FALSE(ContainsUtf16LeSubstring(translated.data, kJpOverwrite));

    // Producer <-> Consumer parity: encrypt both pre-patch and post-patch HXB
    // scripts (DecryptHxb is involutive and keys off BE24 length at [8..10]),
    // pack into DDP2 + SHINMENU v1, apply via menu_autopatch::ApplyXorMenuPatchInMemory,
    // decompress + decrypt Bootup entry #0, and verify byte-for-byte parity +
    // zero-mutation runtime replay idempotence.
    const Bytes origEncryptedHxb = DecryptHxb(origPlainHxb);
    const Bytes expectedEncryptedHxb = DecryptHxb(translated.data);
    const Bytes bootInitEntry = {'I', 'N', 'I', 'T', '_', 'B', 'L', 'O', 'C', 'K', 0x00u};
    const Bytes origSinEntry = {'T', 'G', 'A', '_', 'J', 'P', 0x80u, 0xFFu};
    const Bytes replSinEntry = {'T', 'G', 'A', '_', 'E', 'N', 0x80u, 0xFFu};

    const Bytes origSinSysd = BuildLiteralDdp2Archive({origSinEntry});
    const Bytes origBootup = BuildLiteralDdp2Archive({origEncryptedHxb, bootInitEntry});
    const Bytes patchBlob = BuildBootupShinMenuPatch(
        origSinSysd, 1u, origSinEntry, replSinEntry,
        origBootup, 2u, origEncryptedHxb, expectedEncryptedHxb);

    Bytes patchedSinSysd;
    Bytes patchedBootup;
    ASSERT_TRUE(menu_autopatch::ApplyXorMenuPatchInMemory(
        origSinSysd, origBootup, patchBlob, patchedSinSysd, patchedBootup));

    const Bytes extractedPlainHxb =
        DecryptHxb(ExtractDdp2EntryDecompressed(patchedBootup, 0u));
    EXPECT_EQ(extractedPlainHxb, translated.data);
    EXPECT_EQ(ExtractDdp2EntryDecompressed(patchedBootup, 1u), bootInitEntry);

    int extractedJumpCount = 0;
    EXPECT_TRUE(VerifyBytecodeJumps(
        extractedPlainHxb.data(), extractedPlainHxb.size(), extractedJumpCount));
    EXPECT_EQ(extractedJumpCount, 6);

    // When the runtime decrypt_hxb hook later intercepts an already-patched
    // Bootup.dat script, TranslateHxbScript must perform 0 redundant replacements.
    const HxbTranslationResult runtimeReplay = TranslateHxbScript(
        extractedPlainHxb.data(), extractedPlainHxb.size(), systemMap, kDisableDialogueWordWrap);
    EXPECT_EQ(runtimeReplay.strings_replaced, 0);
    EXPECT_EQ(runtimeReplay.data, translated.data);
}
