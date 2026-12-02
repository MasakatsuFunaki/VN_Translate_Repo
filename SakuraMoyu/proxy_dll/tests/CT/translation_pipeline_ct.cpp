// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Black-box component tests for the FAVORITE proxy runtime facade
// (`favorite_runtime` + `FavoriteTranslateText` + `FavoriteLayoutTextForBox` +
// `FavoriteOnTextPrint`): TSV loading with strict UTF-8->CP932 re-keying,
// runtime lookup/normalization/wrapping, ring-pool bounds, strong reload
// rollback, synthetic PE locale IAT patching, and calibrated 2D GDI pixel
// layout across Dialogue, Backlog, Nameplate, Choices, and NVL surfaces.
#include "translator.h"
#include "translator_logic.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <gtest/gtest.h>

namespace {

namespace fs = std::filesystem;

using favorite_runtime::EnforceHostCodePage;
using favorite_runtime::FavoriteLayoutTextForBox;
using favorite_runtime::FavoriteOnTextPrint;
using favorite_runtime::GetTranslationCounters;
using favorite_runtime::HookedFvpArchiveStrcmpiA;
using favorite_runtime::HookedFvpStrcmpA;
using favorite_runtime::InstallLocaleIatHooks;
using favorite_runtime::kArchiveBsearchCmpCallRva;
using favorite_runtime::kArchiveCacheCmpCallRva;
using favorite_runtime::kLstrcmpAIatRva;
using favorite_runtime::kLstrcmpiAIatRva;
using favorite_runtime::kMinResolvedFunctionAddress;
using favorite_runtime::kSimulateAcpEnvVar;
using favorite_runtime::kSyscallBsearchCmpCallRva;
using favorite_runtime::kTransPoolSlotBytes;
using favorite_runtime::kTransPoolSlotCount;
using favorite_runtime::LoadTranslationsFromPath;
using favorite_runtime::LocaleIatHookResult;
using favorite_runtime::ReleaseRuntimeGdiResources;
using favorite_runtime::ResetTranslatorState;
using favorite_runtime::ResolveEffectiveHostCodePage;
using favorite_runtime::TranslationCounters;
using favorite_runtime::TranslationLoadStats;

using translator_logic::ComputeNaturalEnglishCharSpace;
using translator_logic::FvpLayoutResult;
using translator_logic::FvpTextBoxMetrics;
using translator_logic::FvpTextStyle;
using translator_logic::kCp932FaceMsGothic;
using translator_logic::kCp932WaveDashLead;
using translator_logic::kCp932WaveDashTrail;
using translator_logic::kEnglishStyleTiers;
using translator_logic::kFvpFontIdGlobalDefault;
using translator_logic::kFvpFontIdMsGothic;
using translator_logic::kFvpFontIdMsPGothic;
using translator_logic::kFvpHorizontalWrapGuardPx;
using translator_logic::kFvpModeDisabled;
using translator_logic::kFvpNewlineChar;
using translator_logic::kFvpRubyModeReservedBand;
using translator_logic::kFvpStockBacklogFontSizePx;
using translator_logic::kFvpStockChoiceFontSizePx;
using translator_logic::kFvpStockDialogueFontSizePx;
using translator_logic::kFvpTextObjBufHeightOffset;
using translator_logic::kFvpTextObjBufWidthOffset;
using translator_logic::kFvpTextObjCursorXOffset;
using translator_logic::kFvpTextObjCursorYOffset;
using translator_logic::kFvpTextObjMinReadableBytes;
using translator_logic::kFvpTextObjStyleOffset;
using translator_logic::MakeBacklogBoxMetrics;
using translator_logic::MakeChoiceBoxMetrics;
using translator_logic::MakeDialogueBoxMetrics;
using translator_logic::MakeNameplateBoxMetrics;
using translator_logic::MakeNvlBoxMetrics;

using StrcmpWinApiFn = int(WINAPI*)(LPCSTR, LPCSTR);

constexpr unsigned int kCpJapanese = 932u;
constexpr unsigned int kCpWesternLatin = 1252u;
constexpr unsigned int kCpUtf8 = 65001u;
constexpr std::size_t kSyntheticImageSize = 0x60000u;
constexpr std::size_t kIatPageRva = 0x5D000u;
constexpr std::size_t kPageSizeBytes = 0x1000u;
constexpr std::size_t kTruncatedSmallImageSize = 0x1000u;
constexpr std::size_t kCallSiteOpcodeOffset = 0u;
constexpr std::size_t kCallSiteModRmOffset = 1u;
constexpr std::size_t kCallSiteImm32Offset = 2u;
constexpr BYTE kIndirectCallOpcode = 0xFFu;
constexpr BYTE kIndirectCallModRm = 0x15u;
constexpr BYTE kNopOpcode = 0x90u;
constexpr DWORD kUnresolvedDrmZero = 0u;
constexpr DWORD kUnresolvedDrmLowRva = 0x00004321u;
constexpr DWORD kCorruptTargetDelta = 4u;
constexpr std::size_t kOverlongTranslationBytes = 4500u;
constexpr std::size_t kRingPoolExtraCalls = 8u;

// Pinned CP932 runtime byte vectors (matching Sakura.exe's runtime buffers).
// クロ
constexpr char kKuroCp932[] = "\x83\x4E\x83\x8D";
// "　 　クロ　 "
constexpr char kPaddedKuroCp932[] = "\x81\x40 \x81\x40\x83\x4E\x83\x8D\x81\x40 ";
// 魔法の噂を拭う (0x40 trail bytes 法/拭 + 0x5C trail byte 噂)
constexpr char kPaddedBracketMagicRumorCp932[] =
    "\x81\x40\x81\x75\x96\x82\x96\x40\x82\xCC\x89\x5C\x82\xF0\x90\x40\x82\xA4\x81\x76\x81\x40";
// 「大丈夫。約束する、約束するよ。決してきみを独りにはしない」
constexpr char kPromiseLineCp932[] =
    "\x81\x75\x91\xE5\x8F\xE4\x95\x76\x81\x42\x96\xF1\x91\xA9\x82\xB7\x82\xE9\x81\x41"
    "\x96\xF1\x91\xA9\x82\xB7\x82\xE9\x82\xE6\x81\x42\x8C\x88\x82\xB5\x82\xC4\x82\xAB"
    "\x82\xDD\x82\xF0\x93\xC6\x82\xE8\x82\xC9\x82\xCD\x82\xB5\x82\xC8\x82\xA2\x81\x76";
// 表と能 (0x5C trail bytes 表/能)
constexpr char kTableAbilityCp932[] = "\x95\x5C\x82\xC6\x94\x5C";
// 長文
constexpr char kLongTextKeyCp932[] = "\x92\xB7\x95\xB6";
// Asset path: graph_bs/CHR_クロ_基_私服ネコU
constexpr char kKuroAssetPathCp932[] =
    "graph_bs/\x43\x48\x52\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x8E\x84\x95\x9E\x83\x6C\x83\x52\x55";

// Pinned CP932 archive TOC entries in strict ja-JP ascending order.
constexpr char kTocKuroCasualUpper[] =
    "\x43\x48\x52\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x8E\x84\x95\x9E\x83\x6C\x83\x52\x55";
constexpr char kTocKuroCasualLower[] =
    "\x63\x68\x72\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x8E\x84\x95\x9E\x83\x6C\x83\x52\x75";
constexpr char kTocKuroUniform[] =
    "\x43\x48\x52\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x90\xA7\x95\x9E\x5F\x83\x6C\x83\x52"
    "\x5F\x95\x5C\x8F\xEE";
constexpr char kTocHioriMagical[] =
    "\x43\x48\x52\x5F\x95\x50\x90\x44\x5F\x8A\xEE\x5F\x96\x82\x96\x40\x8F\xAD\x8F\x97\x55"
    "\x5F\x95\x5C\x8F\xEE";
constexpr char kTocHioriShrine[] =
    "\x43\x48\x52\x5F\x95\x50\x90\x44\x5F\x8A\xEE\x5F\x9B\xDE\x8F\x97";

DWORD ResolveOriginalKernel32CmpAddr(const char* proc_name) noexcept {
    const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (k32 == nullptr) {
        return 0u;
    }
    return static_cast<DWORD>(
        reinterpret_cast<std::uintptr_t>(GetProcAddress(k32, proc_name)));
}

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() /
                fs::u8path(std::string(prefix) + "_" + std::to_string(stamp));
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

class ScopedVirtualImage {
public:
    explicit ScopedVirtualImage(std::size_t size)
        : base_(static_cast<BYTE*>(
              VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))),
          size_(size) {}

