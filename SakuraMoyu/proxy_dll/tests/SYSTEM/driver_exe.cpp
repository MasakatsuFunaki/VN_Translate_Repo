// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Isolated Win32 host executable for FAVORITE proxy DLL (`winmm.dll`) system tests.
// Links ZERO production code from `proxy_dll/` or `pipeline_cpp/`; interacts with
// the staged `winmm.dll` strictly out-of-process via `LoadLibraryW`, `GetProcAddress`,
// and live-patched FVP machine-code hook sites at canonical image base `0x00400000`.
//
// Modes:
//   1. Basic non-Sakura host forwarding & unload:
//      favorite_driver <staged_dll_path> <mmio_probe_filename>
//   2. Live inline detour (`0x033610`), trampoline, `TextObj` SEH restore & IAT verification:
//      favorite_driver <staged_dll_path> <mmio_probe_filename> --verify-live-hooks <report_path>
//   3. Retail `.bin` archive TOC binary-search sweep via live-patched `lstrcmpiA` IAT (`0x05D0DC`):
//      favorite_driver <staged_dll_path> --sweep-archives <game_dir> <report_path>
//   4. Full `translation_table.tsv` 2D GDI Dialogue/Backlog sweep + raw `Sakura.hcb` script
//      probe sweep via live-patched `0x033610` inline detour:
//      favorite_driver <staged_dll_path> --sweep-corpus <tsv_path> <probes_path_or_dash> <report_path>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

// Dedicated PE section extending `favorite_driver.exe`'s `SizeOfImage` past
// RVA `0x00090000` so the Windows PE loader reserves RVAs `0x033610..0x081370`
// inside the host module before any heap, NLS table, or DLL is mapped.
#pragma section(".fvphook", read, write)
__declspec(allocate(".fvphook")) BYTE g_fvpHookSection[0x00075000]{};

namespace {

namespace fs = std::filesystem;

constexpr int kExitSuccess = 0;
constexpr int kExitBadArgs = 2;
constexpr int kExitLoadLibraryFailed = 4;
constexpr int kExitException = 5;
constexpr int kExitWrongLoadedModule = 6;
constexpr int kExitTimeGetTimeFailed = 7;
constexpr int kExitMmioForwardFailed = 8;
constexpr int kExitFreeLibraryFailed = 9;
constexpr int kExitTimePeriodFailed = 10;
constexpr int kExitHookArenaAllocFailed = 11;
constexpr int kExitLiveHookNotInstalled = 12;
constexpr int kExitLiveHookBehaviorFailed = 13;
constexpr int kExitArchiveSweepFailed = 14;
constexpr int kExitCorpusSweepFailed = 15;
constexpr int kExitReportWriteFailed = 16;

constexpr std::size_t kMaxWidePathChars = 32768u;
constexpr wchar_t kAsciiMaxChar = 0x7Fu;
constexpr UINT kTimerPeriodMs = 1u;
constexpr UINT kMmioCloseFlags = 0u;
constexpr MMRESULT kMmioSuccess = 0u;

// Documented FVP RVAs in `Sakura.exe` (canonical base `0x00400000`, `references/favorite.md`).
constexpr DWORD kHookArenaStartRva = 0x00030000u;
constexpr std::size_t kHookArenaSizeBytes = 0x00060000u;  // covers 0x030000..0x08FFFF
constexpr DWORD kTextPrintHookRva = 0x00033610u;
constexpr DWORD kSyscallBsearchCmpCallRva = 0x0003434Du;
constexpr DWORD kArchiveCacheCmpCallRva = 0x0004203Du;
constexpr DWORD kArchiveBsearchCmpCallRva = 0x0004220Bu;
constexpr DWORD kLstrcmpAIatRva = 0x0005D088u;
constexpr DWORD kLstrcmpiAIatRva = 0x0005D0DCu;
constexpr DWORD kEngineGlobalPtrRva = 0x00081368u;
constexpr std::size_t kEngineGlobalFaceOffset = 0x006A6B1Cu;
constexpr std::size_t kEngineStateBufferBytes = kEngineGlobalFaceOffset + 64u;

constexpr BYTE kJmpRel32Opcode = 0xE9u;
constexpr BYTE kIndirectCallOpcode0 = 0xFFu;
constexpr BYTE kIndirectCallOpcode1 = 0x15u;

// Verified `TextObj` & 40-byte `FvpTextStyle` layout (`references/favorite.md` §2.1-2.3).
constexpr std::size_t kTextObjBufferBytes = 0x600u;
constexpr std::size_t kTextObjStyleOffset = 0x590u;
constexpr std::size_t kTextObjBufWidthOffset = 0x5DCu;
constexpr std::size_t kTextObjBufHeightOffset = 0x5DEu;
constexpr std::size_t kTextObjCursorXOffset = 0x5E8u;
constexpr std::size_t kTextObjCursorYOffset = 0x5EAu;
constexpr std::uint8_t kTextObjSentinelByte = 0xA5u;

constexpr int kDialogueBufWidthPx = 851;
constexpr int kDialogueBufHeightPx = 150;
constexpr int kDialogueLeftMarginPx = 42;
constexpr int kDialogueRightMarginPx = 42;
constexpr int kDialogueUsableWidthPx =
    kDialogueBufWidthPx - kDialogueLeftMarginPx - kDialogueRightMarginPx;  // 767
constexpr int kDialogueSafeHeightPx = 134;

constexpr int kBacklogBufWidthPx = 800;
constexpr int kBacklogBufHeightPx = 120;
constexpr int kBacklogSafeHeightPx = 116;

constexpr int kChoiceBufWidthPx = 660;
constexpr int kChoiceBufHeightPx = 70;
constexpr int kNameplateBufWidthPx = 330;
constexpr int kNameplateBufHeightPx = 99;
constexpr int kNvlBufWidthPx = 830;
constexpr int kNvlBufHeightPx = 360;

constexpr int kHorizontalWrapGuardPx = 2;
constexpr char kFvpNewlineChar = '~';
constexpr char kTsvContextKeySeparator = '\x1F';
constexpr unsigned char kCp932WaveDashLead = 0x81u;
constexpr unsigned char kCp932WaveDashTrail = 0x60u;
constexpr std::uint16_t kCp932WaveDashCode = 0x8160u;
constexpr unsigned char kAsciiMaxByte = 0x7Fu;

constexpr std::int16_t kFontIdGlobalDefault = -1;
constexpr std::int16_t kFontIdMsGothic = -2;
constexpr std::int16_t kFontIdMsMincho = -3;
constexpr std::int16_t kFontIdMsPGothic = -4;
constexpr std::int16_t kFontIdMsPMincho = -5;

constexpr std::string_view kCp932FaceMsGothic =
    "\x82\x6C\x82\x72\x20\x83\x53\x83\x56\x83\x62\x83\x4E";
constexpr std::string_view kCp932FaceMsMincho =
    "\x82\x6C\x82\x72\x20\x96\xBE\x92\xA9";
constexpr std::string_view kCp932FaceMsPGothic =
    "\x82\x6C\x82\x72\x20\x82\x6F\x83\x53\x83\x56\x83\x62\x83\x4E";
constexpr std::string_view kCp932FaceMsPMincho =
    "\x82\x6C\x82\x72\x20\x82\x6F\x96\xBE\x92\xA9";
constexpr std::string_view kCp932FaceMeiryo =
    "\x83\x81\x83\x43\x83\x8A\x83\x49";

// Pinned CP932 archive keys (`references/favorite.md` §6.1).
constexpr char kPinnedKuroCasualUpper[] =
    "\x43\x48\x52\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x8E\x84\x95\x9E\x83\x6C\x83\x52\x55";
constexpr char kPinnedKuroCasualLower[] =
    "\x63\x68\x72\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x8E\x84\x95\x9E\x83\x6C\x83\x52\x75";
constexpr char kPinnedKuroUniformExpr[] =
    "\x43\x48\x52\x5F\x83\x4E\x83\x8D\x5F\x8A\xEE\x5F\x90\xA7\x95\x9E\x5F\x83\x6C\x83\x52"
    "\x5F\x95\x5C\x8F\xEE";
constexpr char kPinnedGraphXProhibited[] = "\x78\x8B\xD6\x8E\x7E";

constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";
constexpr std::size_t kFvpArchiveHeaderBytes = 8u;
constexpr std::size_t kFvpTocRecordBytes = 12u;
constexpr std::size_t kMaxFailureSamples = 8u;
constexpr std::uint8_t kPrimaryTierSize = 33u;
constexpr std::uint8_t kStockDialogueFontSize = 33u;
constexpr std::uint8_t kStockChoiceFontSize = 32u;
constexpr std::size_t kAsciiTableSize = 128u;
constexpr std::size_t kGdiFaceBufferBytes = 128u;
constexpr int kMinClampedFontSizePx = 8;
constexpr int kMaxClampedFontSizePx = 64;
constexpr int kMaxClampedOutlineShadowPx = 12;
constexpr int kHalfwidthSupersampleMultiplier = 2;
constexpr int kFullwidthSupersampleMultiplier = 4;
constexpr int kSupersampleDivisor = 4;
constexpr int kSupersampleRoundBias = 3;
constexpr int kOutlineMultiplier = 2;
constexpr int kCharSpaceRoundBias = 1;
constexpr int kCreateFontScaleNumerator = 95;
constexpr int kCreateFontScaleDenominator = 100;
constexpr int kProbeOutlineShadowPx = 4;
constexpr int kIdempotentRedrawCount = 3;
constexpr int kExpectedEscapedWaveDashes = 2;
constexpr std::size_t kP95Numerator = 95u;
constexpr std::size_t kP99Numerator = 99u;
constexpr std::size_t kPercentDenominator = 100u;
constexpr unsigned char kPrintableAsciiMin = 0x20u;
constexpr unsigned char kPrintableAsciiMax = 0x7Eu;
constexpr std::uint8_t kRubyModeEnabled = 2u;

struct FvpRawTextStyle {
    std::int16_t font_id = kFontIdGlobalDefault;
    std::uint8_t font_size = 33u;
    std::int8_t ruby_font_id = 0;
    std::uint8_t ruby_size = 16u;
    std::uint8_t outline_size = 5u;
    std::uint8_t ruby_outline_size = 4u;
    std::uint8_t shadow_dist = 5u;
    std::uint32_t text_color = 0u;
    std::uint32_t outline_color = 0u;
    std::uint32_t shadow_color = 0u;
    std::uint8_t ruby_mode = 2u;
    std::uint8_t gaiji_mode = 0u;
    std::uint8_t wait_mode = 2u;
    std::uint8_t reserved_17 = 0u;
    std::int16_t char_space = -5;
    std::int16_t line_space = -5;
    std::int16_t left_margin = 42;
    std::int16_t right_margin = 42;
    std::int16_t ruby_char_space = -2;
    std::int16_t reserved_22 = 0;
    std::int16_t ruby_y_offset = -2;
    std::int16_t reserved_26 = 0;
};
static_assert(sizeof(FvpRawTextStyle) == 40u, "FvpRawTextStyle must be 40 bytes");

using TimePeriodFn = MMRESULT(WINAPI*)(UINT);
using TimeGetTimeFn = DWORD(WINAPI*)();
using MmioOpenAFn = HMMIO(WINAPI*)(LPSTR, LPMMIOINFO, DWORD);
using MmioCloseFn = MMRESULT(WINAPI*)(HMMIO, UINT);
using StrcmpWinApiFn = int(WINAPI*)(LPCSTR, LPCSTR);
using TextPrintFastcallFn = void(__fastcall*)(void* text_obj, void* unused_edx, const char* src);

struct LocalFreeDeleter {
    void operator()(wchar_t** argv) const noexcept {
        if (argv != nullptr) {
            LocalFree(argv);
        }
    }
};

struct CapturedPrintState {
    std::size_t call_count = 0u;
    const void* last_text_obj = nullptr;
    const char* last_raw_ptr = nullptr;
    std::string last_text;
    FvpRawTextStyle active_style{};
};

CapturedPrintState g_capturedPrint;

// Invoked from the live trampoline tail at `base + 0x00033615` after `winmm.dll`'s
// `FavoriteTextPrintDetour` applies `chosen_style` and wraps `src` with `'~'`.
void __stdcall RecordCapturedTextPrint(void* text_obj, const char* rendered_src) noexcept {
    ++g_capturedPrint.call_count;
    g_capturedPrint.last_text_obj = text_obj;
    g_capturedPrint.last_raw_ptr = rendered_src;
    g_capturedPrint.last_text = (rendered_src != nullptr) ? std::string(rendered_src) : std::string{};
    if (text_obj != nullptr) {
        std::memcpy(&g_capturedPrint.active_style,
                    static_cast<const BYTE*>(text_obj) + kTextObjStyleOffset,
                    sizeof(FvpRawTextStyle));
    }
}

class ScopedHookArena {
public:
    ScopedHookArena() = default;
    ScopedHookArena(const ScopedHookArena&) = delete;
    ScopedHookArena& operator=(const ScopedHookArena&) = delete;

