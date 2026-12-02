// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Runtime translator and locale-collation IAT hooks for FAVORITE / FVP
// (Sakura.exe, さくら、もゆ。 -as the Night's, Reincarnation-).
//
// Two hooks are installed once Sakura.exe's runtime-decrypted image appears:
//   1. Inline detour at RVA 0x00033610 (FUN_00433610, TextPrint CP932 glyph
//      walker) to substitute translated English strings wrapped with FVP's
//      native '~' (0x7E) newline using real Win32 GDI GetGlyphOutlineA metrics
//      and a per-line dynamic FvpTextStyle snapshot restored after each call.
//   2. IAT hooks on Sakura.exe's KERNEL32!lstrcmpiA (RVA 0x0005D0DC) and
//      KERNEL32!lstrcmpA (RVA 0x0005D088) so archive TOC binary search
//      (FUN_00441F60) and VM string comparisons always use Japanese (ja-JP,
//      LCID 0x0411) CP932 collation regardless of Windows user/system locale.

#include "translator.h"

#include "engine_scout.h"
#include "log.h"
#include "translator_logic.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

constexpr std::size_t kTextHookLen = 5u;
constexpr BYTE kTextHookPrologue[kTextHookLen] = {
    0x83u, 0xECu, 0x0Cu,  // sub esp, 0Ch
    0x55u,                // push ebp
    0x56u,                // push esi
};

constexpr std::size_t kTrampolineAllocBytes = 256u;
constexpr std::size_t kTrampolineCodeBytes = kTextHookLen + 5u;
constexpr BYTE kJmpRel32Opcode = 0xE9u;
constexpr std::size_t kIndirectCallLen = 6u;
constexpr BYTE kIndirectCallOpcode0 = 0xFFu;
constexpr BYTE kIndirectCallOpcode1 = 0x15u;
constexpr std::size_t kIndirectCallImmOffset = 2u;

constexpr int kMinSaneTextBufDimensionPx = 8;
constexpr int kMaxSaneTextBufDimensionPx = 4096;
constexpr std::size_t kMaxFontFaceScanBytes = 64u;
constexpr int kMaxDetailedStepdownLogs = 20;

constexpr std::size_t kInitialPathBufferChars = MAX_PATH;
constexpr std::size_t kMaxExtendedPathChars = 32768u;
constexpr std::size_t kPathBufferGrowthFactor = 2u;
constexpr std::wstring_view kDefaultTsvFileName = L"translation_table.tsv";
constexpr const wchar_t* kGameExeBaseName = L"Sakura.exe";
constexpr const wchar_t* kDumpRuntimeEnvVar = L"VN_DUMP_RUNTIME";
constexpr const wchar_t* kUnsupportedLocaleDialogTitle =
    L"Sakura, Moyu. - Unsupported Windows Locale";
constexpr std::size_t kEnvFlagBufferChars = 8u;
constexpr std::size_t kEnvCodePageBufferChars = 32u;
constexpr unsigned int kDecimalRadix = 10u;

constexpr std::size_t kSingleByteElementSize = 1u;
constexpr long kFileStartOffset = 0L;
constexpr long kEmptyOrFailedTellSize = 0L;
constexpr std::size_t kMapReserveMultiplier = 2u;
constexpr int kMaxLoggedSampleEntries = 5;

constexpr int kMaxDetailedMissLogs = 100;
constexpr int kPeriodicMissLogStride = 50;
constexpr int kMaxDetailedHitLogs = 50;
constexpr int kPeriodicHitLogStride = 100;
constexpr std::size_t kLogSnippetMaxBytes = 81u;
constexpr std::size_t kMaxRecentMainBoxEntries = 512u;
constexpr unsigned char kCp932Lead1Min = 0x81u;
constexpr unsigned char kCp932Lead1Max = 0x9Fu;
constexpr unsigned char kCp932Lead2Min = 0xE0u;
constexpr unsigned char kCp932Lead2Max = 0xFCu;
constexpr unsigned char kCp932PunctLead = 0x81u;
constexpr unsigned char kCp932IdeographicSpaceTrail = 0x40u;
constexpr unsigned char kCp932KagiOpenTrail = 0x75u;
constexpr unsigned char kCp932NijuuOpenTrail = 0x77u;
constexpr DWORD kWritablePageProtectMask =
    PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY;

struct BoundedMainBoxCache {
    std::unordered_map<std::string, std::string> entries;
    std::array<std::string, kMaxRecentMainBoxEntries> ring{};
    std::size_t write_idx = 0u;

    void Record(const std::string& cur_norm, const std::string& en) {
        if (cur_norm.empty()) {
            return;
        }
        const auto it = entries.find(cur_norm);
        if (it != entries.end()) {
            it->second = en;
            return;
        }
        if (entries.size() >= kMaxRecentMainBoxEntries && !ring[write_idx].empty()) {
            entries.erase(ring[write_idx]);
        }
        ring[write_idx] = cur_norm;
        write_idx = (write_idx + 1u) % kMaxRecentMainBoxEntries;
        entries.emplace(cur_norm, en);
    }

    const std::string* Find(const std::string& cur_norm) const {
        const auto it = entries.find(cur_norm);
        return (it != entries.end()) ? &it->second : nullptr;
    }

    void Clear() {
        entries.clear();
        for (std::string& slot : ring) {
            slot.clear();
        }
        write_idx = 0u;
    }
};

struct RuntimeMeasurerHolder {
    std::mutex mutex;
    std::shared_ptr<translator_logic::GdiFvpGlyphMeasurer> measurer;
};

std::mutex g_translatorMutex;
translator_logic::TranslationMap g_translations;
bool g_translationsLoaded = false;
favorite_runtime::TranslationCounters g_counters{};
translator_logic::DialogueContextRing g_dialogueRing;
BoundedMainBoxCache g_lastResolvedMainBox;

char g_transPool[favorite_runtime::kTransPoolSlotCount]
                [favorite_runtime::kTransPoolSlotBytes]{};
std::size_t g_transPoolIdx = 0u;

// Intentionally immortal heap holder: on process exit (DLL_PROCESS_DETACH with
// lpReserved != nullptr), CRT static teardown runs under the Windows loader
// lock where calling gdi32!DeleteDC is unsafe. Explicit FreeLibrary and
// ResetTranslatorState() release the GDI DC via ReleaseRuntimeGdiResources().
std::once_flag g_measurerHolderOnce;
std::atomic<RuntimeMeasurerHolder*> g_measurerHolder{nullptr};

std::mutex g_hookMutex;
std::atomic<bool> g_engineHooksInstalled{false};
std::atomic<bool> g_hooksConfirmedAtArchiveOpen{false};
std::atomic<bool> g_codePageChecked{false};
std::atomic<bool> g_codePageUnsupported{false};
std::atomic<favorite_runtime::OriginalTextPrintFn> g_origTextPrint{nullptr};
std::atomic<const BYTE*> g_hookedModuleBase{nullptr};
std::atomic<bool> g_loggedFirstLayout{false};
bool g_textHookInstalled = false;
bool g_runtimeDumpAttempted = false;
BYTE* g_hookSite = nullptr;
BYTE* g_trampoline = nullptr;

