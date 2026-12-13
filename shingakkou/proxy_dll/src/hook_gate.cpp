// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "hook_gate.h"

#include "engine_layout.h"
#include "image_probe.h"
#include "log.h"
#include "menu_autopatch.h"
#include "proportionalizer.h"
#include "translator.h"

#include <process.h>
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <utility>

namespace hook_gate {
namespace {

using patcher_logic::ProbeStatus;
using patcher_logic::ProbeVerdict;

enum class GateState : int { kPending, kInstalled };
enum class Trigger { kAttach, kWinmmCall, kWaiter };

constexpr std::size_t kMaxSections = 32u;
constexpr DWORD kSuspendFailed = static_cast<DWORD>(-1);
constexpr DWORD kExecutablePageMask =
    PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;

class ExclusiveLock {
public:
    explicit ExclusiveLock(SRWLOCK& lock) noexcept : lock_(lock) {
        AcquireSRWLockExclusive(&lock_);
    }
    ~ExclusiveLock() { ReleaseSRWLockExclusive(&lock_); }
    ExclusiveLock(const ExclusiveLock&) = delete;
    ExclusiveLock& operator=(const ExclusiveLock&) = delete;

private:
    SRWLOCK& lock_;
};

class ScopedThreadSuspension {
public:
    ScopedThreadSuspension(const HookGateDeps& deps, HANDLE thread) noexcept
        : deps_(deps),
          thread_(thread),
          suspended_(thread != nullptr &&
                     deps.suspend_thread != nullptr &&
                     deps.suspend_thread(deps.context, thread) != kSuspendFailed) {}

    ~ScopedThreadSuspension() { ResumeNow(); }

    ScopedThreadSuspension(const ScopedThreadSuspension&) = delete;
    ScopedThreadSuspension& operator=(const ScopedThreadSuspension&) = delete;

    bool suspended() const noexcept { return suspended_; }

    void ResumeNow() noexcept {
        if (!suspended_) {
            return;
        }
        suspended_ = false;
        if (deps_.resume_thread != nullptr) {
            deps_.resume_thread(deps_.context, thread_);
        }
    }

private:
    const HookGateDeps& deps_;
    HANDLE thread_;
    bool suspended_;
};

const char* TriggerName(Trigger t) noexcept {
    switch (t) {
        case Trigger::kAttach:    return "DllMain";
        case Trigger::kWinmmCall: return "game winmm call";
        case Trigger::kWaiter:    return "waiter thread";
    }
    return "?";
}

bool IsExecutableProtection(DWORD protect) noexcept {
    return (protect & kExecutablePageMask) != 0u && (protect & PAGE_GUARD) == 0u;
}

// SizeOfImage from the main module's PE header, or 0 if unreadable / malformed.
std::size_t MainImageSize(const BYTE* base) noexcept {
    if (base == nullptr) {
        return 0u;
    }
    ScopedTranslatorProbeGuard probeGuard;
    return [](const BYTE* img) noexcept -> std::size_t {
        __try {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(img);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
                return 0u;
            }
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(img + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE) {
                return 0u;
            }
            return nt->OptionalHeader.SizeOfImage;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0u;
        }
    }(base);
}

// Copies up to kMaxSections section headers of the main module (mapped PE
// headers, readable from load time even while a protector has the code
// encrypted). Returns the count copied; 0 if the headers are unreadable.
std::size_t ReadMainSections(const BYTE* base, patcher_logic::SectionInfo* out) noexcept {
    if (base == nullptr || out == nullptr) {
        return 0u;
    }
    ScopedTranslatorProbeGuard probeGuard;
    return [](const BYTE* img, patcher_logic::SectionInfo* dst) noexcept -> std::size_t {
        __try {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(img);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
                return 0u;
            }
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(img + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE) {
                return 0u;
            }
            const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
            std::size_t n = nt->FileHeader.NumberOfSections;
            if (n > kMaxSections) {
                n = kMaxSections;
            }
            for (std::size_t i = 0; i < n; ++i) {
                static_assert(sizeof(dst[i].name) == IMAGE_SIZEOF_SHORT_NAME, "name width");
                for (std::size_t k = 0; k < IMAGE_SIZEOF_SHORT_NAME; ++k) {
                    dst[i].name[k] = static_cast<char>(sec[i].Name[k]);
                }
                dst[i].virtual_size = sec[i].Misc.VirtualSize;
                dst[i].raw_size = sec[i].SizeOfRawData;
            }
            return n;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0u;
        }
    }(base, out);
}

