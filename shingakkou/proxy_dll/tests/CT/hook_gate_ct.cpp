// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room component tests for hook_gate::HookGateController driven strictly
// through its public facade (Start / OnGameWinmmCall / Stop / IsInstalled)
// against an authentic in-memory PE32 image with zero internal mocks and
// mandatory outbound request/payload spies.
#include "hook_gate.h"

#include "engine_layout.h"
#include "proportionalizer.h"
#include "translator.h"

#include <windows.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace {

using hook_gate::HookGateController;
using hook_gate::HookGateDeps;
using hook_gate::QuietInstallOutcome;
using menu_autopatch::ArchiveSet;

constexpr std::uint32_t kProtectedImageSize = 0x100000u;
constexpr std::uint32_t kSafeOepRva = 0x12000u;
constexpr DWORD kMainThreadId = 0x11110001u;
constexpr DWORD kSecondaryWinmmThreadBase = 0x22220000u;
const HANDLE kMainThreadToken = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(0x5A5AA5A5u));

thread_local DWORD g_tlsFakeThreadId = 0u;

void WriteLe32(BYTE* dst, std::uint32_t v) noexcept {
    dst[0] = static_cast<BYTE>(v & 0xFFu);
    dst[1] = static_cast<BYTE>((v >> 8) & 0xFFu);
    dst[2] = static_cast<BYTE>((v >> 16) & 0xFFu);
    dst[3] = static_cast<BYTE>((v >> 24) & 0xFFu);
}

std::vector<BYTE> MakePeBuffer(bool protected_edition) {
    const std::uint32_t image_size =
        protected_edition ? kProtectedImageSize : engine_layout::kOriginalImageSize;
    std::vector<BYTE> img(image_size, 0xCCu);
    std::memset(img.data(), 0, 0x400u);
    // Clear kScriptStateGlobalRva dword to 0 (no script pre-loaded).
    WriteLe32(img.data() + engine_layout::kScriptStateGlobalRva, 0u);

    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(img.data());
    dos->e_magic = IMAGE_DOS_SIGNATURE;
    dos->e_lfanew = 0x80;

    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(img.data() + dos->e_lfanew);
    nt->Signature = IMAGE_NT_SIGNATURE;
    nt->FileHeader.Machine = IMAGE_FILE_MACHINE_I386;
    nt->FileHeader.NumberOfSections = 1;
    nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER32);
    nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    nt->OptionalHeader.SizeOfImage = image_size;

    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    if (protected_edition) {
        std::memset(sec->Name, 0, IMAGE_SIZEOF_SHORT_NAME);
        sec->Misc.VirtualSize = 0x40000u;
        sec->SizeOfRawData = 0x21800u;
    } else {
        const char kTextName[IMAGE_SIZEOF_SHORT_NAME] = {'.', 't', 'e', 'x', 't', 0, 0, 0};
        std::memcpy(sec->Name, kTextName, IMAGE_SIZEOF_SHORT_NAME);
        sec->Misc.VirtualSize = 0x3F5D7u;
        sec->SizeOfRawData = 0x3F600u;
    }
    return img;
}

void WriteUnpackedReadyBytes(std::vector<BYTE>& img) noexcept {
    const auto load_addr =
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(img.data()));
    for (const patcher_logic::ByteProbe& bp : engine_layout::kReadinessBytes) {
        std::memcpy(img.data() + bp.rva, bp.bytes, bp.len);
    }
    for (const patcher_logic::PointerProbe& pp : engine_layout::kReadinessPointers) {
        WriteLe32(img.data() + pp.rva, load_addr + pp.lo_rva);
    }
}

void WriteEncryptedPackedBytes(std::vector<BYTE>& img) noexcept {
    constexpr std::uint32_t kPreferredBase = 0x00400000u;
    for (const patcher_logic::ByteProbe& bp : engine_layout::kReadinessBytes) {
        for (std::size_t k = 0; k < bp.len; ++k) {
            img[bp.rva + k] = static_cast<BYTE>((bp.bytes[k] ^ 0xA7u) + static_cast<BYTE>(k));
        }
    }
    for (const patcher_logic::PointerProbe& pp : engine_layout::kReadinessPointers) {
        WriteLe32(img.data() + pp.rva, kPreferredBase + pp.lo_rva);
    }
}

struct GateSpyHarness {
    std::vector<BYTE> image;

    // Controlled clock & deterministic poll barrier so the test advances the
    // real _beginthreadex waiter thread one poll at a time with zero sleep()
    // flakiness and zero data races while mutating `image`.
    std::mutex poll_mu;
    std::condition_variable poll_cv;
    bool step_mode = false;
    bool waiter_parked = false;
    std::size_t allowed_polls = 0u;
    std::size_t completed_polls = 0u;

    std::atomic<DWORD> tick_ms{1000u};
    std::atomic<std::size_t> tick_queries{0u};
    std::atomic<DWORD> last_observed_sleep_ms{0u};
    std::atomic<DWORD> main_eip{0u};
    std::atomic<DWORD> text_protect{PAGE_EXECUTE_READ};

    // Configurable outcome & fault-injection toggles (clean-room-ct Rules 2 & 3.2).
    std::atomic<bool> configured_prop_ok{true};
    std::atomic<bool> configured_trans_ok{true};
    std::atomic<bool> fail_next_suspend{false};
    std::atomic<bool> fail_next_get_eip{false};
    std::atomic<bool> corrupt_probe_on_next_suspend{false};
    std::atomic<int> failed_suspend_calls{0};

    bool capture_waiter_os_handle = false;
    HANDLE captured_waiter_os_thread = nullptr;

    // Outbound call & payload spies (clean-room-ct Rule 2).
    std::atomic<int> pin_calls{0};
    std::atomic<int> menu_patch_calls{0};
    std::mutex archive_sets_mu;
    std::vector<ArchiveSet> observed_archive_sets;

    std::atomic<int> table_load_calls{0};
    std::atomic<int> prepare_calls{0};
    std::atomic<int> apply_quiet_calls{0};
    std::atomic<int> finalize_calls{0};

    std::atomic<BYTE*> observed_prepare_base{nullptr};
    std::atomic<BYTE*> observed_apply_base{nullptr};
    std::atomic<BYTE*> observed_finalize_base{nullptr};
    std::atomic<bool> finalize_outcome_recorded{false};
    std::atomic<bool> observed_finalize_prop_ok{false};
    std::atomic<bool> observed_finalize_trans_ok{false};
    std::atomic<const void*> observed_protect_query_addr{nullptr};

