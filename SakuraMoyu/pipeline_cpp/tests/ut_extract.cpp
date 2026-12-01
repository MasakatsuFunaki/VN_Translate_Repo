// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room unit tests for fav::extract::run_extract (extract/extractor.h).
#include "common/util.h"
#include "extract/extractor.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;
namespace bj = boost::json;
using namespace fav;

namespace {

constexpr std::uint8_t kPushStringOpcode = 0x0Eu;
constexpr std::uint8_t kUnknownOpcode = 0xFFu;
constexpr std::uint8_t kNulByte = 0x00u;
constexpr std::size_t kNulTerminatorByteCount = 1u;
constexpr std::uint32_t kScriptHeaderByteCount = 4u;
constexpr std::uint32_t kByteMask = 0xFFu;
constexpr unsigned int kOneByteShift = 8u;
constexpr unsigned int kTwoBytesShift = 16u;
constexpr unsigned int kThreeBytesShift = 24u;
constexpr int kSuccessExitCode = 0;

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

Bytes make_hcb_with_strings(const std::vector<Bytes>& payloads,
                            std::vector<std::int64_t>* out_offsets = nullptr) {
    Bytes body;
    for (const auto& p : payloads) {
        if (out_offsets != nullptr) {
            out_offsets->push_back(
                static_cast<std::int64_t>(kScriptHeaderByteCount + body.size()));
        }
        body.push_back(kPushStringOpcode);
        body.push_back(static_cast<std::uint8_t>(p.size() + kNulTerminatorByteCount));
        body.insert(body.end(), p.begin(), p.end());
        body.push_back(kNulByte);
    }
    Bytes out;
    const std::uint32_t len =
        kScriptHeaderByteCount + static_cast<std::uint32_t>(body.size());
    out.push_back(static_cast<std::uint8_t>(len & kByteMask));
    out.push_back(static_cast<std::uint8_t>((len >> kOneByteShift) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((len >> kTwoBytesShift) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((len >> kThreeBytesShift) & kByteMask));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

}  // namespace

TEST(Extract, WritesOrderedSchemaAndExactOffsetsAcrossJpAsciiAndAssetStrings) {
    const ScopedTempDir temp("fav_ut_extract_schema");
    const std::string hcb_path = (temp.path() / "sample.hcb").u8string();
    const std::string out_path = (temp.path() / "extracted_text.json").u8string();

    const std::vector<Bytes> raw_payloads = {
        {0x90u, 0x40u},  // "拭" (CP932 0x40 trail byte)
        {'o', 'k'},      // pure ASCII kept in stream order
        {0x43u, 0x48u, 0x52u, 0x5Fu, 0x83u, 0x4Eu, 0x83u, 0x8Du, 0x5Fu,
         0x8Au, 0xEEu, 0x5Fu, 0x8Eu, 0x84u, 0x95u, 0x9Eu, 0x83u, 0x6Cu,
         0x83u, 0x52u, 0x55u},  // "CHR_クロ_基_私服ネコU"
        {0x82u, 0xA0u, 0xFFu},  // "あ\uF8F3" (special CP932 single byte)
    };
    const std::vector<std::string> expected_contents = {
        "拭",
        "ok",
        "CHR_クロ_基_私服ネコU",
        "あ\uF8F3",
    };

    std::vector<std::int64_t> expected_offsets;
    const Bytes hcb_bytes = make_hcb_with_strings(raw_payloads, &expected_offsets);
    write_file(hcb_path, hcb_bytes);

    ASSERT_EQ(extract::run_extract(hcb_path, out_path), kSuccessExitCode);

    const bj::value root = json_parse_file(out_path);
    ASSERT_TRUE(root.is_object());
    ASSERT_NE(root.get_object().if_contains("Sakura.hcb"), nullptr);
    const auto& script = root.get_object().at("Sakura.hcb").as_object();
    EXPECT_EQ(std::string(script.at("name").as_string()), "Sakura.hcb");
    EXPECT_EQ(script.at("size").as_int64(), static_cast<std::int64_t>(hcb_bytes.size()));

    const auto& lines = script.at("lines").as_array();
    ASSERT_EQ(lines.size(), expected_contents.size());
    const std::vector<std::string> expected_keys{"idx", "type", "offset", "content"};
    for (std::size_t i = 0; i < lines.size(); ++i) {
        SCOPED_TRACE(i);
        const auto& row = lines[i].as_object();
        EXPECT_EQ(row.at("idx").as_int64(), static_cast<std::int64_t>(i));
        EXPECT_EQ(std::string(row.at("type").as_string()), "STRING");
        EXPECT_EQ(row.at("offset").as_int64(), expected_offsets[i]);
        EXPECT_EQ(std::string(row.at("content").as_string()), expected_contents[i]);

        std::vector<std::string> keys;
        for (const auto& kv : row) {
            keys.emplace_back(kv.key());
        }
        EXPECT_EQ(keys, expected_keys);
    }
}

TEST(Extract, EmptyBytecodeWritesValidZeroLineDocument) {
    const ScopedTempDir temp("fav_ut_extract_empty");
    const std::string hcb_path = (temp.path() / "empty.hcb").u8string();
    const std::string out_path = (temp.path() / "extracted_text.json").u8string();

    write_file(hcb_path, make_hcb_with_strings({}));
    ASSERT_EQ(extract::run_extract(hcb_path, out_path), kSuccessExitCode);

    const bj::value root = json_parse_file(out_path);
    ASSERT_TRUE(root.is_object());
    const auto& lines =
        root.get_object().at("Sakura.hcb").as_object().at("lines").as_array();
    EXPECT_TRUE(lines.empty());
}

TEST(Extract, FailsOnMissingOrCorruptHcbWithoutCreatingOutput) {
    const ScopedTempDir temp("fav_ut_extract_errors");
    const fs::path missing_hcb = temp.path() / "missing.hcb";
    const fs::path out_missing = temp.path() / "missing_out.json";

    bool missing_failed = false;
    try {
        missing_failed =
            (extract::run_extract(missing_hcb.u8string(), out_missing.u8string()) !=
             kSuccessExitCode);
    } catch (const std::exception&) {
        missing_failed = true;
    }
    EXPECT_TRUE(missing_failed);
    EXPECT_FALSE(fs::exists(out_missing));

    const fs::path corrupt_hcb = temp.path() / "corrupt.hcb";
    const fs::path out_corrupt = temp.path() / "corrupt_out.json";
    Bytes corrupt;
    corrupt.push_back(0x05u);
    corrupt.push_back(0x00u);
    corrupt.push_back(0x00u);
    corrupt.push_back(0x00u);
    corrupt.push_back(kUnknownOpcode);
    write_file(corrupt_hcb.u8string(), corrupt);

    bool corrupt_failed = false;
    try {
        corrupt_failed =
            (extract::run_extract(corrupt_hcb.u8string(), out_corrupt.u8string()) !=
             kSuccessExitCode);
    } catch (const std::exception&) {
        corrupt_failed = true;
    }
    EXPECT_TRUE(corrupt_failed);
    EXPECT_FALSE(fs::exists(out_corrupt));
}