patcher_logic::ImageEdition DetectEdition(const BYTE* base, std::size_t image_size) noexcept {
    patcher_logic::SectionInfo sections[kMaxSections] = {};
    const std::size_t n = ReadMainSections(base, sections);
    return patcher_logic::ClassifyImageEdition(
        static_cast<std::uint32_t>(image_size),
        sections,
        n,
        engine_layout::kOriginalImageSize);
}

// Evaluates every readiness probe against the live main module. Reads are
// SEH-guarded: while the protector is still unpacking, a page may be
// briefly inaccessible, which simply means "not ready yet".
ProbeVerdict ProbeImageAt(const BYTE* base, std::size_t size) noexcept {
    if (base == nullptr || size == 0u) {
        return {ProbeStatus::kOutOfBounds, false, 0u};
    }
    const patcher_logic::ImageView view{
        base,
        size,
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(base))};
    ScopedTranslatorProbeGuard probeGuard;
    return [](const patcher_logic::ImageView& v) noexcept -> ProbeVerdict {
        __try {
            return patcher_logic::VerifyImageProbes(
                v,
                engine_layout::kReadinessBytes, std::size(engine_layout::kReadinessBytes),
                engine_layout::kReadinessPointers, std::size(engine_layout::kReadinessPointers));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return {ProbeStatus::kOutOfBounds, false, 0u};
        }
    }(view);
}

// True iff `eip` lies inside the protector's appended sections
// [base + kOriginalImageSize, base + image_size) or inside any of the five
// .text patch-site windows [base + rva, base + rva + len).
bool IsEipInUnsafePatchWindow(DWORD eip,
                              const BYTE* base,
                              std::size_t image_size) noexcept {
    const auto base_addr =
        static_cast<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(base));
    const auto eip_addr = static_cast<std::uintptr_t>(eip);

    if (image_size > engine_layout::kOriginalImageSize) {
        const std::uintptr_t prot_lo = base_addr + engine_layout::kOriginalImageSize;
        const std::uintptr_t prot_hi = base_addr + image_size;
        if (eip_addr >= prot_lo && eip_addr < prot_hi) {
            return true;
        }
    }

    for (const patcher_logic::ByteProbe& site : engine_layout::kReadinessBytes) {
        const std::uintptr_t site_lo = base_addr + site.rva;
        const std::uintptr_t site_hi = site_lo + site.len;
        if (eip_addr >= site_lo && eip_addr < site_hi) {
            return true;
        }
    }
    return false;
}

void LogVerdict(const char* prefix, const ProbeVerdict& v) noexcept {
    if (v.status == ProbeStatus::kMatch) {
        Log("%s: all readiness probes match", prefix);
        return;
    }
    const std::uint32_t rva = v.failed_is_pointer
        ? (v.failed_index < std::size(engine_layout::kReadinessPointers)
               ? engine_layout::kReadinessPointers[v.failed_index].rva
               : 0u)
        : (v.failed_index < std::size(engine_layout::kReadinessBytes)
               ? engine_layout::kReadinessBytes[v.failed_index].rva
               : 0u);
    Log("%s: %s probe #%u at RVA 0x%X %s", prefix,
        v.failed_is_pointer ? "relocation" : "code",
        static_cast<unsigned>(v.failed_index), rva,
        v.status == ProbeStatus::kMismatch ? "does not match yet" : "is unreadable");
}

// ── Default Win32 / subsystem seam bindings ──────────────────────────────

struct DefaultInstallScratch {
    ProportionalizerPatchReport prop{};
    TranslatorPrepReport prep{};
    TranslatorPatchReport trans{};
};

DefaultInstallScratch g_defaultScratch{};

BYTE* DefaultGetMainModuleBase(void*) noexcept {
    return reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
}

void DefaultPinSelfModule(void*) noexcept {
    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&DefaultPinSelfModule),
        &self);
}