    std::atomic<int> open_handle_calls{0};
    std::atomic<int> close_handle_calls{0};
    std::atomic<HANDLE> last_closed_handle{nullptr};

    std::atomic<int> suspend_calls{0};
    std::atomic<int> resume_calls{0};
    std::atomic<int> active_suspend_depth{0};
    std::atomic<int> suspend_depth_at_apply{-1};
    std::atomic<int> suspend_depth_at_finalize{-1};
    std::atomic<bool> wrong_handle_seen{false};

    static BYTE* OnGetBase(void* ctx) noexcept {
        return static_cast<GateSpyHarness*>(ctx)->image.data();
    }

    static void OnPinSelf(void* ctx) noexcept {
        static_cast<GateSpyHarness*>(ctx)->pin_calls.fetch_add(1, std::memory_order_relaxed);
    }

    static DWORD OnGetTick(void* ctx) noexcept {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        const DWORD now = self->tick_ms.load(std::memory_order_acquire);
        self->tick_queries.fetch_add(1u, std::memory_order_acq_rel);
        self->poll_cv.notify_all();
        return now;
    }

    static void OnSleepMs(void* ctx, DWORD ms) noexcept {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        self->last_observed_sleep_ms.store(ms, std::memory_order_release);
        self->tick_ms.fetch_add(ms, std::memory_order_acq_rel);

        std::unique_lock<std::mutex> lk(self->poll_mu);
        if (self->capture_waiter_os_handle && self->captured_waiter_os_thread == nullptr) {
            self->captured_waiter_os_thread =
                OpenThread(SYNCHRONIZE, FALSE, GetCurrentThreadId());
        }
        ++self->completed_polls;
        self->waiter_parked = true;
        self->poll_cv.notify_all();
        if (self->step_mode) {
            self->poll_cv.wait(lk, [&] {
                return !self->step_mode || self->completed_polls <= self->allowed_polls;
            });
        }
        self->waiter_parked = false;
    }

    static DWORD OnGetCurrentThreadId(void*) noexcept {
        if (g_tlsFakeThreadId != 0u) {
            return g_tlsFakeThreadId;
        }
        return GetCurrentThreadId();
    }

    static HANDLE OnOpenCurrentThread(void* ctx) noexcept {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        self->open_handle_calls.fetch_add(1, std::memory_order_acq_rel);
        return kMainThreadToken;
    }

    static void OnCloseThreadHandle(void* ctx, HANDLE h) noexcept {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        if (h != kMainThreadToken) {
            self->wrong_handle_seen.store(true, std::memory_order_release);
        }
        self->last_closed_handle.store(h, std::memory_order_release);
        self->close_handle_calls.fetch_add(1, std::memory_order_acq_rel);
    }

    static DWORD OnSuspendThread(void* ctx, HANDLE h) noexcept {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        if (h != kMainThreadToken) {
            self->wrong_handle_seen.store(true, std::memory_order_release);
            return static_cast<DWORD>(-1);
        }
        if (self->fail_next_suspend.exchange(false, std::memory_order_acq_rel)) {
            self->failed_suspend_calls.fetch_add(1, std::memory_order_acq_rel);
            return static_cast<DWORD>(-1);
        }
        const int prev = self->active_suspend_depth.fetch_add(1, std::memory_order_acq_rel);
        self->suspend_calls.fetch_add(1, std::memory_order_acq_rel);
        if (self->corrupt_probe_on_next_suspend.exchange(false, std::memory_order_acq_rel)) {
            self->image[engine_layout::kRenderAdvanceRva] ^= 0xFFu;
        }
        return static_cast<DWORD>(prev);
    }

    static DWORD OnResumeThread(void* ctx, HANDLE h) noexcept {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        if (h != kMainThreadToken) {
            self->wrong_handle_seen.store(true, std::memory_order_release);
            return static_cast<DWORD>(-1);
        }
        const int prev = self->active_suspend_depth.fetch_sub(1, std::memory_order_acq_rel);
        self->resume_calls.fetch_add(1, std::memory_order_acq_rel);
        return static_cast<DWORD>(prev);
    }

    static bool OnGetThreadEip(void* ctx, HANDLE h, DWORD* out_eip) noexcept {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        if (h != kMainThreadToken || out_eip == nullptr) {
            self->wrong_handle_seen.store(true, std::memory_order_release);
            return false;
        }
        if (self->fail_next_get_eip.exchange(false, std::memory_order_acq_rel)) {
            return false;
        }
        *out_eip = self->main_eip.load(std::memory_order_acquire);
        return true;
    }

    static DWORD OnQueryPageProtect(void* ctx, const void* addr) noexcept {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        self->observed_protect_query_addr.store(addr, std::memory_order_release);
        return self->text_protect.load(std::memory_order_acquire);
    }

    static void OnPatchMenuArchives(void* ctx, ArchiveSet set) {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        {
            std::lock_guard<std::mutex> lk(self->archive_sets_mu);
            self->observed_archive_sets.push_back(set);
        }
        self->menu_patch_calls.fetch_add(1, std::memory_order_acq_rel);
    }

    static bool OnLoadTable(void* ctx) {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        self->table_load_calls.fetch_add(1, std::memory_order_acq_rel);
        return true;
    }

    static bool OnPrepareHooks(void* ctx, BYTE* base) noexcept {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        self->observed_prepare_base.store(base, std::memory_order_release);
        self->prepare_calls.fetch_add(1, std::memory_order_acq_rel);
        return true;
    }

    static QuietInstallOutcome OnApplyPatchesQuiet(void* ctx, BYTE* base) noexcept {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        self->observed_apply_base.store(base, std::memory_order_release);
        self->suspend_depth_at_apply.store(
            self->active_suspend_depth.load(std::memory_order_acquire),
            std::memory_order_release);
        self->apply_quiet_calls.fetch_add(1, std::memory_order_acq_rel);
        return {self->configured_prop_ok.load(std::memory_order_acquire),
                self->configured_trans_ok.load(std::memory_order_acquire)};
    }

