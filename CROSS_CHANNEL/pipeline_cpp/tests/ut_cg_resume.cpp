// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Unit tests for narrative-CG resume coverage predicates: per-archive scan
// tracking, painted-BMP + region translation readiness, and moved-root path
// resolution.
#include "cg/cg_pipeline.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace bj = boost::json;
namespace cg = crc::cg;
namespace fs = std::filesystem;

namespace {

class ScopedTempDir {
public:
    ScopedTempDir() {
        static std::atomic<unsigned int> seq{0};
        const std::string name =
            "crc_ut_cg_resume_" + std::to_string(++seq);
        dir_ = fs::temp_directory_path() / fs::u8path(name);
        std::error_code ec;
        fs::remove_all(dir_, ec);
        fs::create_directories(dir_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const fs::path& path() const { return dir_; }

private:
    fs::path dir_;
};

struct ResumePaths {
    ScopedTempDir root;
    std::string painted_file;
    std::string absent_file;
    std::string patched_dir;
    std::string moved_root_path;
    std::string same_name_in_patched_dir;

    ResumePaths() {
        const fs::path painted = root.path() / "patched.bmp";
        {
            std::ofstream out(painted, std::ios::binary);
            out << "BM";
        }
        painted_file = painted.u8string();
        absent_file = (root.path() / "absent.bmp").u8string();

        const fs::path out_dir = root.path() / "out";
        fs::create_directories(out_dir);
        patched_dir = out_dir.u8string();

        moved_root_path =
            (root.path() / "old_root" / "narrative_patched" / "moved.bmp").u8string();

        const fs::path moved_here = out_dir / "moved.bmp";
        {
            std::ofstream out(moved_here, std::ios::binary);
            out << "BM";
        }
        same_name_in_patched_dir = moved_here.u8string();
    }
};

cg::ScanKey key(const std::string& arc, const std::string& entry) {
    return cg::ScanKey{arc, entry};
}

const std::vector<cg::ScanKey>& sample_targets() {
    static const std::vector<cg::ScanKey> v = {
        key("sys.cpk", "title"), key("sys.cpk", "menu"), key("ev.cpk", "title"),
        key("ev.cpk", "ev01"),   key("ev.cpk", "ev02"),
    };
    return v;
}

bj::object candidate(const std::string& entry, bool has_regions,
                     const std::string& patched) {
    bj::object c;
    c["arc"] = "ev.cpk";
    c["entry"] = entry;
    c["regions"] = has_regions ? bj::value(bj::array{}) : bj::value(nullptr);
    if (!patched.empty()) {
        c["patched_bmp"] = patched;
    }
    return c;
}

}  // namespace

TEST(CgResume, ScanCoverageTracksPerArchiveKeysAndIgnoresExtraneousEntries) {
    const std::vector<cg::ScanKey>& targets = sample_targets();

    // Per-archive key isolation: same entry name in a different archive still scans.
    const cg::ScanKeySet single = {key("sys.cpk", "title")};
    EXPECT_FALSE(cg::needs_scan(single, key("sys.cpk", "title")));
    EXPECT_TRUE(cg::needs_scan(single, key("ev.cpk", "title")));

    // Boundary partitions: empty (5/5), extraneous-only (5/5), partial (1/5), full (0/5).
    EXPECT_EQ(cg::count_left_to_scan(targets, {}), 5u);
    EXPECT_EQ(cg::count_left_to_scan(
                  targets, {key("retired.cpk", "gone"), key("retired.cpk", "also_gone")}),
              5u);

    cg::ScanKeySet all_done(targets.begin(), targets.end());
    EXPECT_EQ(cg::count_left_to_scan(targets, all_done), 0u);

    all_done.erase(key("ev.cpk", "ev02"));
    EXPECT_EQ(cg::count_left_to_scan(targets, all_done), 1u);
}

TEST(CgResume, TranslateCoverageRequiresBothRegionsAndExistingPatchedBmp) {
    ResumePaths paths;

    EXPECT_FALSE(cg::needs_translation(candidate("ev01", true, paths.painted_file),
                                       paths.patched_dir));
    EXPECT_TRUE(cg::needs_translation(candidate("ev01", true, paths.absent_file),
                                      paths.patched_dir));
    EXPECT_TRUE(cg::needs_translation(candidate("ev01", false, paths.painted_file),
                                      paths.patched_dir));
    EXPECT_TRUE(cg::needs_translation(candidate("ev02", false, ""), paths.patched_dir));

    const bj::array all_painted{candidate("ev01", true, paths.painted_file),
                                candidate("ev02", true, paths.painted_file)};
    EXPECT_EQ(cg::count_left_to_translate(all_painted, paths.patched_dir), 0u);

    const bj::array one_unpainted{candidate("ev01", true, paths.painted_file),
                                  candidate("ev02", false, "")};
    EXPECT_EQ(cg::count_left_to_translate(one_unpainted, paths.patched_dir), 1u);

    EXPECT_EQ(cg::count_left_to_translate(bj::array{}, paths.patched_dir), 0u);
}

TEST(CgResume, ResolvePatchedPathPrefersRecordedFallsBackToPatchedDirAndReportsMissing) {
    ResumePaths paths;

    EXPECT_EQ(cg::resolve_patched_path(paths.painted_file, paths.patched_dir),
              paths.painted_file);

    ASSERT_FALSE(fs::exists(fs::u8path(paths.moved_root_path)));
    ASSERT_TRUE(fs::exists(fs::u8path(paths.same_name_in_patched_dir)));
    EXPECT_EQ(cg::resolve_patched_path(paths.moved_root_path, paths.patched_dir),
              paths.same_name_in_patched_dir);
    EXPECT_FALSE(cg::needs_translation(
        candidate("ev01", true, paths.moved_root_path), paths.patched_dir));

    EXPECT_TRUE(cg::resolve_patched_path(paths.absent_file, paths.patched_dir).empty());
    EXPECT_TRUE(cg::resolve_patched_path("", paths.patched_dir).empty());
}
