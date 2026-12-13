// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "translator.h"

#include "corpus.h"
#include "iat_hook.h"
#include "log.h"
#include "menu_autopatch.h"
#include "overlay_toggle.h"
#include "translator_logic.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

// IAT-hooks GDI32!TextOutA. On each c=2 CP932 call, snapshots the active YU-RIS
// state buffers (buf38[0..used38), buf3c[0..opc_len)), delegates render-plan
// and overlay English reconstruction to translator_logic::TranslationSession,
// and blanks each matched glyph slot while OverlayDriverThread paints English.

static constexpr DWORD  STATE_PP_RVA              = 0x008095F0u - 0x00400000u;  // 0x4095F0
static constexpr size_t OFF_BUF38                 = 0x38u;
static constexpr size_t OFF_BUF3C                 = 0x3Cu;
static constexpr size_t OFF_MSGLEN                = 0x60u;
static constexpr size_t OFF_OPCOUNT               = 0x64u;
static constexpr size_t BUF_CAP                   = 0x2000u;
static constexpr DWORD  kReadChunkBytes           = 1u << 20;
static constexpr int    kStateRejectDiagThreshold = 32;
static constexpr int    kMaxDiagnosticLogLines    = 200;

static BYTE*                                g_exeBase       = nullptr;
static translator_logic::TranslationSession g_session;
static int                                  g_lastLoggedIdx = -1;

static std::atomic<int>       g_textOutCalls     {0};
static std::atomic<int>       g_cp932Calls       {0};
static std::atomic<int>       g_stateRejectCalls {0};
static std::atomic<bool>      g_rvaDiagLogged    {false};
static std::atomic<uintptr_t> g_lastObsState     {0u};
static std::atomic<uintptr_t> g_lastObsBuf38     {0u};
static std::atomic<uintptr_t> g_lastObsBuf3c     {0u};
static std::atomic<int>       g_lastObsMsgLen    {0};
static std::atomic<int>       g_lastObsOpcLen    {0};

// Isolated from C++ destructors because __try cannot coexist with them.
static int SafeRead(const void* src, void* dst, int n) {
    __try {
        std::memcpy(dst, src, static_cast<size_t>(n));
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

namespace {

class ScopedFileHandle {
public:
    explicit ScopedFileHandle(HANDLE h) noexcept : handle_(h) {}
    ScopedFileHandle(const ScopedFileHandle&) = delete;
    ScopedFileHandle& operator=(const ScopedFileHandle&) = delete;
    ~ScopedFileHandle() {
        if (valid()) {
            CloseHandle(handle_);
        }
    }
    bool valid() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }
    HANDLE get() const noexcept { return handle_; }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

uint32_t Fnv1a32ForCorpus(const void* data, size_t n) noexcept {
    uint32_t h = 0x811C9DC5u;
    const auto* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x01000193u;
    }
    return h ? h : 1u;
}

std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
        nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
        out.data(), needed, nullptr, nullptr);
    if (written <= 0) {
        return {};
    }
    out.resize(static_cast<std::size_t>(written));
    return out;
}

void ReadPeImageMeta(const BYTE* base,
                     DWORD& out_size_of_image,
                     DWORD& out_timestamp) {
    out_size_of_image = 0u;
    out_timestamp = 0u;
    if (base == nullptr) {
        return;
    }
    IMAGE_DOS_HEADER dos{};
    if (SafeRead(base, &dos, static_cast<int>(sizeof(dos))) == 0 ||
        dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) {
        return;
    }
    IMAGE_NT_HEADERS nt{};
    if (SafeRead(base + dos.e_lfanew, &nt, static_cast<int>(sizeof(nt))) == 0 ||
        nt.Signature != IMAGE_NT_SIGNATURE) {
        return;
    }
    out_size_of_image = nt.OptionalHeader.SizeOfImage;
    out_timestamp = nt.FileHeader.TimeDateStamp;
}