DWORD DefaultGetTickCount(void*) noexcept {
    return GetTickCount();
}

void DefaultSleepMs(void*, DWORD ms) noexcept {
    Sleep(ms);
}

DWORD DefaultGetCurrentThreadId(void*) noexcept {
    return GetCurrentThreadId();
}

HANDLE DefaultOpenCurrentThreadHandle(void*) noexcept {
    HANDLE dup = nullptr;
    const BOOL ok = DuplicateHandle(
        GetCurrentProcess(),
        GetCurrentThread(),
        GetCurrentProcess(),
        &dup,
        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
        FALSE,
        0);
    return ok ? dup : nullptr;
}

void DefaultCloseThreadHandle(void*, HANDLE thread) noexcept {
    if (thread != nullptr) {
        CloseHandle(thread);
    }
}

DWORD DefaultSuspendThread(void*, HANDLE thread) noexcept {
    return SuspendThread(thread);
}

DWORD DefaultResumeThread(void*, HANDLE thread) noexcept {
    return ResumeThread(thread);
}

bool DefaultGetThreadEip(void*, HANDLE thread, DWORD* out_eip) noexcept {
    if (thread == nullptr || out_eip == nullptr) {
        return false;
    }
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL;
    if (!GetThreadContext(thread, &ctx)) {
        return false;
    }
    *out_eip = ctx.Eip;
    return true;
}

DWORD DefaultQueryPageProtect(void*, const void* addr) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0u || mbi.State != MEM_COMMIT) {
        return 0u;
    }
    return mbi.Protect;
}

void DefaultPatchMenuArchives(void*, menu_autopatch::ArchiveSet set) {
    menu_autopatch::EnsureMenuArchivePatched(set);
}

bool DefaultLoadTranslationTable(void*) {
    return TranslatorLoadTable();
}

bool DefaultPrepareHooks(void*, BYTE* base) noexcept {
    g_defaultScratch.prep = {};
    return TranslatorPrepareHooks(base, g_defaultScratch.prep);
}

QuietInstallOutcome DefaultApplyPatchesQuiet(void*, BYTE* base) noexcept {
    g_defaultScratch.prop = ProportionalizerApplyQuiet(base);
    g_defaultScratch.trans = {};
    if (g_defaultScratch.prep.decrypt_tramp_ready) {
        g_defaultScratch.trans = TranslatorApplyHooksQuiet(base);
    }
    return {g_defaultScratch.prop.all_ok, g_defaultScratch.trans.decrypt_installed};
}

void DefaultFinalizeInstall(void*, BYTE* base, const QuietInstallOutcome&) noexcept {
    ProportionalizerLogReport(g_defaultScratch.prop);
    TranslatorFinalizeHooks(base, g_defaultScratch.prep, g_defaultScratch.trans);
}

HookGateDeps NormalizeDeps(HookGateDeps deps) noexcept {
    const HookGateDeps def = HookGateDeps::MakeDefault();
    if (!deps.get_main_module_base) deps.get_main_module_base = def.get_main_module_base;
    if (!deps.pin_self_module) deps.pin_self_module = def.pin_self_module;
    if (!deps.get_tick_count) deps.get_tick_count = def.get_tick_count;
    if (!deps.sleep_ms) deps.sleep_ms = def.sleep_ms;
    if (!deps.get_current_thread_id) deps.get_current_thread_id = def.get_current_thread_id;
    if (!deps.open_current_thread_handle) {
        deps.open_current_thread_handle = def.open_current_thread_handle;
    }
    if (!deps.close_thread_handle) deps.close_thread_handle = def.close_thread_handle;
    if (!deps.suspend_thread) deps.suspend_thread = def.suspend_thread;
    if (!deps.resume_thread) deps.resume_thread = def.resume_thread;
    if (!deps.get_thread_eip) deps.get_thread_eip = def.get_thread_eip;
    if (!deps.query_page_protect) deps.query_page_protect = def.query_page_protect;
    if (!deps.patch_menu_archives) deps.patch_menu_archives = def.patch_menu_archives;
    if (!deps.load_translation_table) deps.load_translation_table = def.load_translation_table;
    if (!deps.prepare_hooks) deps.prepare_hooks = def.prepare_hooks;
    if (!deps.apply_patches_quiet) deps.apply_patches_quiet = def.apply_patches_quiet;
    if (!deps.finalize_install) deps.finalize_install = def.finalize_install;
    return deps;
}

}  // namespace