    ScopedVirtualImage(const ScopedVirtualImage&) = delete;
    ScopedVirtualImage& operator=(const ScopedVirtualImage&) = delete;

    ~ScopedVirtualImage() {
        if (base_ != nullptr) {
            VirtualFree(base_, 0u, MEM_RELEASE);
        }
    }

    BYTE* base() const noexcept { return base_; }
    std::size_t size() const noexcept { return size_; }

private:
    BYTE* base_ = nullptr;
    std::size_t size_ = 0u;
};

bool WriteFileBytes(const fs::path& file_path, std::string_view bytes) {
    std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

std::string ReadFileBytes(const fs::path& file_path) {
    std::ifstream in(file_path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

void WriteIndirectCallSite(BYTE* base, DWORD call_rva, DWORD iat_rva) {
    BYTE* const site = base + call_rva;
    site[kCallSiteOpcodeOffset] = kIndirectCallOpcode;
    site[kCallSiteModRmOffset] = kIndirectCallModRm;
    const DWORD target_va =
        static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(base) + iat_rva);
    std::memcpy(site + kCallSiteImm32Offset, &target_va, sizeof(target_va));
}

void WriteIatSlot(BYTE* base, DWORD iat_rva, DWORD value) {
    std::memcpy(base + iat_rva, &value, sizeof(value));
}

DWORD ReadIatSlot(const BYTE* base, DWORD iat_rva) {
    DWORD value = 0u;
    std::memcpy(&value, base + iat_rva, sizeof(value));
    return value;
}

void PopulateValidSyntheticImage(BYTE* base) {
    WriteIndirectCallSite(base, kArchiveCacheCmpCallRva, kLstrcmpiAIatRva);
    WriteIndirectCallSite(base, kArchiveBsearchCmpCallRva, kLstrcmpiAIatRva);
    WriteIndirectCallSite(base, kSyscallBsearchCmpCallRva, kLstrcmpAIatRva);

    // Populate with real KERNEL32!lstrcmpiA / lstrcmpA addresses (always >= 0x00100000
    // regardless of x86 ASLR placement of the test executable).
    WriteIatSlot(base, kLstrcmpiAIatRva, ResolveOriginalKernel32CmpAddr("lstrcmpiA"));
    WriteIatSlot(base, kLstrcmpAIatRva, ResolveOriginalKernel32CmpAddr("lstrcmpA"));
}

// Mirrors FUN_00441F60's archive TOC binary search using the patched IAT function.
int BinarySearchToc(const char* const* entries,
                    int count,
                    const char* needle,
                    StrcmpWinApiFn cmp_fn) {
    int lo = 0;
    int hi = count - 1;
    while (lo <= hi) {
        const int mid = lo + (hi - lo) / 2;
        const int cmp = cmp_fn(entries[mid], needle);
        if (cmp == 0) {
            return mid;
        }
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

class RuntimeFacadeCt : public ::testing::Test {
protected:
    void SetUp() override { ResetTranslatorState(); }
    void TearDown() override {
        ResetTranslatorState();
        ReleaseRuntimeGdiResources();
    }
};

constexpr std::size_t kSyntheticTextObjBytes = 0x600u;
static_assert(kSyntheticTextObjBytes >= kFvpTextObjMinReadableBytes,
              "Synthetic TextObj buffer must cover all verified FVP offsets");
constexpr std::uint8_t kTextObjSentinelByte = 0xA5u;
constexpr std::uint8_t kPrimaryEnglishFontSize = kEnglishStyleTiers[0].font_size;
constexpr std::int16_t kNameplateRelaxedCharSpace = -4;
constexpr std::uint8_t kCp932Lead1Min = 0x81u;
constexpr std::uint8_t kCp932Lead1Max = 0x9Fu;
constexpr std::uint8_t kCp932Lead2Min = 0xE0u;
constexpr std::uint8_t kCp932Lead2Max = 0xFCu;

// Pinned upper-tail realistic SakuraMoyu lines (always verified offline on CI).
constexpr std::string_view kScreenshotRow425JpUtf8 =
    "まるで長いながい間引きこもっていて、久しぶりに人と会話をするのだというふうに、"
    "舌先が暖まるまでは言葉を所々詰まらせたりもする。";
constexpr std::string_view kScreenshotRow425En =
    "Just like someone speaking to another person for the first time after shutting "
    "themselves away for a long, long while, she sometimes stumbles over her words "
    "here and there until her tongue warms up.";
static_assert(kScreenshotRow425En.size() == 198u);

constexpr std::string_view kWorstCase292JpUtf8 = "最長日本語テキスト二百九十二文字検証用";
constexpr std::string_view kWorstCase292En =
    "Even if the night wind scatters every last blossom from the hill before dawn, "
    "I will keep walking down this lantern-lit street with you until the morning sun "
    "finally rises over the quiet rooftops, remembering every single promise that we "
    "whispered beneath those pale silver moonbeams tonight.";
static_assert(kWorstCase292En.size() == 292u);

constexpr std::string_view kProjectedWorstCase346JpUtf8 =
    "全編予測最長日本語テキスト三百四十六文字検証用";
constexpr std::string_view kProjectedWorstCase346En =
    "Even if the night wind scatters every last blossom from the hill before dawn, "
    "I will keep walking down this lantern-lit street with you until the morning sun "
    "finally rises over the quiet rooftops, remembering every single promise that we "
    "whispered beneath those pale silver moonbeams tonight, "
    "holding fast to the warmth of your hand until spring.";
static_assert(kProjectedWorstCase346En.size() == 346u);

constexpr std::string_view kTildeControlJpUtf8 = "えっ、それで完璧って言うの？";
constexpr std::string_view kTildeControlEn =
    "Ehh~? You call that perfect? Let's test <brackets>, [ruby], and {wait} too~!";

constexpr std::string_view kShortChoiceJpUtf8 = "屋上へ行く";
constexpr std::string_view kShortChoiceEn = "Go to the rooftop";

constexpr std::string_view kLongChoiceJpUtf8 = "夜明けまで桜の木の下で静かに待ち続ける";
constexpr std::string_view kLongChoiceEn =
    "Wait quietly beneath the cherry tree on the hill until the morning bell rings across town";

constexpr std::string_view kUntranslatedJpUtf8 = "未翻訳の日本語セリフ";

bool IsCp932LeadByte(unsigned char byte) noexcept {
    return (byte >= kCp932Lead1Min && byte <= kCp932Lead1Max) ||
           (byte >= kCp932Lead2Min && byte <= kCp932Lead2Max);
}

bool EncodeUtf8ToCp932ForHostSim(std::string_view utf8, std::string& out_cp932) {
    out_cp932.clear();
    if (utf8.empty()) {
        return true;
    }
    const int wide_len = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wide_len <= 0) {
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(wide_len), L'\0');
    if (MultiByteToWideChar(CP_UTF8,
                            MB_ERR_INVALID_CHARS,
                            utf8.data(),
                            static_cast<int>(utf8.size()),
                            wide.data(),
                            wide_len) != wide_len) {
        return false;
    }
    BOOL used_default = FALSE;
    const int mb_len = WideCharToMultiByte(
        kCpJapanese, WC_NO_BEST_FIT_CHARS, wide.data(), wide_len, nullptr, 0, nullptr, &used_default);
    if (mb_len <= 0 || used_default != FALSE) {
        return false;
    }
    out_cp932.assign(static_cast<std::size_t>(mb_len), '\0');
    used_default = FALSE;
    if (WideCharToMultiByte(kCpJapanese,
                            WC_NO_BEST_FIT_CHARS,
                            wide.data(),
                            wide_len,
                            out_cp932.data(),
                            mb_len,
                            nullptr,
                            &used_default) != mb_len ||
        used_default != FALSE) {
        out_cp932.clear();
        return false;
    }
    return true;
}

std::string EscapeTildesToCp932WaveDash(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        if (ch == kFvpNewlineChar) {
            out.push_back(static_cast<char>(kCp932WaveDashLead));
            out.push_back(static_cast<char>(kCp932WaveDashTrail));
            continue;
        }
        out.push_back(ch);
    }
    return out;
}

std::string StripSpacesAndWrapTildesCp932Aware(std::string_view cp932) {
    std::string out;
    out.reserve(cp932.size());
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto byte = static_cast<unsigned char>(cp932[i]);
        if (IsCp932LeadByte(byte) && i + 1u < cp932.size()) {
            out.push_back(cp932[i]);
            out.push_back(cp932[i + 1u]);
            ++i;
            continue;
        }
        if (cp932[i] != ' ' && cp932[i] != kFvpNewlineChar) {
            out.push_back(cp932[i]);
        }
    }
    return out;
}

int CountNewlineTildesCp932Aware(std::string_view cp932) noexcept {
    int count = 0;
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto byte = static_cast<unsigned char>(cp932[i]);
        if (IsCp932LeadByte(byte) && i + 1u < cp932.size()) {
            ++i;
            continue;
        }
        if (cp932[i] == kFvpNewlineChar) {
            ++count;
        }
    }
    return count;
}