void EmitRvaStateDiagnosticOnce(const char* reason,
                                const void* state_pp,
                                uintptr_t state_val,
                                uintptr_t buf38_val,
                                uintptr_t buf3c_val,
                                int msg_len,
                                int opc_len) {
    if (g_rvaDiagLogged.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const std::string exe_name = WideToUtf8(
        detail_log::BasenameOfPath(detail_log::GetModuleFullPath(nullptr)));
    DWORD size_of_image = 0u;
    DWORD timestamp = 0u;
    ReadPeImageMeta(g_exeBase, size_of_image, timestamp);

    Log("Translator DIAG [STATE_PP_RVA=0x%X]: %s | exe=\"%s\" base=%p "
        "SizeOfImage=0x%lX TimeDateStamp=0x%08lX state_pp=%p state=%p "
        "buf38=%p buf3c=%p msglen=%d opcount=%d (cp932_calls=%d rejects=%d)",
        static_cast<unsigned>(STATE_PP_RVA),
        reason,
        exe_name.c_str(),
        g_exeBase,
        static_cast<unsigned long>(size_of_image),
        static_cast<unsigned long>(timestamp),
        state_pp,
        reinterpret_cast<const void*>(state_val),
        reinterpret_cast<const void*>(buf38_val),
        reinterpret_cast<const void*>(buf3c_val),
        msg_len,
        opc_len,
        g_cp932Calls.load(std::memory_order_relaxed),
        g_stateRejectCalls.load(std::memory_order_relaxed));
}

bool ReadWholeFileBinary(const std::wstring& path, std::vector<char>& out) {
    out.clear();
    ScopedFileHandle file(CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!file.valid()) {
        return false;
    }
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(file.get(), &li) || li.QuadPart <= 0 ||
        static_cast<uint64_t>(li.QuadPart) >
            static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        return false;
    }
    out.resize(static_cast<size_t>(li.QuadPart));
    size_t offset = 0u;
    while (offset < out.size()) {
        const size_t rem = out.size() - offset;
        const DWORD chunk = static_cast<DWORD>(
            std::min<size_t>(rem, static_cast<size_t>(kReadChunkBytes)));
        DWORD got = 0u;
        if (!ReadFile(file.get(), out.data() + offset, chunk, &got, nullptr) ||
            got == 0u) {
            out.clear();
            return false;
        }
        offset += got;
    }
    return true;
}

}  // namespace

// ── Narrow font cache for blanked slot metric preservation ─────────────────

struct NarrowFontKey {
    int height;
    int cps;
};
static constexpr int FONT_CACHE_CAP = 16;
static HFONT         g_narrowFontHandles[FONT_CACHE_CAP] = {nullptr};
static NarrowFontKey g_narrowFontKeys[FONT_CACHE_CAP]    = {{0, 0}};
static int           g_narrowFontCount                   = 0;

static HFONT GetNarrowFontFor(int height, int cps) {
    if (height <= 0 || cps <= 0) {
        return nullptr;
    }
    for (int i = 0; i < g_narrowFontCount; i++) {
        if (g_narrowFontKeys[i].height == height &&
            g_narrowFontKeys[i].cps == cps) {
            return g_narrowFontHandles[i];
        }
    }
    LOGFONTW lf{};
    lf.lfHeight = height;
    lf.lfWidth = height / cps;
    lf.lfWeight = FW_BOLD;
    lf.lfCharSet = ANSI_CHARSET;
    lf.lfOutPrecision = OUT_TT_PRECIS;
    lf.lfClipPrecision = CLIP_DEFAULT_PRECIS;
    lf.lfQuality = ANTIALIASED_QUALITY;
    lf.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
    wcscpy_s(lf.lfFaceName, L"Consolas");
    HFONT hf = CreateFontIndirectW(&lf);
    if (hf != nullptr && g_narrowFontCount < FONT_CACHE_CAP) {
        g_narrowFontHandles[g_narrowFontCount] = hf;
        g_narrowFontKeys[g_narrowFontCount] = {height, cps};
        g_narrowFontCount++;
    }
    return hf;
}

// ── TextOutA hook ──────────────────────────────────────────────────────────