    static void OnFinalizeInstall(void* ctx,
                                  BYTE* base,
                                  const QuietInstallOutcome& outcome) noexcept {
        auto* self = static_cast<GateSpyHarness*>(ctx);
        self->observed_finalize_base.store(base, std::memory_order_release);
        self->observed_finalize_prop_ok.store(outcome.proportionalizer_ok,
                                              std::memory_order_release);
        self->observed_finalize_trans_ok.store(outcome.translator_ok,
                                               std::memory_order_release);
        self->finalize_outcome_recorded.store(true, std::memory_order_release);
        self->suspend_depth_at_finalize.store(
            self->active_suspend_depth.load(std::memory_order_acquire),
            std::memory_order_release);
        self->finalize_calls.fetch_add(1, std::memory_order_acq_rel);
        self->poll_cv.notify_all();
    }

    HookGateDeps BuildDeps(DWORD timeout_ms = 5000u) noexcept {
        HookGateDeps d = HookGateDeps::MakeDefault();
        d.context = this;
        d.get_main_module_base = &OnGetBase;
        d.pin_self_module = &OnPinSelf;
        d.get_tick_count = &OnGetTick;
        d.sleep_ms = &OnSleepMs;
        d.get_current_thread_id = &OnGetCurrentThreadId;
        d.open_current_thread_handle = &OnOpenCurrentThread;
        d.close_thread_handle = &OnCloseThreadHandle;
        d.suspend_thread = &OnSuspendThread;
        d.resume_thread = &OnResumeThread;
        d.get_thread_eip = &OnGetThreadEip;
        d.query_page_protect = &OnQueryPageProtect;
        d.patch_menu_archives = &OnPatchMenuArchives;
        d.load_translation_table = &OnLoadTable;
        d.prepare_hooks = &OnPrepareHooks;
        d.apply_patches_quiet = &OnApplyPatchesQuiet;
        d.finalize_install = &OnFinalizeInstall;
        d.waiter_timeout_ms = timeout_ms;
        d.poll_interval_ms = 1u;
        return d;
    }

    void WaitForWaiterParkedOnPoll(std::size_t target_poll) {
        std::unique_lock<std::mutex> lk(poll_mu);
        ASSERT_TRUE(poll_cv.wait_for(lk, std::chrono::seconds(5), [&] {
            return waiter_parked && completed_polls >= target_poll;
        })) << "Timed out waiting for waiter poll #" << target_poll;
    }

    void AdvanceOneWaiterPoll(std::size_t next_poll) {
        {
            std::lock_guard<std::mutex> lk(poll_mu);
            allowed_polls = next_poll - 1u;
        }
        poll_cv.notify_all();
        WaitForWaiterParkedOnPoll(next_poll);
    }

    void ReleaseStepMode() {
        {
            std::lock_guard<std::mutex> lk(poll_mu);
            step_mode = false;
        }
        poll_cv.notify_all();
    }
};

class ScopedFakeThreadId {
public:
    explicit ScopedFakeThreadId(DWORD id) noexcept : prev_(g_tlsFakeThreadId) {
        g_tlsFakeThreadId = id;
    }
    ~ScopedFakeThreadId() { g_tlsFakeThreadId = prev_; }
    ScopedFakeThreadId(const ScopedFakeThreadId&) = delete;
    ScopedFakeThreadId& operator=(const ScopedFakeThreadId&) = delete;

private:
    DWORD prev_;
};

}  // namespace

TEST(HookGateControllerCt, PlainEditionInstallsImmediatelyOnAttachWithoutSelfSuspend) {
    const ScopedFakeThreadId main_tid(kMainThreadId);
    GateSpyHarness spy;
    spy.image = MakePeBuffer(/*protected_edition=*/false);
    WriteUnpackedReadyBytes(spy.image);

    HookGateController gate(spy.BuildDeps());
    gate.Start();

    EXPECT_TRUE(gate.IsInstalled());
    EXPECT_EQ(spy.pin_calls.load(), 1);
    ASSERT_EQ(spy.menu_patch_calls.load(), 1);
    ASSERT_EQ(spy.observed_archive_sets.size(), 1u);
    EXPECT_EQ(spy.observed_archive_sets[0], ArchiveSet::kSinSysdAndBootup);

    EXPECT_EQ(spy.table_load_calls.load(), 1);
    EXPECT_EQ(spy.prepare_calls.load(), 1);
    EXPECT_EQ(spy.apply_quiet_calls.load(), 1);
    EXPECT_EQ(spy.finalize_calls.load(), 1);
    EXPECT_EQ(spy.observed_prepare_base.load(), spy.image.data());
    EXPECT_EQ(spy.observed_apply_base.load(), spy.image.data());
    EXPECT_EQ(spy.observed_finalize_base.load(), spy.image.data());
    EXPECT_TRUE(spy.finalize_outcome_recorded.load());
    EXPECT_TRUE(spy.observed_finalize_prop_ok.load());
    EXPECT_TRUE(spy.observed_finalize_trans_ok.load());
    EXPECT_EQ(spy.observed_protect_query_addr.load(),
              spy.image.data() + engine_layout::kTextStart);

    // Same-thread install never duplicates or suspends the calling main thread.
    EXPECT_EQ(spy.open_handle_calls.load(), 0);
    EXPECT_EQ(spy.suspend_calls.load(), 0);
    EXPECT_EQ(spy.resume_calls.load(), 0);

    // Subsequent forwarded winmm calls are wait-free no-ops.
    gate.OnGameWinmmCall();
    EXPECT_EQ(spy.apply_quiet_calls.load(), 1);
    EXPECT_EQ(spy.table_load_calls.load(), 1);
    gate.Stop();
}