bool IsEnvFlagOne(const wchar_t* env_var) noexcept {
    wchar_t value[kEnvFlagBufferChars]{};
    const DWORD len = GetEnvironmentVariableW(
        env_var, value, static_cast<DWORD>(kEnvFlagBufferChars));
    return len == 1u && value[0] == L'1';
}

bool IsRuntimeDumpEnabled() noexcept {
    return IsEnvFlagOne(kDumpRuntimeEnvVar);
}

bool IsNoUiDialogEnabled() noexcept {
    return IsEnvFlagOne(favorite_runtime::kNoUiDialogEnvVar);
}

bool TryReadSimulatedCodePage(unsigned int& out_acp) noexcept {
    wchar_t value[kEnvCodePageBufferChars]{};
    const DWORD len = GetEnvironmentVariableW(
        favorite_runtime::kSimulateAcpEnvVar,
        value,
        static_cast<DWORD>(kEnvCodePageBufferChars));
    if (len == 0u || len >= kEnvCodePageBufferChars) {
        return false;
    }

    unsigned int parsed = 0u;
    for (DWORD i = 0u; i < len; ++i) {
        const wchar_t ch = value[i];
        if (ch < L'0' || ch > L'9') {
            return false;
        }
        const unsigned int digit = static_cast<unsigned int>(ch - L'0');
        if (parsed > (UINT_MAX - digit) / kDecimalRadix) {
            return false;
        }
        parsed = parsed * kDecimalRadix + digit;
    }
    out_acp = parsed;
    return true;
}

std::wstring QueryHostExecutablePathWide() {
    std::size_t capacity = kInitialPathBufferChars;
    while (capacity <= kMaxExtendedPathChars) {
        std::wstring buf(capacity, L'\0');
        const DWORD len = GetModuleFileNameW(
            nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0u) {
            return {};
        }
        if (len < buf.size()) {
            buf.resize(static_cast<std::size_t>(len));
            return buf;
        }
        if (capacity == kMaxExtendedPathChars) {
            break;
        }
        capacity = (std::min)(capacity * kPathBufferGrowthFactor, kMaxExtendedPathChars);
    }
    return {};
}

bool IsHostExecutableNamedSakura() {
    const std::wstring exe_path = QueryHostExecutablePathWide();
    if (exe_path.empty()) {
        return false;
    }
    const std::size_t sep = exe_path.find_last_of(L"\\/");
    const wchar_t* const base_name =
        (sep == std::wstring::npos) ? exe_path.c_str() : (exe_path.c_str() + sep + 1u);
    return _wcsicmp(base_name, kGameExeBaseName) == 0;
}

bool IsMemoryRangeAccessible(const void* ptr,
                             std::size_t len,
                             DWORD required_protect_mask) noexcept {
    if (ptr == nullptr || len == 0u) {
        return false;
    }
    const auto start = reinterpret_cast<std::uintptr_t>(ptr);
    if (len > static_cast<std::size_t>(~std::uintptr_t{0u}) - start) {
        return false;
    }
    const std::uintptr_t end = start + len;
    std::uintptr_t cursor = start;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi)) == 0u) {
            return false;
        }
        if (mbi.State != MEM_COMMIT) {
            return false;
        }
        if ((mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
            return false;
        }
        if (required_protect_mask != 0u &&
            (mbi.Protect & required_protect_mask) == 0u) {
            return false;
        }
        const auto region_base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const std::uintptr_t region_end = region_base + mbi.RegionSize;
        if (region_end <= cursor) {
            return false;
        }
        cursor = region_end;
    }
    return true;
}

bool IsReadableRange(const void* ptr, std::size_t len) noexcept {
    return IsMemoryRangeAccessible(ptr, len, 0u);
}

bool IsWritableRange(const void* ptr, std::size_t len) noexcept {
    return IsMemoryRangeAccessible(ptr, len, kWritablePageProtectMask);
}

bool IsRangeInModule(const BYTE* module_base,
                     std::size_t image_size,
                     DWORD rva,
                     std::size_t len) noexcept {
    if (module_base == nullptr || len == 0u) {
        return false;
    }
    if (image_size > 0u) {
        const auto rva_sz = static_cast<std::size_t>(rva);
        if (rva_sz > image_size || len > image_size - rva_sz) {
            return false;
        }
    }
    return IsReadableRange(module_base + rva, len);
}

bool VerifyIndirectCallSite(const BYTE* module_base,
                            std::size_t image_size,
                            DWORD call_rva,
                            DWORD iat_rva) noexcept {
    if (!IsRangeInModule(module_base, image_size, call_rva, kIndirectCallLen)) {
        return false;
    }
    const BYTE* const site = module_base + call_rva;
    if (site[0] != kIndirectCallOpcode0 || site[1] != kIndirectCallOpcode1) {
        return false;
    }
    std::uint32_t target_va = 0u;
    std::memcpy(&target_va, site + kIndirectCallImmOffset, sizeof(target_va));

    const std::uint32_t canonical_va =
        static_cast<std::uint32_t>(favorite_runtime::kCanonicalSakuraImageBase + iat_rva);
    const std::uint32_t relocated_va = static_cast<std::uint32_t>(
        reinterpret_cast<std::uintptr_t>(module_base) + iat_rva);
    return target_va == canonical_va || target_va == relocated_va;
}

bool PatchIatSlot(BYTE* module_base,
                  std::size_t image_size,
                  DWORD iat_rva,
                  void* replacement,
                  const char* symbol_name) {
    if (!IsRangeInModule(module_base, image_size, iat_rva, sizeof(std::uintptr_t))) {
        return false;
    }
    BYTE* const slot = module_base + iat_rva;
    std::uintptr_t current_va = 0u;
    std::memcpy(&current_va, slot, sizeof(current_va));

    const auto replacement_va = reinterpret_cast<std::uintptr_t>(replacement);
    if (current_va == replacement_va) {
        return true;
    }
    if (current_va < favorite_runtime::kMinResolvedFunctionAddress) {
        return false;
    }

    DWORD old_protect = 0u;
    if (!VirtualProtect(slot, sizeof(std::uintptr_t), PAGE_READWRITE, &old_protect)) {
        Log("LOCALE IAT HOOK: VirtualProtect failed for %s at RVA 0x%X",
            symbol_name, iat_rva);
        return false;
    }
    InterlockedExchange(reinterpret_cast<volatile LONG*>(slot),
                        static_cast<LONG>(replacement_va));
    DWORD dummy = 0u;
    VirtualProtect(slot, sizeof(std::uintptr_t), old_protect, &dummy);

    Log("LOCALE IAT HOOK: patched %s at RVA 0x%X (0x%08X -> 0x%08X)",
        symbol_name,
        iat_rva,
        static_cast<DWORD>(current_va),
        static_cast<DWORD>(replacement_va));
    return true;
}