using PFN_TextOutA = BOOL(WINAPI*)(HDC, int, int, LPCSTR, int);
static PFN_TextOutA g_realTextOutA = nullptr;

static void RecordStateRejection(const char* reason,
                                 const void* state_pp,
                                 const void* state,
                                 const void* buf38,
                                 const void* buf3c,
                                 int msg_len,
                                 int opc_len,
                                 bool immediate_fault) {
    const uintptr_t s_val = reinterpret_cast<uintptr_t>(state);
    const uintptr_t b38_val = reinterpret_cast<uintptr_t>(buf38);
    const uintptr_t b3c_val = reinterpret_cast<uintptr_t>(buf3c);
    g_lastObsState.store(s_val, std::memory_order_relaxed);
    g_lastObsBuf38.store(b38_val, std::memory_order_relaxed);
    g_lastObsBuf3c.store(b3c_val, std::memory_order_relaxed);
    g_lastObsMsgLen.store(msg_len, std::memory_order_relaxed);
    g_lastObsOpcLen.store(opc_len, std::memory_order_relaxed);

    const int rejects = g_stateRejectCalls.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto stats = g_session.GetStats();
    const bool zero_plans = (stats.plan_builds == 0 && stats.plan_misses == 0);
    if (immediate_fault ||
        (zero_plans && rejects >= kStateRejectDiagThreshold)) {
        EmitRvaStateDiagnosticOnce(
            reason, state_pp, s_val, b38_val, b3c_val, msg_len, opc_len);
    }
}