HookGateDeps HookGateDeps::MakeDefault() noexcept {
    HookGateDeps d{};
    d.context = nullptr;
    d.get_main_module_base = &DefaultGetMainModuleBase;
    d.pin_self_module = &DefaultPinSelfModule;
    d.get_tick_count = &DefaultGetTickCount;
    d.sleep_ms = &DefaultSleepMs;
    d.get_current_thread_id = &DefaultGetCurrentThreadId;
    d.open_current_thread_handle = &DefaultOpenCurrentThreadHandle;
    d.close_thread_handle = &DefaultCloseThreadHandle;
    d.suspend_thread = &DefaultSuspendThread;
    d.resume_thread = &DefaultResumeThread;
    d.get_thread_eip = &DefaultGetThreadEip;
    d.query_page_protect = &DefaultQueryPageProtect;
    d.patch_menu_archives = &DefaultPatchMenuArchives;
    d.load_translation_table = &DefaultLoadTranslationTable;
    d.prepare_hooks = &DefaultPrepareHooks;
    d.apply_patches_quiet = &DefaultApplyPatchesQuiet;
    d.finalize_install = &DefaultFinalizeInstall;
    d.waiter_timeout_ms = 120000u;
    d.poll_interval_ms = 1u;
    return d;
}

struct HookGateController::Impl {
    explicit Impl(HookGateDeps deps_in) noexcept : deps(NormalizeDeps(deps_in)) {}

    ~Impl() {
        if (abandoned_for_process_exit.load(std::memory_order_acquire)) {
            return;
        }
        Stop(false);
    }

    HookGateDeps deps;
    std::atomic<GateState> state{GateState::kPending};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> deferred{false};
    std::atomic<bool> abandoned_for_process_exit{false};
    std::atomic<DWORD> waiter_thread_id{0u};

    DWORD main_thread_id = 0u;
    DWORD attach_tick = 0u;
    HANDLE waiter_thread = nullptr;

    // SRWLOCK rather than std::mutex: constant-initialized, cannot throw, and
    // safe under the loader lock. Everything below is guarded by install_lock.
    SRWLOCK install_lock = SRWLOCK_INIT;
    HANDLE main_thread = nullptr;   // guarded
    bool table_attempted = false;   // guarded
    ProbeVerdict last_verdict{};    // guarded

    void CloseMainThreadLocked() noexcept {
        if (main_thread != nullptr) {
            deps.close_thread_handle(deps.context, main_thread);
            main_thread = nullptr;
        }
    }

    void EnsureTableLoadedLocked() {
        if (table_attempted) {
            return;
        }
        table_attempted = true;
        deps.load_translation_table(deps.context);
    }

    static DWORD ReadScriptStateQuiet(const BYTE* base) noexcept {
        ScopedTranslatorProbeGuard probeGuard;
        return [](const BYTE* img) noexcept -> DWORD {
            __try {
                return *reinterpret_cast<const DWORD*>(
                    img + engine_layout::kScriptStateGlobalRva);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0u;
            }
        }(base);
    }

