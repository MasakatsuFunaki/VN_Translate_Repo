// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Keyless SHINMENU v1 XOR-delta menu patcher and first-launch auto-patcher
// for Data\sin_sysd.dat and Bootup.dat.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace menu_autopatch {

enum class PatchStatus {
    kApplied,
    kAlreadyUpToDate,
    kSkippedMissingInput,
    kFailed,
};

struct PatchResult {
    PatchStatus status = PatchStatus::kFailed;
    std::uint64_t patched_sin_sysd_bytes = 0u;
    std::uint64_t patched_bootup_bytes = 0u;
};

// Which archives a patch run touches.
//
// kSinSysdAndBootup (plain edition): both, as recorded in menu_patch.bin.
// kSinSysdOnly (DLsite edition): Data\sin_sysd.dat only, best effort per
// entry. That edition's Bootup.dat is a different revision (10 of 18
// entries differ, including 5 the patch replaces) and lives inside the
// Enigma protector's virtual file system rather than on disk, so its Bootup
// records are skipped (framing still validated) and no Bootup file is read
// or written. Its sin_sysd.dat also differs in 11 entries, 7 of which the
// patch replaces: a record whose original slice hash does not match is
// skipped (that entry stays as shipped) instead of failing the whole run.
// The patch content itself is still verified (new-payload hash), and a run
// where no sin_sysd record applies fails.
enum class ArchiveSet {
    kSinSysdAndBootup,
    kSinSysdOnly,
};

// Synchronized, idempotent SHINMENU v1 auto-patcher for Data\sin_sysd.dat
// and Bootup.dat. Creates atomic .bak backups, tracks applied patch identity
// via <game_dir>\menu_patch.applied so v2 updates re-apply cleanly from .bak,
// and recovers missing live archives from .bak.
class MenuAutoPatcher {
public:
    static constexpr const wchar_t* kDefaultMutexName =
        L"Local\\ShingakkouMenuPatchMutex";
    static constexpr std::uint32_t kDefaultMutexTimeoutMs = 10000u;

    explicit MenuAutoPatcher(
        std::wstring mutex_name = kDefaultMutexName,
        std::uint32_t mutex_timeout_ms = kDefaultMutexTimeoutMs);
    ~MenuAutoPatcher();

    MenuAutoPatcher(const MenuAutoPatcher&) = delete;
    MenuAutoPatcher& operator=(const MenuAutoPatcher&) = delete;
    MenuAutoPatcher(MenuAutoPatcher&&) noexcept;
    MenuAutoPatcher& operator=(MenuAutoPatcher&&) noexcept;

    PatchResult Apply(const std::wstring& game_dir,
                      ArchiveSet set = ArchiveSet::kSinSysdAndBootup) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Applies a SHINMENU v1 XOR-delta patch blob to unpatched DDP2 archives
// (Data\sin_sysd.dat and Bootup.dat) in memory.
// Returns true and populates out_patched_sin_sysd and out_patched_bootup on
// success; returns false on any header, entry count, or MurmurHash2 mismatch.
// The archives' total sizes need not equal the reference sizes recorded in
// the blob header: editions differ in entries the patch does not touch
// (the DLsite sin_sysd.dat differs in 11 unrelated entries), so integrity
// is established by the entry count plus the per-record hash of every
// original slice the patch replaces; untouched entries are copied verbatim.
// Every entry's stored slice must lie wholly inside its archive (a
// truncated archive is rejected, never padded or clamped).
// With ArchiveSet::kSinSysdOnly, orig_bootup is ignored, Bootup records are
// bounds-checked but not hash-validated or applied, out_patched_bootup is
// left empty, and sin_sysd records whose original slice differs are skipped
// (counted in *out_skipped_records when non-null; that count is 0 whenever
// the call returns false) rather than failing.
bool ApplyXorMenuPatchInMemory(
    const std::vector<std::uint8_t>& orig_sin_sysd,
    const std::vector<std::uint8_t>& orig_bootup,
    const std::vector<std::uint8_t>& patch_blob,
    std::vector<std::uint8_t>& out_patched_sin_sysd,
    std::vector<std::uint8_t>& out_patched_bootup,
    ArchiveSet set = ArchiveSet::kSinSysdAndBootup,
    std::size_t* out_skipped_records = nullptr);

// Synchronizes via Local\ShingakkouMenuPatchMutex, backs up Data\sin_sysd.dat
// and Bootup.dat to .bak if needed, and atomically patches them from
// <game_dir>\menu_patch.bin when not yet up to date with menu_patch.applied.
bool EnsureMenuArchivePatchedInDir(const std::wstring& game_dir,
                                   ArchiveSet set = ArchiveSet::kSinSysdAndBootup);

// Startup entrypoint (hook_gate, before the engine opens the archives):
// finds the game dir (exe dir, dll dir, or cwd holding menu_patch.bin +
// sin_sysd.dat) and patches it.
void EnsureMenuArchivePatched(ArchiveSet set = ArchiveSet::kSinSysdAndBootup);

}  // namespace menu_autopatch