static BOOL WINAPI HookedTextOutA(HDC hdc, int x, int y, LPCSTR s, int c) {
    g_textOutCalls.fetch_add(1, std::memory_order_relaxed);

    if (!g_session.IsLoaded() || c != 2 || !s) {
        return g_realTextOutA(hdc, x, y, s, c);
    }
    unsigned char b0 = 0;
    unsigned char b1 = 0;
    if (SafeRead(s, &b0, 1) <= 0) {
        return g_realTextOutA(hdc, x, y, s, c);
    }
    SafeRead(s + 1, &b1, 1);
    if (!translator_logic::IsCp932LeadByte(b0)) {
        return g_realTextOutA(hdc, x, y, s, c);
    }
    g_cp932Calls.fetch_add(1, std::memory_order_relaxed);

    if (!g_exeBase) {
        return g_realTextOutA(hdc, x, y, s, c);
    }
    auto* state_pp = reinterpret_cast<char**>(g_exeBase + STATE_PP_RVA);
    char* state = nullptr;
    if (SafeRead(state_pp, &state, static_cast<int>(sizeof(state))) == 0) {
        RecordStateRejection("state_pp RVA faulted (unmapped/unsupported EXE)",
                             state_pp, nullptr, nullptr, nullptr, 0, 0, true);
        return g_realTextOutA(hdc, x, y, s, c);
    }
    if (!state) {
        RecordStateRejection("*(state_pp) is null during CP932 TextOutA",
                             state_pp, nullptr, nullptr, nullptr, 0, 0, false);
        return g_realTextOutA(hdc, x, y, s, c);
    }

    char* buf38 = nullptr;
    char* buf3c = nullptr;
    int opc_len = 0;
    int msg_len = 0;
    const bool fields_ok =
        SafeRead(state + OFF_BUF38, &buf38, static_cast<int>(sizeof(buf38))) > 0 &&
        SafeRead(state + OFF_BUF3C, &buf3c, static_cast<int>(sizeof(buf3c))) > 0 &&
        SafeRead(state + OFF_OPCOUNT, &opc_len, static_cast<int>(sizeof(opc_len))) > 0 &&
        SafeRead(state + OFF_MSGLEN, &msg_len, static_cast<int>(sizeof(msg_len))) > 0;
    if (!fields_ok || !buf38 || !buf3c || opc_len <= 0 ||
        opc_len > static_cast<int>(BUF_CAP) || msg_len <= 0 ||
        msg_len > static_cast<int>(BUF_CAP)) {
        RecordStateRejection(
            fields_ok ? "state fields out of range (msglen/opcount/buffers)"
                      : "state struct dereference faulted",
            state_pp, state, buf38, buf3c, msg_len, opc_len, !fields_ok);
        return g_realTextOutA(hdc, x, y, s, c);
    }

    char snap38[BUF_CAP];
    char snap3c[BUF_CAP];
    const int used38 =
        msg_len < static_cast<int>(BUF_CAP) ? msg_len : static_cast<int>(BUF_CAP);
    if (SafeRead(buf38, snap38, used38) == 0 ||
        SafeRead(buf3c, snap3c, opc_len) == 0) {
        RecordStateRejection("buf38/buf3c buffer read faulted",
                             state_pp, state, buf38, buf3c, msg_len, opc_len, true);
        return g_realTextOutA(hdc, x, y, s, c);
    }

    // Pass exact populated byte counts (used38 and opc_len), NEVER BUF_CAP.
    const translator_logic::GlyphDecision dec = g_session.OnCp932Glyph(
        snap38, static_cast<std::size_t>(used38),
        snap3c, static_cast<std::size_t>(opc_len));
    const translator_logic::SessionStats stats = g_session.GetStats();

    // Record glyph BEFORE SetCurrentEnglish so glyph 0 is already present when
    // OverlayDriverThread wakes up, and subsequent typewriter slots mark g_jpDirty.
    if (dec.total_slots <= 0 || dec.slot_index < dec.total_slots) {
        overlay_toggle::RecordDialogCall(
            hdc, x, y, b0, b1, dec.slot_index, dec.message_hash);
    }

    if (dec.is_new_message) {
        g_lastLoggedIdx = -1;
        if (dec.prev_had_message && stats.plan_builds <= kMaxDiagnosticLogLines &&
            (dec.prev_oor_glyphs > 0 ||
             dec.prev_max_slot_index + 1 != dec.prev_total_slots)) {
            Log("RDIAG done: overlay=%d maxIdx=%d chunks=%u oorGlyphs=%d",
                static_cast<int>(dec.prev_had_translation),
                dec.prev_max_slot_index,
                static_cast<unsigned>(dec.prev_total_slots),
                dec.prev_oor_glyphs);
        }

        if (dec.has_translation) {
            overlay_toggle::SetCurrentEnglish(
                dec.speaker_en, dec.body_en, dec.message_hash);
            if (stats.plan_builds <= kMaxDiagnosticLogLines) {
                Log("EN #%d: spk=[%.20s] slots=%d body=[%.120s]",
                    stats.plan_builds - 1,
                    dec.speaker_en.c_str(),
                    dec.speaker_slots,
                    dec.body_en.c_str());
                std::string flat;
                for (const auto& chunk : dec.plan_chunks) {
                    flat += '[';
                    flat += chunk;
                    flat += ']';
                }
                Log("Plan #%d: JP[%.60s] -> SLOTS=%u PLAN=%.180s",
                    stats.plan_builds,
                    dec.reconstructed_jp.c_str(),
                    static_cast<unsigned>(dec.plan_chunks.size()),
                    flat.c_str());
            }
        } else {
            overlay_toggle::SetCurrentEnglish("", "", dec.message_hash);
            if (stats.plan_misses <= kMaxDiagnosticLogLines) {
                Log("PlanMiss #%d: JP[%.80s] (jp_bytes=%u, opc_len=%d)",
                    stats.plan_misses,
                    dec.reconstructed_jp.c_str(),
                    static_cast<unsigned>(dec.reconstructed_jp.size()),
                    opc_len);
            }
        }

        CorpusCapture(dec.reconstructed_jp,
                      Fnv1a32ForCorpus(dec.reconstructed_jp.data(),
                                       dec.reconstructed_jp.size()));
    }

    if (!dec.has_translation || dec.blank_width == 0u) {
        return g_realTextOutA(hdc, x, y, s, c);
    }

    if (dec.slot_index >= dec.total_slots) {
        static const char kBlankRun[] = "        ";
        return g_realTextOutA(hdc, x, y, kBlankRun, 2);
    }

    const std::string blank(dec.blank_width, ' ');
    if (stats.glyph_substitutions <= kMaxDiagnosticLogLines &&
        dec.slot_index != g_lastLoggedIdx) {
        Log("Sub #%d: glyph=[%02X %02X] idx=%d -> blank (len=%u)",
            stats.glyph_substitutions, b0, b1, dec.slot_index,
            static_cast<unsigned>(blank.size()));
        g_lastLoggedIdx = dec.slot_index;
    }

    TEXTMETRICW tm{};
    GetTextMetricsW(hdc, &tm);
    HFONT narrow = GetNarrowFontFor(tm.tmHeight, dec.chars_per_slot);
    HGDIOBJ saved_font = narrow ? SelectObject(hdc, narrow) : nullptr;
    const BOOL r =
        g_realTextOutA(hdc, x, y, blank.data(), static_cast<int>(blank.size()));
    if (saved_font != nullptr) {
        SelectObject(hdc, saved_font);
    }
    return r;
}

