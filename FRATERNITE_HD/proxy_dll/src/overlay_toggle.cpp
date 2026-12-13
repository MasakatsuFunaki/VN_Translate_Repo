// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// F1 JP/EN toggle + Win32 layered overlay window with 16ms message pump,
// live typewriter JP dirtying, and dynamic per-line English font fitting.

#include "overlay_toggle.h"

#include "log.h"
#include "translator_logic.h"

#include <process.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>

namespace overlay_toggle {
namespace {

constexpr DWORD kOverlayTickMs      = 16u;
constexpr DWORD kShutdownWaitMs     = 2000u;
constexpr int   kMinGameClientW     = 200;
constexpr int   kMinGameClientH     = 100;
constexpr int   kJpFontHeightPx     = -28;
constexpr int   kJpOverlayMarginX   = 30;
constexpr int   kJpOverlayTopY      = 24;
constexpr int   kShadowOffsetPx     = 2;
constexpr DWORD kOvlClearDebounceMs = 450u;

// RGB(1,1,1) avoids punching holes in shadow strokes that use pure black.
constexpr COLORREF kOvlColorKey = RGB(1, 1, 1);

const wchar_t* const kOverlayClassName = L"FraterniteOverlay";

class ScopedSrwExclusive {
public:
    explicit ScopedSrwExclusive(SRWLOCK& lock) noexcept : lock_(lock) {
        AcquireSRWLockExclusive(&lock_);
    }
    ScopedSrwExclusive(const ScopedSrwExclusive&) = delete;
    ScopedSrwExclusive& operator=(const ScopedSrwExclusive&) = delete;
    ~ScopedSrwExclusive() {
        ReleaseSRWLockExclusive(&lock_);
    }

private:
    SRWLOCK& lock_;
};

// ── Per-message TextOutA recording (deduplicated 1 entry per slot_idx) ──
struct RecordedCall {
    uint8_t bytes[2];
    int     slot_idx;
};

SRWLOCK                   g_recordLock     = SRWLOCK_INIT;
std::vector<RecordedCall> g_lastFrameCalls;
uint32_t                  g_lastFrameHash  = 0;
std::atomic<bool>         g_jpDirty        {false};

// ── Thread lifecycle & F1 toggle state ─────────────────────────────────
SRWLOCK            g_lifecycleLock = SRWLOCK_INIT;
std::atomic<bool>  g_armed         {false};
std::atomic<bool>  g_threadRunning {false};
std::atomic<bool>  g_showJapanese  {false};
HANDLE             g_threadHandle  = nullptr;
unsigned           g_threadId      = 0u;

// ── English overlay state ──────────────────────────────────────────────
SRWLOCK                g_ovlLock        = SRWLOCK_INIT;
std::string            g_curEnglish;
std::string            g_curSpeaker;
uint32_t               g_curEnHash      = 0;
std::atomic<bool>      g_enDirty        {false};
std::atomic<int (*)()> g_msgLenProvider {nullptr};

// ── Overlay window & GDI objects (owned strictly by OverlayDriverThread) ──
HWND                              g_gameWindow         = nullptr;
bool                              g_loggedNoWindow     = false;
HWND                              g_ovlHwnd            = nullptr;
HINSTANCE                         g_ovlClassHinst      = nullptr;
bool                              g_ovlClassRegistered = false;
HDC                               g_ovlBackDc          = nullptr;
HBITMAP                           g_ovlBackBmp         = nullptr;
HBRUSH                            g_ovlKeyBrush        = nullptr;
HFONT                             g_ovlJpFont          = nullptr;
translator_logic::OverlayFontBank g_enFontBank;
int                               g_ovlX               = 0;
int                               g_ovlY               = 0;
int                               g_ovlW               = 0;
int                               g_ovlH               = 0;
bool                              g_ovlActive          = false;

std::string WideToUtf8ForLog(std::wstring_view wide) {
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

// ── Game window discovery ──────────────────────────────────────────────

bool IsEligibleGameWindow(HWND h, bool allow_iconic) {
    if (!h || h == g_ovlHwnd || !IsWindow(h) || !IsWindowVisible(h)) {
        return false;
    }
    DWORD wpid = 0;
    GetWindowThreadProcessId(h, &wpid);
    if (wpid != GetCurrentProcessId()) {
        return false;
    }
    if (GetWindow(h, GW_OWNER) != nullptr) {
        return false;
    }
    const LONG style = GetWindowLongW(h, GWL_STYLE);
    if ((style & WS_CHILD) != 0) {
        return false;
    }
    const LONG ex_style = GetWindowLongW(h, GWL_EXSTYLE);
    if ((ex_style & WS_EX_TOOLWINDOW) != 0) {
        return false;
    }
    if (IsIconic(h)) {
        return allow_iconic;
    }
    RECT rc{};
    if (!GetClientRect(h, &rc)) {
        return false;
    }
    return (rc.right - rc.left >= kMinGameClientW) &&
           (rc.bottom - rc.top >= kMinGameClientH);
}

BOOL CALLBACK FindGameWndProc(HWND h, LPARAM lp) {
    if (!IsEligibleGameWindow(h, false)) {
        return TRUE;
    }
    *reinterpret_cast<HWND*>(lp) = h;
    return FALSE;
}

HWND FindGameWindow() {
    if (g_gameWindow != nullptr) {
        if (IsEligibleGameWindow(g_gameWindow, true)) {
            return g_gameWindow;
        }
        Log("FindGameWindow: cached hwnd=%p became invalid/hidden -- re-enumerating",
            g_gameWindow);
        g_gameWindow = nullptr;
    }

    HWND found = nullptr;
    EnumWindows(FindGameWndProc, reinterpret_cast<LPARAM>(&found));
    g_gameWindow = found;
    if (g_gameWindow != nullptr) {
        g_loggedNoWindow = false;
        wchar_t title_w[128] = {0};
        GetWindowTextW(g_gameWindow, title_w, 128);
        const std::string title_utf8 = WideToUtf8ForLog(title_w);
        RECT rc{};
        GetClientRect(g_gameWindow, &rc);
        Log("FindGameWindow: chose hwnd=%p title=\"%s\" client=%dx%d",
            g_gameWindow, title_utf8.c_str(),
            static_cast<int>(rc.right - rc.left),
            static_cast<int>(rc.bottom - rc.top));
    } else if (!g_loggedNoWindow) {
        g_loggedNoWindow = true;
        Log("FindGameWindow: no top-level visible window >= %dx%d for PID %lu",
            kMinGameClientW, kMinGameClientH, GetCurrentProcessId());
    }
    return g_gameWindow;
}

// ── Overlay window infrastructure ──────────────────────────────────────

LRESULT CALLBACK OverlayWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(h, &ps);
        if (g_ovlBackDc != nullptr) {
            BitBlt(hdc, 0, 0, g_ovlW, g_ovlH, g_ovlBackDc, 0, 0, SRCCOPY);
        }
        EndPaint(h, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(h, msg, wp, lp);
    }
}

bool EnsureOverlayBackBuffer(int w, int h) {
    if (w <= 0 || h <= 0) {
        return false;
    }
    if (g_ovlBackDc != nullptr && g_ovlBackBmp != nullptr &&
        g_ovlW == w && g_ovlH == h) {
        return true;
    }
    if (g_ovlBackDc != nullptr) {
        DeleteDC(g_ovlBackDc);
        g_ovlBackDc = nullptr;
    }
    if (g_ovlBackBmp != nullptr) {
        DeleteObject(g_ovlBackBmp);
        g_ovlBackBmp = nullptr;
    }

    HDC screen = GetDC(nullptr);
    g_ovlBackDc = CreateCompatibleDC(screen);
    const DWORD dc_err = (g_ovlBackDc == nullptr) ? GetLastError() : ERROR_SUCCESS;
    g_ovlBackBmp = (g_ovlBackDc != nullptr)
                       ? CreateCompatibleBitmap(screen, w, h)
                       : nullptr;
    const DWORD create_err = (g_ovlBackBmp == nullptr)
                                 ? ((g_ovlBackDc == nullptr) ? dc_err : GetLastError())
                                 : ERROR_SUCCESS;
    ReleaseDC(nullptr, screen);

    if (g_ovlBackDc == nullptr || g_ovlBackBmp == nullptr) {
        if (g_ovlBackBmp != nullptr) {
            DeleteObject(g_ovlBackBmp);
            g_ovlBackBmp = nullptr;
        }
        if (g_ovlBackDc != nullptr) {
            DeleteDC(g_ovlBackDc);
            g_ovlBackDc = nullptr;
        }
        g_ovlW = 0;
        g_ovlH = 0;
        Log("Overlay: failed to create back buffer %dx%d (err=%lu)",
            w, h, create_err);
        return false;
    }

    SelectObject(g_ovlBackDc, g_ovlBackBmp);
    if (g_ovlKeyBrush == nullptr) {
        g_ovlKeyBrush = CreateSolidBrush(kOvlColorKey);
    }
    RECT fr{0, 0, w, h};
    FillRect(g_ovlBackDc, &fr, g_ovlKeyBrush);
    g_ovlW = w;
    g_ovlH = h;
    return true;
}

bool EnsureOverlayWindow(HWND game, bool show_window) {
    if (!game || IsIconic(game) || !IsWindowVisible(game)) {
        return false;
    }
    RECT cr{};
    if (!GetClientRect(game, &cr)) {
        return false;
    }
    POINT pt{0, 0};
    if (!ClientToScreen(game, &pt)) {
        return false;
    }
    const int w = cr.right - cr.left;
    const int h = cr.bottom - cr.top;
    if (w <= 0 || h <= 0) {
        return false;
    }

    if (g_ovlHwnd == nullptr) {
        HINSTANCE hinst = detail_log::GetSelfModuleHandle();
        if (hinst == nullptr) {
            hinst = GetModuleHandleW(nullptr);
        }
        WNDCLASSW wc{};
        wc.lpfnWndProc = OverlayWndProc;
        wc.hInstance = hinst;
        wc.lpszClassName = kOverlayClassName;
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
        const ATOM atom = RegisterClassW(&wc);
        if (!atom && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            Log("Overlay: RegisterClassW failed err=%lu", GetLastError());
            return false;
        }
        g_ovlClassHinst = hinst;
        g_ovlClassRegistered = true;

        // Keep hWndParent = nullptr so cross-thread input queues are NEVER attached.
        g_ovlHwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
                WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            kOverlayClassName, L"",
            WS_POPUP,
            pt.x, pt.y, w, h,
            nullptr, nullptr, hinst, nullptr);
        if (g_ovlHwnd == nullptr) {
            Log("Overlay: CreateWindowExW failed err=%lu", GetLastError());
            return false;
        }
        SetLayeredWindowAttributes(g_ovlHwnd, kOvlColorKey, 0, LWA_COLORKEY);
        if (!EnsureOverlayBackBuffer(w, h)) {
            DestroyWindow(g_ovlHwnd);
            g_ovlHwnd = nullptr;
            return false;
        }
        g_ovlX = pt.x;
        g_ovlY = pt.y;
        if (show_window) {
            ShowWindow(g_ovlHwnd, SW_SHOWNOACTIVATE);
        }
        Log("Overlay: created hwnd=%p at (%d,%d) %dx%d",
            g_ovlHwnd, pt.x, pt.y, w, h);
    } else {
        if (!EnsureOverlayBackBuffer(w, h)) {
            return false;
        }
        const UINT swp_flags = SWP_NOACTIVATE |
                               (show_window ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
        SetWindowPos(g_ovlHwnd, HWND_TOPMOST, pt.x, pt.y, w, h, swp_flags);
        g_ovlX = pt.x;
        g_ovlY = pt.y;
    }
    return true;
}

void ClearOverlay() {
    if (g_ovlBackDc != nullptr && g_ovlKeyBrush != nullptr) {
        RECT fr{0, 0, g_ovlW, g_ovlH};
        FillRect(g_ovlBackDc, &fr, g_ovlKeyBrush);
    }
    if (g_ovlHwnd != nullptr && IsWindowVisible(g_ovlHwnd)) {
        ShowWindow(g_ovlHwnd, SW_HIDE);
    }
}

void DestroyOverlayResourcesOnOwnerThread() {
    if (g_ovlHwnd != nullptr) {
        DestroyWindow(g_ovlHwnd);
        g_ovlHwnd = nullptr;
    }
    if (g_ovlClassRegistered && g_ovlClassHinst != nullptr) {
        UnregisterClassW(kOverlayClassName, g_ovlClassHinst);
        g_ovlClassRegistered = false;
        g_ovlClassHinst = nullptr;
    }
    g_enFontBank.Clear();
    if (g_ovlBackDc != nullptr) {
        DeleteDC(g_ovlBackDc);
        g_ovlBackDc = nullptr;
    }
    if (g_ovlBackBmp != nullptr) {
        DeleteObject(g_ovlBackBmp);
        g_ovlBackBmp = nullptr;
    }
    if (g_ovlKeyBrush != nullptr) {
        DeleteObject(g_ovlKeyBrush);
        g_ovlKeyBrush = nullptr;
    }
    if (g_ovlJpFont != nullptr) {
        DeleteObject(g_ovlJpFont);
        g_ovlJpFont = nullptr;
    }
    g_gameWindow = nullptr;
    g_loggedNoWindow = false;
    g_ovlX = 0;
    g_ovlY = 0;
    g_ovlW = 0;
    g_ovlH = 0;
    g_ovlActive = false;
}

// ── Locale-independent UTF-16 text painting ────────────────────────────

HFONT GetOverlayJpFont() {
    if (g_ovlJpFont != nullptr) {
        return g_ovlJpFont;
    }
    LOGFONTW lf{};
    lf.lfHeight = kJpFontHeightPx;
    lf.lfWeight = FW_BOLD;
    lf.lfCharSet = SHIFTJIS_CHARSET;
    lf.lfOutPrecision = OUT_TT_PRECIS;
    lf.lfClipPrecision = CLIP_DEFAULT_PRECIS;
    lf.lfQuality = ANTIALIASED_QUALITY;
    lf.lfPitchAndFamily = DEFAULT_PITCH | FF_MODERN;
    wcscpy_s(lf.lfFaceName, L"MS Gothic");
    g_ovlJpFont = CreateFontIndirectW(&lf);
    return g_ovlJpFont;
}

void DrawShadowedWide(const std::wstring& text, RECT r, UINT fmt, COLORREF fg) {
    if (text.empty() || g_ovlBackDc == nullptr) {
        return;
    }
    RECT rs = r;
    OffsetRect(&rs, kShadowOffsetPx, kShadowOffsetPx);
    SetTextColor(g_ovlBackDc, RGB(0, 0, 0));
    DrawTextW(g_ovlBackDc, text.c_str(), static_cast<int>(text.size()), &rs, fmt);
    SetTextColor(g_ovlBackDc, fg);
    DrawTextW(g_ovlBackDc, text.c_str(), static_cast<int>(text.size()), &r, fmt);
}

void PaintJapaneseOverlay(const std::string& cp932Bytes) {
    if (cp932Bytes.empty() || g_ovlBackDc == nullptr) {
        return;
    }
    const std::wstring wide = translator_logic::Cp932ToWideString(cp932Bytes);
    if (wide.empty()) {
        return;
    }
    HFONT jp_font = GetOverlayJpFont();
    HGDIOBJ saved = jp_font ? SelectObject(g_ovlBackDc, jp_font) : nullptr;
    SetBkMode(g_ovlBackDc, TRANSPARENT);

    RECT r{};
    r.left = kJpOverlayMarginX;
    r.top = kJpOverlayTopY;
    r.right = std::max(kJpOverlayMarginX + 60, g_ovlW - kJpOverlayMarginX);
    r.bottom = std::max(kJpOverlayTopY + 60, g_ovlH / 2);

    const UINT fmt = DT_WORDBREAK | DT_EDITCONTROL | DT_LEFT | DT_TOP |
                     DT_NOPREFIX | DT_NOCLIP;
    DrawShadowedWide(wide, r, fmt, RGB(255, 220, 60));

    if (saved != nullptr) {
        SelectObject(g_ovlBackDc, saved);
    }
}

void PaintEnglishBody(const std::string& speakerCp932, const std::string& bodyCp932) {
    if (g_ovlBackDc == nullptr || (bodyCp932.empty() && speakerCp932.empty())) {
        return;
    }
    const std::wstring speakerWide = translator_logic::Cp932ToWideString(speakerCp932);
    const std::wstring bodyWide = translator_logic::Cp932ToWideString(bodyCp932);
    const auto metrics = translator_logic::ComputeOverlayBoxMetrics(g_ovlW, g_ovlH);

    SetBkMode(g_ovlBackDc, TRANSPARENT);
    const UINT fmt = DT_WORDBREAK | DT_LEFT | DT_TOP | DT_NOPREFIX |
                     DT_NOCLIP | DT_EXTERNALLEADING;

    if (!speakerWide.empty()) {
        HFONT spk_font = g_enFontBank.GetFont(metrics.base_font_px);
        HGDIOBJ saved = spk_font ? SelectObject(g_ovlBackDc, spk_font) : nullptr;
        RECT sr{metrics.speaker_left, metrics.speaker_top,
                metrics.speaker_right, metrics.speaker_bottom};
        DrawShadowedWide(speakerWide, sr, fmt | DT_SINGLELINE, RGB(236, 226, 120));
        if (saved != nullptr) {
            SelectObject(g_ovlBackDc, saved);
        }
    }

    if (!bodyWide.empty()) {
        const int fitted_px = g_enFontBank.FitBodyFontPx(
            g_ovlBackDc, bodyWide, g_ovlW, g_ovlH, nullptr);
        HFONT body_font = g_enFontBank.GetFont(fitted_px);
        HGDIOBJ saved = body_font ? SelectObject(g_ovlBackDc, body_font) : nullptr;
        RECT r{metrics.body_left, metrics.body_top,
               metrics.body_right, metrics.body_bottom};
        DrawShadowedWide(bodyWide, r, fmt, RGB(255, 255, 255));
        if (saved != nullptr) {
            SelectObject(g_ovlBackDc, saved);
        }
    }
}

bool RepaintOverlay(HWND game, bool show_window) {
    if (!EnsureOverlayWindow(game, show_window)) {
        return false;
    }
    if (g_ovlBackDc == nullptr || g_ovlKeyBrush == nullptr) {
        return false;
    }

    RECT fr{0, 0, g_ovlW, g_ovlH};
    FillRect(g_ovlBackDc, &fr, g_ovlKeyBrush);

    if (g_showJapanese.load(std::memory_order_acquire)) {
        std::string jp_text;
        {
            ScopedSrwExclusive lock(g_recordLock);
            jp_text.reserve(g_lastFrameCalls.size() * 2u);
            for (const auto& rc : g_lastFrameCalls) {
                jp_text.append(reinterpret_cast<const char*>(rc.bytes), 2u);
            }
        }
        PaintJapaneseOverlay(jp_text);
    } else {
        std::string speaker;
        std::string body;
        {
            ScopedSrwExclusive lock(g_ovlLock);
            speaker = g_curSpeaker;
            body = g_curEnglish;
        }
        PaintEnglishBody(speaker, body);
    }

    GdiFlush();
    if (show_window) {
        InvalidateRect(g_ovlHwnd, nullptr, FALSE);
        UpdateWindow(g_ovlHwnd);
    }
    return true;
}

// ── Overlay driver thread (owns HWND, message pump, and GDI handles) ──

unsigned __stdcall OverlayDriverThread(void*) {
    MSG initMsg{};
    PeekMessageW(&initMsg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    Log("Overlay driver: thread started (%ums tick + PeekMessageW pump, default=ENGLISH)",
        static_cast<unsigned>(kOverlayTickMs));

    bool  prev_down         = false;
    bool  zero_seen         = false;
    DWORD zero_since        = 0u;
    bool  back_buffer_dirty = false;

    while (g_threadRunning.load(std::memory_order_acquire)) {
        MSG msg{};
        bool quit_received = false;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                quit_received = true;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (quit_received) {
            break;
        }

        HWND fg = GetForegroundWindow();
        DWORD fg_pid = 0u;
        if (fg != nullptr) {
            GetWindowThreadProcessId(fg, &fg_pid);
        }
        const DWORD self_pid = GetCurrentProcessId();
        const bool strict_game_focused = (fg != nullptr) && (fg_pid == self_pid);
        // Treat fg == nullptr (transient focus handoff or headless test desktop) as
        // non-occluded while hiding whenever another process owns foreground focus.
        const bool overlay_allowed_visible = (fg == nullptr) || (fg_pid == self_pid);

        const SHORT key_state = GetAsyncKeyState(VK_F1);
        const bool now_down = (key_state & 0x8000) != 0;
        if (strict_game_focused && now_down && !prev_down) {
            const bool was = g_showJapanese.load(std::memory_order_relaxed);
            g_showJapanese.store(!was, std::memory_order_release);
            Log("F1 DOWN-EDGE: toggling display: %s -> %s",
                was ? "JAPANESE" : "ENGLISH", !was ? "JAPANESE" : "ENGLISH");
            if (g_ovlActive) {
                back_buffer_dirty = true;
            }
        }
        prev_down = now_down;

        if (g_enDirty.exchange(false, std::memory_order_acq_rel)) {
            bool has_en = false;
            {
                ScopedSrwExclusive lock(g_ovlLock);
                has_en = !g_curEnglish.empty() || !g_curSpeaker.empty();
            }
            g_ovlActive = has_en;
            zero_seen = false;
            if (has_en) {
                back_buffer_dirty = true;
            } else {
                back_buffer_dirty = false;
                ClearOverlay();
            }
        }

        const bool jp_dirty = g_jpDirty.exchange(false, std::memory_order_acq_rel);
        if (jp_dirty && g_ovlActive && g_showJapanese.load(std::memory_order_acquire)) {
            back_buffer_dirty = true;
        }

        int (* const provider)() = g_msgLenProvider.load(std::memory_order_acquire);
        const int msglen = provider ? provider() : -1;
        if (msglen == 0) {
            if (!zero_seen) {
                zero_seen = true;
                zero_since = GetTickCount();
            } else if (g_ovlActive &&
                       GetTickCount() - zero_since >= kOvlClearDebounceMs) {
                ClearOverlay();
                g_ovlActive = false;
                back_buffer_dirty = false;
                Log("Overlay: cleared (engine msglen=0 held %ums)",
                    static_cast<unsigned>(kOvlClearDebounceMs));
            }
        } else {
            zero_seen = false;
        }

        HWND game = FindGameWindow();
        if (!game || !g_ovlActive || IsIconic(game) || !IsWindowVisible(game)) {
            if (g_ovlHwnd != nullptr && IsWindowVisible(g_ovlHwnd)) {
                ShowWindow(g_ovlHwnd, SW_HIDE);
            }
        } else {
            RECT cr{};
            POINT pt{0, 0};
            if (GetClientRect(game, &cr) && ClientToScreen(game, &pt)) {
                const int w = cr.right - cr.left;
                const int h = cr.bottom - cr.top;
                if (w > 0 && h > 0) {
                    if (back_buffer_dirty || g_ovlHwnd == nullptr ||
                        w != g_ovlW || h != g_ovlH) {
                        if (RepaintOverlay(game, overlay_allowed_visible)) {
                            back_buffer_dirty = false;
                        }
                    } else if (!overlay_allowed_visible) {
                        if (IsWindowVisible(g_ovlHwnd)) {
                            ShowWindow(g_ovlHwnd, SW_HIDE);
                        }
                    } else if (pt.x != g_ovlX || pt.y != g_ovlY ||
                               !IsWindowVisible(g_ovlHwnd)) {
                        SetWindowPos(g_ovlHwnd, HWND_TOPMOST, pt.x, pt.y, w, h,
                                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
                        g_ovlX = pt.x;
                        g_ovlY = pt.y;
                        InvalidateRect(g_ovlHwnd, nullptr, FALSE);
                        UpdateWindow(g_ovlHwnd);
                    }
                }
            }
        }

        Sleep(kOverlayTickMs);
    }

    DestroyOverlayResourcesOnOwnerThread();
    Log("Overlay driver: thread exiting");
    return 0u;
}

void EnsureDriverThreadStarted() {
    if (!g_armed.load(std::memory_order_acquire)) {
        return;
    }
    ScopedSrwExclusive lock(g_lifecycleLock);
    if (!g_armed.load(std::memory_order_relaxed) || g_threadHandle != nullptr) {
        return;
    }
    g_threadRunning.store(true, std::memory_order_release);
    unsigned tid = 0u;
    const uintptr_t raw = _beginthreadex(
        nullptr, 0u, &OverlayDriverThread, nullptr, 0u, &tid);
    if (raw == 0u) {
        g_threadRunning.store(false, std::memory_order_release);
        Log("Overlay driver: _beginthreadex FAILED (errno=%d) -- overlay disabled", errno);
        return;
    }
    g_threadHandle = reinterpret_cast<HANDLE>(raw);
    g_threadId = tid;
    Log("Overlay driver: thread spawned lazily outside DllMain (handle=%p, tid=%u)",
        g_threadHandle, tid);
}

}  // namespace

// ── Public API ──────────────────────────────────────────────────────────

void Init() {
    ScopedSrwExclusive lock(g_lifecycleLock);
    g_armed.store(true, std::memory_order_release);
    Log("Overlay driver: armed (lazy thread startup outside DllMain)");
}

void Shutdown(bool process_terminating) {
    g_armed.store(false, std::memory_order_release);
    g_threadRunning.store(false, std::memory_order_release);

    if (process_terminating) {
        return;
    }

    HANDLE handle_to_join = nullptr;
    unsigned tid_to_wake = 0u;
    {
        ScopedSrwExclusive lock(g_lifecycleLock);
        handle_to_join = g_threadHandle;
        tid_to_wake = g_threadId;
        g_threadHandle = nullptr;
        g_threadId = 0u;
    }

    if (handle_to_join != nullptr) {
        if (tid_to_wake != 0u) {
            PostThreadMessageW(tid_to_wake, WM_NULL, 0, 0);
        }
        WaitForSingleObject(handle_to_join, kShutdownWaitMs);
        CloseHandle(handle_to_join);
    }

    {
        ScopedSrwExclusive lock(g_recordLock);
        g_lastFrameCalls.clear();
        g_lastFrameHash = 0u;
    }
    {
        ScopedSrwExclusive lock(g_ovlLock);
        g_curSpeaker.clear();
        g_curEnglish.clear();
        g_curEnHash = 0u;
    }
    g_enDirty.store(false, std::memory_order_release);
    g_jpDirty.store(false, std::memory_order_release);
    g_showJapanese.store(false, std::memory_order_release);
    g_msgLenProvider.store(nullptr, std::memory_order_release);
}

void SetCurrentEnglish(const std::string& speaker, const std::string& body,
                       uint32_t msg_hash) {
    {
        ScopedSrwExclusive lock(g_ovlLock);
        g_curSpeaker = speaker;
        g_curEnglish = body;
        g_curEnHash = msg_hash;
    }
    g_enDirty.store(true, std::memory_order_release);
    EnsureDriverThreadStarted();
}

void SetMsgLenProvider(int (*fn)()) {
    g_msgLenProvider.store(fn, std::memory_order_release);
}

void RecordDialogCall(HDC /*hdc*/, int /*x*/, int /*y*/,
                      uint8_t b0, uint8_t b1,
                      int slot_idx, uint32_t msg_hash) {
    if (slot_idx < 0) {
        return;
    }
    bool added_new_slot = false;
    {
        ScopedSrwExclusive lock(g_recordLock);
        if (msg_hash != g_lastFrameHash) {
            g_lastFrameHash = msg_hash;
            g_lastFrameCalls.clear();
        }
        if (g_lastFrameCalls.empty() ||
            slot_idx > g_lastFrameCalls.back().slot_idx) {
            g_lastFrameCalls.push_back({{b0, b1}, slot_idx});
            added_new_slot = true;
        }
    }
    if (added_new_slot) {
        g_jpDirty.store(true, std::memory_order_release);
    }
    EnsureDriverThreadStarted();
}

}  // namespace overlay_toggle