// REQUIRES: g_translatorMutex is held.
char* AllocTransSlotLocked() noexcept {
    const std::size_t idx = g_transPoolIdx;
    g_transPoolIdx = (g_transPoolIdx + 1u) % favorite_runtime::kTransPoolSlotCount;
    return g_transPool[idx];
}

void CopySnippet(char (&dst)[kLogSnippetMaxBytes], const char* src, std::size_t len) noexcept {
    const std::size_t take = (std::min)(len, kLogSnippetMaxBytes - 1u);
    if (take > 0u) {
        std::memcpy(dst, src, take);
    }
    dst[take] = '\0';
}

std::wstring QueryExecutableSiblingPathWide(std::wstring_view sibling_name) {
    const std::wstring exe_path = QueryHostExecutablePathWide();
    if (exe_path.empty()) {
        return std::wstring(sibling_name);
    }
    const std::size_t sep = exe_path.find_last_of(L"\\/");
    if (sep == std::wstring::npos) {
        return std::wstring(sibling_name);
    }
    std::wstring out = exe_path.substr(0u, sep + 1u);
    out.append(sibling_name);
    return out;
}

RuntimeMeasurerHolder& GetOrCreateMeasurerHolder() {
    std::call_once(g_measurerHolderOnce, []() {
        g_measurerHolder.store(
            new RuntimeMeasurerHolder(), std::memory_order_release);
    });
    return *g_measurerHolder.load(std::memory_order_acquire);
}

std::shared_ptr<translator_logic::GdiFvpGlyphMeasurer> AcquireRuntimeMeasurer() {
    RuntimeMeasurerHolder& holder = GetOrCreateMeasurerHolder();
    std::lock_guard<std::mutex> lock(holder.mutex);
    if (!holder.measurer) {
        holder.measurer = std::make_shared<translator_logic::GdiFvpGlyphMeasurer>();
    }
    return holder.measurer;
}

bool TryReadCStringSafe(const char* ptr, std::size_t max_bytes, std::string& out) {
    out.clear();
    if (ptr == nullptr || max_bytes == 0u) {
        return false;
    }
    for (std::size_t i = 0u; i < max_bytes; ++i) {
        if (!IsReadableRange(ptr + i, 1u)) {
            out.clear();
            return false;
        }
        const char ch = ptr[i];
        if (ch == '\0') {
            return !out.empty();
        }
        out.push_back(ch);
    }
    out.clear();
    return false;
}

std::string ResolveEngineFontFaceSafe(const BYTE* module_base,
                                      std::int16_t font_id) {
    const std::string_view builtin =
        translator_logic::ResolveBuiltinFvpFontFace(font_id);
    if (!builtin.empty()) {
        return std::string(builtin);
    }

    if (module_base == nullptr ||
        !IsReadableRange(module_base + favorite_runtime::kEngineGlobalPtrRva,
                         sizeof(const BYTE*))) {
        return std::string(translator_logic::kCp932FaceMsGothic);
    }

    const BYTE* engine_ptr = nullptr;
    std::memcpy(&engine_ptr,
                module_base + favorite_runtime::kEngineGlobalPtrRva,
                sizeof(engine_ptr));
    if (engine_ptr == nullptr) {
        return std::string(translator_logic::kCp932FaceMsGothic);
    }

    if (font_id == translator_logic::kFvpFontIdGlobalDefault) {
        const BYTE* const face_slot =
            engine_ptr + favorite_runtime::kEngineGlobalFaceOffset;
        if (!IsReadableRange(face_slot, sizeof(const char*))) {
            return std::string(translator_logic::kCp932FaceMsGothic);
        }
        const char* face_ptr = nullptr;
        std::memcpy(&face_ptr, face_slot, sizeof(face_ptr));
        std::string face;
        if (TryReadCStringSafe(face_ptr, kMaxFontFaceScanBytes, face)) {
            return face;
        }
        return std::string(translator_logic::kCp932FaceMsGothic);
    }

    if (font_id >= 0) {
        const BYTE* const list_slot =
            engine_ptr + favorite_runtime::kEngineFontListOffset;
        if (!IsReadableRange(list_slot, sizeof(const BYTE*))) {
            return std::string(translator_logic::kCp932FaceMsGothic);
        }
        const BYTE* font_list = nullptr;
        std::memcpy(&font_list, list_slot, sizeof(font_list));
        if (font_list == nullptr ||
            !IsReadableRange(font_list + favorite_runtime::kFontListVecBeginOffset,
                             sizeof(const char**) * 2u)) {
            return std::string(translator_logic::kCp932FaceMsGothic);
        }
        const char* const* vec_begin = nullptr;
        const char* const* vec_end = nullptr;
        std::memcpy(&vec_begin,
                    font_list + favorite_runtime::kFontListVecBeginOffset,
                    sizeof(vec_begin));
        std::memcpy(&vec_end,
                    font_list + favorite_runtime::kFontListVecEndOffset,
                    sizeof(vec_end));
        if (vec_begin != nullptr && vec_end > vec_begin) {
            const auto count = static_cast<std::size_t>(vec_end - vec_begin);
            const auto idx = static_cast<std::size_t>(font_id);
            if (idx < count && IsReadableRange(vec_begin + idx, sizeof(const char*))) {
                const char* face_ptr = nullptr;
                std::memcpy(&face_ptr, vec_begin + idx, sizeof(face_ptr));
                std::string face;
                if (TryReadCStringSafe(face_ptr, kMaxFontFaceScanBytes, face)) {
                    return face;
                }
            }
        }
    }

    return std::string(translator_logic::kCp932FaceMsGothic);
}

bool TryReadTextBoxMetrics(const void* text_obj,
                           const BYTE* module_base,
                           translator_logic::FvpTextBoxMetrics& out) {
    if (text_obj == nullptr ||
        !IsReadableRange(text_obj, translator_logic::kFvpTextObjMinReadableBytes)) {
        return false;
    }

    const auto* const obj = static_cast<const BYTE*>(text_obj);
    if (!IsWritableRange(obj + translator_logic::kFvpTextObjStyleOffset,
                         sizeof(translator_logic::FvpTextStyle))) {
        return false;
    }

    std::int16_t buf_w = 0;
    std::int16_t buf_h = 0;
    std::int16_t cur_x = 0;
    std::int16_t cur_y = 0;
    translator_logic::FvpTextStyle style{};

    std::memcpy(&buf_w, obj + translator_logic::kFvpTextObjBufWidthOffset, sizeof(buf_w));
    std::memcpy(&buf_h, obj + translator_logic::kFvpTextObjBufHeightOffset, sizeof(buf_h));
    std::memcpy(&cur_x, obj + translator_logic::kFvpTextObjCursorXOffset, sizeof(cur_x));
    std::memcpy(&cur_y, obj + translator_logic::kFvpTextObjCursorYOffset, sizeof(cur_y));
    std::memcpy(&style, obj + translator_logic::kFvpTextObjStyleOffset, sizeof(style));

    if (buf_w < kMinSaneTextBufDimensionPx || buf_w > kMaxSaneTextBufDimensionPx ||
        buf_h < kMinSaneTextBufDimensionPx || buf_h > kMaxSaneTextBufDimensionPx) {
        return false;
    }

    out.buf_width = static_cast<int>(buf_w);
    out.buf_height = static_cast<int>(buf_h);
    out.cursor_x = static_cast<int>(cur_x);
    out.cursor_y = static_cast<int>(cur_y);
    out.style = style;
    out.resolved_global_face = ResolveEngineFontFaceSafe(module_base, style.font_id);
    return true;
}