// ── TSV loading (<= 32768-char paths across exe_dir and dll_dir) ───────────

static bool LoadTranslations(HMODULE selfModule) {
    const HMODULE dll_mod =
        (selfModule != nullptr) ? selfModule : detail_log::GetSelfModuleHandle();

    std::vector<std::wstring> candidate_dirs;
    const std::wstring exe_dir = detail_log::GetModuleParentDir(nullptr);
    if (!exe_dir.empty()) {
        candidate_dirs.push_back(exe_dir);
    }
    if (dll_mod != nullptr) {
        const std::wstring dll_dir = detail_log::GetModuleParentDir(dll_mod);
        if (!dll_dir.empty() &&
            std::find(candidate_dirs.begin(), candidate_dirs.end(), dll_dir) ==
                candidate_dirs.end()) {
            candidate_dirs.push_back(dll_dir);
        }
    }

    std::vector<char> buf;
    std::wstring loaded_from;
    for (const std::wstring& dir : candidate_dirs) {
        const std::wstring candidate = dir + L"\\translation_table.tsv";
        if (ReadWholeFileBinary(candidate, buf)) {
            loaded_from = candidate;
            break;
        }
    }
    if (buf.empty() && candidate_dirs.empty()) {
        if (ReadWholeFileBinary(L"translation_table.tsv", buf)) {
            loaded_from = L"translation_table.tsv";
        }
    }

    if (buf.empty() || !g_session.LoadTsvBuffer(buf.data(), buf.size())) {
        Log("Translator: translation_table.tsv NOT FOUND or empty (checked exe_dir and dll_dir) - JP passthrough");
        return false;
    }

    const auto stats = g_session.GetStats();
    const std::string source_utf8 =
        WideToUtf8(detail_log::BasenameOfPath(loaded_from));
    Log("Translator: loaded %d TSV entries (+%d speaker/quote splits) from %s (CP932)",
        stats.loaded_entries,
        stats.speaker_quote_splits,
        source_utf8.empty() ? "translation_table.tsv" : source_utf8.c_str());
    return true;
}

static int ReadEngineMsgLen() {
    if (!g_exeBase) {
        return -1;
    }
    auto* state_pp = reinterpret_cast<char**>(g_exeBase + STATE_PP_RVA);
    char* state = nullptr;
    if (SafeRead(state_pp, &state, static_cast<int>(sizeof(state))) == 0 || !state) {
        return -1;
    }
    int msglen = -1;
    if (SafeRead(state + OFF_MSGLEN, &msglen, static_cast<int>(sizeof(msglen))) == 0) {
        return -1;
    }
    return msglen;
}

// ── Public API ──────────────────────────────────────────────────────────────