int CountWaveDashesCp932Aware(std::string_view cp932) noexcept {
    int count = 0;
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto byte = static_cast<unsigned char>(cp932[i]);
        if (IsCp932LeadByte(byte) && i + 1u < cp932.size()) {
            const auto trail = static_cast<unsigned char>(cp932[i + 1u]);
            if (byte == kCp932WaveDashLead && trail == kCp932WaveDashTrail) {
                ++count;
            }
            ++i;
        }
    }
    return count;
}

std::array<std::uint8_t, kSyntheticTextObjBytes> BuildSyntheticTextObj(
    const FvpTextBoxMetrics& box) {
    std::array<std::uint8_t, kSyntheticTextObjBytes> buf{};
    buf.fill(kTextObjSentinelByte);

    std::memcpy(buf.data() + kFvpTextObjStyleOffset, &box.style, sizeof(box.style));
    const auto bw = static_cast<std::int16_t>(box.buf_width);
    const auto bh = static_cast<std::int16_t>(box.buf_height);
    const auto cx = static_cast<std::int16_t>(box.cursor_x);
    const auto cy = static_cast<std::int16_t>(box.cursor_y);
    std::memcpy(buf.data() + kFvpTextObjBufWidthOffset, &bw, sizeof(bw));
    std::memcpy(buf.data() + kFvpTextObjBufHeightOffset, &bh, sizeof(bh));
    std::memcpy(buf.data() + kFvpTextObjCursorXOffset, &cx, sizeof(cx));
    std::memcpy(buf.data() + kFvpTextObjCursorYOffset, &cy, sizeof(cy));
    return buf;
}

struct SpyTextPrintCapture {
    int call_count = 0;
    void* received_text_obj = nullptr;
    const char* received_src_ptr = nullptr;
    std::string received_src_text;
    FvpTextStyle live_style_inside_orig{};
};

SpyTextPrintCapture* g_active_spy_capture = nullptr;

class ScopedSpyCapture {
public:
    explicit ScopedSpyCapture(SpyTextPrintCapture& capture) noexcept {
        g_active_spy_capture = &capture;
    }
    ScopedSpyCapture(const ScopedSpyCapture&) = delete;
    ScopedSpyCapture& operator=(const ScopedSpyCapture&) = delete;
    ~ScopedSpyCapture() { g_active_spy_capture = nullptr; }
};

void __fastcall SpyOriginalTextPrint(void* text_obj, void* /*unused_edx*/, const char* src) {
    if (g_active_spy_capture == nullptr) {
        return;
    }
    ++g_active_spy_capture->call_count;
    g_active_spy_capture->received_text_obj = text_obj;
    g_active_spy_capture->received_src_ptr = src;
    g_active_spy_capture->received_src_text = (src != nullptr) ? std::string(src) : std::string();
    if (text_obj != nullptr) {
        const auto* bytes = static_cast<const std::uint8_t*>(text_obj);
        std::memcpy(&g_active_spy_capture->live_style_inside_orig,
                    bytes + kFvpTextObjStyleOffset,
                    sizeof(FvpTextStyle));
    }
}

void __fastcall ThrowingOriginalTextPrint(void* text_obj, void* unused_edx, const char* src) {
    SpyOriginalTextPrint(text_obj, unused_edx, src);
    throw std::runtime_error("simulated orig_fn failure");
}

std::string BuildUpperTailTsvPayload() {
    std::string tsv = "\xEF\xBB\xBF";
    tsv += std::string(kScreenshotRow425JpUtf8) + "\t" + std::string(kScreenshotRow425En) + "\r\n";
    tsv += std::string(kWorstCase292JpUtf8) + "\t" + std::string(kWorstCase292En) + "\r\n";
    tsv += std::string(kProjectedWorstCase346JpUtf8) + "\t" +
           std::string(kProjectedWorstCase346En) + "\r\n";
    tsv += std::string(kTildeControlJpUtf8) + "\t" + std::string(kTildeControlEn) + "\r\n";
    tsv += "クロ\tKuro\r\n";
    tsv += std::string(kShortChoiceJpUtf8) + "\t" + std::string(kShortChoiceEn) + "\r\n";
    tsv += std::string(kLongChoiceJpUtf8) + "\t" + std::string(kLongChoiceEn) + "\r\n";
    return tsv;
}

}  // namespace

TEST_F(RuntimeFacadeCt, LoadsTsvStrictlyTranslatesAndWrapsWhileLeavingAssetsUntouched) {
    const ScopedTempDir sandbox("fav_ct_runtime_facade");
    const fs::path tsv_path = sandbox.path() / "translation_table.tsv";

    const std::string tsv_payload =
        "\xEF\xBB\xBF"
        "クロ\tKuro\r\n"
        "魔法の噂を拭う\t\"Wipe away the magic rumor.\"\r\n"
        "「大丈夫。約束する、約束するよ。決してきみを独りにはしない」\t"
        "It's okay. I promise, I promise. I won't ever let you be alone.\r\n"
        "表と能\tSurface and ability\n"
        "caf\xC3\xA9\tBestFitRejected\r\n"
        "\xF0\x9F\x8C\xB8桜\tEmojiRejected\r\n"
        "\xFF\xFEinvalid\tInvalidUtf8Rejected\r\n"
        "malformed_without_tab\r\n"
        "\r\n";

    ASSERT_TRUE(WriteFileBytes(tsv_path, tsv_payload));

    TranslationLoadStats stats{};
    ASSERT_TRUE(LoadTranslationsFromPath(tsv_path.c_str(), &stats));
    EXPECT_EQ(stats.parsed_rows, 7);
    EXPECT_EQ(stats.dropped_rows, 3);
    EXPECT_EQ(stats.unique_cp932_keys, 4u);
    EXPECT_EQ(ReadFileBytes(tsv_path), tsv_payload);

    // 1. Exact spoken line triggers 58-column space-padded word wrap.
    const char* const wrapped = FavoriteTranslateText(kPromiseLineCp932);
    ASSERT_NE(wrapped, nullptr);
    EXPECT_NE(wrapped, kPromiseLineCp932);
    EXPECT_STREQ(wrapped,
                 "It's okay. I promise, I promise. I won't ever let you be  alone.");

    // 2. Padded FVP nameplate resolves via CP932 key normalization.
    const char* const kuro = FavoriteTranslateText(kPaddedKuroCp932);
    ASSERT_NE(kuro, nullptr);
    EXPECT_STREQ(kuro, "Kuro");

    // 3. Bracketed dialogue with 0x40 and 0x5C trail-byte kanji resolves via normalization.
    const char* const magic = FavoriteTranslateText(kPaddedBracketMagicRumorCp932);
    ASSERT_NE(magic, nullptr);
    EXPECT_STREQ(magic, "\"Wipe away the magic rumor.\"");

    // 4. Exact match containing 0x5C trail-byte kanji (表, 能).
    const char* const table_ability = FavoriteTranslateText(kTableAbilityCp932);
    ASSERT_NE(table_ability, nullptr);
    EXPECT_STREQ(table_ability, "Surface and ability");

    // 5. Non-dialogue asset path passes through byte-for-byte untouched.
    const std::string asset_copy(kKuroAssetPathCp932);
    const char* const asset_out = FavoriteTranslateText(asset_copy.c_str());
    EXPECT_EQ(asset_out, asset_copy.c_str());
    EXPECT_EQ(std::string(asset_out), std::string(kKuroAssetPathCp932));

    // 6. Null and empty inputs pass through safely.
    EXPECT_EQ(FavoriteTranslateText(nullptr), nullptr);
    const char empty_buf[] = "";
    EXPECT_EQ(FavoriteTranslateText(empty_buf), empty_buf);

    const TranslationCounters counters = GetTranslationCounters();
    EXPECT_EQ(counters.hook_hits, 5);
    EXPECT_EQ(counters.translation_hits, 4);
    EXPECT_EQ(counters.exact_hits, 2);
    EXPECT_EQ(counters.norm_hits, 2);
    EXPECT_EQ(counters.miss_hits, 1);

    // 7. Idempotent reload preserves identical stats and translation behavior.
    TranslationLoadStats reload_stats{};
    ASSERT_TRUE(LoadTranslationsFromPath(tsv_path.c_str(), &reload_stats));
    EXPECT_EQ(reload_stats.parsed_rows, stats.parsed_rows);
    EXPECT_EQ(reload_stats.dropped_rows, stats.dropped_rows);
    EXPECT_EQ(reload_stats.unique_cp932_keys, stats.unique_cp932_keys);
    EXPECT_STREQ(FavoriteTranslateText(kPaddedKuroCp932), "Kuro");
}