TEST(HookGateControllerCt, ProtectedEditionDefersAcrossUnsafeEipAndPageStatesThenInstallsOnceConcurrently) {
    const ScopedFakeThreadId main_tid(kMainThreadId);
    GateSpyHarness spy;
    spy.image = MakePeBuffer(/*protected_edition=*/true);
    WriteEncryptedPackedBytes(spy.image);

    const auto base_addr =
        static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(spy.image.data()));
    spy.main_eip.store(base_addr + engine_layout::kOriginalImageSize + 0x200u,
                       std::memory_order_release);
    spy.step_mode = true;
    spy.allowed_polls = 0u;

    HookGateController gate(spy.BuildDeps());
    gate.Start();

    // Immediately after Start(): sin_sysd-only menu patch ran, hooks still deferred.
    ASSERT_EQ(spy.menu_patch_calls.load(), 1);
    ASSERT_EQ(spy.observed_archive_sets.size(), 1u);
    EXPECT_EQ(spy.observed_archive_sets[0], ArchiveSet::kSinSysdOnly);
    EXPECT_EQ(spy.open_handle_calls.load(), 1);
    EXPECT_FALSE(gate.IsInstalled());

    // Poll 1 (still packed): waiter probes unsuspended, does not suspend or install.
    spy.WaitForWaiterParkedOnPoll(1u);
    EXPECT_EQ(spy.table_load_calls.load(), 1);
    EXPECT_EQ(spy.suspend_calls.load(), 0);
    EXPECT_EQ(spy.apply_quiet_calls.load(), 0);

    // Phase 2: protector decrypted & relocated .text, but main-thread EIP is still
    // inside protector sections [base + kOriginalImageSize, base + kProtectedImageSize).
    WriteUnpackedReadyBytes(spy.image);
    spy.main_eip.store(base_addr + engine_layout::kOriginalImageSize + 0x10u,
                       std::memory_order_release);
    spy.AdvanceOneWaiterPoll(2u);
    EXPECT_EQ(spy.suspend_calls.load(), 1);
    EXPECT_EQ(spy.resume_calls.load(), 1);
    EXPECT_EQ(spy.apply_quiet_calls.load(), 0);
    EXPECT_FALSE(gate.IsInstalled());

    // Phase 3: main-thread EIP sits mid-prologue inside a patch site
    // [kDecryptHxbRva, kDecryptHxbRva + 7) -> must NOT overwrite instructions under EIP!
    spy.main_eip.store(base_addr + engine_layout::kDecryptHxbRva + 3u,
                       std::memory_order_release);
    spy.AdvanceOneWaiterPoll(3u);
    EXPECT_EQ(spy.suspend_calls.load(), 2);
    EXPECT_EQ(spy.resume_calls.load(), 2);
    EXPECT_EQ(spy.apply_quiet_calls.load(), 0);
    EXPECT_FALSE(gate.IsInstalled());

    // Phase 4: main-thread EIP at safe .text OEP, but .text is still PAGE_READWRITE
    // (not yet marked executable by protector) -> must NOT install yet!
    spy.main_eip.store(base_addr + kSafeOepRva, std::memory_order_release);
    spy.text_protect.store(PAGE_READWRITE, std::memory_order_release);
    spy.AdvanceOneWaiterPoll(4u);
    EXPECT_EQ(spy.suspend_calls.load(), 3);
    EXPECT_EQ(spy.resume_calls.load(), 3);
    EXPECT_EQ(spy.apply_quiet_calls.load(), 0);
    EXPECT_FALSE(gate.IsInstalled());

    // Phase 5: .text transitions to PAGE_EXECUTE_READ while concurrent waiter thread
    // and four game threads calling OnGameWinmmCall() race to install.
    spy.text_protect.store(PAGE_EXECUTE_READ, std::memory_order_release);
    std::vector<std::thread> racers;
    racers.reserve(4u);
    for (DWORD t = 0; t < 4u; ++t) {
        racers.emplace_back([&gate, t] {
            const ScopedFakeThreadId worker_tid(kSecondaryWinmmThreadBase + t);
            for (int iter = 0; iter < 8; ++iter) {
                gate.OnGameWinmmCall();
            }
        });
    }
    spy.ReleaseStepMode();

    {
        std::unique_lock<std::mutex> lk(spy.poll_mu);
        ASSERT_TRUE(spy.poll_cv.wait_for(lk, std::chrono::seconds(5), [&] {
            return spy.finalize_calls.load(std::memory_order_acquire) >= 1;
        }));
    }
    for (std::thread& th : racers) {
        th.join();
    }

    // Main-thread OnGameWinmmCall after installation is an immediate no-op.
    gate.OnGameWinmmCall();
    gate.Stop();

    EXPECT_TRUE(gate.IsInstalled());
    EXPECT_FALSE(spy.wrong_handle_seen.load());
    EXPECT_EQ(spy.table_load_calls.load(), 1);
    EXPECT_EQ(spy.apply_quiet_calls.load(), 1);
    EXPECT_EQ(spy.finalize_calls.load(), 1);

    EXPECT_EQ(spy.observed_prepare_base.load(), spy.image.data());
    EXPECT_EQ(spy.observed_apply_base.load(), spy.image.data());
    EXPECT_EQ(spy.observed_finalize_base.load(), spy.image.data());
    EXPECT_TRUE(spy.finalize_outcome_recorded.load());
    EXPECT_TRUE(spy.observed_finalize_prop_ok.load());
    EXPECT_TRUE(spy.observed_finalize_trans_ok.load());
    EXPECT_EQ(spy.last_observed_sleep_ms.load(), 1u);
    EXPECT_EQ(spy.observed_protect_query_addr.load(),
              spy.image.data() + engine_layout::kTextStart);

    // Cross-thread commit happened strictly while main thread was suspended (depth == 1),
    // and finalize/logging happened strictly AFTER ResumeThread (depth == 0).
    EXPECT_EQ(spy.suspend_depth_at_apply.load(), 1);
    EXPECT_EQ(spy.suspend_depth_at_finalize.load(), 0);
    EXPECT_EQ(spy.active_suspend_depth.load(), 0);
    EXPECT_EQ(spy.suspend_calls.load(), spy.resume_calls.load());
    EXPECT_GE(spy.suspend_calls.load(), 4);

    // Duplicated main-thread handle was closed exactly once upon installation.
    EXPECT_EQ(spy.open_handle_calls.load(), 1);
    EXPECT_EQ(spy.close_handle_calls.load(), 1);
    EXPECT_EQ(spy.last_closed_handle.load(), kMainThreadToken);
}