    ~ScopedHookArena() { Release(); }

    bool AllocateAndPopulate() {
        // Reference `g_fvpHookSection` so `/OPT:REF` retains `.fvphook` inside the PE image.
        g_fvpHookSection[0] = 0u;

        base_ = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
        if (base_ == nullptr) {
            return false;
        }
        const auto sec_begin = reinterpret_cast<std::uintptr_t>(&g_fvpHookSection[0]);
        const auto sec_end = sec_begin + sizeof(g_fvpHookSection);
        const auto req_begin = reinterpret_cast<std::uintptr_t>(base_ + kHookArenaStartRva);
        const auto req_end = req_begin + kHookArenaSizeBytes;
        if (req_begin < sec_begin || req_end > sec_end) {
            return false;
        }

        DWORD old_protect = 0u;
        if (!VirtualProtect(base_ + kHookArenaStartRva,
                            kHookArenaSizeBytes,
                            PAGE_EXECUTE_READWRITE,
                            &old_protect)) {
            return false;
        }
        arena_ = base_ + kHookArenaStartRva;

        // Write `FUN_00433610` stub at `base_ + 0x00033610`:
        //   83 EC 0C              sub esp, 0Ch        \ 5-byte prologue checked by
        //   55                    push ebp            | winmm.dll's InstallTextHookLocked
        //   56                    push esi            /
        //   FF 74 24 18           push dword ptr [esp + 18h]  ; rendered_src
        //   51                    push ecx                    ; text_obj
        //   B8 <imm32>            mov eax, &RecordCapturedTextPrint
        //   FF D0                 call eax                    ; __stdcall pops 8 bytes
        //   5E                    pop esi
        //   5D                    pop ebp
        //   83 C4 0C              add esp, 0Ch
        //   C2 04 00              ret 4
        BYTE* p = base_ + kTextPrintHookRva;
        const BYTE prologue_and_push[] = {
            0x83u, 0xECu, 0x0Cu,
            0x55u,
            0x56u,
            0xFFu, 0x74u, 0x24u, 0x18u,
            0x51u,
            0xB8u,
        };
        std::memcpy(p, prologue_and_push, sizeof(prologue_and_push));
        p += sizeof(prologue_and_push);
        const auto fn_addr =
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&RecordCapturedTextPrint));
        std::memcpy(p, &fn_addr, sizeof(fn_addr));
        p += sizeof(fn_addr);
        const BYTE epilogue[] = {
            0xFFu, 0xD0u,
            0x5Eu,
            0x5Du,
            0x83u, 0xC4u, 0x0Cu,
            0xC2u, 0x04u, 0x00u,
        };
        std::memcpy(p, epilogue, sizeof(epilogue));

        // Write indirect call sites `FF 15 <iat_va>` verified by `InstallLocaleIatHooks`.
        WriteIndirectCallSite(kArchiveCacheCmpCallRva, kLstrcmpiAIatRva);
        WriteIndirectCallSite(kArchiveBsearchCmpCallRva, kLstrcmpiAIatRva);
        WriteIndirectCallSite(kSyscallBsearchCmpCallRva, kLstrcmpAIatRva);

        const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        if (k32 == nullptr) {
            return false;
        }
        orig_lstrcmpi_ = reinterpret_cast<std::uintptr_t>(GetProcAddress(k32, "lstrcmpiA"));
        orig_lstrcmp_ = reinterpret_cast<std::uintptr_t>(GetProcAddress(k32, "lstrcmpA"));
        if (orig_lstrcmpi_ == 0u || orig_lstrcmp_ == 0u) {
            return false;
        }
        std::memcpy(base_ + kLstrcmpiAIatRva, &orig_lstrcmpi_, sizeof(orig_lstrcmpi_));
        std::memcpy(base_ + kLstrcmpAIatRva, &orig_lstrcmp_, sizeof(orig_lstrcmp_));

        // Allocate simulated engine global block so `[*(BYTE**)(base + 0x81368) + 0x6A6B1C]`
        // points to a live CP932 font face C-string pointer just like `Sakura.exe`.
        engine_state_.assign(kEngineStateBufferBytes, 0u);
        SetEngineGlobalFace(kCp932FaceMsGothic);
        BYTE* const engine_ptr = engine_state_.data();
        std::memcpy(base_ + kEngineGlobalPtrRva, &engine_ptr, sizeof(engine_ptr));

        FlushInstructionCache(GetCurrentProcess(), arena_, kHookArenaSizeBytes);
        return true;
    }

    void SetEngineGlobalFace(std::string_view cp932_face) {
        active_global_face_.assign(cp932_face.data(), cp932_face.size());
        const char* const face_cstr = active_global_face_.c_str();
        std::memcpy(engine_state_.data() + kEngineGlobalFaceOffset,
                    &face_cstr,
                    sizeof(face_cstr));
    }

    bool VerifyPatchedByProxy() const noexcept {
        if (base_ == nullptr || arena_ == nullptr) {
            return false;
        }
        if ((base_ + kTextPrintHookRva)[0] != kJmpRel32Opcode) {
            return false;
        }
        std::uintptr_t cur_lstrcmpi = 0u;
        std::uintptr_t cur_lstrcmp = 0u;
        std::memcpy(&cur_lstrcmpi, base_ + kLstrcmpiAIatRva, sizeof(cur_lstrcmpi));
        std::memcpy(&cur_lstrcmp, base_ + kLstrcmpAIatRva, sizeof(cur_lstrcmp));
        return cur_lstrcmpi != 0u && cur_lstrcmpi != orig_lstrcmpi_ &&
               cur_lstrcmp != 0u && cur_lstrcmp != orig_lstrcmp_;
    }

    TextPrintFastcallFn TextPrintEntry() const noexcept {
        return reinterpret_cast<TextPrintFastcallFn>(base_ + kTextPrintHookRva);
    }

    StrcmpWinApiFn PatchedStrcmpiA() const noexcept {
        StrcmpWinApiFn fn = nullptr;
        std::memcpy(&fn, base_ + kLstrcmpiAIatRva, sizeof(fn));
        return fn;
    }

    StrcmpWinApiFn PatchedStrcmpA() const noexcept {
        StrcmpWinApiFn fn = nullptr;
        std::memcpy(&fn, base_ + kLstrcmpAIatRva, sizeof(fn));
        return fn;
    }

    void Release() noexcept {
        arena_ = nullptr;
    }

private:
    void WriteIndirectCallSite(DWORD call_rva, DWORD iat_rva) noexcept {
        BYTE* const site = base_ + call_rva;
        site[0] = kIndirectCallOpcode0;
        site[1] = kIndirectCallOpcode1;
        const auto target_va =
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(base_ + iat_rva));
        std::memcpy(site + 2u, &target_va, sizeof(target_va));
    }

    BYTE* base_ = nullptr;
    BYTE* arena_ = nullptr;
    std::uintptr_t orig_lstrcmpi_ = 0u;
    std::uintptr_t orig_lstrcmp_ = 0u;
    std::vector<BYTE> engine_state_;
    std::string active_global_face_;
};