TEST_F(RuntimeFacadeCt, FailedReloadPreservesCatalogAndRingPoolHandlesWrapAndTruncation) {
    const ScopedTempDir sandbox("fav_ct_rollback_pool");
    const fs::path valid_tsv = sandbox.path() / "valid.tsv";
    const fs::path empty_tsv = sandbox.path() / "empty.tsv";
    const fs::path unmappable_tsv = sandbox.path() / "unmappable.tsv";
    const fs::path missing_tsv = sandbox.path() / "missing.tsv";

    const std::string overlong_en(kOverlongTranslationBytes, 'X');
    const std::string valid_payload =
        "クロ\tKuro\n"
        "長文\t" + overlong_en + "\n";

    ASSERT_TRUE(WriteFileBytes(valid_tsv, valid_payload));
    ASSERT_TRUE(WriteFileBytes(empty_tsv, ""));
    ASSERT_TRUE(WriteFileBytes(unmappable_tsv, "caf\xC3\xA9\tCafe\n\xF0\x9F\x8C\xB8\tBlossom\n"));

    TranslationLoadStats initial_stats{};
    ASSERT_TRUE(LoadTranslationsFromPath(valid_tsv.c_str(), &initial_stats));
    EXPECT_EQ(initial_stats.unique_cp932_keys, 2u);
    ASSERT_STREQ(FavoriteTranslateText(kKuroCp932), "Kuro");

    // Failed reloads must return false and leave the active catalog intact.
    EXPECT_FALSE(LoadTranslationsFromPath(nullptr));
    EXPECT_FALSE(LoadTranslationsFromPath(L""));
    EXPECT_FALSE(LoadTranslationsFromPath(missing_tsv.c_str()));
    EXPECT_FALSE(LoadTranslationsFromPath(empty_tsv.c_str()));

    TranslationLoadStats bad_stats{};
    EXPECT_FALSE(LoadTranslationsFromPath(unmappable_tsv.c_str(), &bad_stats));
    EXPECT_EQ(bad_stats.parsed_rows, 2);
    EXPECT_EQ(bad_stats.dropped_rows, 2);
    EXPECT_EQ(bad_stats.unique_cp932_keys, 0u);

    EXPECT_STREQ(FavoriteTranslateText(kKuroCp932), "Kuro");

    // Exercise > kTransPoolSlotCount (64) sequential calls to verify ring-pool wrap-around.
    const char* first_slot_ptr = nullptr;
    const char* second_slot_ptr = nullptr;
    const char* wrapped_slot_ptr = nullptr;
    const std::size_t total_calls = kTransPoolSlotCount + kRingPoolExtraCalls;
    for (std::size_t i = 0u; i < total_calls; ++i) {
        const char* const res = FavoriteTranslateText(kKuroCp932);
        ASSERT_NE(res, nullptr);
        ASSERT_NE(res, kKuroCp932);
        ASSERT_STREQ(res, "Kuro");
        if (i == 0u) {
            first_slot_ptr = res;
        } else if (i == 1u) {
            second_slot_ptr = res;
        } else if (i == kTransPoolSlotCount) {
            wrapped_slot_ptr = res;
        }
    }
    EXPECT_NE(first_slot_ptr, second_slot_ptr);
    EXPECT_EQ(first_slot_ptr, wrapped_slot_ptr);

    // Overlong translation (> kTransPoolSlotBytes) truncates cleanly with NUL termination.
    const char* const truncated = FavoriteTranslateText(kLongTextKeyCp932);
    ASSERT_NE(truncated, nullptr);
    ASSERT_NE(truncated, kLongTextKeyCp932);
    EXPECT_EQ(std::strlen(truncated), kTransPoolSlotBytes - 1u);
    EXPECT_EQ(std::string(truncated), std::string(kTransPoolSlotBytes - 1u, 'X'));

    // ResetTranslatorState clears catalog and zeroes all counters.
    ResetTranslatorState();
    const TranslationCounters zeroed = GetTranslationCounters();
    EXPECT_EQ(zeroed.hook_hits, 0);
    EXPECT_EQ(zeroed.translation_hits, 0);
    EXPECT_EQ(zeroed.miss_hits, 0);
    EXPECT_EQ(FavoriteTranslateText(kKuroCp932), kKuroCp932);
}

TEST_F(RuntimeFacadeCt, SyntheticPeImageInstallLocaleIatHooksPatchesProtectsAndSearchesToc) {
    ScopedVirtualImage image(kSyntheticImageSize);
    ASSERT_NE(image.base(), nullptr);
    PopulateValidSyntheticImage(image.base());

    const DWORD orig_strcmpi_addr = ResolveOriginalKernel32CmpAddr("lstrcmpiA");
    const DWORD orig_strcmp_addr = ResolveOriginalKernel32CmpAddr("lstrcmpA");
    ASSERT_GE(static_cast<std::uintptr_t>(orig_strcmpi_addr), kMinResolvedFunctionAddress);
    ASSERT_GE(static_cast<std::uintptr_t>(orig_strcmp_addr), kMinResolvedFunctionAddress);

    // Mirror PE .rdata protection on the IAT page before patching.
    DWORD old_protect = 0u;
    ASSERT_TRUE(VirtualProtect(image.base() + kIatPageRva,
                               kPageSizeBytes,
                               PAGE_READONLY,
                               &old_protect));

    const LocaleIatHookResult first = InstallLocaleIatHooks(image.base(), image.size());
    EXPECT_TRUE(first.ok());
    EXPECT_TRUE(first.lstrcmpi_patched);
    EXPECT_TRUE(first.lstrcmp_patched);

    const DWORD expected_strcmpi =
        static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(&HookedFvpArchiveStrcmpiA));
    const DWORD expected_strcmp =
        static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(&HookedFvpStrcmpA));
    EXPECT_EQ(ReadIatSlot(image.base(), kLstrcmpiAIatRva), expected_strcmpi);
    EXPECT_EQ(ReadIatSlot(image.base(), kLstrcmpAIatRva), expected_strcmp);

    MEMORY_BASIC_INFORMATION mbi_i{};
    ASSERT_NE(VirtualQuery(image.base() + kLstrcmpiAIatRva, &mbi_i, sizeof(mbi_i)), 0u);
    EXPECT_EQ(mbi_i.Protect, static_cast<DWORD>(PAGE_READONLY));
    MEMORY_BASIC_INFORMATION mbi_s{};
    ASSERT_NE(VirtualQuery(image.base() + kLstrcmpAIatRva, &mbi_s, sizeof(mbi_s)), 0u);
    EXPECT_EQ(mbi_s.Protect, static_cast<DWORD>(PAGE_READONLY));

    // Second call is idempotent and keeps both slots and PAGE_READONLY intact.
    const LocaleIatHookResult second = InstallLocaleIatHooks(image.base(), image.size());
    EXPECT_TRUE(second.ok());
    EXPECT_EQ(ReadIatSlot(image.base(), kLstrcmpiAIatRva), expected_strcmpi);
    EXPECT_EQ(ReadIatSlot(image.base(), kLstrcmpAIatRva), expected_strcmp);
    ASSERT_NE(VirtualQuery(image.base() + kLstrcmpiAIatRva, &mbi_i, sizeof(mbi_i)), 0u);
    EXPECT_EQ(mbi_i.Protect, static_cast<DWORD>(PAGE_READONLY));

    // Dispatch through the patched IAT pointers to binary-search a CP932 ja-JP TOC.
    const auto patched_strcmpi =
        reinterpret_cast<StrcmpWinApiFn>(ReadIatSlot(image.base(), kLstrcmpiAIatRva));
    const auto patched_strcmp =
        reinterpret_cast<StrcmpWinApiFn>(ReadIatSlot(image.base(), kLstrcmpAIatRva));

    constexpr std::array<const char*, 8u> kSortedToc = {
        kTocKuroCasualUpper,
        kTocKuroUniform,
        kTocHioriMagical,
        kTocHioriShrine,
        "line_c",
        "line2_a",
        "staff_frame2",
        "staff1",
    };

    ASSERT_EQ(kSortedToc.size(), 8u);
    for (std::size_t i = 1u; i < kSortedToc.size(); ++i) {
        EXPECT_LT(patched_strcmpi(kSortedToc[i - 1u], kSortedToc[i]), 0) << "index=" << i;
    }
    for (std::size_t i = 0u; i < kSortedToc.size(); ++i) {
        EXPECT_EQ(BinarySearchToc(kSortedToc.data(),
                                  static_cast<int>(kSortedToc.size()),
                                  kSortedToc[i],
                                  patched_strcmpi),
                  static_cast<int>(i))
            << "entry=" << i;
    }

    // Case-insensitive archive lookup matches lowercase ASCII; case-sensitive hook distinguishes.
    EXPECT_EQ(BinarySearchToc(kSortedToc.data(),
                              static_cast<int>(kSortedToc.size()),
                              kTocKuroCasualLower,
                              patched_strcmpi),
              0);
    EXPECT_LT(patched_strcmp(kTocKuroCasualLower, kTocKuroCasualUpper), 0);
    EXPECT_LT(patched_strcmp("line_c", "line2_a"), 0);
}

