// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Deterministic DDP2 menu archive patcher, SHINMENU v1 keyless XOR-delta codec,
// SHINAPLD v1 applied-patch sentinel writer, and TGA 24/32-bit RAW/RLE codec
// for Data/sin_sysd.dat and Bootup.dat.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

#include "common/util.h"

namespace shin::menu {

inline constexpr std::size_t kTgaHeaderByteCount = 18;
inline constexpr std::uint8_t kTgaImageTypeUncompressedTrueColor = 2;
inline constexpr std::uint8_t kTgaImageTypeRleTrueColor = 10;
inline constexpr std::uint8_t kTgaBitDepth24 = 24;
inline constexpr std::uint8_t kTgaBitDepth32 = 32;
inline constexpr std::uint8_t kTgaDescriptorOriginMask = 0x20U;
inline constexpr std::size_t kBitsPerByte = 8;

inline constexpr std::size_t kXorMenuPatchMagicSize = 8;
inline constexpr std::uint32_t kXorMenuPatchFormatVersion = 1;
inline constexpr std::size_t kXorMenuPatchHeaderSize = 36;
inline constexpr std::size_t kXorMenuPatchRecordHeaderSize = 20;
inline constexpr std::uint32_t kXorMenuArchiveIdSinSysd = 0;
inline constexpr std::uint32_t kXorMenuArchiveIdBootup = 1;

// Target archive selection for menu patching:
//   - kAuto: inspects <game_dir>\神学校.exe (or Shingakkou.exe) PE layout on
//     disk; selects kSinSysdOnly when Enigma-protected (SizeOfImage > 0x98000,
//     unnamed first section, SizeOfRawData < VirtualSize) or when neither
//     executable nor Bootup.dat(.bak) exists on disk while the patch expects
//     Bootup, and kSinSysdAndBootup otherwise.
//   - kSinSysdAndBootup: plain edition; requires every replaced slice hash to
//     match and patches both Data\sin_sysd.dat and Bootup.dat when Bootup
//     records are present.
//   - kSinSysdOnly: DLsite edition; patches Data\sin_sysd.dat best-effort
//     (skipping entries whose original stored-slice hash differs in that
//     edition while still verifying new_raw_hash on every applied entry and
//     requiring >= 1 applied entry when sin_sysd records exist) and leaves
//     Bootup.dat untouched while still validating Bootup record framing and
//     archive_id in menu_patch.bin.
enum class MenuArchiveSet {
    kAuto,
    kSinSysdAndBootup,
    kSinSysdOnly,
};

struct TgaHeaderInfo {
    std::uint8_t id_length = 0;
    std::uint8_t color_map_type = 0;
    std::uint8_t image_type = 0;
    std::uint16_t color_map_first_entry = 0;
    std::uint16_t color_map_length = 0;
    std::uint8_t color_map_entry_size = 0;
    std::uint16_t x_origin = 0;
    std::uint16_t y_origin = 0;
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    std::uint8_t bpp = 0;
    std::uint8_t descriptor = 0;
};

struct MenuPatchOptions {
    std::string game_dir;
    std::string assets_dir;
    std::string patch_file;
    std::string build_patch_out;
    MenuArchiveSet archive_set = MenuArchiveSet::kAuto;
    bool verify = false;
};

struct MenuPatchStats {
    std::size_t sin_sysd_total_entries = 0;
    std::size_t sin_sysd_patched_tga_count = 0;
    std::size_t sin_sysd_patched_csv_count = 0;
    std::size_t sin_sysd_patched_raw_count = 0;
    std::size_t sin_sysd_skipped_count = 0;
    std::size_t bootup_total_entries = 0;
    std::size_t bootup_patched_count = 0;
    bool bootup_skipped = false;
    bool verified = false;
};

// Parses and validates the 18-byte TrueColor TGA header at the start of `data`.
// Preconditions: `data` holds candidate TGA bytes.
// Postconditions: returns parsed header with `color_map_type == 0`,
//   `image_type` in {2, 10}, `bpp` in {24, 32}, `width > 0`, `height > 0`, and
//   `data.size() >= 18 + id_length`.
// Errors: throws `std::runtime_error` if `data.size() < 18`, the image ID field
//   is truncated, or any header field violates the supported TrueColor contract.
TgaHeaderInfo ReadTgaHeader(const Bytes& data);

// Decodes a complete 24-bit or 32-bit TrueColor TGA (type 2 RAW or type 10 RLE).
// Preconditions: `data` satisfies `ReadTgaHeader(data)` and contains complete
//   pixel data after the 18-byte header and `id_length` ID bytes.
// Postconditions: returns `width * height * (bpp / 8)` BGR(A) bytes in the
//   scanline order stored in `data`.
// Errors: throws `std::runtime_error` on invalid header, truncated RAW pixel
//   data, truncated RLE stream/packet, or an RLE run overflowing total pixels.
Bytes DecodeTgaPixels(const Bytes& data);

// Encodes BGR(A) scanline pixels into a complete TGA buffer (type 2 or type 10).
// Preconditions: `header` has `id_length == 0`, `color_map_type == 0`,
//   `image_type` in {2, 10}, `bpp` in {24, 32}, `width > 0`, `height > 0`, and
//   `pixels.size() == width * height * (bpp / 8)`.
// Postconditions: returns a self-contained TGA image whose `DecodeTgaPixels`
//   round-trips `pixels` byte-for-byte; RLE packets never cross scanline ends.
// Errors: throws `std::runtime_error` on any invalid header field, non-zero
//   `id_length`, or pixel buffer size mismatch.
Bytes EncodeTga(const TgaHeaderInfo& header, const Bytes& pixels);

// Computes 32-bit little-endian MurmurHash2 (`m = 0x5BD1E995`, `r = 24`,
// `seed = static_cast<uint32_t>(len)`).
// Preconditions: `data != nullptr` whenever `len > 0` (`len == 0` permits null
//   or non-null `data` and returns `0`).
// Postconditions: returns the deterministic 32-bit digest used by SHINMENU v1
//   slice verification and SHINAPLD v1 sentinels.
std::uint32_t ComputeMenuMurmurHash2(const std::uint8_t* data, std::size_t len);

// Builds a SHINMENU v1 keyless XOR-delta patch blob from unpatched DDP2
// archives and uncompressed replacement payloads keyed by 0-based entry index.
// Preconditions: `orig_sin_sysd` (and `orig_bootup` when non-empty) are valid,
//   non-truncated DDP2 archives whose entry slices lie wholly within the data
//   region (`data_start <= offset` and `offset + stored <= archive.size()`) and
//   have non-zero stored length for every replaced entry.
// Postconditions: returns a self-contained SHINMENU v1 blob (`36`-byte header +
//   `sin_sysd` records + `Bootup` records).
// Errors: throws `std::runtime_error` if any DDP2 header/index/slice is invalid
//   or truncated, `orig_bootup.empty() && !bootup_replacements.empty()`, any
//   replacement index is out of range, or any replacement payload is empty.
Bytes BuildXorMenuPatchBlob(const Bytes& orig_sin_sysd,
                            const std::map<std::size_t, Bytes>& sin_sysd_replacements,
                            const Bytes& orig_bootup,
                            const std::map<std::size_t, Bytes>& bootup_replacements);

// Validates and applies a SHINMENU v1 XOR-delta patch blob in memory.
// Preconditions: `orig_sin_sysd` is a complete DDP2 archive matching the blob's
//   `sin_sysd` entry count (total archive byte size need not match the header's
//   reference size, provided every entry slice lies inside `[data_start, size]`).
//   When `set == MenuArchiveSet::kSinSysdAndBootup` (or `kAuto` with non-empty
//   `orig_bootup`) and the blob expects Bootup, `orig_bootup` must likewise be
//   a complete DDP2 archive matching `bootup_total`. When `set == kSinSysdOnly`
//   (or `kAuto` with empty `orig_bootup` when the blob expects Bootup),
//   `orig_bootup` is ignored while Bootup record framing and `archive_id` are
//   still validated.
// Postconditions: populates `out_patched_sin_sysd` (and `out_patched_bootup`
//   when Bootup is applied; empty otherwise) with reconstructed DDP2 bytes
//   wrapping replaced entries in 5-byte `0x1F` SHS literal blocks and copying
//   untouched/skipped entries verbatim; writes the skipped `sin_sysd` record
//   count to `*out_skipped_records` when non-null.
// Errors: throws `std::runtime_error` (leaving `*out_skipped_records == 0` when
//   non-null) on invalid magic/version, entry-count mismatch, truncated or
//   header-overlapping DDP2 slices, record framing/trailing-byte errors, wrong
//   `archive_id`, duplicate `entry_index`, out-of-range `entry_index`, zero-byte
//   original slice, `orig_slice_hash` mismatch under `kSinSysdAndBootup`,
//   `new_raw_hash` mismatch, or `0` applied `sin_sysd` records when
//   `sin_sysd_patch_count > 0`.
void ApplyXorMenuPatchBlobToDdp2(
    const Bytes& orig_sin_sysd,
    const Bytes& orig_bootup,
    const Bytes& patch_blob,
    Bytes& out_patched_sin_sysd,
    Bytes& out_patched_bootup,
    MenuArchiveSet set = MenuArchiveSet::kSinSysdAndBootup,
    std::size_t* out_skipped_records = nullptr);

// Thread-compatible per instance; cross-process file mutations on Windows are
// serialized via named mutex `Local\ShingakkouMenuPatchMutex`.
class MenuArchivePatcher {
public:
    // Stores `options` without performing disk I/O.
    explicit MenuArchivePatcher(MenuPatchOptions options);
    MenuArchivePatcher(const MenuArchivePatcher&) = delete;
    MenuArchivePatcher& operator=(const MenuArchivePatcher&) = delete;
    MenuArchivePatcher(MenuArchivePatcher&& other) noexcept;
    MenuArchivePatcher& operator=(MenuArchivePatcher&& other) noexcept;
    ~MenuArchivePatcher();

    // Synchronizes via `Local\ShingakkouMenuPatchMutex` (on Windows), reads
    // originals from `.bak` when present (else live `.dat`), validates and
    // reconstructs all target archives in memory (including optional `--verify`
    // SHS decompression and TGA header/pixel checks) BEFORE creating `.bak`
    // backups or modifying live files, then atomically commits `.bak` (once),
    // live archives, and (in `patch_file` mode) the 48-byte `SHINAPLD` v1
    // `<game_dir>\menu_patch.applied` sentinel.
    // Errors: throws `std::runtime_error` on mutex timeout, missing inputs,
    //   validation/verification failure (with zero `.bak` or `.tmp` files left
    //   behind), or disk commit failure.
    MenuPatchStats PatchArchives();

    // Returns the configured options passed at construction.
    const MenuPatchOptions& options() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace shin::menu