bool IsCp932LeadByte(unsigned char b) noexcept {
    return (b >= 0x81u && b <= 0x9Fu) || (b >= 0xE0u && b <= 0xFCu);
}

bool WideToAscii(const wchar_t* wide, std::string& out) {
    out.clear();
    if (wide == nullptr || *wide == L'\0') {
        return false;
    }
    for (const wchar_t* p = wide; *p != L'\0'; ++p) {
        if (*p > kAsciiMaxChar) {
            out.clear();
            return false;
        }
        out.push_back(static_cast<char>(*p));
    }
    return true;
}

bool VerifyModuleMatchesPath(HMODULE module, const wchar_t* expected_path) {
    std::wstring loaded_buf(kMaxWidePathChars, L'\0');
    const DWORD len = GetModuleFileNameW(
        module, loaded_buf.data(), static_cast<DWORD>(loaded_buf.size()));
    if (len == 0u || len >= loaded_buf.size()) {
        return false;
    }
    loaded_buf.resize(len);

    std::error_code ec1;
    std::error_code ec2;
    const fs::path actual = fs::weakly_canonical(fs::path(loaded_buf), ec1);
    const fs::path expected = fs::weakly_canonical(fs::path(expected_path), ec2);
    if (ec1 || ec2) {
        return _wcsicmp(loaded_buf.c_str(), expected_path) == 0;
    }
    return _wcsicmp(actual.c_str(), expected.c_str()) == 0;
}

int ExerciseWinMmExports(HMODULE loaded, const char* mmio_file_ascii) {
    const auto fn_time_begin_period =
        reinterpret_cast<TimePeriodFn>(GetProcAddress(loaded, "timeBeginPeriod"));
    const auto fn_time_end_period =
        reinterpret_cast<TimePeriodFn>(GetProcAddress(loaded, "timeEndPeriod"));
    if (fn_time_begin_period == nullptr || fn_time_end_period == nullptr ||
        fn_time_begin_period(kTimerPeriodMs) != TIMERR_NOERROR ||
        fn_time_end_period(kTimerPeriodMs) != TIMERR_NOERROR) {
        return kExitTimePeriodFailed;
    }

    const auto fn_time_get_time =
        reinterpret_cast<TimeGetTimeFn>(GetProcAddress(loaded, "timeGetTime"));
    if (fn_time_get_time == nullptr) {
        return kExitTimeGetTimeFailed;
    }
    const DWORD t1 = fn_time_get_time();
    const DWORD t2 = fn_time_get_time();
    if (t1 == 0u && t2 == 0u) {
        return kExitTimeGetTimeFailed;
    }

    if (mmio_file_ascii != nullptr && mmio_file_ascii[0] != '\0') {
        const auto fn_mmio_open_a =
            reinterpret_cast<MmioOpenAFn>(GetProcAddress(loaded, "mmioOpenA"));
        const auto fn_mmio_close =
            reinterpret_cast<MmioCloseFn>(GetProcAddress(loaded, "mmioClose"));
        if (fn_mmio_open_a == nullptr || fn_mmio_close == nullptr) {
            return kExitMmioForwardFailed;
        }
        std::string mutable_name(mmio_file_ascii);
        const HMMIO hmmio = fn_mmio_open_a(mutable_name.data(), nullptr, MMIO_READ);
        if (hmmio == nullptr || fn_mmio_close(hmmio, kMmioCloseFlags) != kMmioSuccess) {
            return kExitMmioForwardFailed;
        }
    }
    return kExitSuccess;
}

std::string ReadAllBytes(const fs::path& file_path) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

bool WriteReportFile(const fs::path& report_path, const std::string& content) {
    std::ofstream out(report_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    return static_cast<bool>(out);
}

bool Utf8ToCp932StrictWin32(std::string_view utf8, std::string& out_cp932) {
    out_cp932.clear();
    if (utf8.empty()) {
        return true;
    }
    const int wlen = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wlen <= 0) {
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(wlen), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
            wide.data(), wlen) != wlen) {
        return false;
    }
    BOOL used_default = FALSE;
    const int clen = WideCharToMultiByte(
        932u, WC_NO_BEST_FIT_CHARS, wide.data(), wlen, nullptr, 0, nullptr, &used_default);
    if (clen <= 0 || used_default != FALSE) {
        return false;
    }
    out_cp932.assign(static_cast<std::size_t>(clen), '\0');
    used_default = FALSE;
    if (WideCharToMultiByte(
            932u, WC_NO_BEST_FIT_CHARS, wide.data(), wlen,
            out_cp932.data(), clen, nullptr, &used_default) != clen ||
        used_default != FALSE) {
        out_cp932.clear();
        return false;
    }
    return true;
}