TEST_F(RuntimeFacadeCt, SyntheticPeImageInstallLocaleIatHooksRejectsUnresolvedBadOpcodeAndTruncated) {
    // 1. Null base or truncated image_size refuses cleanly.
    EXPECT_FALSE(InstallLocaleIatHooks(nullptr, kSyntheticImageSize).ok());

    ScopedVirtualImage image(kSyntheticImageSize);
    ASSERT_NE(image.base(), nullptr);
    PopulateValidSyntheticImage(image.base());

    const LocaleIatHookResult too_small =
        InstallLocaleIatHooks(image.base(), kTruncatedSmallImageSize);
    EXPECT_FALSE(too_small.lstrcmpi_patched);
    EXPECT_FALSE(too_small.lstrcmp_patched);

    // Truncated right before the 4-byte lstrcmpiA IAT slot: lstrcmpA fits, lstrcmpiA refuses.
    const LocaleIatHookResult truncated_at_iat =
        InstallLocaleIatHooks(image.base(), kLstrcmpiAIatRva);
    EXPECT_FALSE(truncated_at_iat.lstrcmpi_patched);

    // 2. Unresolved DRM IAT slots (0 and < kMinResolvedFunctionAddress) refuse without latching.
    PopulateValidSyntheticImage(image.base());
    WriteIatSlot(image.base(), kLstrcmpiAIatRva, kUnresolvedDrmZero);
    WriteIatSlot(image.base(), kLstrcmpAIatRva, kUnresolvedDrmLowRva);

    const LocaleIatHookResult unresolved = InstallLocaleIatHooks(image.base(), image.size());
    EXPECT_FALSE(unresolved.ok());
    EXPECT_FALSE(unresolved.lstrcmpi_patched);
    EXPECT_FALSE(unresolved.lstrcmp_patched);
    EXPECT_EQ(ReadIatSlot(image.base(), kLstrcmpiAIatRva), kUnresolvedDrmZero);
    EXPECT_EQ(ReadIatSlot(image.base(), kLstrcmpAIatRva), kUnresolvedDrmLowRva);

    // Once DRM resolves IAT pointers, a subsequent call succeeds (never latched failed state).
    PopulateValidSyntheticImage(image.base());
    EXPECT_TRUE(InstallLocaleIatHooks(image.base(), image.size()).ok());

    // 3. Mismatched call-site opcode or target immediate refuses cleanly without patching.
    PopulateValidSyntheticImage(image.base());
    const DWORD orig_strcmpi_addr = ResolveOriginalKernel32CmpAddr("lstrcmpiA");
    const DWORD orig_strcmp_addr = ResolveOriginalKernel32CmpAddr("lstrcmpA");
    image.base()[kArchiveBsearchCmpCallRva + kCallSiteOpcodeOffset] = kNopOpcode;
    image.base()[kArchiveBsearchCmpCallRva + kCallSiteModRmOffset] = kNopOpcode;
    const DWORD corrupt_target =
        static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(image.base()) +
                           kLstrcmpAIatRva + kCorruptTargetDelta);
    std::memcpy(image.base() + kSyscallBsearchCmpCallRva + kCallSiteImm32Offset,
                &corrupt_target,
                sizeof(corrupt_target));

    const LocaleIatHookResult bad_sig = InstallLocaleIatHooks(image.base(), image.size());
    EXPECT_FALSE(bad_sig.lstrcmpi_patched);
    EXPECT_FALSE(bad_sig.lstrcmp_patched);
    EXPECT_EQ(ReadIatSlot(image.base(), kLstrcmpiAIatRva), orig_strcmpi_addr);
    EXPECT_EQ(ReadIatSlot(image.base(), kLstrcmpAIatRva), orig_strcmp_addr);
}

TEST_F(RuntimeFacadeCt, HostCodePageEnforcementValidatesEnvOverrideAndNonTerminatingFailFast) {
    struct ScopedEnvVar {
        explicit ScopedEnvVar(const wchar_t* name) : name_(name) {
            const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0u);
            if (needed > 0u) {
                std::wstring buf(static_cast<std::size_t>(needed), L'\0');
                const DWORD written = GetEnvironmentVariableW(name, buf.data(), needed);
                if (written > 0u && written < needed) {
                    buf.resize(written);
                    prior_ = std::move(buf);
                }
            }
        }
        ScopedEnvVar(const ScopedEnvVar&) = delete;
        ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
        ~ScopedEnvVar() {
            SetEnvironmentVariableW(
                name_.c_str(), prior_.has_value() ? prior_->c_str() : nullptr);
        }
        void Set(const wchar_t* value) const {
            SetEnvironmentVariableW(name_.c_str(), value);
        }
        std::wstring name_;
        std::optional<std::wstring> prior_;
    };

    const ScopedEnvVar sim_acp_guard(kSimulateAcpEnvVar);
    const unsigned int real_acp = GetACP();

    sim_acp_guard.Set(nullptr);
    EXPECT_EQ(ResolveEffectiveHostCodePage(), real_acp);

    sim_acp_guard.Set(L"1252");
    EXPECT_EQ(ResolveEffectiveHostCodePage(), kCpWesternLatin);

    sim_acp_guard.Set(L"932");
    EXPECT_EQ(ResolveEffectiveHostCodePage(), kCpJapanese);

    sim_acp_guard.Set(L"65001");
    EXPECT_EQ(ResolveEffectiveHostCodePage(), kCpUtf8);

    // Invalid override values must fall back cleanly to GetACP().
    constexpr const wchar_t* kInvalidOverrides[] = {
        L"",
        L"abc",
        L"-1",
        L"1252abc",
        L"99999999999999999",
    };
    for (const wchar_t* bad : kInvalidOverrides) {
        SCOPED_TRACE(bad);
        sim_acp_guard.Set(bad);
        EXPECT_EQ(ResolveEffectiveHostCodePage(), real_acp);
    }

    // Valid -> Failing -> Valid non-terminating enforcement seam.
    std::wstring message = L"stale-message";
    EXPECT_TRUE(EnforceHostCodePage(kCpJapanese, false, false, &message));
    EXPECT_TRUE(message.empty());

    EXPECT_FALSE(EnforceHostCodePage(kCpWesternLatin, false, false, &message));
    EXPECT_NE(message.find(L"CP1252"), std::wstring::npos);
    EXPECT_NE(message.find(L"Locale Emulator"), std::wstring::npos);
    EXPECT_NE(message.find(L"Japanese (Japan)"), std::wstring::npos);

    EXPECT_FALSE(EnforceHostCodePage(kCpUtf8, false, false, nullptr));

    EXPECT_TRUE(EnforceHostCodePage(kCpJapanese, false, false, &message));
    EXPECT_TRUE(message.empty());
}