static_assert(std::is_trivially_copyable_v<translator_logic::FvpTextStyle>,
              "FvpTextStyle must be trivially copyable for SEH __finally restoration");
static_assert(std::is_trivially_destructible_v<translator_logic::FvpTextStyle>,
              "FvpTextStyle must be trivially destructible for SEH __finally restoration");

// Temporarily replaces [TextObj + 0x590] with replacement for the duration of
// FUN_00433610 and restores the saved 40-byte template inside an SEH __finally
// block so restoration runs on normal return, C++ exceptions, and Win32 SEH
// faults alike (even under /EHsc).
__declspec(noinline)
void InvokeOrigWithTemporaryStyle(
    void* text_obj,
    const translator_logic::FvpTextStyle* replacement,
    const char* text_ptr,
    favorite_runtime::OriginalTextPrintFn orig_fn,
    bool* out_orig_invoked) {
    if (text_obj == nullptr || replacement == nullptr || orig_fn == nullptr) {
        return;
    }
    BYTE* const style_dst =
        static_cast<BYTE*>(text_obj) + translator_logic::kFvpTextObjStyleOffset;
    translator_logic::FvpTextStyle saved{};
    std::memcpy(&saved, style_dst, sizeof(saved));
    std::memcpy(style_dst, replacement, sizeof(*replacement));
    __try {
        if (out_orig_invoked != nullptr) {
            *out_orig_invoked = true;
        }
        orig_fn(text_obj, nullptr, text_ptr);
    } __finally {
        std::memcpy(style_dst, &saved, sizeof(saved));
    }
}

constexpr bool IsMainDialogueSurface(
    const translator_logic::FvpTextBoxMetrics& box) noexcept {
    return (box.buf_width == translator_logic::kFvpDialogueBufWidthPx &&
            box.buf_height == translator_logic::kFvpDialogueBufHeightPx) ||
           (box.buf_width == translator_logic::kFvpNvlBufWidthPx &&
            box.buf_height == translator_logic::kFvpNvlBufHeightPx);
}

constexpr bool IsBacklogSurface(
    const translator_logic::FvpTextBoxMetrics& box) noexcept {
    return box.buf_width == translator_logic::kFvpBacklogBufWidthPx &&
           box.buf_height == translator_logic::kFvpBacklogBufHeightPx;
}

bool IsCp932Lead(unsigned char b) noexcept {
    return (b >= kCp932Lead1Min && b <= kCp932Lead1Max) ||
           (b >= kCp932Lead2Min && b <= kCp932Lead2Max);
}