TEST(HookGateControllerCt, UnknownExeBuildNeverInstallsAndProtectedTimeoutStillAllowsMainWinmmFallback) {
    // Part A: Unprotected unknown/mismatched EXE build -> 0 install calls.
    {
        const ScopedFakeThreadId main_tid(kMainThreadId);
        GateSpyHarness spy;
        spy.image = MakePeBuffer(/*protected_edition=*/false);
        WriteEncryptedPackedBytes(spy.image);  // wrong build bytes

        HookGateController gate(spy.BuildDeps());
        gate.Start();
        gate.OnGameWinmmCall();
        gate.Stop();

        EXPECT_FALSE(gate.IsInstalled());
        ASSERT_EQ(spy.menu_patch_calls.load(), 1);
        EXPECT_EQ(spy.observed_archive_sets[0], ArchiveSet::kSinSysdAndBootup);
        EXPECT_EQ(spy.table_load_calls.load(), 0);
        EXPECT_EQ(spy.prepare_calls.load(), 0);
        EXPECT_EQ(spy.apply_quiet_calls.load(), 0);
        EXPECT_EQ(spy.finalize_calls.load(), 0);
    }

    // Part B: Protected build whose waiter times out while packed still installs
    // cleanly via the main-thread OnGameWinmmCall() fallback once unpacked.
    {
        const ScopedFakeThreadId main_tid(kMainThreadId);
        GateSpyHarness spy;
        spy.image = MakePeBuffer(/*protected_edition=*/true);
        WriteEncryptedPackedBytes(spy.image);

        HookGateDeps deps = spy.BuildDeps(/*timeout_ms=*/5u);
        deps.poll_interval_ms = 5u;
        HookGateController gate(deps);
        gate.Start();

        // Tick query #1 = Start() attach_tick, #2 = WaiterLoop start,
        // #3 = Poll 1 (0 < 5 -> Sleep(5)), #4 = Poll 2 (5 >= 5 -> timeout exit
        // after Poll 2's TryInstallLocked already returned false).
        {
            std::unique_lock<std::mutex> lk(spy.poll_mu);
            ASSERT_TRUE(spy.poll_cv.wait_for(lk, std::chrono::seconds(5), [&] {
                return spy.tick_queries.load(std::memory_order_acquire) >= 4u;
            }));
        }
        EXPECT_FALSE(gate.IsInstalled());
        EXPECT_EQ(spy.apply_quiet_calls.load(), 0);

        // Unpack and invoke OnGameWinmmCall() on the main thread: installs without suspend!
        WriteUnpackedReadyBytes(spy.image);
        gate.OnGameWinmmCall();
        gate.Stop();

        EXPECT_TRUE(gate.IsInstalled());
        EXPECT_EQ(spy.last_observed_sleep_ms.load(), 5u);
        EXPECT_TRUE(spy.finalize_outcome_recorded.load());
        EXPECT_TRUE(spy.observed_finalize_prop_ok.load());
        EXPECT_TRUE(spy.observed_finalize_trans_ok.load());
        EXPECT_EQ(spy.table_load_calls.load(), 1);
        EXPECT_EQ(spy.apply_quiet_calls.load(), 1);
        EXPECT_EQ(spy.finalize_calls.load(), 1);
        EXPECT_EQ(spy.suspend_depth_at_apply.load(), 0);
        EXPECT_EQ(spy.suspend_calls.load(), 0);
        EXPECT_EQ(spy.resume_calls.load(), 0);
        EXPECT_EQ(spy.close_handle_calls.load(), 1);
    }
}

namespace {

class ScopedVirtualImage {
public:
    explicit ScopedVirtualImage(std::size_t size) noexcept
        : base_(static_cast<BYTE*>(
              VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))),
          size_(size) {}

    ~ScopedVirtualImage() {
        if (base_ != nullptr) {
            VirtualFree(base_, 0u, MEM_RELEASE);
        }
    }

    ScopedVirtualImage(const ScopedVirtualImage&) = delete;
    ScopedVirtualImage& operator=(const ScopedVirtualImage&) = delete;

    BYTE* get() const noexcept { return base_; }
    std::size_t size() const noexcept { return size_; }

private:
    BYTE* base_ = nullptr;
    std::size_t size_ = 0u;
};

class ScopedExeDirTsvFile {
public:
    explicit ScopedExeDirTsvFile(const std::string& content) {
        wchar_t buf[MAX_PATH] = {};
        const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
        if (len > 0u && len < MAX_PATH) {
            path_ = std::filesystem::path(std::wstring(buf, len)).parent_path() /
                    "translation_table.tsv";
            std::error_code ec;
            had_existing_ = std::filesystem::exists(path_, ec);
            if (!had_existing_) {
                std::ofstream out(path_, std::ios::binary);
                out.write(content.data(), static_cast<std::streamsize>(content.size()));
            }
        }
    }

    ~ScopedExeDirTsvFile() {
        if (!path_.empty() && !had_existing_) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
    }

    ScopedExeDirTsvFile(const ScopedExeDirTsvFile&) = delete;
    ScopedExeDirTsvFile& operator=(const ScopedExeDirTsvFile&) = delete;

    bool created() const noexcept { return !path_.empty() && !had_existing_; }

private:
    std::filesystem::path path_;
    bool had_existing_ = false;
};

class ScopedRealHooksCleanup {
public:
    ScopedRealHooksCleanup() { TranslatorInit(); }
    ~ScopedRealHooksCleanup() { CleanupNow(); }

    ScopedRealHooksCleanup(const ScopedRealHooksCleanup&) = delete;
    ScopedRealHooksCleanup& operator=(const ScopedRealHooksCleanup&) = delete;

    void CleanupNow() noexcept {
        if (cleaned_) {
            return;
        }
        cleaned_ = true;
        ProportionalizerShutdown(false);
        TranslatorShutdown(false);
    }

private:
    bool cleaned_ = false;
};

struct RealHostBoundarySpy {
    BYTE* image_base = nullptr;
    int pin_calls = 0;
    int menu_patch_calls = 0;
    ArchiveSet observed_archive_set = ArchiveSet::kSinSysdOnly;

    static BYTE* OnGetBase(void* ctx) noexcept {
        return static_cast<RealHostBoundarySpy*>(ctx)->image_base;
    }

    static void OnPinSelf(void* ctx) noexcept {
        ++static_cast<RealHostBoundarySpy*>(ctx)->pin_calls;
    }

    static void OnPatchMenuArchives(void* ctx, ArchiveSet set) {
        auto* self = static_cast<RealHostBoundarySpy*>(ctx);
        ++self->menu_patch_calls;
        self->observed_archive_set = set;
    }
};

std::int32_t ReadSignedLe32(const BYTE* p) noexcept {
    const std::uint32_t u =
        static_cast<std::uint32_t>(p[0]) |
        (static_cast<std::uint32_t>(p[1]) << 8) |
        (static_cast<std::uint32_t>(p[2]) << 16) |
        (static_cast<std::uint32_t>(p[3]) << 24);
    return static_cast<std::int32_t>(u);
}