TEST_F(RuntimeFacadeCt, FavoriteLayoutTextForBoxFitsUpperTailLinesAcrossAllFiveSurfaces) {
    const ScopedTempDir sandbox("fav_ct_layout_upper_tail");
    const fs::path tsv_path = sandbox.path() / "translation_table.tsv";
    const std::string tsv_payload = BuildUpperTailTsvPayload();
    ASSERT_TRUE(WriteFileBytes(tsv_path, tsv_payload));

    TranslationLoadStats stats{};
    ASSERT_TRUE(LoadTranslationsFromPath(tsv_path.c_str(), &stats));
    EXPECT_EQ(stats.parsed_rows, 7);
    EXPECT_EQ(stats.dropped_rows, 0);
    EXPECT_EQ(stats.unique_cp932_keys, 7u);
    EXPECT_EQ(ReadFileBytes(tsv_path), tsv_payload);

    std::string row425_cp932;
    std::string max292_cp932;
    std::string proj346_cp932;
    std::string tilde_cp932;
    std::string short_choice_cp932;
    std::string long_choice_cp932;
    std::string untranslated_cp932;
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kScreenshotRow425JpUtf8, row425_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kWorstCase292JpUtf8, max292_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kProjectedWorstCase346JpUtf8, proj346_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kTildeControlJpUtf8, tilde_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kShortChoiceJpUtf8, short_choice_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kLongChoiceJpUtf8, long_choice_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kUntranslatedJpUtf8, untranslated_cp932));

    struct TailLine {
        const char* label;
        const std::string* cp932_key;
        std::string_view expected_en;
        int expected_wave_dashes;
    };
    const TailLine kTailLines[] = {
        {"screenshot_row_425_198chars", &row425_cp932, kScreenshotRow425En, 0},
        {"corpus_max_292chars", &max292_cp932, kWorstCase292En, 0},
        {"projected_max_346chars", &proj346_cp932, kProjectedWorstCase346En, 0},
        {"tilde_and_control_delimiters", &tilde_cp932, kTildeControlEn, 2},
    };

    // Drive real runtime GdiFvpGlyphMeasurer across Dialogue (default & explicit MS Gothic),
    // Backlog (default & explicit MS Gothic), and NVL on all pinned upper-tail lines.
    FvpTextBoxMetrics dialogue_default = MakeDialogueBoxMetrics(kCp932FaceMsGothic);
    FvpTextBoxMetrics dialogue_mono = MakeDialogueBoxMetrics(kCp932FaceMsGothic);
    dialogue_mono.style.font_id = kFvpFontIdMsGothic;
    FvpTextBoxMetrics backlog_default = MakeBacklogBoxMetrics(kCp932FaceMsGothic);
    FvpTextBoxMetrics backlog_mono = MakeBacklogBoxMetrics(kCp932FaceMsGothic);
    backlog_mono.style.font_id = kFvpFontIdMsGothic;
    FvpTextBoxMetrics nvl_default = MakeNvlBoxMetrics(kCp932FaceMsGothic);

    struct SurfaceCase {
        const char* name;
        const FvpTextBoxMetrics* box;
        std::int16_t expected_font_id;
    };
    const SurfaceCase kSurfaces[] = {
        {"dialogue_851x150_default", &dialogue_default, kFvpFontIdMsPGothic},
        {"dialogue_851x150_explicit_mono", &dialogue_mono, kFvpFontIdMsGothic},
        {"backlog_800x120_default", &backlog_default, kFvpFontIdMsPGothic},
        {"backlog_800x120_explicit_mono", &backlog_mono, kFvpFontIdMsGothic},
        {"nvl_830x360_default", &nvl_default, kFvpFontIdMsPGothic},
    };

    for (const auto& surface : kSurfaces) {
        for (const auto& line : kTailLines) {
            SCOPED_TRACE(std::string(surface.name) + "/" + line.label);
            FvpLayoutResult out{};
            ASSERT_TRUE(FavoriteLayoutTextForBox(line.cp932_key->c_str(), *surface.box, out));
            EXPECT_TRUE(out.fits_box);
            EXPECT_GE(out.row_count, 1);
            EXPECT_LE(out.max_line_width_px, out.usable_width_px - kFvpHorizontalWrapGuardPx);
            EXPECT_LE(out.total_height_px, out.effective_height_px);
            EXPECT_EQ(out.chosen_style.font_id, surface.expected_font_id);
            EXPECT_EQ(out.chosen_style.char_space,
                      ComputeNaturalEnglishCharSpace(out.chosen_style.outline_size,
                                                     out.chosen_style.shadow_dist));
            EXPECT_EQ(out.chosen_style.ruby_mode, kFvpModeDisabled);
            EXPECT_EQ(out.chosen_style.gaiji_mode, kFvpModeDisabled);
            EXPECT_EQ(out.chosen_style.wait_mode, kFvpModeDisabled);
            EXPECT_EQ(CountNewlineTildesCp932Aware(out.wrapped_cp932_text), out.row_count - 1);
            EXPECT_EQ(CountWaveDashesCp932Aware(out.wrapped_cp932_text), line.expected_wave_dashes);

            const std::string expected_escaped = EscapeTildesToCp932WaveDash(line.expected_en);
            EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(out.wrapped_cp932_text),
                      StripSpacesAndWrapTildesCp932Aware(expected_escaped));

            if (line.expected_wave_dashes > 0) {
                EXPECT_NE(out.wrapped_cp932_text.find("<brackets>"), std::string::npos);
                EXPECT_NE(out.wrapped_cp932_text.find("[ruby]"), std::string::npos);
                EXPECT_NE(out.wrapped_cp932_text.find("{wait}"), std::string::npos);
            }
        }
    }

    // Nameplate (330x99): padded CP932 speaker resolves, keeps orig_size=33 on 1 row,
    // and relaxes cramped stock char_space (-5 -> -4).
    {
        FvpLayoutResult nameplate_out{};
        ASSERT_TRUE(FavoriteLayoutTextForBox(
            kPaddedKuroCp932, MakeNameplateBoxMetrics(), nameplate_out));
        EXPECT_TRUE(nameplate_out.fits_box);
        EXPECT_EQ(nameplate_out.row_count, 1);
        EXPECT_EQ(nameplate_out.chosen_style.font_size, kFvpStockDialogueFontSizePx);
        EXPECT_EQ(nameplate_out.chosen_style.char_space, kNameplateRelaxedCharSpace);
        EXPECT_LE(nameplate_out.max_line_width_px,
                  nameplate_out.usable_width_px - kFvpHorizontalWrapGuardPx);
        EXPECT_LE(nameplate_out.total_height_px, nameplate_out.effective_height_px);
        EXPECT_EQ(nameplate_out.wrapped_cp932_text, "Kuro");
    }

    // Choices (660x70): short choice preserves orig_size=32 and spacious char_space=0;
    // long choice wraps cleanly within box.
    {
        FvpLayoutResult short_out{};
        ASSERT_TRUE(FavoriteLayoutTextForBox(
            short_choice_cp932.c_str(), MakeChoiceBoxMetrics(), short_out));
        EXPECT_TRUE(short_out.fits_box);
        EXPECT_EQ(short_out.row_count, 1);
        EXPECT_EQ(short_out.chosen_style.font_size, kFvpStockChoiceFontSizePx);
        EXPECT_EQ(short_out.chosen_style.char_space, 0);
        EXPECT_EQ(short_out.wrapped_cp932_text, kShortChoiceEn);

        FvpLayoutResult long_out{};
        ASSERT_TRUE(FavoriteLayoutTextForBox(
            long_choice_cp932.c_str(), MakeChoiceBoxMetrics(), long_out));
        EXPECT_TRUE(long_out.fits_box);
        EXPECT_LE(long_out.max_line_width_px,
                  long_out.usable_width_px - kFvpHorizontalWrapGuardPx);
        EXPECT_LE(long_out.total_height_px, long_out.effective_height_px);
        EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(long_out.wrapped_cp932_text),
                  StripSpacesAndWrapTildesCp932Aware(kLongChoiceEn));
    }

    // Miss / null / empty must return false without mutating caller's output struct.
    {
        FvpLayoutResult sentinel{};
        sentinel.wrapped_cp932_text = "untouched";
        sentinel.row_count = 7;
        sentinel.fits_box = false;

        EXPECT_FALSE(FavoriteLayoutTextForBox(untranslated_cp932.c_str(), dialogue_default, sentinel));
        EXPECT_FALSE(FavoriteLayoutTextForBox(nullptr, dialogue_default, sentinel));
        EXPECT_FALSE(FavoriteLayoutTextForBox("", dialogue_default, sentinel));
        EXPECT_EQ(sentinel.wrapped_cp932_text, "untouched");
        EXPECT_EQ(sentinel.row_count, 7);
        EXPECT_FALSE(sentinel.fits_box);
    }

    // Interleaved GDI teardown and lazy recreation produces identical layout output.
    {
        FvpLayoutResult before_release{};
        ASSERT_TRUE(FavoriteLayoutTextForBox(row425_cp932.c_str(), dialogue_default, before_release));
        ReleaseRuntimeGdiResources();
        FvpLayoutResult after_release{};
        ASSERT_TRUE(FavoriteLayoutTextForBox(row425_cp932.c_str(), dialogue_default, after_release));
        EXPECT_EQ(after_release.wrapped_cp932_text, before_release.wrapped_cp932_text);
        EXPECT_EQ(after_release.chosen_style.font_size, before_release.chosen_style.font_size);
        EXPECT_EQ(after_release.max_line_width_px, before_release.max_line_width_px);
        EXPECT_EQ(after_release.total_height_px, before_release.total_height_px);
    }

    EXPECT_EQ(GetTranslationCounters().layout_overflows, 0);
}