bool IsAsciiSpaceChar(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Identifies speaker-badge strings padded on both sides with whitespace
// (`"　クロ　"`, `"　 ？？？ 　"`, `"　　ぼく　　"`) and lacking outer corner
// brackets when invoked without a `TextObj` surface (`FavoriteTranslateText`).
bool IsPaddedBadgeWithoutCornerBrackets(const char* src, std::size_t len) noexcept {
    if (src == nullptr || len == 0u) {
        return false;
    }
    struct ByteSpan {
        std::size_t off = 0u;
        std::size_t sz = 0u;
    };
    std::vector<ByteSpan> spans;
    spans.reserve(len);
    for (std::size_t i = 0u; i < len;) {
        const auto b = static_cast<unsigned char>(src[i]);
        if (IsCp932Lead(b) && i + 1u < len) {
            spans.push_back({i, 2u});
            i += 2u;
        } else {
            spans.push_back({i, 1u});
            ++i;
        }
    }
    auto is_ws = [&](const ByteSpan& sp) noexcept {
        if (sp.sz == 1u) {
            return IsAsciiSpaceChar(src[sp.off]);
        }
        return static_cast<unsigned char>(src[sp.off]) == kCp932PunctLead &&
               static_cast<unsigned char>(src[sp.off + 1u]) == kCp932IdeographicSpaceTrail;
    };
    std::size_t lo = 0u;
    std::size_t hi = spans.size();
    while (lo < hi && is_ws(spans[lo])) {
        ++lo;
    }
    while (lo < hi && is_ws(spans[hi - 1u])) {
        --hi;
    }
    if (lo == 0u || hi == spans.size() || lo >= hi) {
        return false;
    }
    if (spans[lo].sz == 2u &&
        static_cast<unsigned char>(src[spans[lo].off]) == kCp932PunctLead) {
        const auto trail = static_cast<unsigned char>(src[spans[lo].off + 1u]);
        if (trail == kCp932KagiOpenTrail || trail == kCp932NijuuOpenTrail) {
            return false;
        }
    }
    return true;
}

struct LookupOutcome {
    bool catalog_loaded = false;
    bool hit = false;
    bool was_norm_hit = false;
    bool was_context_hit = false;
    bool should_log_miss = false;
    bool should_log_hit = false;
    bool had_norm_attempt = false;
    int log_event_num = 0;
    int log_hook_num = 0;
    char log_src[kLogSnippetMaxBytes]{};
    char log_aux[kLogSnippetMaxBytes]{};
    std::string translated_en;
};

LookupOutcome LookupCatalogEntry(const char* src,
                                 std::size_t src_len,
                                 const translator_logic::FvpTextBoxMetrics* box,
                                 bool use_stream_context) {
    LookupOutcome outcome{};
    std::lock_guard<std::mutex> lock(g_translatorMutex);
    if (!g_translationsLoaded) {
        return outcome;
    }
    outcome.catalog_loaded = true;
    ++g_counters.hook_hits;

    const std::string key(src, src_len);
    std::string norm;
    const std::string* en = nullptr;

    if (!use_stream_context ||
        key.find(translator_logic::kContextKeySeparator) != std::string::npos) {
        norm = translator_logic::NormalizeCp932LookupKey(src, src_len);
        en = translator_logic::FindTranslationContextual(
            g_translations, {}, key, norm, &outcome.was_context_hit, &outcome.was_norm_hit);
    } else {
        norm = translator_logic::NormalizeCp932LookupKey(src, src_len);
        if (box != nullptr) {
            if (IsMainDialogueSurface(*box)) {
                const std::string_view prev_norm =
                    g_dialogueRing.ObserveMainDialogueTurn(norm);
                en = translator_logic::FindTranslationContextual(
                    g_translations,
                    prev_norm,
                    key,
                    norm,
                    &outcome.was_context_hit,
                    &outcome.was_norm_hit);
                if (en != nullptr && !norm.empty()) {
                    g_lastResolvedMainBox.Record(norm, *en);
                }
            } else if (IsBacklogSurface(*box)) {
                if (!norm.empty()) {
                    en = g_lastResolvedMainBox.Find(norm);
                    if (en != nullptr) {
                        outcome.was_norm_hit = (norm.size() != src_len);
                    }
                }
                if (en == nullptr) {
                    en = translator_logic::FindTranslationContextual(
                        g_translations,
                        {},
                        key,
                        norm,
                        &outcome.was_context_hit,
                        &outcome.was_norm_hit);
                }
            } else {
                en = translator_logic::FindTranslationContextual(
                    g_translations,
                    {},
                    key,
                    norm,
                    &outcome.was_context_hit,
                    &outcome.was_norm_hit);
            }
        } else if (IsPaddedBadgeWithoutCornerBrackets(src, src_len)) {
            en = translator_logic::FindTranslationContextual(
                g_translations,
                {},
                key,
                norm,
                &outcome.was_context_hit,
                &outcome.was_norm_hit);
        } else {
            const std::string_view prev_norm =
                g_dialogueRing.ObserveMainDialogueTurn(norm);
            en = translator_logic::FindTranslationContextual(
                g_translations,
                prev_norm,
                key,
                norm,
                &outcome.was_context_hit,
                &outcome.was_norm_hit);
            if (en != nullptr && !norm.empty()) {
                g_lastResolvedMainBox.Record(norm, *en);
            }
        }
    }

    if (en == nullptr) {
        ++g_counters.miss_hits;
        if (g_counters.miss_hits <= kMaxDetailedMissLogs ||
            (g_counters.miss_hits % kPeriodicMissLogStride) == 0) {
            outcome.should_log_miss = true;
            outcome.log_event_num = g_counters.miss_hits;
            outcome.log_hook_num = g_counters.hook_hits;
            CopySnippet(outcome.log_src, src, src_len);
            if (!norm.empty() && norm.size() != src_len) {
                outcome.had_norm_attempt = true;
                CopySnippet(outcome.log_aux, norm.data(), norm.size());
            }
        }
        return outcome;
    }

    outcome.hit = true;
    outcome.translated_en = *en;
    if (outcome.was_context_hit) {
        ++g_counters.context_hits;
    }
    if (outcome.was_norm_hit) {
        ++g_counters.norm_hits;
    } else {
        ++g_counters.exact_hits;
    }
    ++g_counters.translation_hits;

    if (g_counters.translation_hits <= kMaxDetailedHitLogs ||
        (g_counters.translation_hits % kPeriodicHitLogStride) == 0) {
        outcome.should_log_hit = true;
        outcome.log_event_num = g_counters.translation_hits;
        outcome.log_hook_num = g_counters.hook_hits;
        CopySnippet(outcome.log_src, src, src_len);
        CopySnippet(outcome.log_aux, outcome.translated_en.data(),
                    outcome.translated_en.size());
    }
    return outcome;
}

void EmitLookupLogs(const LookupOutcome& outcome, const char* rendered_override = nullptr,
                    std::size_t rendered_len = 0u) {
    if (outcome.should_log_miss) {
        if (outcome.had_norm_attempt) {
            Log("MISS #%d hook=#%d: [%.80s] (norm tried: [%.80s])",
                outcome.log_event_num, outcome.log_hook_num,
                outcome.log_src, outcome.log_aux);
        } else {
            Log("MISS #%d hook=#%d: [%.80s]",
                outcome.log_event_num, outcome.log_hook_num, outcome.log_src);
        }
        return;
    }
    if (!outcome.should_log_hit) {
        return;
    }
    char rendered_snip[kLogSnippetMaxBytes]{};
    const char* aux = outcome.log_aux;
    if (rendered_override != nullptr) {
        CopySnippet(rendered_snip, rendered_override, rendered_len);
        aux = rendered_snip;
    }
    Log("HIT  #%d hook=#%d %s: [%.60s] -> [%.60s]",
        outcome.log_event_num, outcome.log_hook_num,
        outcome.was_norm_hit ? "(norm)" : "(exact)",
        outcome.log_src, aux);
}

void RecordLayoutTelemetry(const translator_logic::FvpTextBoxMetrics& box,
                           const translator_logic::FvpLayoutResult& layout) {
    const int primary_size = static_cast<int>(translator_logic::kEnglishStyleTiers[0].font_size);
    const bool stepped_down =
        (static_cast<int>(box.style.font_size) >= primary_size) &&
        (static_cast<int>(layout.chosen_style.font_size) < primary_size);
    const bool overflowed = !layout.fits_box;

    int stepdown_num = 0;
    int overflow_num = 0;
    if (stepped_down || overflowed) {
        std::lock_guard<std::mutex> lock(g_translatorMutex);
        if (stepped_down) {
            stepdown_num = ++g_counters.tier_stepdowns;
        }
        if (overflowed) {
            overflow_num = ++g_counters.layout_overflows;
        }
    }

    if (!g_loggedFirstLayout.exchange(true, std::memory_order_acq_rel)) {
        Log("Layout: active pixel layout engine engaged (box=%dx%d usable=%dx%d "
            "font_id=%d size=%u->%u rows=%d px=%dx%d)",
            box.buf_width, box.buf_height,
            layout.usable_width_px, layout.effective_height_px,
            static_cast<int>(layout.chosen_style.font_id),
            static_cast<unsigned int>(box.style.font_size),
            static_cast<unsigned int>(layout.chosen_style.font_size),
            layout.row_count,
            layout.max_line_width_px,
            layout.total_height_px);
    } else if (stepped_down && stepdown_num <= kMaxDetailedStepdownLogs) {
        Log("Layout: stepdown #%d box=%dx%d size=%u->%u rows=%d px=%dx%d fits=%d",
            stepdown_num,
            box.buf_width, box.buf_height,
            static_cast<unsigned int>(box.style.font_size),
            static_cast<unsigned int>(layout.chosen_style.font_size),
            layout.row_count,
            layout.max_line_width_px,
            layout.total_height_px,
            layout.fits_box ? 1 : 0);
    }

    if (overflowed && overflow_num <= kMaxDetailedStepdownLogs) {
        Log("Layout: WARNING overflow #%d box=%dx%d size=%u rows=%d px=%dx%d limit=%dx%d",
            overflow_num,
            box.buf_width, box.buf_height,
            static_cast<unsigned int>(layout.chosen_style.font_size),
            layout.row_count,
            layout.max_line_width_px,
            layout.total_height_px,
            layout.usable_width_px,
            layout.effective_height_px);
    }
}

__declspec(noinline)
const char* TranslateTextInner(const char* src) {
    if (src == nullptr || !IsReadableRange(src, 1u) || src[0] == '\0') {
        return src;
    }

    const std::size_t src_len = std::strlen(src);
    const LookupOutcome outcome = LookupCatalogEntry(
        src, src_len, /*box=*/nullptr, /*use_stream_context=*/true);
    if (!outcome.catalog_loaded) {
        return src;
    }
    if (!outcome.hit) {
        EmitLookupLogs(outcome);
        return src;
    }

    const std::string wrapped = translator_logic::WrapAsciiToColumnGrid(
        outcome.translated_en, translator_logic::kDefaultFvpColumnGridWidth);
    char* slot = nullptr;
    std::size_t copy_len = 0u;
    {
        std::lock_guard<std::mutex> lock(g_translatorMutex);
        slot = AllocTransSlotLocked();
        copy_len = (std::min)(
            wrapped.size(), favorite_runtime::kTransPoolSlotBytes - 1u);
        std::memcpy(slot, wrapped.data(), copy_len);
        slot[copy_len] = '\0';
    }
    EmitLookupLogs(outcome, slot, copy_len);
    return slot;
}

__declspec(noinline)
void OnTextPrintInner(void* text_obj,
                      const char* src,
                      favorite_runtime::OriginalTextPrintFn orig_fn,
                      translator_logic::IFvpGlyphMeasurer* custom_measurer,
                      bool* out_orig_invoked) {
    if (orig_fn == nullptr) {
        return;
    }
    auto invoke_orig = [&](const char* ptr) {
        if (out_orig_invoked != nullptr) {
            *out_orig_invoked = true;
        }
        orig_fn(text_obj, nullptr, ptr);
    };

    if (src == nullptr || !IsReadableRange(src, 1u) || src[0] == '\0') {
        invoke_orig(src);
        return;
    }

    const BYTE* const module_base =
        g_hookedModuleBase.load(std::memory_order_acquire);
    translator_logic::FvpTextBoxMetrics box{};
    const bool has_box = TryReadTextBoxMetrics(text_obj, module_base, box);

    const std::size_t src_len = std::strlen(src);
    const LookupOutcome outcome = LookupCatalogEntry(
        src, src_len, has_box ? &box : nullptr, /*use_stream_context=*/true);
    if (!outcome.catalog_loaded || !outcome.hit) {
        if (outcome.catalog_loaded) {
            EmitLookupLogs(outcome);
        }
        invoke_orig(src);
        return;
    }

    if (!has_box) {
        EmitLookupLogs(outcome);
        invoke_orig(outcome.translated_en.c_str());
        return;
    }

    std::shared_ptr<translator_logic::GdiFvpGlyphMeasurer> owned_measurer;
    translator_logic::IFvpGlyphMeasurer* measurer = custom_measurer;
    if (measurer == nullptr) {
        owned_measurer = AcquireRuntimeMeasurer();
        measurer = owned_measurer.get();
    }

    const translator_logic::FvpLayoutResult layout =
        translator_logic::LayoutEnglishForFvpBox(outcome.translated_en, box, *measurer);
    RecordLayoutTelemetry(box, layout);
    EmitLookupLogs(outcome,
                   layout.wrapped_cp932_text.data(),
                   layout.wrapped_cp932_text.size());

    InvokeOrigWithTemporaryStyle(text_obj,
                                 &layout.chosen_style,
                                 layout.wrapped_cp932_text.c_str(),
                                 orig_fn,
                                 out_orig_invoked);
}

// REQUIRES: g_hookMutex is held.
bool InstallTextHookLocked(BYTE* base) {
    if (base == nullptr) {
        return false;
    }
    BYTE* const hook_site = base + favorite_runtime::kTextPrintHookRva;
    if (!IsReadableRange(hook_site, kTextHookLen)) {
        return false;
    }

    const auto detour_addr =
        reinterpret_cast<std::uintptr_t>(&FavoriteTextPrintDetour);
    if (g_textHookInstalled && g_hookSite == hook_site && g_trampoline != nullptr &&
        g_origTextPrint.load(std::memory_order_acquire) != nullptr &&
        hook_site[0] == kJmpRel32Opcode) {
        DWORD rel = 0u;
        std::memcpy(&rel, hook_site + 1u, sizeof(rel));
        const DWORD expected_rel =
            static_cast<DWORD>(detour_addr -
                               reinterpret_cast<std::uintptr_t>(hook_site + kTextHookLen));
        if (rel == expected_rel) {
            return true;
        }
    }

    if (std::memcmp(hook_site, kTextHookPrologue, kTextHookLen) != 0) {
        return false;
    }

    if (g_trampoline == nullptr) {
        g_trampoline = static_cast<BYTE*>(VirtualAlloc(
            nullptr, kTrampolineAllocBytes,
            MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (g_trampoline == nullptr) {
            Log("TEXT HOOK: VirtualAlloc failed");
            return false;
        }
    }

    // Build a 10-byte original-prologue trampoline that executes FUN_00433610's
    // displaced 5 bytes and jumps back to hook_site + 5.
    BYTE* const return_addr = hook_site + kTextHookLen;
    BYTE* p = g_trampoline;
    std::memcpy(p, kTextHookPrologue, kTextHookLen);
    p += kTextHookLen;
    *p++ = kJmpRel32Opcode;
    const DWORD ret_rel =
        static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(return_addr) -
                           reinterpret_cast<std::uintptr_t>(p + 4u));
    std::memcpy(p, &ret_rel, sizeof(ret_rel));
    FlushInstructionCache(GetCurrentProcess(), g_trampoline, kTrampolineCodeBytes);

    // Publish the trampoline pointer and verified module base before patching.
    g_hookedModuleBase.store(base, std::memory_order_release);
    g_origTextPrint.store(
        reinterpret_cast<favorite_runtime::OriginalTextPrintFn>(g_trampoline),
        std::memory_order_release);

    DWORD old_protect = 0u;
    if (!VirtualProtect(hook_site, kTextHookLen, PAGE_EXECUTE_READWRITE, &old_protect)) {
        Log("TEXT HOOK: VirtualProtect failed");
        return false;
    }

    hook_site[0] = kJmpRel32Opcode;
    const DWORD jmp_rel =
        static_cast<DWORD>(detour_addr -
                           reinterpret_cast<std::uintptr_t>(hook_site + kTextHookLen));
    std::memcpy(hook_site + 1u, &jmp_rel, sizeof(jmp_rel));

    DWORD dummy = 0u;
    VirtualProtect(hook_site, kTextHookLen, old_protect, &dummy);
    FlushInstructionCache(GetCurrentProcess(), hook_site, kTextHookLen);

    g_hookSite = hook_site;
    g_textHookInstalled = true;
    Log("TEXT HOOK: installed at 0x%08X (RVA 0x%X), detour=0x%08X, trampoline=0x%08X",
        static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(hook_site)),
        favorite_runtime::kTextPrintHookRva,
        static_cast<DWORD>(detour_addr),
        static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(g_trampoline)));
    return true;
}

}  // namespace