    bool TryInstallLocked(Trigger trigger) {
        if (state.load(std::memory_order_acquire) == GateState::kInstalled) {
            return true;
        }

        // Step 1 (unsuspended): load TSV table, probe readiness, and allocate
        // W^X trampolines before any thread suspension.
        EnsureTableLoadedLocked();

        BYTE* base = deps.get_main_module_base(deps.context);
        const std::size_t image_size = MainImageSize(base);
        last_verdict = ProbeImageAt(base, image_size);
        if (last_verdict.status != ProbeStatus::kMatch) {
            return false;
        }

        deps.prepare_hooks(deps.context, base);

        const bool on_main_thread =
            (deps.get_current_thread_id(deps.context) == main_thread_id);

        DWORD script_state = 0u;
        DWORD install_elapsed_ms = 0u;
        QuietInstallOutcome outcome{};

        if (on_main_thread) {
            // Main thread is already stopped inside our call (DllMain or
            // forwarded winmm export): verify .text execute permission and
            // patch directly without self-suspending.
            const DWORD text_prot =
                deps.query_page_protect(deps.context, base + engine_layout::kTextStart);
            if (!IsExecutableProtection(text_prot)) {
                return false;
            }
            script_state = ReadScriptStateQuiet(base);
            outcome = deps.apply_patches_quiet(deps.context, base);
            install_elapsed_ms = deps.get_tick_count(deps.context) - attach_tick;
        } else {
            // Step 2 (cross-thread, main thread suspended): ZERO heap, ZERO
            // CRT locks, and ZERO Log() calls until ResumeNow() completes.
            if (main_thread == nullptr) {
                return false;
            }
            ScopedThreadSuspension suspension(deps, main_thread);
            if (!suspension.suspended()) {
                return false;
            }

            DWORD eip = 0u;
            if (!deps.get_thread_eip(deps.context, main_thread, &eip)) {
                return false;
            }
            if (IsEipInUnsafePatchWindow(eip, base, image_size)) {
                return false;
            }

            const DWORD text_prot =
                deps.query_page_protect(deps.context, base + engine_layout::kTextStart);
            if (!IsExecutableProtection(text_prot)) {
                return false;
            }

            last_verdict = ProbeImageAt(base, image_size);
            if (last_verdict.status != ProbeStatus::kMatch) {
                return false;
            }

            script_state = ReadScriptStateQuiet(base);
            outcome = deps.apply_patches_quiet(deps.context, base);
            install_elapsed_ms = deps.get_tick_count(deps.context) - attach_tick;
            suspension.ResumeNow();
        }

        // Step 3 (unsuspended): close main-thread handle, emit all diagnostics,
        // arm crash logger, and publish kInstalled.
        CloseMainThreadLocked();

        Log("HookGate: image ready -- installing (trigger: %s, %lu ms after attach)",
            TriggerName(trigger), install_elapsed_ms);
        if (script_state != 0u) {
            Log("HookGate: WARNING -- engine already had a script loaded; early "
                "system scripts were not patched");
        }

        deps.finalize_install(deps.context, base, outcome);
        state.store(GateState::kInstalled, std::memory_order_release);
        Log("HookGate: install complete (proportionalizer %s, translator %s)",
            outcome.proportionalizer_ok ? "OK" : "PARTIAL",
            outcome.translator_ok ? "OK" : "FAILED");
        return true;
    }

    static unsigned __stdcall WaiterThreadEntry(void* arg) noexcept {
        return static_cast<Impl*>(arg)->WaiterLoop();
    }

    unsigned WaiterLoop() noexcept {
        {
            ExclusiveLock lock(install_lock);
            EnsureTableLoadedLocked();
        }
        const DWORD start = deps.get_tick_count(deps.context);
        while (!stop_requested.load(std::memory_order_acquire)) {
            {
                ExclusiveLock lock(install_lock);
                if (TryInstallLocked(Trigger::kWaiter)) {
                    return 0u;
                }
                if (deps.get_tick_count(deps.context) - start >= deps.waiter_timeout_ms) {
                    LogVerdict("HookGate: waiter stopped after timeout (unknown exe "
                               "build?); only the winmm trigger remains",
                               last_verdict);
                    return 0u;
                }
            }
            deps.sleep_ms(deps.context, deps.poll_interval_ms);
        }
        return 0u;
    }