void UnescapeTsvField(std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0u; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1u < s.size()) {
            const char next = s[i + 1u];
            if (next == 'r') {
                out.push_back('\r');
                ++i;
                continue;
            }
            if (next == 'n') {
                out.push_back('\n');
                ++i;
                continue;
            }
            if (next == 't') {
                out.push_back('\t');
                ++i;
                continue;
            }
            if (next == '\\') {
                out.push_back('\\');
                ++i;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    s.swap(out);
}

std::string NormalizeCp932KeySpec(std::string_view src) {
    struct Span {
        std::size_t off;
        std::size_t len;
    };
    std::vector<Span> spans;
    spans.reserve(src.size());
    for (std::size_t i = 0u; i < src.size();) {
        const auto b = static_cast<unsigned char>(src[i]);
        if (IsCp932LeadByte(b) && i + 1u < src.size()) {
            spans.push_back({i, 2u});
            i += 2u;
        } else {
            spans.push_back({i, 1u});
            ++i;
        }
    }
    auto is_ws = [&](const Span& sp) {
        if (sp.len == 1u) {
            const char c = src[sp.off];
            return c == ' ' || c == '\t' || c == '\r' || c == '\n';
        }
        return static_cast<unsigned char>(src[sp.off]) == 0x81u &&
               static_cast<unsigned char>(src[sp.off + 1u]) == 0x40u;
    };
    auto is_pair = [&](const Span& sp, unsigned char b0, unsigned char b1) {
        return sp.len == 2u &&
               static_cast<unsigned char>(src[sp.off]) == b0 &&
               static_cast<unsigned char>(src[sp.off + 1u]) == b1;
    };

    std::size_t lo = 0u;
    std::size_t hi = spans.size();
    auto trim = [&]() {
        while (lo < hi && is_ws(spans[lo])) ++lo;
        while (lo < hi && is_ws(spans[hi - 1u])) --hi;
    };
    trim();
    if (hi - lo >= 2u) {
        const bool kagi = is_pair(spans[lo], 0x81u, 0x75u) && is_pair(spans[hi - 1u], 0x81u, 0x76u);
        const bool nijuu = is_pair(spans[lo], 0x81u, 0x77u) && is_pair(spans[hi - 1u], 0x81u, 0x78u);
        if (kagi || nijuu) {
            ++lo;
            --hi;
            trim();
        }
    }
    if (lo >= hi) {
        return {};
    }
    return std::string(src.substr(spans[lo].off,
                                  spans[hi - 1u].off + spans[hi - 1u].len - spans[lo].off));
}

bool IsTranslatableCp932HcbString(std::string_view raw_cp932) {
    if (raw_cp932.empty() || raw_cp932.find('/') != std::string_view::npos) {
        return false;
    }
    const std::string norm = NormalizeCp932KeySpec(raw_cp932);
    if (norm.empty() || norm.front() == '_') {
        return false;
    }
    const int wlen = MultiByteToWideChar(
        932u, MB_ERR_INVALID_CHARS, norm.data(), static_cast<int>(norm.size()), nullptr, 0);
    if (wlen <= 0) {
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(wlen), L'\0');
    MultiByteToWideChar(932u, 0, norm.data(), static_cast<int>(norm.size()), wide.data(), wlen);
    for (const wchar_t ch : wide) {
        if ((ch >= 0x3040u && ch <= 0x309Fu) ||
            (ch >= 0x30A0u && ch <= 0x30FFu) ||
            (ch >= 0x3400u && ch <= 0x4DBFu) ||
            (ch >= 0x4E00u && ch <= 0x9FFFu) ||
            (ch >= 0xFF66u && ch <= 0xFF9Fu)) {
            return true;
        }
    }
    return false;
}

bool ExtractSakuraHcbCp932Strings(const fs::path& hcb_path,
                                  std::vector<std::string>& out_strings) {
    out_strings.clear();
    const std::string data = ReadAllBytes(hcb_path);
    if (data.size() < 4u) {
        return false;
    }
    std::uint32_t script_len = 0u;
    std::memcpy(&script_len, data.data(), sizeof(script_len));
    const std::size_t end = (std::min)(static_cast<std::size_t>(script_len), data.size());
    std::size_t pos = 4u;
    while (pos < end) {
        const auto op = static_cast<std::uint8_t>(data[pos++]);
        switch (op) {
        case 0x01u:
            pos = (std::min)(pos + 2u, end);
            break;
        case 0x02u:
        case 0x06u:
        case 0x07u:
        case 0x0Au:
            pos = (std::min)(pos + 4u, end);
            break;
        case 0x03u:
        case 0x0Bu:
        case 0x0Fu:
        case 0x11u:
        case 0x15u:
        case 0x17u:
            pos = (std::min)(pos + 2u, end);
            break;
        case 0x0Cu:
        case 0x10u:
        case 0x12u:
        case 0x16u:
        case 0x18u:
            pos = (std::min)(pos + 1u, end);
            break;
        case 0x04u:
        case 0x05u:
        case 0x08u:
        case 0x09u:
        case 0x14u:
        case 0x19u:
        case 0x1Au:
        case 0x1Bu:
        case 0x1Cu:
        case 0x1Du:
        case 0x1Eu:
        case 0x1Fu:
        case 0x20u:
        case 0x21u:
        case 0x22u:
        case 0x23u:
        case 0x24u:
        case 0x25u:
        case 0x26u:
        case 0x27u:
            break;
        case 0x0Eu: {
            if (pos >= end) return false;
            const auto len_byte = static_cast<std::uint8_t>(data[pos++]);
            const std::size_t avail = end - pos;
            const std::size_t payload_len = (len_byte > 0u) ? (len_byte - 1u) : 0u;
            const std::size_t take = (std::min)(payload_len, avail);
            out_strings.emplace_back(data.data() + pos, take);
            pos += (std::min)(static_cast<std::size_t>(len_byte), avail);
            break;
        }
        default:
            return false;
        }
    }
    return !out_strings.empty();
}

std::string EscapeTildesToWaveDash(std::string_view en) {
    std::string out;
    out.reserve(en.size());
    for (const char ch : en) {
        if (ch == kFvpNewlineChar) {
            out.push_back(static_cast<char>(kCp932WaveDashLead));
            out.push_back(static_cast<char>(kCp932WaveDashTrail));
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

std::string StripWhitespaceAndWrapTildes(std::string_view cp932) {
    std::string out;
    out.reserve(cp932.size());
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto b = static_cast<unsigned char>(cp932[i]);
        if (IsCp932LeadByte(b) && i + 1u < cp932.size()) {
            out.push_back(cp932[i]);
            out.push_back(cp932[i + 1u]);
            ++i;
            continue;
        }
        const char ch = cp932[i];
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' && ch != kFvpNewlineChar) {
            out.push_back(ch);
        }
    }
    return out;
}

bool IsCleanEnglishOrWaveDashCp932(std::string_view cp932) noexcept {
    if (cp932.empty()) {
        return false;
    }
    for (std::size_t i = 0u; i < cp932.size(); ++i) {
        const auto b = static_cast<unsigned char>(cp932[i]);
        if (b == 0u) {
            return false;
        }
        if (b <= kAsciiMaxByte) {
            continue;
        }
        if (b == kCp932WaveDashLead && i + 1u < cp932.size() &&
            static_cast<unsigned char>(cp932[i + 1u]) == kCp932WaveDashTrail) {
            ++i;
            continue;
        }
        return false;
    }
    return true;
}

// Independent Win32 GDI verifier implementing FVP's `FUN_0042d1f0` / `FUN_00432770` /
// `FUN_00432b60` pixel advance and row-height equations (`references/favorite.md` §2.2).
class IndependentFvpGdiVerifier {
public:
    IndependentFvpGdiVerifier() : hdc_(CreateCompatibleDC(nullptr)) {}
    IndependentFvpGdiVerifier(const IndependentFvpGdiVerifier&) = delete;
    IndependentFvpGdiVerifier& operator=(const IndependentFvpGdiVerifier&) = delete;

    ~IndependentFvpGdiVerifier() {
        for (auto& kv : tables_) {
            if (kv.second.hfont != nullptr) {
                DeleteObject(kv.second.hfont);
            }
        }
        if (hdc_ != nullptr) {
            DeleteDC(hdc_);
        }
    }

    struct MeasuredBoxLayout {
        int row_count = 0;
        int max_line_width_px = 0;
        int total_height_px = 0;
        int newline_tildes = 0;
        int wave_dashes = 0;
    };

    std::string ResolveGdiFaceName(std::string_view requested_face,
                                   int font_size,
                                   int outline,
                                   int shadow) {
        const FontTable& tbl = GetTable(std::string(requested_face), font_size, outline, shadow);
        return tbl.resolved_face;
    }

    MeasuredBoxLayout MeasureRenderedText(std::string_view wrapped_cp932,
                                          const FvpRawTextStyle& style,
                                          std::string_view global_face) {
        MeasuredBoxLayout out{};
        const std::string face = ResolveStyleFace(style.font_id, global_face);
        const FontTable& tbl = GetTable(
            face,
            static_cast<int>(style.font_size),
            static_cast<int>(style.outline_size),
            static_cast<int>(style.shadow_dist));

        out.row_count = 1;
        int cursor_x = 0;
        bool row_has_glyph = false;

        for (std::size_t i = 0u; i < wrapped_cp932.size(); ++i) {
            const auto b = static_cast<unsigned char>(wrapped_cp932[i]);
            if (IsCp932LeadByte(b) && i + 1u < wrapped_cp932.size()) {
                const auto trail = static_cast<unsigned char>(wrapped_cp932[i + 1u]);
                const auto code = static_cast<std::uint16_t>((b << 8u) | trail);
                if (code == kCp932WaveDashCode) {
                    ++out.wave_dashes;
                }
                const int gw = (code == kCp932WaveDashCode) ? tbl.wave_dash_w : tbl.fullwidth_fallback_w;
                if (row_has_glyph) {
                    cursor_x += static_cast<int>(style.char_space);
                }
                cursor_x += gw;
                out.max_line_width_px = (std::max)(out.max_line_width_px, cursor_x);
                row_has_glyph = true;
                ++i;
                continue;
            }
            if (wrapped_cp932[i] == kFvpNewlineChar) {
                ++out.newline_tildes;
                ++out.row_count;
                cursor_x = 0;
                row_has_glyph = false;
                continue;
            }
            const int gw = (b < kAsciiTableSize) ? tbl.ascii_w[b] : tbl.halfwidth_fallback_w;
            if (row_has_glyph) {
                cursor_x += static_cast<int>(style.char_space);
            }
            cursor_x += gw;
            out.max_line_width_px = (std::max)(out.max_line_width_px, cursor_x);
            row_has_glyph = true;
        }

        const int ruby_band =
            (style.ruby_mode == kRubyModeEnabled)
                ? (static_cast<int>(style.ruby_size) + static_cast<int>(style.ruby_y_offset))
                : 0;
        const int pitch =
            ruby_band + static_cast<int>(style.font_size) + static_cast<int>(style.line_space);
        out.total_height_px =
            (out.row_count - 1) * pitch + ruby_band + static_cast<int>(style.font_size);
        return out;
    }

private:
    struct FontTable {
        HFONT hfont = nullptr;
        std::array<int, kAsciiTableSize> ascii_w{};
        int wave_dash_w = 0;
        int halfwidth_fallback_w = 1;
        int fullwidth_fallback_w = 1;
        std::string resolved_face;
    };

    static std::string ResolveStyleFace(std::int16_t font_id, std::string_view global_face) {
        switch (font_id) {
        case kFontIdMsGothic:
            return std::string(kCp932FaceMsGothic);
        case kFontIdMsMincho:
            return std::string(kCp932FaceMsMincho);
        case kFontIdMsPGothic:
            return std::string(kCp932FaceMsPGothic);
        case kFontIdMsPMincho:
            return std::string(kCp932FaceMsPMincho);
        default:
            return global_face.empty() ? std::string(kCp932FaceMsGothic)
                                       : std::string(global_face);
        }
    }

    static int ClampInt(int v, int lo, int hi) noexcept {
        return (v < lo) ? lo : ((v > hi) ? hi : v);
    }

    static int ComputeGlyphW(int gm_inc_x, int outline, int shadow) noexcept {
        const int co = ClampInt(outline, 0, kMaxClampedOutlineShadowPx);
        const int cs = ClampInt(shadow, 0, kMaxClampedOutlineShadowPx);
        return (std::max)(
            1,
            (gm_inc_x + kOutlineMultiplier * co + cs + kSupersampleRoundBias) /
                kSupersampleDivisor);
    }

    const FontTable& GetTable(const std::string& face, int font_size, int outline, int shadow) {
        const int csize = ClampInt(font_size, kMinClampedFontSizePx, kMaxClampedFontSizePx);
        const int co = ClampInt(outline, 0, kMaxClampedOutlineShadowPx);
        const int cs = ClampInt(shadow, 0, kMaxClampedOutlineShadowPx);
        const std::string key =
            face + "|" + std::to_string(csize) + "|" + std::to_string(co) + "|" + std::to_string(cs);
        const auto it = tables_.find(key);
        if (it != tables_.end()) {
            return it->second;
        }

        FontTable tbl{};
        tbl.halfwidth_fallback_w = ComputeGlyphW(csize * kHalfwidthSupersampleMultiplier, co, cs);
        tbl.fullwidth_fallback_w = ComputeGlyphW(csize * kFullwidthSupersampleMultiplier, co, cs);

        const int lf_height =
            -(((kFullwidthSupersampleMultiplier * csize - kOutlineMultiplier * co - cs) *
               kCreateFontScaleNumerator) /
              kCreateFontScaleDenominator);
        tbl.hfont = CreateFontA(
            lf_height, 0, 0, 0, 0, 0, 0, 0, SHIFTJIS_CHARSET, 0, 0, 0, 0,
            face.empty() ? kCp932FaceMsGothic.data() : face.c_str());

        HGDIOBJ old_obj = (hdc_ != nullptr && tbl.hfont != nullptr)
                              ? SelectObject(hdc_, tbl.hfont)
                              : nullptr;

        char face_buf[kGdiFaceBufferBytes]{};
        if (hdc_ != nullptr && GetTextFaceA(hdc_, sizeof(face_buf), face_buf) > 0) {
            tbl.resolved_face = face_buf;
        }

        MAT2 ident{};
        ident.eM11.value = 1;
        ident.eM22.value = 1;
        auto measure_code = [&](UINT code, int fallback_w) -> int {
            if (hdc_ == nullptr || tbl.hfont == nullptr) {
                return fallback_w;
            }
            GLYPHMETRICS gm{};
            if (GetGlyphOutlineA(hdc_, code, GGO_METRICS, &gm, 0u, nullptr, &ident) == GDI_ERROR) {
                return fallback_w;
            }
            return ComputeGlyphW(static_cast<int>(gm.gmCellIncX), co, cs);
        };

        for (std::size_t ch = 0u; ch < kAsciiTableSize; ++ch) {
            tbl.ascii_w[ch] = (ch >= kPrintableAsciiMin && ch <= kPrintableAsciiMax)
                                  ? measure_code(static_cast<UINT>(ch), tbl.halfwidth_fallback_w)
                                  : tbl.halfwidth_fallback_w;
        }
        tbl.wave_dash_w = measure_code(kCp932WaveDashCode, tbl.fullwidth_fallback_w);

        if (old_obj != nullptr) {
            SelectObject(hdc_, old_obj);
        }

        return tables_.emplace(key, tbl).first->second;
    }

    HDC hdc_ = nullptr;
    std::unordered_map<std::string, FontTable> tables_;
};

std::array<BYTE, kTextObjBufferBytes> BuildTextObj(int buf_w,
                                                   int buf_h,
                                                   int cursor_x,
                                                   const FvpRawTextStyle& style) {
    std::array<BYTE, kTextObjBufferBytes> obj{};
    obj.fill(kTextObjSentinelByte);
    std::memcpy(obj.data() + kTextObjStyleOffset, &style, sizeof(style));
    const auto bw = static_cast<std::int16_t>(buf_w);
    const auto bh = static_cast<std::int16_t>(buf_h);
    const auto cx = static_cast<std::int16_t>(cursor_x);
    const std::int16_t cy = 0;
    std::memcpy(obj.data() + kTextObjBufWidthOffset, &bw, sizeof(bw));
    std::memcpy(obj.data() + kTextObjBufHeightOffset, &bh, sizeof(bh));
    std::memcpy(obj.data() + kTextObjCursorXOffset, &cx, sizeof(cx));
    std::memcpy(obj.data() + kTextObjCursorYOffset, &cy, sizeof(cy));
    return obj;
}

FvpRawTextStyle MakeStockDialogueStyle(std::int16_t font_id = kFontIdGlobalDefault) {
    FvpRawTextStyle s{};
    s.font_id = font_id;
    s.font_size = 33u;
    s.ruby_size = 16u;
    s.outline_size = 5u;
    s.ruby_outline_size = 4u;
    s.shadow_dist = 5u;
    s.ruby_mode = 2u;
    s.gaiji_mode = 0u;
    s.wait_mode = 2u;
    s.char_space = -5;
    s.line_space = -5;
    s.left_margin = 42;
    s.right_margin = 42;
    s.ruby_char_space = -2;
    s.ruby_y_offset = -2;
    return s;
}

FvpRawTextStyle MakeStockBacklogStyle(std::int16_t font_id = kFontIdGlobalDefault) {
    FvpRawTextStyle s{};
    s.font_id = font_id;
    s.font_size = 30u;
    s.ruby_size = 15u;
    s.outline_size = 5u;
    s.ruby_outline_size = 4u;
    s.shadow_dist = 5u;
    s.ruby_mode = 2u;
    s.gaiji_mode = 0u;
    s.wait_mode = 0u;
    s.char_space = -3;
    s.line_space = -4;
    s.left_margin = 0;
    s.right_margin = 0;
    s.ruby_char_space = -1;
    s.ruby_y_offset = -4;
    return s;
}

FvpRawTextStyle MakeStockSingleLineUiStyle(std::uint8_t font_size) {
    FvpRawTextStyle s{};
    s.font_id = kFontIdGlobalDefault;
    s.font_size = font_size;
    s.ruby_size = 0u;
    s.outline_size = 5u;
    s.shadow_dist = 5u;
    s.ruby_mode = 0u;
    s.gaiji_mode = 0u;
    s.wait_mode = 0u;
    s.char_space = -4;
    s.line_space = 0;
    s.left_margin = 0;
    s.right_margin = 0;
    return s;
}

std::int16_t ComputeMinNaturalCharSpace(int outline, int shadow) noexcept {
    const int co = (outline < 0) ? 0 : ((outline > kMaxClampedOutlineShadowPx)
                                            ? kMaxClampedOutlineShadowPx
                                            : outline);
    const int cs = (shadow < 0) ? 0 : ((shadow > kMaxClampedOutlineShadowPx)
                                           ? kMaxClampedOutlineShadowPx
                                           : shadow);
    return static_cast<std::int16_t>(
        -((kOutlineMultiplier * co + cs + kCharSpaceRoundBias) / kSupersampleDivisor));
}

int RunVerifyLiveHooksMode(const wchar_t* dll_path,
                           const std::string& mmio_file_ascii,
                           const fs::path& report_path) {
    ScopedHookArena arena;
    if (!arena.AllocateAndPopulate()) {
        return kExitHookArenaAllocFailed;
    }

    const HMODULE loaded = LoadLibraryW(dll_path);
    if (loaded == nullptr) {
        return kExitLoadLibraryFailed;
    }
    if (!VerifyModuleMatchesPath(loaded, dll_path)) {
        FreeLibrary(loaded);
        return kExitWrongLoadedModule;
    }

    const int export_rc = ExerciseWinMmExports(loaded, mmio_file_ascii.c_str());
    if (export_rc != kExitSuccess) {
        FreeLibrary(loaded);
        return export_rc;
    }

    if (!arena.VerifyPatchedByProxy()) {
        FreeLibrary(loaded);
        return kExitLiveHookNotInstalled;
    }

    // 1. Verify live-patched IAT comparators (`lstrcmpiA` @ 0x5D0DC & `lstrcmpA` @ 0x5D088).
    const StrcmpWinApiFn cmpi_fn = arena.PatchedStrcmpiA();
    const StrcmpWinApiFn cmp_fn = arena.PatchedStrcmpA();
    if (cmpi_fn(kPinnedKuroCasualUpper, kPinnedKuroCasualLower) != 0 ||
        cmpi_fn(kPinnedKuroCasualUpper, kPinnedKuroUniformExpr) >= 0 ||
        cmpi_fn("line_c", "line2_a") >= 0 ||
        cmpi_fn("staff_frame2", "staff1") >= 0 ||
        cmp_fn("CHR_A", "chr_a") == 0) {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }

    IndependentFvpGdiVerifier verifier;
    const TextPrintFastcallFn text_print = arena.TextPrintEntry();

    auto invoke_and_verify_restore = [&](std::array<BYTE, kTextObjBufferBytes>& obj,
                                         const char* cp932_src) -> bool {
        const auto snapshot = obj;
        const std::size_t before = g_capturedPrint.call_count;
        text_print(obj.data(), nullptr, cp932_src);
        return g_capturedPrint.call_count == before + 1u &&
               g_capturedPrint.last_text_obj == obj.data() &&
               obj == snapshot;
    };

    // 2. Verify Nameplate (`　？クロ　　` -> `?Kuro`), Choice (`夜月神社` -> `Yozuki Shrine`),
    //    contextual homograph (`「……え？」`) with 3x frame-redraw idempotence, wave-dash
    //    escaping, 346-char Dialogue + Backlog fit, and untranslated miss passthrough.
    std::string plate_cp932;
    std::string shrine_cp932;
    std::string pred_a_cp932;
    std::string pred_b_cp932;
    std::string homograph_cp932;
    std::string tilde_cp932;
    std::string long346_cp932;
    std::string miss_cp932;
    if (!Utf8ToCp932StrictWin32("　？クロ　　", plate_cp932) ||
        !Utf8ToCp932StrictWin32("夜月神社", shrine_cp932) ||
        !Utf8ToCp932StrictWin32("「大丈夫？　怪我はないかい」", pred_a_cp932) ||
        !Utf8ToCp932StrictWin32("「もう春だよ、顔を上げて」", pred_b_cp932) ||
        !Utf8ToCp932StrictWin32("「……え？」", homograph_cp932) ||
        !Utf8ToCp932StrictWin32("えっ、それで完璧って言うの？", tilde_cp932) ||
        !Utf8ToCp932StrictWin32("全編予測最長日本語テキスト三百四十六文字検証用", long346_cp932) ||
        !Utf8ToCp932StrictWin32("未登録の日本語テスト文字列", miss_cp932)) {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }

    auto nameplate_obj = BuildTextObj(
        kNameplateBufWidthPx,
        kNameplateBufHeightPx,
        0,
        MakeStockSingleLineUiStyle(kStockDialogueFontSize));
    if (!invoke_and_verify_restore(nameplate_obj, plate_cp932.c_str()) ||
        g_capturedPrint.last_text != "?Kuro") {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }

    auto choice_obj = BuildTextObj(
        kChoiceBufWidthPx,
        kChoiceBufHeightPx,
        0,
        MakeStockSingleLineUiStyle(kStockChoiceFontSize));
    if (!invoke_and_verify_restore(choice_obj, shrine_cp932.c_str()) ||
        g_capturedPrint.last_text != "Yozuki Shrine" ||
        g_capturedPrint.active_style.font_size != kStockChoiceFontSize) {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }

    auto dlg_obj = BuildTextObj(
        kDialogueBufWidthPx, kDialogueBufHeightPx, kDialogueLeftMarginPx, MakeStockDialogueStyle());
    if (!invoke_and_verify_restore(dlg_obj, pred_a_cp932.c_str())) {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }
    for (int redraw = 0; redraw < kIdempotentRedrawCount; ++redraw) {
        if (!invoke_and_verify_restore(dlg_obj, homograph_cp932.c_str()) ||
            g_capturedPrint.last_text != "\"...Are you sure?\"") {
            FreeLibrary(loaded);
            return kExitLiveHookBehaviorFailed;
        }
    }
    if (!invoke_and_verify_restore(dlg_obj, pred_b_cp932.c_str()) ||
        !invoke_and_verify_restore(dlg_obj, homograph_cp932.c_str()) ||
        g_capturedPrint.last_text != "\"...Wait, spring already?\"") {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }

    if (!invoke_and_verify_restore(dlg_obj, tilde_cp932.c_str())) {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }
    const auto tilde_measured = verifier.MeasureRenderedText(
        g_capturedPrint.last_text, g_capturedPrint.active_style, kCp932FaceMsGothic);
    if (tilde_measured.wave_dashes != kExpectedEscapedWaveDashes ||
        g_capturedPrint.last_text.find("<brackets>") == std::string::npos ||
        g_capturedPrint.last_text.find("[ruby]") == std::string::npos ||
        g_capturedPrint.last_text.find("{wait}") == std::string::npos) {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }

    if (!invoke_and_verify_restore(dlg_obj, long346_cp932.c_str())) {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }
    const auto dlg346 = verifier.MeasureRenderedText(
        g_capturedPrint.last_text, g_capturedPrint.active_style, kCp932FaceMsGothic);
    if (g_capturedPrint.active_style.font_id != kFontIdMsPGothic ||
        g_capturedPrint.active_style.ruby_mode != 0u ||
        g_capturedPrint.active_style.gaiji_mode != 0u ||
        g_capturedPrint.active_style.wait_mode != 0u ||
        dlg346.max_line_width_px > (kDialogueUsableWidthPx - kHorizontalWrapGuardPx) ||
        dlg346.total_height_px > kDialogueSafeHeightPx) {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }

    auto backlog_obj = BuildTextObj(
        kBacklogBufWidthPx, kBacklogBufHeightPx, 0, MakeStockBacklogStyle());
    if (!invoke_and_verify_restore(backlog_obj, long346_cp932.c_str())) {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }
    const auto log346 = verifier.MeasureRenderedText(
        g_capturedPrint.last_text, g_capturedPrint.active_style, kCp932FaceMsGothic);
    if (log346.max_line_width_px > (kBacklogBufWidthPx - kHorizontalWrapGuardPx) ||
        log346.total_height_px > kBacklogSafeHeightPx) {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }

    // Untranslated miss forwards original pointer without mutating TextObj.
    if (!invoke_and_verify_restore(dlg_obj, miss_cp932.c_str()) ||
        g_capturedPrint.last_raw_ptr != miss_cp932.c_str() ||
        g_capturedPrint.last_text != miss_cp932) {
        FreeLibrary(loaded);
        return kExitLiveHookBehaviorFailed;
    }

    if (!FreeLibrary(loaded)) {
        return kExitFreeLibraryFailed;
    }

    const std::string report =
        "status=ok\n"
        "trampoline_calls=" + std::to_string(g_capturedPrint.call_count) + "\n" +
        "dlg346_w=" + std::to_string(dlg346.max_line_width_px) + "\n" +
        "dlg346_h=" + std::to_string(dlg346.total_height_px) + "\n" +
        "log346_w=" + std::to_string(log346.max_line_width_px) + "\n" +
        "log346_h=" + std::to_string(log346.total_height_px) + "\n";
    return WriteReportFile(report_path, report) ? kExitSuccess : kExitReportWriteFailed;
}

struct FvpTocEntry {
    std::uint32_t name_offset = 0u;
    std::uint32_t data_offset = 0u;
    std::uint32_t data_size = 0u;
};

struct ParsedArchiveToc {
    std::vector<FvpTocEntry> entries;
    std::vector<char> name_pool;
    std::vector<const char*> names;
};

enum class ArchiveStatus { Ok, NotFvp, Corrupt };

ArchiveStatus ReadArchiveToc(const fs::path& bin_path, ParsedArchiveToc& out) {
    out = {};
    std::error_code ec;
    const auto fsize = fs::file_size(bin_path, ec);
    if (ec || fsize < kFvpArchiveHeaderBytes) {
        return ArchiveStatus::NotFvp;
    }
    std::ifstream in(bin_path, std::ios::binary);
    if (!in) {
        return ArchiveStatus::Corrupt;
    }
    char hdr[kFvpArchiveHeaderBytes]{};
    if (!in.read(hdr, sizeof(hdr))) {
        return ArchiveStatus::Corrupt;
    }
    if (hdr[0] == 'M' && hdr[1] == 'Z') {
        return ArchiveStatus::NotFvp;
    }
    std::uint32_t file_count = 0u;
    std::uint32_t pool_size = 0u;
    std::memcpy(&file_count, hdr, 4u);
    std::memcpy(&pool_size, hdr + 4u, 4u);
    if (file_count == 0u || pool_size == 0u) {
        return ArchiveStatus::NotFvp;
    }
    const std::uint64_t toc_bytes = static_cast<std::uint64_t>(file_count) * kFvpTocRecordBytes;
    if (kFvpArchiveHeaderBytes + toc_bytes + pool_size > fsize) {
        return ArchiveStatus::NotFvp;
    }
    out.entries.resize(file_count);
    out.name_pool.resize(pool_size);
    if (!in.read(reinterpret_cast<char*>(out.entries.data()),
                 static_cast<std::streamsize>(toc_bytes)) ||
        !in.read(out.name_pool.data(), static_cast<std::streamsize>(pool_size))) {
        return ArchiveStatus::Corrupt;
    }
    out.names.reserve(file_count);
    for (std::uint32_t i = 0u; i < file_count; ++i) {
        const auto& e = out.entries[i];
        if (e.name_offset >= pool_size ||
            std::memchr(out.name_pool.data() + e.name_offset, '\0', pool_size - e.name_offset) == nullptr ||
            static_cast<std::uint64_t>(e.data_offset) + e.data_size > fsize) {
            return ArchiveStatus::Corrupt;
        }
        out.names.push_back(out.name_pool.data() + e.name_offset);
    }
    return ArchiveStatus::Ok;
}

int BinarySearchTocLive(const std::vector<const char*>& names,
                        const char* needle,
                        StrcmpWinApiFn cmp_fn) {
    int lo = 0;
    int hi = static_cast<int>(names.size()) - 1;
    while (lo <= hi) {
        const int mid = lo + (hi - lo) / 2;
        const int cmp = cmp_fn(names[static_cast<std::size_t>(mid)], needle);
        if (cmp == 0) return mid;
        if (cmp < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

std::wstring ToLowerWide(std::wstring s) {
    for (wchar_t& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

int RunSweepArchivesMode(const wchar_t* dll_path,
                         const fs::path& game_dir,
                         const fs::path& report_path) {
    ScopedHookArena arena;
    if (!arena.AllocateAndPopulate()) {
        return kExitHookArenaAllocFailed;
    }
    const HMODULE loaded = LoadLibraryW(dll_path);
    if (loaded == nullptr) {
        return kExitLoadLibraryFailed;
    }
    if (!VerifyModuleMatchesPath(loaded, dll_path)) {
        FreeLibrary(loaded);
        return kExitWrongLoadedModule;
    }
    const int export_rc = ExerciseWinMmExports(loaded, nullptr);
    if (export_rc != kExitSuccess) {
        FreeLibrary(loaded);
        return export_rc;
    }
    if (!arena.VerifyPatchedByProxy()) {
        FreeLibrary(loaded);
        return kExitLiveHookNotInstalled;
    }
    const StrcmpWinApiFn cmpi_fn = arena.PatchedStrcmpiA();

    std::vector<fs::path> bins;
    for (const auto& entry : fs::directory_iterator(game_dir)) {
        if (entry.is_regular_file() && ToLowerWide(entry.path().extension().native()) == L".bin") {
            bins.push_back(entry.path());
        }
    }
    std::sort(bins.begin(), bins.end());

    bool saw_graph_bs = false;
    bool saw_graph = false;
    std::size_t archives_verified = 0u;
    std::size_t entries_verified = 0u;
    std::size_t inversions = 0u;
    std::size_t misses = 0u;
    bool pinned_ok = true;

    for (const fs::path& bin_path : bins) {
        const std::wstring lower = ToLowerWide(bin_path.filename().native());
        const bool required = (lower == L"graph_bs.bin" || lower == L"graph.bin");
        ParsedArchiveToc toc;
        const ArchiveStatus st = ReadArchiveToc(bin_path, toc);
        if (st == ArchiveStatus::NotFvp) {
            if (required) pinned_ok = false;
            continue;
        }
        if (st != ArchiveStatus::Ok || toc.names.empty()) {
            FreeLibrary(loaded);
            return kExitArchiveSweepFailed;
        }
        ++archives_verified;
        for (std::size_t i = 1u; i < toc.names.size(); ++i) {
            if (cmpi_fn(toc.names[i - 1u], toc.names[i]) >= 0) {
                ++inversions;
            }
        }
        for (std::size_t i = 0u; i < toc.names.size(); ++i) {
            if (BinarySearchTocLive(toc.names, toc.names[i], cmpi_fn) != static_cast<int>(i)) {
                ++misses;
            }
        }
        entries_verified += toc.names.size();

        if (lower == L"graph_bs.bin") {
            saw_graph_bs = true;
            const int u = BinarySearchTocLive(toc.names, kPinnedKuroCasualUpper, cmpi_fn);
            const int l = BinarySearchTocLive(toc.names, kPinnedKuroCasualLower, cmpi_fn);
            const int expr = BinarySearchTocLive(toc.names, kPinnedKuroUniformExpr, cmpi_fn);
            if (u < 0 || l != u || expr <= u) pinned_ok = false;
        }
        if (lower == L"graph.bin") {
            saw_graph = true;
            const int lc = BinarySearchTocLive(toc.names, "line_c", cmpi_fn);
            const int l2 = BinarySearchTocLive(toc.names, "line2_a", cmpi_fn);
            const int sf2 = BinarySearchTocLive(toc.names, "staff_frame2", cmpi_fn);
            const int s1 = BinarySearchTocLive(toc.names, "staff1", cmpi_fn);
            const int xk = BinarySearchTocLive(toc.names, kPinnedGraphXProhibited, cmpi_fn);
            if (lc < 0 || l2 <= lc || sf2 < 0 || s1 <= sf2 || xk < 0) pinned_ok = false;
        }
    }

    if (!FreeLibrary(loaded)) {
        return kExitFreeLibraryFailed;
    }

    const std::string report =
        "archives_verified=" + std::to_string(archives_verified) + "\n" +
        "entries_verified=" + std::to_string(entries_verified) + "\n" +
        "inversions=" + std::to_string(inversions) + "\n" +
        "misses=" + std::to_string(misses) + "\n" +
        "graph_bs=" + std::string(saw_graph_bs ? "1" : "0") + "\n" +
        "graph=" + std::string(saw_graph ? "1" : "0") + "\n" +
        "pinned_ok=" + std::string(pinned_ok ? "1" : "0") + "\n";
    if (!WriteReportFile(report_path, report)) {
        return kExitReportWriteFailed;
    }
    return (saw_graph_bs && saw_graph && pinned_ok && inversions == 0u && misses == 0u)
               ? kExitSuccess
               : kExitArchiveSweepFailed;
}

struct TsvCorpusItem {
    std::string cp932_key;
    std::string norm_key;
    std::vector<std::string> expected_bodies;
};

int RunSweepCorpusMode(const wchar_t* dll_path,
                       const fs::path& tsv_path,
                       const std::wstring& probes_arg,
                       const fs::path& report_path) {
    ScopedHookArena arena;
    if (!arena.AllocateAndPopulate()) {
        return kExitHookArenaAllocFailed;
    }
    const HMODULE loaded = LoadLibraryW(dll_path);
    if (loaded == nullptr) {
        return kExitLoadLibraryFailed;
    }
    if (!VerifyModuleMatchesPath(loaded, dll_path)) {
        FreeLibrary(loaded);
        return kExitWrongLoadedModule;
    }
    const int export_rc = ExerciseWinMmExports(loaded, nullptr);
    if (export_rc != kExitSuccess) {
        FreeLibrary(loaded);
        return export_rc;
    }
    if (!arena.VerifyPatchedByProxy()) {
        FreeLibrary(loaded);
        return kExitLiveHookNotInstalled;
    }

    const std::string tsv_bytes = ReadAllBytes(tsv_path);
    if (tsv_bytes.empty()) {
        FreeLibrary(loaded);
        return kExitCorpusSweepFailed;
    }

    std::size_t pos = 0u;
    if (tsv_bytes.size() >= kUtf8Bom.size() &&
        std::string_view(tsv_bytes.data(), kUtf8Bom.size()) == kUtf8Bom) {
        pos = kUtf8Bom.size();
    }

    std::vector<TsvCorpusItem> items;
    std::unordered_map<std::string, std::size_t> key_idx;
    std::unordered_map<std::string, std::vector<std::string>> norm_to_bodies;
    std::size_t dropped_cp932_keys = 0u;

    while (pos < tsv_bytes.size()) {
        std::size_t eol = tsv_bytes.find('\n', pos);
        if (eol == std::string::npos) eol = tsv_bytes.size();
        std::size_t end = eol;
        if (end > pos && tsv_bytes[end - 1u] == '\r') --end;
        const std::string_view line(tsv_bytes.data() + pos, end - pos);
        pos = (eol < tsv_bytes.size()) ? (eol + 1u) : tsv_bytes.size();

        const std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos || tab == 0u || tab + 1u >= line.size()) {
            continue;
        }
        std::string jp_utf8(line.substr(0u, tab));
        std::string en_text(line.substr(tab + 1u));
        UnescapeTsvField(jp_utf8);
        UnescapeTsvField(en_text);
        if (jp_utf8.empty() || en_text.empty()) {
            continue;
        }
        std::string cp932_key;
        if (!Utf8ToCp932StrictWin32(jp_utf8, cp932_key) || cp932_key.empty()) {
            ++dropped_cp932_keys;
            continue;
        }
        const std::string body = StripWhitespaceAndWrapTildes(EscapeTildesToWaveDash(en_text));
        const std::string norm = NormalizeCp932KeySpec(cp932_key);
        norm_to_bodies[norm].push_back(body);
        if (const std::size_t sep = cp932_key.find(kTsvContextKeySeparator);
            sep != std::string::npos) {
            norm_to_bodies[NormalizeCp932KeySpec(cp932_key.substr(sep + 1u))].push_back(body);
        }
        const auto [it, inserted] = key_idx.emplace(cp932_key, items.size());
        if (inserted) {
            items.push_back(TsvCorpusItem{std::move(cp932_key), norm, {body}});
        } else {
            items[it->second].expected_bodies.push_back(body);
        }
    }

    IndependentFvpGdiVerifier verifier;
    struct FaceCfg {
        const char* label;
        std::int16_t font_id;
        std::string_view global_face;
        std::string_view probe_face;
    };
    constexpr FaceCfg kFaceCfgs[] = {
        {"ms_pgothic_default", kFontIdGlobalDefault, kCp932FaceMsGothic, kCp932FaceMsPGothic},
        {"ms_gothic_mono", kFontIdMsGothic, kCp932FaceMsGothic, kCp932FaceMsGothic},
        {"meiryo", kFontIdGlobalDefault, kCp932FaceMeiryo, kCp932FaceMeiryo},
    };
    std::set<std::string> seen_faces;
    std::vector<FaceCfg> active_faces;
    for (const auto& fc : kFaceCfgs) {
        const std::string resolved = verifier.ResolveGdiFaceName(
            fc.probe_face, kStockDialogueFontSize, kProbeOutlineShadowPx, kProbeOutlineShadowPx);
        if (resolved.empty()) continue;
        const bool novel = seen_faces.insert(resolved).second;
        if (active_faces.empty() || novel) {
            active_faces.push_back(fc);
        }
    }

    const TextPrintFastcallFn text_print = arena.TextPrintEntry();
    std::size_t misses = 0u;
    std::size_t horiz_overflows = 0u;
    std::size_t vert_overflows = 0u;
    std::size_t truncations = 0u;
    std::size_t style_leaks = 0u;
    std::size_t restore_failures = 0u;
    std::size_t total_stepdowns = 0u;
    std::size_t dialogue_stepdowns = 0u;
    std::size_t backlog_stepdowns = 0u;
    int max_width_px = 0;
    int max_height_px = 0;
    int max_rows = 0;
    int dlg_max_w = 0;
    int dlg_max_h = 0;
    int log_max_w = 0;
    int log_max_h = 0;
    std::vector<int> primary_dlg_widths;
    primary_dlg_widths.reserve(items.size());
    std::vector<std::string> failure_samples;

    for (std::size_t f_idx = 0u; f_idx < active_faces.size(); ++f_idx) {
        const FaceCfg& fc = active_faces[f_idx];
        arena.SetEngineGlobalFace(fc.global_face);

        struct SurfaceDef {
            const char* name;
            bool is_dialogue;
            int buf_w;
            int buf_h;
            int cur_x;
            int usable_w;
            int safe_h;
            FvpRawTextStyle stock_style;
        };
        // Sweep Backlog before Dialogue so `g_lastResolvedMainBox` starts clean, then
        // Dialogue exercises the live stream ring across 100% of rows.
        const SurfaceDef surfaces[] = {
            {"backlog", false, kBacklogBufWidthPx, kBacklogBufHeightPx, 0,
             kBacklogBufWidthPx, kBacklogSafeHeightPx, MakeStockBacklogStyle(fc.font_id)},
            {"dialogue", true, kDialogueBufWidthPx, kDialogueBufHeightPx, kDialogueLeftMarginPx,
             kDialogueUsableWidthPx, kDialogueSafeHeightPx, MakeStockDialogueStyle(fc.font_id)},
        };

        for (const auto& surf : surfaces) {
            auto obj = BuildTextObj(surf.buf_w, surf.buf_h, surf.cur_x, surf.stock_style);
            const auto expected_snapshot = obj;
            const int max_allowed_w = surf.usable_w - kHorizontalWrapGuardPx;

            for (std::size_t r = 0u; r < items.size(); ++r) {
                const TsvCorpusItem& item = items[r];
                text_print(obj.data(), nullptr, item.cp932_key.c_str());

                if (obj != expected_snapshot) {
                    ++restore_failures;
                    obj = expected_snapshot;
                }
                if (g_capturedPrint.last_raw_ptr == item.cp932_key.c_str()) {
                    ++misses;
                    if (failure_samples.size() < kMaxFailureSamples) {
                        failure_samples.push_back(
                            std::string(fc.label) + "/" + surf.name +
                            " row=" + std::to_string(r) + ": miss");
                    }
                    continue;
                }

                const FvpRawTextStyle& chosen = g_capturedPrint.active_style;
                if (chosen.ruby_mode != 0u || chosen.gaiji_mode != 0u || chosen.wait_mode != 0u ||
                    chosen.char_space <
                        ComputeMinNaturalCharSpace(chosen.outline_size, chosen.shadow_dist)) {
                    ++style_leaks;
                    if (failure_samples.size() < kMaxFailureSamples) {
                        failure_samples.push_back(
                            std::string(fc.label) + "/" + surf.name +
                            " row=" + std::to_string(r) + ": style_leak");
                    }
                }

                const auto m = verifier.MeasureRenderedText(
                    g_capturedPrint.last_text, chosen, fc.global_face);
                if (m.max_line_width_px > max_allowed_w) {
                    ++horiz_overflows;
                    if (failure_samples.size() < kMaxFailureSamples) {
                        failure_samples.push_back(
                            std::string(fc.label) + "/" + surf.name +
                            " row=" + std::to_string(r) + " horiz_w=" +
                            std::to_string(m.max_line_width_px));
                    }
                }
                if (m.total_height_px > surf.safe_h) {
                    ++vert_overflows;
                    if (failure_samples.size() < kMaxFailureSamples) {
                        failure_samples.push_back(
                            std::string(fc.label) + "/" + surf.name +
                            " row=" + std::to_string(r) + " vert_h=" +
                            std::to_string(m.total_height_px));
                    }
                }

                const std::string actual_body =
                    StripWhitespaceAndWrapTildes(g_capturedPrint.last_text);
                const auto& allowed_vec = norm_to_bodies[item.norm_key];
                const bool body_ok =
                    std::find(item.expected_bodies.begin(),
                              item.expected_bodies.end(),
                              actual_body) != item.expected_bodies.end() ||
                    std::find(allowed_vec.begin(), allowed_vec.end(), actual_body) !=
                        allowed_vec.end();
                if (!body_ok || m.newline_tildes != (m.row_count - 1) ||
                    !IsCleanEnglishOrWaveDashCp932(g_capturedPrint.last_text)) {
                    ++truncations;
                    if (failure_samples.size() < kMaxFailureSamples) {
                        failure_samples.push_back(
                            std::string(fc.label) + "/" + surf.name +
                            " row=" + std::to_string(r) + ": body_or_tilde_mismatch");
                    }
                }

                const std::uint8_t primary_sz =
                    (std::min)(surf.stock_style.font_size, kPrimaryTierSize);
                if (chosen.font_size < primary_sz) {
                    ++total_stepdowns;
                    if (surf.is_dialogue) ++dialogue_stepdowns;
                    else ++backlog_stepdowns;
                }

                max_width_px = (std::max)(max_width_px, m.max_line_width_px);
                max_height_px = (std::max)(max_height_px, m.total_height_px);
                max_rows = (std::max)(max_rows, m.row_count);
                if (surf.is_dialogue) {
                    dlg_max_w = (std::max)(dlg_max_w, m.max_line_width_px);
                    dlg_max_h = (std::max)(dlg_max_h, m.total_height_px);
                    if (f_idx == 0u) {
                        primary_dlg_widths.push_back(m.max_line_width_px);
                    }
                } else {
                    log_max_w = (std::max)(log_max_w, m.max_line_width_px);
                    log_max_h = (std::max)(log_max_h, m.total_height_px);
                }
            }
        }
    }

    // Optional full retail `Sakura.hcb` bytecode sweep (`probes_arg != L"-"`):
    // feeds 100% of translatable Japanese `0x0E` CP932 strings (plus runtime
    // `"「...」"` spoken-envelope forms) through `winmm.dll`'s live `0x033610` detour.
    std::size_t script_probes = 0u;
    std::size_t script_misses = 0u;
    std::size_t script_dirty = 0u;
    if (probes_arg != L"-" && !probes_arg.empty()) {
        std::vector<std::string> hcb_strings;
        if (!ExtractSakuraHcbCp932Strings(fs::path(probes_arg), hcb_strings)) {
            FreeLibrary(loaded);
            return kExitCorpusSweepFailed;
        }
        arena.SetEngineGlobalFace(kCp932FaceMsGothic);
        auto dlg_obj = BuildTextObj(
            kDialogueBufWidthPx, kDialogueBufHeightPx, kDialogueLeftMarginPx,
            MakeStockDialogueStyle());

        auto probe_one = [&](const std::string& cp932_probe, std::size_t hcb_idx) {
            ++script_probes;
            text_print(dlg_obj.data(), nullptr, cp932_probe.c_str());
            if (g_capturedPrint.last_raw_ptr == cp932_probe.c_str()) {
                ++script_misses;
                if (failure_samples.size() < kMaxFailureSamples) {
                    failure_samples.push_back("hcb_miss_idx=" + std::to_string(hcb_idx));
                }
                return;
            }
            if (!IsCleanEnglishOrWaveDashCp932(g_capturedPrint.last_text)) {
                ++script_dirty;
                if (failure_samples.size() < kMaxFailureSamples) {
                    failure_samples.push_back("hcb_dirty_idx=" + std::to_string(hcb_idx));
                }
            }
        };

        for (std::size_t idx = 0u; idx < hcb_strings.size(); ++idx) {
            std::string raw = hcb_strings[idx];
            for (char& ch : raw) {
                if (ch == '\r' || ch == '\n') {
                    ch = ' ';
                }
            }
            if (!IsTranslatableCp932HcbString(raw)) {
                continue;
            }
            probe_one(raw, idx);
            // Spoken lines in `Sakura.hcb` are stored unquoted and wrapped in `「...」`
            // (`0x81 0x75 .. 0x81 0x76`) by FVP speaker subroutines at runtime.
            const bool starts_ws_or_quote =
                raw.front() == ' ' ||
                (raw.size() >= 2u && static_cast<unsigned char>(raw[0]) == 0x81u &&
                 (static_cast<unsigned char>(raw[1]) == 0x40u ||
                  static_cast<unsigned char>(raw[1]) == 0x75u ||
                  static_cast<unsigned char>(raw[1]) == 0x77u));
            if (!starts_ws_or_quote) {
                std::string quoted = "\x81\x75" + raw + "\x81\x76";
                probe_one(quoted, idx);
            }
        }
    }

    if (!FreeLibrary(loaded)) {
        return kExitFreeLibraryFailed;
    }

    std::sort(primary_dlg_widths.begin(), primary_dlg_widths.end());
    auto pct = [&](std::size_t num) -> int {
        if (primary_dlg_widths.empty()) return 0;
        return primary_dlg_widths[(primary_dlg_widths.size() - 1u) * num / kPercentDenominator];
    };

    std::string report =
        "rows=" + std::to_string(items.size()) + "\n" +
        "dropped_cp932_keys=" + std::to_string(dropped_cp932_keys) + "\n" +
        "faces_swept=" + std::to_string(active_faces.size()) + "\n" +
        "misses=" + std::to_string(misses) + "\n" +
        "horiz_overflows=" + std::to_string(horiz_overflows) + "\n" +
        "vert_overflows=" + std::to_string(vert_overflows) + "\n" +
        "truncations=" + std::to_string(truncations) + "\n" +
        "style_leaks=" + std::to_string(style_leaks) + "\n" +
        "restore_failures=" + std::to_string(restore_failures) + "\n" +
        "p95_width_px=" + std::to_string(pct(kP95Numerator)) + "\n" +
        "p99_width_px=" + std::to_string(pct(kP99Numerator)) + "\n" +
        "max_width_px=" + std::to_string(max_width_px) + "\n" +
        "max_height_px=" + std::to_string(max_height_px) + "\n" +
        "max_rows=" + std::to_string(max_rows) + "\n" +
        "stepdowns=" + std::to_string(total_stepdowns) + "\n" +
        "dialogue_max_width_px=" + std::to_string(dlg_max_w) + "\n" +
        "dialogue_max_height_px=" + std::to_string(dlg_max_h) + "\n" +
        "dialogue_stepdowns=" + std::to_string(dialogue_stepdowns) + "\n" +
        "backlog_max_width_px=" + std::to_string(log_max_w) + "\n" +
        "backlog_max_height_px=" + std::to_string(log_max_h) + "\n" +
        "backlog_stepdowns=" + std::to_string(backlog_stepdowns) + "\n" +
        "script_probes=" + std::to_string(script_probes) + "\n" +
        "script_misses=" + std::to_string(script_misses) + "\n" +
        "script_dirty=" + std::to_string(script_dirty) + "\n";
    for (std::size_t i = 0u; i < failure_samples.size(); ++i) {
        report += "sample_" + std::to_string(i) + "=" + failure_samples[i] + "\n";
    }
    if (!WriteReportFile(report_path, report)) {
        return kExitReportWriteFailed;
    }

    const bool ok =
        dropped_cp932_keys == 0u && misses == 0u && horiz_overflows == 0u &&
        vert_overflows == 0u && truncations == 0u && style_leaks == 0u &&
        restore_failures == 0u && script_misses == 0u && script_dirty == 0u &&
        !items.empty() && !active_faces.empty();
    return ok ? kExitSuccess : kExitCorpusSweepFailed;
}

}  // namespace

int main() {
    try {
        const wchar_t* const cmdline = GetCommandLineW();
        if (cmdline == nullptr || *cmdline == L'\0') {
            return kExitBadArgs;
        }
        int wargc = 0;
        const std::unique_ptr<wchar_t*, LocalFreeDeleter> wargv(
            CommandLineToArgvW(cmdline, &wargc));
        if (!wargv || wargc < 3) {
            return kExitBadArgs;
        }

        const wchar_t* const dll_path = wargv.get()[1];

        if (wargc == 5 && std::wcscmp(wargv.get()[2], L"--sweep-archives") == 0) {
            return RunSweepArchivesMode(dll_path, fs::path(wargv.get()[3]), fs::path(wargv.get()[4]));
        }
        if (wargc == 6 && std::wcscmp(wargv.get()[2], L"--sweep-corpus") == 0) {
            return RunSweepCorpusMode(
                dll_path, fs::path(wargv.get()[3]), wargv.get()[4], fs::path(wargv.get()[5]));
        }
        if (wargc == 5 && std::wcscmp(wargv.get()[3], L"--verify-live-hooks") == 0) {
            std::string mmio_ascii;
            if (!WideToAscii(wargv.get()[2], mmio_ascii)) {
                return kExitBadArgs;
            }
            return RunVerifyLiveHooksMode(dll_path, mmio_ascii, fs::path(wargv.get()[4]));
        }
        if (wargc != 3) {
            return kExitBadArgs;
        }

        std::string mmio_file_ascii;
        if (!WideToAscii(wargv.get()[2], mmio_file_ascii)) {
            return kExitBadArgs;
        }

        const HMODULE loaded = LoadLibraryW(dll_path);
        if (loaded == nullptr) {
            return kExitLoadLibraryFailed;
        }
        if (!VerifyModuleMatchesPath(loaded, dll_path)) {
            FreeLibrary(loaded);
            return kExitWrongLoadedModule;
        }

        const int export_rc = ExerciseWinMmExports(loaded, mmio_file_ascii.c_str());
        if (export_rc != kExitSuccess) {
            FreeLibrary(loaded);
            return export_rc;
        }

        if (!FreeLibrary(loaded)) {
            return kExitFreeLibraryFailed;
        }
        return kExitSuccess;
    } catch (...) {
        return kExitException;
    }
}
