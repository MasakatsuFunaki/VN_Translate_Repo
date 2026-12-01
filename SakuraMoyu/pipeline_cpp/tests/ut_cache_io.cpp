// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests for cache disk IO, corruption diagnosis, discard
// guard counting, and failed-entry purge round-tripping.
#include "common/util.h"
#include "translate/translate_core.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
namespace tr = fav::translate;

namespace {

constexpr std::size_t kEmptyCacheCount = 0u;
constexpr int kSampleCacheCount = 7;
constexpr std::size_t kSeedEntryCount = 8u;
constexpr std::size_t kExpectedPurgedCount = 4u;

const char* const kNotACache[] = {
    "",
    "{\"unterminated\": ",
    "[]",
    "\"text\"",
    "42",
};

class ScopedTempDir {
public:
    explicit ScopedTempDir(const char* name)
        : path_(fs::temp_directory_path() / fs::u8path(name)) {
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

std::string read_bytes(const std::string& path) {
    std::ifstream in(fs::u8path(path), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

bool has_tmp_files(const fs::path& dir) {
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() == ".tmp") {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST(CacheIo, AbsentCacheLoadsEmptyAndCountsZero) {
    const ScopedTempDir temp("fav_ut_cache_io_absent");
    const std::string path = (temp.path() / "cache.json").u8string();
    EXPECT_EQ(tr::load_cache(path).size(), kEmptyCacheCount);
    EXPECT_EQ(tr::cache_entry_count(path), kEmptyCacheCount);
}

TEST(CacheIo, CorruptCacheThrowsDiagnosisNamingTheFileInBothLoaderAndGuard) {
    const ScopedTempDir temp("fav_ut_cache_io_corrupt");
    const std::string path = (temp.path() / "cache.json").u8string();

    for (const char* content : kNotACache) {
        SCOPED_TRACE(content);
        fav::write_file(path, std::string(content));

        try {
            (void)tr::load_cache(path);
            ADD_FAILURE() << "load_cache accepted non-cache content";
        } catch (const std::exception& e) {
            EXPECT_NE(std::string(e.what()).find(path), std::string::npos) << e.what();
        }

        try {
            (void)tr::cache_entry_count(path);
            ADD_FAILURE() << "cache_entry_count accepted non-cache content";
        } catch (const std::exception& e) {
            EXPECT_NE(std::string(e.what()).find(path), std::string::npos) << e.what();
        }
    }
}

TEST(CacheIo, SaveAndLoadRoundTripCountsEntriesUsesCrlfAndLeavesNoTmpFiles) {
    const ScopedTempDir temp("fav_ut_cache_io_roundtrip");
    const std::string path = (temp.path() / "cache.json").u8string();

    tr::Cache cache;
    for (int i = 0; i < kSampleCacheCount; ++i) {
        cache.set("日本語" + std::to_string(i), "English " + std::to_string(i));
    }
    tr::save_cache(cache, path);

    EXPECT_FALSE(has_tmp_files(temp.path()));
    EXPECT_EQ(tr::cache_entry_count(path), static_cast<std::size_t>(kSampleCacheCount));

    const std::string raw = read_bytes(path);
    EXPECT_NE(raw.find("\r\n"), std::string::npos);

    const tr::Cache loaded = tr::load_cache(path);
    EXPECT_EQ(loaded.items(), cache.items());
}

TEST(CacheIo, PurgeWritesBackExactPinnedSurvivorsInInsertionOrder) {
    const ScopedTempDir temp("fav_ut_cache_io_purge");
    const std::string path = (temp.path() / "cache.json").u8string();

    tr::Cache seed;
    seed.set("朝が来た。", "Morning came.");
    seed.set("こんにちは", "こんにちは");                      // JP echo -> purge
    seed.set("OK", "OK");                                      // pure ASCII -> keep
    seed.set("Eスbg152n", "Eスbg152n");                        // JP echo -> purge
    seed.set("_制服_吹出L", "_Uniform_Bubble L");              // sprite tag -> purge
    seed.set("graph_bs/CHR_クロ_基_私服ネコU", "CHR Kuro U");  // asset path -> purge
    seed.set("bg152n", "bg152n");                              // pure ASCII -> keep
    seed.set("雨が降る。", "It is raining.");
    tr::save_cache(seed, path);

    tr::Cache purged = tr::load_cache(path);
    ASSERT_EQ(purged.size(), kSeedEntryCount);
    EXPECT_EQ(tr::purge_failed_entries(purged), kExpectedPurgedCount);
    tr::save_cache(purged, path);
    EXPECT_FALSE(has_tmp_files(temp.path()));

    // Independent pinned ground truth (never derived via production is_failed_entry).
    const std::vector<std::pair<std::string, std::string>> expected_survivors = {
        {"朝が来た。", "Morning came."},
        {"OK", "OK"},
        {"bg152n", "bg152n"},
        {"雨が降る。", "It is raining."},
    };

    const tr::Cache reloaded = tr::load_cache(path);
    EXPECT_EQ(reloaded.items(), expected_survivors);
    EXPECT_EQ(tr::cache_entry_count(path), expected_survivors.size());
}