    void Start() {
        main_thread_id = deps.get_current_thread_id(deps.context);
        attach_tick = deps.get_tick_count(deps.context);
        deps.pin_self_module(deps.context);

        BYTE* base = deps.get_main_module_base(deps.context);
        const std::size_t image_size = MainImageSize(base);
        const patcher_logic::ImageEdition edition = DetectEdition(base, image_size);
        const ProbeVerdict at_attach = ProbeImageAt(base, image_size);

        if (edition == patcher_logic::ImageEdition::kProtected) {
            Log("HookGate: EDITION = protected (DLsite/Enigma layout: unnamed packed "
                "first section, SizeOfImage 0x%X) -- sin_sysd-only menu patch, "
                "deferred hook install",
                static_cast<unsigned>(image_size));
            deps.patch_menu_archives(deps.context, menu_autopatch::ArchiveSet::kSinSysdOnly);

            if (at_attach.status == ProbeStatus::kMatch) {
                ExclusiveLock lock(install_lock);
                if (TryInstallLocked(Trigger::kAttach)) {
                    return;
                }
            }

            LogVerdict("HookGate: main module still packed -- deferring install", at_attach);
            {
                ExclusiveLock lock(install_lock);
                main_thread = deps.open_current_thread_handle(deps.context);
            }
            if (main_thread == nullptr) {
                Log("HookGate: DuplicateHandle(main thread) failed (gle=%lu); "
                    "relying on main-thread winmm trigger",
                    GetLastError());
            }

            deferred.store(true, std::memory_order_release);
            unsigned tid = 0u;
            const std::uintptr_t raw = _beginthreadex(
                nullptr, 0u, &Impl::WaiterThreadEntry, this, 0u, &tid);
            waiter_thread = reinterpret_cast<HANDLE>(raw);
            waiter_thread_id.store(tid, std::memory_order_release);
            if (waiter_thread == nullptr) {
                Log("HookGate: _beginthreadex failed (gle=%lu); relying on winmm trigger only",
                    GetLastError());
            }
            return;
        }

        Log("HookGate: EDITION = %s -- full menu patch, immediate hook install",
            edition == patcher_logic::ImageEdition::kPlain
                ? "plain (unprotected exe)"
                : "unrecognized layout (treated as plain)");
        deps.patch_menu_archives(deps.context, menu_autopatch::ArchiveSet::kSinSysdAndBootup);
        if (at_attach.status != ProbeStatus::kMatch) {
            LogVerdict("HookGate: UNKNOWN EXE BUILD -- hooks NOT installed", at_attach);
            return;
        }
        ExclusiveLock lock(install_lock);
        TryInstallLocked(Trigger::kAttach);
    }

    void OnGameWinmmCall() noexcept {
        if (!deferred.load(std::memory_order_acquire)) {
            return;
        }
        if (state.load(std::memory_order_acquire) == GateState::kInstalled) {
            return;
        }
        ExclusiveLock lock(install_lock);
        TryInstallLocked(Trigger::kWinmmCall);
    }

    void Stop(bool process_terminating) noexcept {
        stop_requested.store(true, std::memory_order_release);
        if (process_terminating) {
            abandoned_for_process_exit.store(true, std::memory_order_release);
            return;
        }
        if (waiter_thread != nullptr) {
            const DWORD caller_tid = deps.get_current_thread_id(deps.context);
            if (caller_tid != waiter_thread_id.load(std::memory_order_acquire)) {
                WaitForSingleObject(waiter_thread, INFINITE);
            }
            CloseHandle(waiter_thread);
            waiter_thread = nullptr;
        }
        ExclusiveLock lock(install_lock);
        CloseMainThreadLocked();
    }
};

HookGateController::HookGateController(HookGateDeps deps)
    : impl_(std::make_unique<Impl>(deps)) {}

HookGateController::~HookGateController() = default;
HookGateController::HookGateController(HookGateController&&) noexcept = default;
HookGateController& HookGateController::operator=(HookGateController&&) noexcept = default;

void HookGateController::Start() {
    if (impl_) {
        impl_->Start();
    }
}

void HookGateController::OnGameWinmmCall() noexcept {
    if (impl_) {
        impl_->OnGameWinmmCall();
    }
}

void HookGateController::Stop(bool process_terminating) noexcept {
    if (impl_) {
        impl_->Stop(process_terminating);
    }
}

bool HookGateController::IsInstalled() const noexcept {
    return impl_ && impl_->state.load(std::memory_order_acquire) == GateState::kInstalled;
}

namespace {

HookGateController& GlobalGate() {
    static HookGateController instance;
    return instance;
}

}  // namespace

void Start() {
    GlobalGate().Start();
}

void OnGameWinmmCall() noexcept {
    GlobalGate().OnGameWinmmCall();
}

void Stop(bool process_terminating) noexcept {
    GlobalGate().Stop(process_terminating);
}

}  // namespace hook_gate