std::uint32_t ReadUnsignedLe32(const BYTE* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

const void* ResolveRelJmpTarget(const BYTE* site) noexcept {
    const auto next_ip = reinterpret_cast<std::uintptr_t>(site + 5);
    const auto disp = static_cast<std::intptr_t>(ReadSignedLe32(site + 1));
    return reinterpret_cast<const void*>(
        static_cast<std::uintptr_t>(static_cast<std::intptr_t>(next_ip) + disp));
}

}  // namespace

TEST(HookGateControllerCt, RealCollaboratorsPatchExecutableImageEnforceWxAndRestoreOnDynamicUnload) {
    ScopedVirtualImage pe_mem(engine_layout::kOriginalImageSize);
    ASSERT_NE(pe_mem.get(), nullptr);
    BYTE* const base = pe_mem.get();

    // Populate authentic plain PE32 layout, readiness bytes, and relocated operands
    // pointing at this VirtualAlloc load address.
    const std::vector<BYTE> template_pe = MakePeBuffer(/*protected_edition=*/false);
    ASSERT_EQ(template_pe.size(), pe_mem.size());
    std::memcpy(base, template_pe.data(), template_pe.size());

    const auto load_addr =
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(base));
    for (const patcher_logic::ByteProbe& bp : engine_layout::kReadinessBytes) {
        std::memcpy(base + bp.rva, bp.bytes, bp.len);
    }
    WriteLe32(base + engine_layout::kDispatchOperandRva,
              load_addr + engine_layout::kOpDispatchTableRva);
    WriteLe32(base + engine_layout::kHeapOperandRva,
              load_addr + engine_layout::kGameHeapGlobalRva);
    WriteLe32(base + engine_layout::kStateOperandRva,
              load_addr + engine_layout::kScriptStateGlobalRva);

    // Distinct in-.text handler addresses for each of the 5 relocated jump opcodes.
    std::uint32_t orig_dispatch_handlers[sizeof(engine_layout::kJumpOpcodes)] = {};
    for (std::size_t idx = 0; idx < sizeof(engine_layout::kJumpOpcodes); ++idx) {
        const unsigned char op = engine_layout::kJumpOpcodes[idx];
        const std::uint32_t handler_addr =
            load_addr + 0x11100u + static_cast<std::uint32_t>(idx) * 0x100u;
        orig_dispatch_handlers[idx] = handler_addr;
        WriteLe32(base + engine_layout::DispatchEntryRva(op), handler_addr);
    }

    const std::vector<BYTE> unpatched_snapshot(base, base + pe_mem.size());

    // Enforce realistic section page protections (PE headers R, .text RX, .rdata/.data R)
    // so real ProportionalizerApplyQuiet / TranslatorApplyHooksQuiet must unprotect and
    // restore real Win32 page permissions via VirtualProtect.
    DWORD old_prot = 0u;
    ASSERT_NE(VirtualProtect(base, engine_layout::kTextStart, PAGE_READONLY, &old_prot), FALSE);
    ASSERT_NE(VirtualProtect(base + engine_layout::kTextStart,
                             engine_layout::kTextEnd - engine_layout::kTextStart,
                             PAGE_EXECUTE_READ,
                             &old_prot),
              FALSE);
    ASSERT_NE(VirtualProtect(base + engine_layout::kTextEnd,
                             engine_layout::kOriginalImageSize - engine_layout::kTextEnd,
                             PAGE_READONLY,
                             &old_prot),
              FALSE);

    const std::string kTsvContent = "\xEF\xBB\xBFテスト\tTest\r\n会話\tDialogue\r\n";
    ScopedExeDirTsvFile staged_tsv(kTsvContent);
    ASSERT_TRUE(staged_tsv.created());

    ScopedRealHooksCleanup hooks_cleanup;
    RealHostBoundarySpy host_spy;
    host_spy.image_base = base;

    // Keep 100% real MakeDefault() internal collaborators (TranslatorLoadTable,
    // TranslatorPrepareHooks, ProportionalizerApplyQuiet, TranslatorApplyHooksQuiet,
    // ProportionalizerLogReport, TranslatorFinalizeHooks, DefaultQueryPageProtect).
    HookGateDeps deps = HookGateDeps::MakeDefault();
    deps.context = &host_spy;
    deps.get_main_module_base = &RealHostBoundarySpy::OnGetBase;
    deps.pin_self_module = &RealHostBoundarySpy::OnPinSelf;
    deps.patch_menu_archives = &RealHostBoundarySpy::OnPatchMenuArchives;

    HookGateController gate(deps);
    gate.Start();

    ASSERT_TRUE(gate.IsInstalled());
    EXPECT_EQ(host_spy.pin_calls, 1);
    EXPECT_EQ(host_spy.menu_patch_calls, 1);
    EXPECT_EQ(host_spy.observed_archive_set, ArchiveSet::kSinSysdAndBootup);

    // 1. Verify all 3 proportionalizer .text patch sites.
    constexpr BYTE kExpectedRenderAdv[3] = {0x6Au, 0x08u, 0x5Bu};
    constexpr BYTE kExpectedMeasureHalf[2] = {0xB0u, 0x08u};
    constexpr BYTE kExpectedLoopAdv[3] = {0x6Au, 0x10u, 0x5Eu};
    EXPECT_EQ(std::memcmp(base + engine_layout::kRenderAdvanceRva, kExpectedRenderAdv, 3u), 0);
    EXPECT_EQ(std::memcmp(base + engine_layout::kMeasureHalfRva, kExpectedMeasureHalf, 2u), 0);
    EXPECT_EQ(std::memcmp(base + engine_layout::kLoopAdvanceRva, kExpectedLoopAdv, 3u), 0);

    // 2. Verify decrypt_hxb (0xE810, 7B) and wide_sprintf reporter (0xCFD0, 8B) JMPs + NOP tails.
    const BYTE* const decrypt_site = base + engine_layout::kDecryptHxbRva;
    ASSERT_EQ(decrypt_site[0], 0xE9u);
    EXPECT_EQ(decrypt_site[5], 0x90u);
    EXPECT_EQ(decrypt_site[6], 0x90u);
    const void* const decrypt_tramp = ResolveRelJmpTarget(decrypt_site);

    const BYTE* const reporter_site = base + engine_layout::kWideSprintfRva;
    ASSERT_EQ(reporter_site[0], 0xE9u);
    EXPECT_EQ(reporter_site[5], 0x90u);
    EXPECT_EQ(reporter_site[6], 0x90u);
    EXPECT_EQ(reporter_site[7], 0x90u);
    const void* const reporter_tramp = ResolveRelJmpTarget(reporter_site);

    // 3. Verify all 5 kJumpOpcodes dispatch-table entries point to distinct jump stubs.
    std::uint32_t patched_jump_stubs[sizeof(engine_layout::kJumpOpcodes)] = {};
    for (std::size_t idx = 0; idx < sizeof(engine_layout::kJumpOpcodes); ++idx) {
        const unsigned char op = engine_layout::kJumpOpcodes[idx];
        patched_jump_stubs[idx] = ReadUnsignedLe32(base + engine_layout::DispatchEntryRva(op));
        EXPECT_NE(patched_jump_stubs[idx], orig_dispatch_handlers[idx]) << "opcode=" << int{op};
        for (std::size_t prev = 0; prev < idx; ++prev) {
            EXPECT_NE(patched_jump_stubs[idx], patched_jump_stubs[prev]);
        }
    }
    const void* const jump_stub0 =
        reinterpret_cast<const void*>(static_cast<std::uintptr_t>(patched_jump_stubs[0]));

    // 4. Verify W^X (PAGE_EXECUTE_READ, never RWX) on all three allocated trampolines,
    // and verify section protections on .text (RX) and .rdata (R) were restored.
    MEMORY_BASIC_INFORMATION mbi_decrypt{};
    MEMORY_BASIC_INFORMATION mbi_reporter{};
    MEMORY_BASIC_INFORMATION mbi_jump{};
    ASSERT_NE(VirtualQuery(decrypt_tramp, &mbi_decrypt, sizeof(mbi_decrypt)), 0u);
    ASSERT_NE(VirtualQuery(reporter_tramp, &mbi_reporter, sizeof(mbi_reporter)), 0u);
    ASSERT_NE(VirtualQuery(jump_stub0, &mbi_jump, sizeof(mbi_jump)), 0u);

    EXPECT_EQ(mbi_decrypt.State, static_cast<DWORD>(MEM_COMMIT));
    EXPECT_EQ(mbi_decrypt.Protect, static_cast<DWORD>(PAGE_EXECUTE_READ));
    EXPECT_EQ(mbi_reporter.State, static_cast<DWORD>(MEM_COMMIT));
    EXPECT_EQ(mbi_reporter.Protect, static_cast<DWORD>(PAGE_EXECUTE_READ));
    EXPECT_EQ(mbi_jump.State, static_cast<DWORD>(MEM_COMMIT));
    EXPECT_EQ(mbi_jump.Protect, static_cast<DWORD>(PAGE_EXECUTE_READ));

    PVOID const decrypt_alloc_base = mbi_decrypt.AllocationBase;
    PVOID const reporter_alloc_base = mbi_reporter.AllocationBase;
    PVOID const jump_alloc_base = mbi_jump.AllocationBase;

    MEMORY_BASIC_INFORMATION mbi_text{};
    MEMORY_BASIC_INFORMATION mbi_rdata{};
    ASSERT_NE(VirtualQuery(base + engine_layout::kTextStart, &mbi_text, sizeof(mbi_text)), 0u);
    ASSERT_NE(
        VirtualQuery(base + engine_layout::kOpDispatchTableRva, &mbi_rdata, sizeof(mbi_rdata)),
        0u);
    EXPECT_EQ(mbi_text.Protect, static_cast<DWORD>(PAGE_EXECUTE_READ));
    EXPECT_EQ(mbi_rdata.Protect, static_cast<DWORD>(PAGE_READONLY));

    // 5. Dynamic unload (process_terminating = false) restores all 5 .text sites and
    // all 5 dispatch-table entries byte-for-byte and frees all 3 trampoline allocations.
    gate.Stop(false);
    hooks_cleanup.CleanupNow();

    EXPECT_EQ(std::memcmp(base, unpatched_snapshot.data(), unpatched_snapshot.size()), 0);

    MEMORY_BASIC_INFORMATION freed_decrypt{};
    MEMORY_BASIC_INFORMATION freed_reporter{};
    MEMORY_BASIC_INFORMATION freed_jump{};
    ASSERT_NE(VirtualQuery(decrypt_alloc_base, &freed_decrypt, sizeof(freed_decrypt)), 0u);
    ASSERT_NE(VirtualQuery(reporter_alloc_base, &freed_reporter, sizeof(freed_reporter)), 0u);
    ASSERT_NE(VirtualQuery(jump_alloc_base, &freed_jump, sizeof(freed_jump)), 0u);
    EXPECT_EQ(freed_decrypt.State, static_cast<DWORD>(MEM_FREE));
    EXPECT_EQ(freed_reporter.State, static_cast<DWORD>(MEM_FREE));
    EXPECT_EQ(freed_jump.State, static_cast<DWORD>(MEM_FREE));
}