TEST_F(RuntimeFacadeCt, FavoriteOnTextPrintMutatesAndRestoresTextObjStyleAndSparesUntranslatedJp) {
    const ScopedTempDir sandbox("fav_ct_on_text_print");
    const fs::path tsv_path = sandbox.path() / "translation_table.tsv";
    ASSERT_TRUE(WriteFileBytes(tsv_path, BuildUpperTailTsvPayload()));
    ASSERT_TRUE(LoadTranslationsFromPath(tsv_path.c_str()));

    std::string row425_cp932;
    std::string max292_cp932;
    std::string proj346_cp932;
    std::string tilde_cp932;
    std::string short_choice_cp932;
    std::string untranslated_cp932;
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kScreenshotRow425JpUtf8, row425_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kWorstCase292JpUtf8, max292_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kProjectedWorstCase346JpUtf8, proj346_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kTildeControlJpUtf8, tilde_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kShortChoiceJpUtf8, short_choice_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim(kUntranslatedJpUtf8, untranslated_cp932));

    struct HookSurfaceCase {
        const char* name;
        FvpTextBoxMetrics box;
        std::string cp932_input;
        std::string_view expected_en;
        std::uint8_t max_expected_font_size;
        std::uint8_t min_expected_font_size;
    };
    const HookSurfaceCase kCases[] = {
        {"dialogue_row425",
         MakeDialogueBoxMetrics(),
         row425_cp932,
         kScreenshotRow425En,
         kPrimaryEnglishFontSize,
         12u},
        {"dialogue_projected_346",
         MakeDialogueBoxMetrics(),
         proj346_cp932,
         kProjectedWorstCase346En,
         kPrimaryEnglishFontSize,
         12u},
        {"dialogue_tilde_escaped",
         MakeDialogueBoxMetrics(),
         tilde_cp932,
         kTildeControlEn,
         kPrimaryEnglishFontSize,
         12u},
        {"backlog_max_292",
         MakeBacklogBoxMetrics(),
         max292_cp932,
         kWorstCase292En,
         static_cast<std::uint8_t>(kFvpStockBacklogFontSizePx),
         12u},
        {"nvl_projected_346",
         MakeNvlBoxMetrics(),
         proj346_cp932,
         kProjectedWorstCase346En,
         kPrimaryEnglishFontSize,
         12u},
        {"nameplate_kuro_preserves_33px",
         MakeNameplateBoxMetrics(),
         std::string(kPaddedKuroCp932),
         "Kuro",
         kFvpStockDialogueFontSizePx,
         kFvpStockDialogueFontSizePx},
        {"choice_short_preserves_32px",
         MakeChoiceBoxMetrics(),
         short_choice_cp932,
         kShortChoiceEn,
         kFvpStockChoiceFontSizePx,
         kFvpStockChoiceFontSizePx},
    };

    for (const auto& c : kCases) {
        SCOPED_TRACE(c.name);
        auto text_obj = BuildSyntheticTextObj(c.box);
        const auto snapshot_before = text_obj;

        SpyTextPrintCapture spy{};
        g_active_spy_capture = &spy;
        FavoriteOnTextPrint(text_obj.data(), c.cp932_input.c_str(), &SpyOriginalTextPrint);
        g_active_spy_capture = nullptr;

        ASSERT_EQ(spy.call_count, 1);
        EXPECT_EQ(spy.received_text_obj, text_obj.data());
        EXPECT_NE(spy.received_src_ptr, c.cp932_input.c_str());
        EXPECT_EQ(spy.live_style_inside_orig.ruby_mode, kFvpModeDisabled);
        EXPECT_EQ(spy.live_style_inside_orig.gaiji_mode, kFvpModeDisabled);
        EXPECT_EQ(spy.live_style_inside_orig.wait_mode, kFvpModeDisabled);
        EXPECT_LE(spy.live_style_inside_orig.font_size, c.max_expected_font_size);
        EXPECT_GE(spy.live_style_inside_orig.font_size, c.min_expected_font_size);
        EXPECT_GE(spy.live_style_inside_orig.char_space,
                  ComputeNaturalEnglishCharSpace(spy.live_style_inside_orig.outline_size,
                                                 spy.live_style_inside_orig.shadow_dist));

        const std::string expected_escaped = EscapeTildesToCp932WaveDash(c.expected_en);
        EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(spy.received_src_text),
                  StripSpacesAndWrapTildesCp932Aware(expected_escaped));

        // After FavoriteOnTextPrint returns, the entire TextObj (including 40-byte style at +0x590
        // and all surrounding sentinel bytes) must be restored byte-for-byte.
        EXPECT_EQ(text_obj, snapshot_before);
    }

    // Untranslated Japanese passes original src pointer & stock ruby_mode=2 untouched.
    {
        const FvpTextBoxMetrics dialogue = MakeDialogueBoxMetrics();
        auto text_obj = BuildSyntheticTextObj(dialogue);
        const auto snapshot_before = text_obj;

        SpyTextPrintCapture spy{};
        g_active_spy_capture = &spy;
        FavoriteOnTextPrint(
            text_obj.data(), untranslated_cp932.c_str(), &SpyOriginalTextPrint);
        g_active_spy_capture = nullptr;

        ASSERT_EQ(spy.call_count, 1);
        EXPECT_EQ(spy.received_text_obj, text_obj.data());
        EXPECT_EQ(spy.received_src_ptr, untranslated_cp932.c_str());
        EXPECT_EQ(spy.received_src_text, untranslated_cp932);
        EXPECT_EQ(spy.live_style_inside_orig.ruby_mode, kFvpRubyModeReservedBand);
        EXPECT_EQ(spy.live_style_inside_orig.font_size, kFvpStockDialogueFontSizePx);
        EXPECT_EQ(std::memcmp(&spy.live_style_inside_orig,
                              snapshot_before.data() + kFvpTextObjStyleOffset,
                              sizeof(FvpTextStyle)),
                  0);
        EXPECT_EQ(text_obj, snapshot_before);
    }

    // Null orig_fn is a safe no-op; empty/null src passes through untouched.
    {
        auto text_obj = BuildSyntheticTextObj(MakeDialogueBoxMetrics());
        const auto snapshot_before = text_obj;
        FavoriteOnTextPrint(text_obj.data(), row425_cp932.c_str(), nullptr);
        EXPECT_EQ(text_obj, snapshot_before);

        SpyTextPrintCapture spy{};
        {
            const ScopedSpyCapture active_spy(spy);
            const char empty_str[] = "";
            FavoriteOnTextPrint(text_obj.data(), empty_str, &SpyOriginalTextPrint);
            ASSERT_EQ(spy.call_count, 1);
            EXPECT_EQ(spy.received_src_ptr, empty_str);
            EXPECT_EQ(text_obj, snapshot_before);
        }
    }

    // Throwing orig_fn must still restore the entire 0x600 TextObj buffer byte-for-byte on unwind.
    {
        auto text_obj = BuildSyntheticTextObj(MakeDialogueBoxMetrics());
        const auto snapshot_before = text_obj;

        SpyTextPrintCapture spy{};
        {
            const ScopedSpyCapture active_spy(spy);
            EXPECT_THROW(
                FavoriteOnTextPrint(
                    text_obj.data(), row425_cp932.c_str(), &ThrowingOriginalTextPrint),
                std::runtime_error);
        }

        ASSERT_EQ(spy.call_count, 1);
        EXPECT_EQ(spy.received_text_obj, text_obj.data());
        EXPECT_NE(spy.received_src_ptr, row425_cp932.c_str());
        EXPECT_EQ(spy.live_style_inside_orig.ruby_mode, kFvpModeDisabled);
        EXPECT_EQ(text_obj, snapshot_before);
    }

    // Read-only TextObj page must not AV, must remain byte-for-byte untouched, and must still
    // invoke orig_fn safely with the translated English text.
    {
        const auto snapshot_before = BuildSyntheticTextObj(MakeDialogueBoxMetrics());
        ScopedVirtualImage ro_obj(kPageSizeBytes);
        ASSERT_NE(ro_obj.base(), nullptr);
        std::memcpy(ro_obj.base(), snapshot_before.data(), snapshot_before.size());

        DWORD old_protect = 0u;
        ASSERT_TRUE(VirtualProtect(ro_obj.base(), kPageSizeBytes, PAGE_READONLY, &old_protect));

        SpyTextPrintCapture spy{};
        {
            const ScopedSpyCapture active_spy(spy);
            FavoriteOnTextPrint(ro_obj.base(), row425_cp932.c_str(), &SpyOriginalTextPrint);
        }

        ASSERT_EQ(spy.call_count, 1);
        EXPECT_EQ(spy.received_text_obj, ro_obj.base());
        EXPECT_NE(spy.received_src_ptr, row425_cp932.c_str());
        EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(spy.received_src_text),
                  StripSpacesAndWrapTildesCp932Aware(kScreenshotRow425En));
        EXPECT_EQ(std::memcmp(ro_obj.base(), snapshot_before.data(), snapshot_before.size()), 0);
    }

    // Null text_obj must not AV and must still invoke orig_fn safely with translated English text.
    {
        SpyTextPrintCapture spy{};
        {
            const ScopedSpyCapture active_spy(spy);
            FavoriteOnTextPrint(nullptr, row425_cp932.c_str(), &SpyOriginalTextPrint);
        }

        ASSERT_EQ(spy.call_count, 1);
        EXPECT_EQ(spy.received_text_obj, nullptr);
        EXPECT_NE(spy.received_src_ptr, row425_cp932.c_str());
        EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(spy.received_src_text),
                  StripSpacesAndWrapTildesCp932Aware(kScreenshotRow425En));
    }

    const TranslationCounters counters = GetTranslationCounters();
    EXPECT_EQ(counters.translation_hits, 10);
    EXPECT_EQ(counters.miss_hits, 1);
    EXPECT_EQ(counters.layout_overflows, 0);
}