namespace favorite_runtime {

bool LoadTranslationsFromPath(const wchar_t* tsv_path,
                              TranslationLoadStats* stats_out) {
    TranslationLoadStats stats{};
    auto finish_failed = [&]() {
        if (stats_out != nullptr) {
            *stats_out = stats;
        }
        return false;
    };

    if (tsv_path == nullptr || tsv_path[0] == L'\0') {
        return finish_failed();
    }

    using ScopedFile = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
    ScopedFile file(_wfopen(tsv_path, L"rb"), &std::fclose);
    if (!file) {
        Log("Translator: translation_table.tsv not found");
        return finish_failed();
    }

    if (std::fseek(file.get(), kFileStartOffset, SEEK_END) != 0) {
        return finish_failed();
    }
    const long size = std::ftell(file.get());
    if (size <= kEmptyOrFailedTellSize) {
        return finish_failed();
    }
    if (std::fseek(file.get(), kFileStartOffset, SEEK_SET) != 0) {
        return finish_failed();
    }

    std::vector<char> buf(static_cast<std::size_t>(size));
    const std::size_t bytes_read =
        std::fread(buf.data(), kSingleByteElementSize, buf.size(), file.get());
    file.reset();
    if (bytes_read == 0u) {
        return finish_failed();
    }

    translator_logic::TranslationMap utf8_map;
    stats.parsed_rows = translator_logic::ParseTsvBuffer(buf.data(), bytes_read, utf8_map);

    translator_logic::TranslationMap cp932_map;
    cp932_map.reserve(utf8_map.size() * kMapReserveMultiplier);
    for (const auto& kv : utf8_map) {
        std::string cp932_key;
        if (!translator_logic::Utf8ToCp932Strict(kv.first, cp932_key) ||
            cp932_key.empty()) {
            ++stats.dropped_rows;
            continue;
        }
        cp932_map.emplace(std::move(cp932_key), kv.second);
    }
    stats.unique_cp932_keys = cp932_map.size();
    if (cp932_map.empty()) {
        return finish_failed();
    }

    std::vector<std::pair<std::string, std::string>> samples;
    samples.reserve(static_cast<std::size_t>(kMaxLoggedSampleEntries));
    for (const auto& kv : cp932_map) {
        if (static_cast<int>(samples.size()) >= kMaxLoggedSampleEntries) {
            break;
        }
        samples.emplace_back(kv.first, kv.second);
    }

    {
        std::lock_guard<std::mutex> lock(g_translatorMutex);
        g_translations = std::move(cp932_map);
        g_translationsLoaded = true;
        g_dialogueRing.Reset();
        g_lastResolvedMainBox.Clear();
    }

    Log("Translator: loaded %d translations from translation_table.tsv "
        "(re-keyed UTF-8->CP932 strict, %d dropped, %zu unique CP932 keys)",
        stats.parsed_rows, stats.dropped_rows, stats.unique_cp932_keys);
    for (const auto& sample : samples) {
        Log("Translator: sample [%s] -> [%s]",
            sample.first.c_str(), sample.second.c_str());
    }

    if (stats_out != nullptr) {
        *stats_out = stats;
    }
    return true;
}

void ResetTranslatorState() {
    {
        std::lock_guard<std::mutex> lock(g_translatorMutex);
        g_translations.clear();
        g_translationsLoaded = false;
        g_counters = {};
        g_transPoolIdx = 0u;
        g_dialogueRing.Reset();
        g_lastResolvedMainBox.Clear();
    }
    g_loggedFirstLayout.store(false, std::memory_order_release);
    ReleaseRuntimeGdiResources();
}

TranslationCounters GetTranslationCounters() noexcept {
    std::lock_guard<std::mutex> lock(g_translatorMutex);
    return g_counters;
}

int WINAPI HookedFvpArchiveStrcmpiA(LPCSTR a, LPCSTR b) noexcept {
    return translator_logic::CompareCp932JaJp(a, b, /*ignore_case=*/true);
}

int WINAPI HookedFvpStrcmpA(LPCSTR a, LPCSTR b) noexcept {
    return translator_logic::CompareCp932JaJp(a, b, /*ignore_case=*/false);
}

LocaleIatHookResult InstallLocaleIatHooks(BYTE* module_base,
                                          std::size_t image_size) {
    LocaleIatHookResult result{};
    if (module_base == nullptr) {
        return result;
    }

    if (VerifyIndirectCallSite(module_base, image_size,
                               kArchiveCacheCmpCallRva, kLstrcmpiAIatRva) &&
        VerifyIndirectCallSite(module_base, image_size,
                               kArchiveBsearchCmpCallRva, kLstrcmpiAIatRva)) {
        result.lstrcmpi_patched = PatchIatSlot(
            module_base,
            image_size,
            kLstrcmpiAIatRva,
            reinterpret_cast<void*>(&HookedFvpArchiveStrcmpiA),
            "lstrcmpiA");
    }

    if (VerifyIndirectCallSite(module_base, image_size,
                               kSyscallBsearchCmpCallRva, kLstrcmpAIatRva)) {
        result.lstrcmp_patched = PatchIatSlot(
            module_base,
            image_size,
            kLstrcmpAIatRva,
            reinterpret_cast<void*>(&HookedFvpStrcmpA),
            "lstrcmpA");
    }

    return result;
}

bool EnsureEngineHooksInstalled() {
    if (g_engineHooksInstalled.load(std::memory_order_acquire)) {
        return true;
    }

    std::lock_guard<std::mutex> lock(g_hookMutex);
    if (g_engineHooksInstalled.load(std::memory_order_relaxed)) {
        return true;
    }

    BYTE* const base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    if (base == nullptr) {
        return false;
    }

    const bool text_ok = InstallTextHookLocked(base);
    const LocaleIatHookResult locale_res = InstallLocaleIatHooks(base, 0u);
    if (text_ok && locale_res.ok()) {
        g_engineHooksInstalled.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

unsigned int ResolveEffectiveHostCodePage() noexcept {
    unsigned int simulated_acp = 0u;
    if (TryReadSimulatedCodePage(simulated_acp)) {
        return simulated_acp;
    }
    return static_cast<unsigned int>(GetACP());
}

bool EnforceHostCodePage(unsigned int acp,
                         bool show_ui,
                         bool terminate_process,
                         std::wstring* message_out) {
    if (translator_logic::IsSupportedHostCodePage(acp)) {
        if (message_out != nullptr) {
            message_out->clear();
        }
        return true;
    }

    const std::wstring message =
        translator_logic::FormatUnsupportedCodePageMessage(acp);
    if (message_out != nullptr) {
        *message_out = message;
    }

    Log("FATAL: Unsupported Windows ANSI code page CP%u (Japanese CP%u required). "
        "Launch Sakura.exe with Locale Emulator or set Windows System Locale to "
        "Japanese (Japan).",
        acp,
        translator_logic::kRequiredJapaneseCodePage);

    if (show_ui) {
        MessageBoxW(nullptr,
                    message.c_str(),
                    kUnsupportedLocaleDialogTitle,
                    MB_OK | MB_ICONERROR);
    }
    if (terminate_process) {
        ExitProcess(kUnsupportedCodePageExitCode);
    }
    return false;
}

void EnsureEngineHooksInstalledForArchiveOpen() {
    if (g_hooksConfirmedAtArchiveOpen.load(std::memory_order_acquire) ||
        g_codePageUnsupported.load(std::memory_order_acquire)) {
        return;
    }

    bool need_code_page_fail_fast = false;
    unsigned int effective_acp = 0u;
    bool run_optional_scout = false;
    {
        std::lock_guard<std::mutex> lock(g_hookMutex);
        if (g_hooksConfirmedAtArchiveOpen.load(std::memory_order_relaxed) ||
            g_codePageUnsupported.load(std::memory_order_relaxed)) {
            return;
        }

        BYTE* const base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
        const bool text_ok = (base != nullptr) && InstallTextHookLocked(base);
        const LocaleIatHookResult locale_res =
            (base != nullptr) ? InstallLocaleIatHooks(base, 0u) : LocaleIatHookResult{};

        if (!g_codePageChecked.load(std::memory_order_relaxed)) {
            unsigned int simulated_acp = 0u;
            const bool has_sim_override = TryReadSimulatedCodePage(simulated_acp);
            const bool is_game_host =
                has_sim_override || text_ok || locale_res.lstrcmpi_patched ||
                IsHostExecutableNamedSakura();
            if (is_game_host) {
                g_codePageChecked.store(true, std::memory_order_release);
                effective_acp = has_sim_override
                                    ? simulated_acp
                                    : static_cast<unsigned int>(GetACP());
                if (!translator_logic::IsSupportedHostCodePage(effective_acp)) {
                    g_codePageUnsupported.store(true, std::memory_order_release);
                    need_code_page_fail_fast = true;
                }
            }
        }

        if (!need_code_page_fail_fast && text_ok && locale_res.ok()) {
            g_engineHooksInstalled.store(true, std::memory_order_release);
            g_hooksConfirmedAtArchiveOpen.store(true, std::memory_order_release);
            if (!g_runtimeDumpAttempted && IsRuntimeDumpEnabled()) {
                g_runtimeDumpAttempted = true;
                run_optional_scout = true;
            }
        }
    }

    if (need_code_page_fail_fast) {
        EnforceHostCodePage(effective_acp,
                            /*show_ui=*/!IsNoUiDialogEnabled(),
                            /*terminate_process=*/true,
                            nullptr);
        return;
    }

    if (run_optional_scout) {
        ScoutEngine();
    }
}

bool FavoriteLayoutTextForBox(
    const char* src_cp932,
    const translator_logic::FvpTextBoxMetrics& box,
    translator_logic::FvpLayoutResult& out,
    translator_logic::IFvpGlyphMeasurer* custom_measurer) {
    if (src_cp932 == nullptr || !IsReadableRange(src_cp932, 1u) || src_cp932[0] == '\0') {
        return false;
    }

    const std::size_t src_len = std::strlen(src_cp932);
    const LookupOutcome outcome = LookupCatalogEntry(
        src_cp932, src_len, &box, /*use_stream_context=*/false);
    if (!outcome.catalog_loaded || !outcome.hit) {
        if (outcome.catalog_loaded) {
            EmitLookupLogs(outcome);
        }
        return false;
    }

    std::shared_ptr<translator_logic::GdiFvpGlyphMeasurer> owned_measurer;
    translator_logic::IFvpGlyphMeasurer* measurer = custom_measurer;
    if (measurer == nullptr) {
        owned_measurer = AcquireRuntimeMeasurer();
        measurer = owned_measurer.get();
    }

    out = translator_logic::LayoutEnglishForFvpBox(outcome.translated_en, box, *measurer);
    RecordLayoutTelemetry(box, out);
    EmitLookupLogs(outcome,
                   out.wrapped_cp932_text.data(),
                   out.wrapped_cp932_text.size());
    return true;
}

void FavoriteOnTextPrint(
    void* text_obj,
    const char* src,
    OriginalTextPrintFn orig_fn,
    translator_logic::IFvpGlyphMeasurer* custom_measurer) {
    OnTextPrintInner(text_obj, src, orig_fn, custom_measurer, nullptr);
}

void ReleaseRuntimeGdiResources() noexcept {
    RuntimeMeasurerHolder* const holder =
        g_measurerHolder.load(std::memory_order_acquire);
    if (holder == nullptr) {
        return;
    }
    try {
        std::lock_guard<std::mutex> lock(holder->mutex);
        holder->measurer.reset();
    } catch (...) {
        // Never propagate exceptions across DllMain or noexcept teardown seams.
    }
}

}  // namespace favorite_runtime

extern "C" const char* __cdecl FavoriteTranslateText(const char* src) {
    __try {
        return TranslateTextInner(src);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        const auto counters = favorite_runtime::GetTranslationCounters();
        Log("Translator: EXCEPTION in FavoriteTranslateText, ptr=0x%p hit=%d",
            src, counters.hook_hits);
        return src;
    }
}

extern "C" void __fastcall FavoriteTextPrintDetour(void* text_obj,
                                                   void* /*unused_edx*/,
                                                   const char* src) {
    const favorite_runtime::OriginalTextPrintFn orig_fn =
        g_origTextPrint.load(std::memory_order_acquire);
    if (orig_fn == nullptr) {
        return;
    }

    bool orig_invoked = false;
    __try {
        OnTextPrintInner(text_obj, src, orig_fn, nullptr, &orig_invoked);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        const auto counters = favorite_runtime::GetTranslationCounters();
        Log("Translator: EXCEPTION in FavoriteTextPrintDetour, obj=0x%p ptr=0x%p hit=%d",
            text_obj, src, counters.hook_hits);
        if (!orig_invoked) {
            orig_fn(text_obj, nullptr, src);
        }
    }
}

void TranslatorInit() {
    const std::wstring tsv_path = QueryExecutableSiblingPathWide(kDefaultTsvFileName);
    favorite_runtime::LoadTranslationsFromPath(tsv_path.c_str(), nullptr);

    BYTE* const base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    Log("Translator: host base=0x%08X",
        static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(base)));

    // Try once synchronously in case the host image is already decrypted; for
    // DRM-packed Sakura.exe, WinMM calls (timeBeginPeriod/timeGetTime/mmioOpenA)
    // install hooks synchronously after unpacking without spawning any thread
    // inside DllMain (so explicit FreeLibrary unloads cleanly with zero race).
    favorite_runtime::EnsureEngineHooksInstalled();
}

void TranslatorShutdown() {
    const auto counters = favorite_runtime::GetTranslationCounters();
    Log("Translator: %d hook hits, %d translations applied "
        "(exact=%d, norm=%d, miss=%d, stepdowns=%d, overflows=%d)",
        counters.hook_hits, counters.translation_hits,
        counters.exact_hits, counters.norm_hits, counters.miss_hits,
        counters.tier_stepdowns, counters.layout_overflows);
}