TEST(HookGateControllerCt,
     RecoversFromSuspendEipAndToctouProbeFaultsForwardsAsymmetricOutcomesAndSupportsPendingStopModes) {
    // Part A: Sequential recoverable OS faults (SuspendThread failure, GetThreadContext
    // failure while suspended, and suspended TOCTOU re-probe mismatch) + asymmetric
    // {true, false} QuietInstallOutcome forwarding.
    {
        const ScopedFakeThreadId main_tid(kMainThreadId);
        GateSpyHarness spy;
        spy.image = MakePeBuffer(/*protected_edition=*/true);
        WriteEncryptedPackedBytes(spy.image);

        const auto base_addr =
            static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(spy.image.data()));
        spy.main_eip.store(base_addr + kSafeOepRva, std::memory_order_release);
        spy.configured_prop_ok.store(true, std::memory_order_release);
        spy.configured_trans_ok.store(false, std::memory_order_release);
        spy.step_mode = true;
        spy.allowed_polls = 0u;

        HookGateDeps deps = spy.BuildDeps();
        deps.poll_interval_ms = 3u;
        HookGateController gate(deps);
        gate.Start();

        // Poll 1 (still packed): park waiter, verify poll_interval_ms == 3u forwarded.
        spy.WaitForWaiterParkedOnPoll(1u);
        EXPECT_EQ(spy.last_observed_sleep_ms.load(), 3u);
        EXPECT_FALSE(gate.IsInstalled());

        // Unpack bytes, then inject Fault 1: SuspendThread returns (DWORD)-1 ->
        // ScopedThreadSuspension must NOT call ResumeThread.
        WriteUnpackedReadyBytes(spy.image);
        spy.fail_next_suspend.store(true, std::memory_order_release);
        spy.AdvanceOneWaiterPoll(2u);
        EXPECT_EQ(spy.failed_suspend_calls.load(), 1);
        EXPECT_EQ(spy.suspend_calls.load(), 0);
        EXPECT_EQ(spy.resume_calls.load(), 0);
        EXPECT_FALSE(gate.IsInstalled());

        // Fault 2: GetThreadContext/get_thread_eip fails while suspended ->
        // ScopedThreadSuspension MUST call ResumeThread cleanly.
        spy.fail_next_get_eip.store(true, std::memory_order_release);
        spy.AdvanceOneWaiterPoll(3u);
        EXPECT_EQ(spy.suspend_calls.load(), 1);
        EXPECT_EQ(spy.resume_calls.load(), 1);
        EXPECT_EQ(spy.active_suspend_depth.load(), 0);
        EXPECT_FALSE(gate.IsInstalled());

        // Fault 3: TOCTOU probe mismatch while suspended (unsuspended ProbeImageAt
        // matches, then byte at kRenderAdvanceRva flips before suspended re-probe) ->
        // ScopedThreadSuspension MUST call ResumeThread without patching.
        spy.corrupt_probe_on_next_suspend.store(true, std::memory_order_release);
        spy.AdvanceOneWaiterPoll(4u);
        EXPECT_EQ(spy.suspend_calls.load(), 2);
        EXPECT_EQ(spy.resume_calls.load(), 2);
        EXPECT_EQ(spy.active_suspend_depth.load(), 0);
        EXPECT_EQ(spy.apply_quiet_calls.load(), 0);
        EXPECT_FALSE(gate.IsInstalled());

        // Restore corrupted byte -> next poll installs cleanly and forwards {true, false}.
        spy.image[engine_layout::kRenderAdvanceRva] = engine_layout::kRenderAdvanceOrig[0];
        spy.ReleaseStepMode();
        {
            std::unique_lock<std::mutex> lk(spy.poll_mu);
            ASSERT_TRUE(spy.poll_cv.wait_for(lk, std::chrono::seconds(5), [&] {
                return spy.finalize_calls.load(std::memory_order_acquire) >= 1;
            }));
        }
        gate.Stop(false);

        EXPECT_TRUE(gate.IsInstalled());
        EXPECT_EQ(spy.suspend_calls.load(), 3);
        EXPECT_EQ(spy.resume_calls.load(), 3);
        EXPECT_EQ(spy.active_suspend_depth.load(), 0);
        EXPECT_TRUE(spy.finalize_outcome_recorded.load());
        EXPECT_TRUE(spy.observed_finalize_prop_ok.load());
        EXPECT_FALSE(spy.observed_finalize_trans_ok.load());
    }

    // Part B: Opposite asymmetric {false, true} QuietInstallOutcome forwarding.
    {
        const ScopedFakeThreadId main_tid(kMainThreadId);
        GateSpyHarness spy;
        spy.image = MakePeBuffer(/*protected_edition=*/false);
        WriteUnpackedReadyBytes(spy.image);
        spy.configured_prop_ok.store(false, std::memory_order_release);
        spy.configured_trans_ok.store(true, std::memory_order_release);

        HookGateController gate(spy.BuildDeps());
        gate.Start();
        gate.Stop(false);

        EXPECT_TRUE(gate.IsInstalled());
        EXPECT_TRUE(spy.finalize_outcome_recorded.load());
        EXPECT_FALSE(spy.observed_finalize_prop_ok.load());
        EXPECT_TRUE(spy.observed_finalize_trans_ok.load());
    }

    // Part C: Active-waiter Stop(false) while GateState::kPending joins waiter thread
    // and closes the duplicated main-thread handle.
    {
        const ScopedFakeThreadId main_tid(kMainThreadId);
        GateSpyHarness spy;
        spy.image = MakePeBuffer(/*protected_edition=*/true);
        WriteEncryptedPackedBytes(spy.image);
        spy.step_mode = true;
        spy.allowed_polls = 0u;

        HookGateDeps deps = spy.BuildDeps();
        deps.poll_interval_ms = 7u;
        HookGateController gate(deps);
        gate.Start();

        spy.WaitForWaiterParkedOnPoll(1u);
        EXPECT_EQ(spy.last_observed_sleep_ms.load(), 7u);
        EXPECT_FALSE(gate.IsInstalled());

        spy.ReleaseStepMode();
        gate.Stop(false);

        EXPECT_FALSE(gate.IsInstalled());
        EXPECT_EQ(spy.open_handle_calls.load(), 1);
        EXPECT_EQ(spy.close_handle_calls.load(), 1);
        EXPECT_EQ(spy.last_closed_handle.load(), kMainThreadToken);
    }

    // Part D: Active-waiter Stop(true) (process_terminating = true) while
    // GateState::kPending returns non-blocking without waiting on the parked waiter
    // or closing handles under loader shutdown; we then release the barrier and
    // join the captured OS thread handle before test teardown.
    {
        const ScopedFakeThreadId main_tid(kMainThreadId);
        GateSpyHarness spy;
        spy.image = MakePeBuffer(/*protected_edition=*/true);
        WriteEncryptedPackedBytes(spy.image);
        spy.step_mode = true;
        spy.allowed_polls = 0u;
        spy.capture_waiter_os_handle = true;

        HookGateController gate(spy.BuildDeps());
        gate.Start();

        spy.WaitForWaiterParkedOnPoll(1u);
        ASSERT_NE(spy.captured_waiter_os_thread, nullptr);

        // Waiter is still parked inside OnSleepMs: Stop(true) MUST return immediately!
        gate.Stop(true);
        EXPECT_FALSE(gate.IsInstalled());
        EXPECT_EQ(spy.close_handle_calls.load(), 0);

        spy.ReleaseStepMode();
        EXPECT_EQ(WaitForSingleObject(spy.captured_waiter_os_thread, 5000u), WAIT_OBJECT_0);
        CloseHandle(spy.captured_waiter_os_thread);
        spy.captured_waiter_os_thread = nullptr;
    }
}