TEST_F(RuntimeFacadeCt,
       DisambiguatesHomographsAcrossMainDialogueNameplateIdempotentRedrawsAndBacklog) {
    const ScopedTempDir sandbox("fav_ct_homograph_context_ring");
    const fs::path tsv_path = sandbox.path() / "translation_table.tsv";

    const std::string sep(1u, translator_logic::kContextKeySeparator);
    const std::string tsv_payload =
        "クロ\tKuro\n"
        "　　ぼく　　\tMe\n"
        "ぼく\t\"Could it be me?\"\n"
        "「大丈夫？」\t\"Are you okay?\"\n"
        "「もう春だよ」\t\"It is spring already.\"\n"
        "「……え？」\t\"...Huh?\"\n"
        "大丈夫？" + sep + "……え？\t\"...Are you sure?\"\n"
        "もう春だよ" + sep + "……え？\t\"...Wait, spring already?\"\n";
    ASSERT_TRUE(WriteFileBytes(tsv_path, tsv_payload));

    TranslationLoadStats stats{};
    ASSERT_TRUE(LoadTranslationsFromPath(tsv_path.c_str(), &stats));
    EXPECT_EQ(stats.dropped_rows, 0);
    EXPECT_EQ(stats.unique_cp932_keys, 8u);

    std::string plate_boku_cp932;
    std::string prose_boku_cp932;
    std::string pred1_cp932;
    std::string pred2_cp932;
    std::string homograph_cp932;
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim("　　ぼく　　", plate_boku_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim("ぼく", prose_boku_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim("「大丈夫？」", pred1_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim("「もう春だよ」", pred2_cp932));
    ASSERT_TRUE(EncodeUtf8ToCp932ForHostSim("「……え？」", homograph_cp932));

    auto render_on_box = [](const FvpTextBoxMetrics& box, const std::string& cp932_in) {
        auto text_obj = BuildSyntheticTextObj(box);
        SpyTextPrintCapture spy{};
        const ScopedSpyCapture active_spy(spy);
        FavoriteOnTextPrint(text_obj.data(), cp932_in.c_str(), &SpyOriginalTextPrint);
        return spy.received_src_text;
    };

    const FvpTextBoxMetrics dialogue_box = MakeDialogueBoxMetrics();
    const FvpTextBoxMetrics nameplate_box = MakeNameplateBoxMetrics();
    const FvpTextBoxMetrics backlog_box = MakeBacklogBoxMetrics();

    // 1. Cold homograph with empty ring falls back to corpus-majority default.
    EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(render_on_box(dialogue_box, homograph_cp932)),
              StripSpacesAndWrapTildesCp932Aware("\"...Huh?\""));
    EXPECT_EQ(GetTranslationCounters().context_hits, 0);

    // 2. Padded speaker plate `　　ぼく　　` renders `"Me"`, while prose `ぼく`
    //    renders `"\"Could it be me?\""` (never `"Me"` or `"boku"`).
    EXPECT_EQ(render_on_box(nameplate_box, plate_boku_cp932), "Me");
    EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(render_on_box(dialogue_box, prose_boku_cp932)),
              StripSpacesAndWrapTildesCp932Aware("\"Could it be me?\""));

    // 3. Predecessor 1 -> interleaved Nameplate (`　クロ　`) -> Homograph:
    //    Nameplate must NOT clobber `prev_before_cur`.
    EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(render_on_box(dialogue_box, pred1_cp932)),
              StripSpacesAndWrapTildesCp932Aware("\"Are you okay?\""));
    EXPECT_EQ(render_on_box(nameplate_box, std::string(kPaddedKuroCp932)), "Kuro");
    EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(render_on_box(dialogue_box, homograph_cp932)),
              StripSpacesAndWrapTildesCp932Aware("\"...Are you sure?\""));
    EXPECT_EQ(GetTranslationCounters().context_hits, 1);

    // 4. Three consecutive per-frame redraws of the active homograph line reuse
    //    `prev_before_cur` idempotently without collapsing to default `"...Huh?"`.
    for (int redraw = 0; redraw < 3; ++redraw) {
        SCOPED_TRACE(redraw);
        EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(render_on_box(dialogue_box, homograph_cp932)),
                  StripSpacesAndWrapTildesCp932Aware("\"...Are you sure?\""));
    }
    EXPECT_EQ(GetTranslationCounters().context_hits, 4);

    // 5. Backlog (`800x120`) resolves the most recent main-box disambiguation.
    EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(render_on_box(backlog_box, homograph_cp932)),
              StripSpacesAndWrapTildesCp932Aware("\"...Are you sure?\""));

    // 6. Advancing to Predecessor 2 updates both Main Dialogue and Backlog resolution.
    EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(render_on_box(dialogue_box, pred2_cp932)),
              StripSpacesAndWrapTildesCp932Aware("\"It is spring already.\""));
    EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(render_on_box(dialogue_box, homograph_cp932)),
              StripSpacesAndWrapTildesCp932Aware("\"...Wait, spring already?\""));
    EXPECT_EQ(StripSpacesAndWrapTildesCp932Aware(render_on_box(backlog_box, homograph_cp932)),
              StripSpacesAndWrapTildesCp932Aware("\"...Wait, spring already?\""));
}