void TranslatorInit(HMODULE hModule) {
    menu_autopatch::EnsureMenuArchivePatched();

    g_exeBase = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    DWORD size_of_image = 0u;
    DWORD timestamp = 0u;
    ReadPeImageMeta(g_exeBase, size_of_image, timestamp);
    const std::string exe_name = WideToUtf8(
        detail_log::BasenameOfPath(detail_log::GetModuleFullPath(nullptr)));
    Log("Translator (TextOutA IAT hook + render plan): exe=\"%s\" base=%p "
        "SizeOfImage=0x%lX TimeDateStamp=0x%08lX state_pp_RVA=0x%X",
        exe_name.c_str(), g_exeBase,
        static_cast<unsigned long>(size_of_image),
        static_cast<unsigned long>(timestamp),
        static_cast<unsigned>(STATE_PP_RVA));

    LoadTranslations(hModule);

    g_realTextOutA = reinterpret_cast<PFN_TextOutA>(
        IATHook(reinterpret_cast<HMODULE>(g_exeBase),
                "GDI32.dll",
                "TextOutA",
                reinterpret_cast<void*>(&HookedTextOutA)));
    if (!g_realTextOutA) {
        Log("Translator: TextOutA IAT hook FAILED -- main module \"%s\" does "
            "not import GDI32!TextOutA via static IAT.",
            exe_name.c_str());
        return;
    }

    // Pin winmm.dll in the host process once the IAT hook is live so FreeLibrary
    // can never unmap HookedTextOutA or OverlayDriverThread code pages.
    HMODULE pinned_self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&TranslatorInit),
        &pinned_self);

    Log("Translator: TextOutA IAT hooked. (pinned=%p)", pinned_self);

    overlay_toggle::SetMsgLenProvider(&ReadEngineMsgLen);
    overlay_toggle::Init();
}

void TranslatorShutdown(bool process_terminating) {
    overlay_toggle::Shutdown(process_terminating);

    const auto stats = g_session.GetStats();
    if (g_stateRejectCalls.load(std::memory_order_relaxed) > 0 &&
        stats.plan_builds == 0 &&
        stats.plan_misses == 0 &&
        !g_rvaDiagLogged.load(std::memory_order_acquire)) {
        const void* state_pp =
            g_exeBase ? reinterpret_cast<const void*>(g_exeBase + STATE_PP_RVA)
                      : nullptr;
        EmitRvaStateDiagnosticOnce(
            "CP932 TextOutA calls occurred with 0 message plans built before exit",
            state_pp,
            g_lastObsState.load(std::memory_order_relaxed),
            g_lastObsBuf38.load(std::memory_order_relaxed),
            g_lastObsBuf3c.load(std::memory_order_relaxed),
            g_lastObsMsgLen.load(std::memory_order_relaxed),
            g_lastObsOpcLen.load(std::memory_order_relaxed));
    }

    Log("Translator stats: textout_calls=%d cp932_calls=%d state_rejects=%d "
        "textout_subs=%d plan_builds=%d plan_misses=%d",
        g_textOutCalls.load(std::memory_order_relaxed),
        g_cp932Calls.load(std::memory_order_relaxed),
        g_stateRejectCalls.load(std::memory_order_relaxed),
        stats.glyph_substitutions,
        stats.plan_builds,
        stats.plan_misses);

    if (!process_terminating) {
        if (g_realTextOutA != nullptr && g_exeBase != nullptr) {
            IATHook(reinterpret_cast<HMODULE>(g_exeBase),
                    "GDI32.dll",
                    "TextOutA",
                    reinterpret_cast<void*>(g_realTextOutA));
            g_realTextOutA = nullptr;
        }
        for (int i = 0; i < g_narrowFontCount; ++i) {
            if (g_narrowFontHandles[i] != nullptr) {
                DeleteObject(g_narrowFontHandles[i]);
                g_narrowFontHandles[i] = nullptr;
            }
        }
        g_narrowFontCount = 0;
        g_session.Clear();
        g_lastLoggedIdx = -1;
        g_textOutCalls.store(0, std::memory_order_relaxed);
        g_cp932Calls.store(0, std::memory_order_relaxed);
        g_stateRejectCalls.store(0, std::memory_order_relaxed);
        g_rvaDiagLogged.store(false, std::memory_order_release);
    }
}
