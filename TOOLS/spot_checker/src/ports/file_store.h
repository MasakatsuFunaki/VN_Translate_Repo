// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once

#include "common/status.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace spot_checker {

// Pure protocol interface for filesystem access and atomic file replacement.
// Enables deterministic mid-batch write-fault injection in component tests
// without OS file-locking hacks.
class IFileStore {
public:
    virtual ~IFileStore();

    IFileStore(const IFileStore&) = delete;
    IFileStore& operator=(const IFileStore&) = delete;

    virtual bool exists(const std::filesystem::path& path) const = 0;
    virtual bool is_directory(const std::filesystem::path& path) const = 0;

    // Lists immediate regular files in `dir`, sorted lexicographically by UTF-8
    // filename (`path.filename().u8string()`). Returns an empty vector if `dir`
    // does not exist.
    virtual std::vector<std::filesystem::path> list_regular_files(
        const std::filesystem::path& dir) const = 0;

    // Reads full binary/UTF-8 bytes of `path` without newline translation.
    // Returns `ErrorCode::IoError` if `path` does not exist or cannot be read.
    virtual Result<std::string> read_text(
        const std::filesystem::path& path) const = 0;

    // Writes `content` to a sibling `<path>.tmp` file (creating parent
    // directories if needed) and atomically renames over `path`. Removes
    // `<path>.tmp` on failure and returns `ErrorCode::IoError`.
    virtual Status write_text_atomic(const std::filesystem::path& path,
                                     std::string_view content) = 0;

    // Removes a regular file at `path`. Returns `Status::ok()` when `path`
    // does not exist, `ErrorCode::InvalidArgument` when `path` is empty, and
    // `ErrorCode::IoError` if `path` is a directory or removal fails.
    virtual Status remove_file(const std::filesystem::path& path) = 0;

protected:
    IFileStore() = default;
    IFileStore(IFileStore&&) noexcept = default;
    IFileStore& operator=(IFileStore&&) noexcept = default;
};

class DiskFileStore final : public IFileStore {
public:
    DiskFileStore() = default;
    ~DiskFileStore() override;

    bool exists(const std::filesystem::path& path) const override;
    bool is_directory(const std::filesystem::path& path) const override;
    std::vector<std::filesystem::path> list_regular_files(
        const std::filesystem::path& dir) const override;
    Result<std::string> read_text(
        const std::filesystem::path& path) const override;
    Status write_text_atomic(const std::filesystem::path& path,
                             std::string_view content) override;
    Status remove_file(const std::filesystem::path& path) override;
};

// Defunctionalized all-or-nothing multi-file atomic write plan over `IFileStore`.
// Snapshots pre-images (`std::optional<std::string>`) before mutating `store`;
// on mid-batch write failure or explicit post-commit `rollback`, restores
// pre-existing files via `write_text_atomic` and removes newly created files
// via `remove_file` in strict LIFO reverse order.
class TransactionalFilePlan {
public:
    TransactionalFilePlan() = default;

    // Pre-allocates storage for `count` staged file writes without altering
    // `empty()` or `size()`.
    void reserve(std::size_t count);
    bool empty() const noexcept { return entries_.empty(); }
    std::size_t size() const noexcept { return entries_.size(); }

    // Snapshots the current on-disk pre-image of `path` via `store.exists(path)`
    // and (when present) `store.read_text(path)`, then appends `(path, content)`.
    // - Error/Postcondition: if `store.exists(path)` is true and `read_text`
    //   fails, returns that `Status` (`ErrorCode::IoError`) without mutating
    //   staged entries (`empty()` and `size()` remain unchanged).
    Status stage(const IFileStore& store,
                 std::filesystem::path path,
                 std::string content);

    // Appends `(path, content)` with a caller-supplied `pre_image`
    // (`std::nullopt` when `path` did not exist prior to this transaction;
    // non-null bytes when `path` already existed), performing zero `store` I/O.
    void stage_with_pre_image(std::filesystem::path path,
                              std::optional<std::string> pre_image,
                              std::string content);

    // Executes all staged writes `[0, size())` in FIFO order via
    // `store.write_text_atomic`.
    // - Postcondition on success: returns `Status::ok()` with all `size()`
    //   entries committed and armed for optional post-commit `rollback()`.
    // - Postcondition on failure at index `k`: automatically rolls back
    //   `[0, k)` in strict LIFO reverse order (`k - 1` down to `0`, so
    //   duplicate paths restore their earliest pre-image last), resets the
    //   committed count to `0`, and returns the failing `Status`.
    Status commit(IFileStore& store);

    // Rolls back all currently committed entries (`[0, committed_count_)`) in
    // strict LIFO reverse order (`write_text_atomic(*pre_image)` if pre-existing,
    // `remove_file(path)` if newly created) and resets `committed_count_` to `0`
    // so repeat `rollback()` calls are idempotent no-ops.
    void rollback(IFileStore& store);

private:
    struct StagedWrite {
        std::filesystem::path path;
        std::optional<std::string> pre_image;
        std::string content;
    };

    void rollback_prefix(IFileStore& store, std::size_t count);

    std::vector<StagedWrite> entries_;
    std::size_t committed_count_ = 0;
};

}  // namespace spot_checker
