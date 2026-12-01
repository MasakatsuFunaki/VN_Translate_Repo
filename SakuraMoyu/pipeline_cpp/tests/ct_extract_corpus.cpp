// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// Clean-room component tests validating `fav::extract::run_extract` across
// multi-record FVP bytecode: schema integrity, input immutability, idempotent
// replay, and corrupt-bytecode fault isolation.
#include "common/util.h"
#include "extract/extractor.h"

#include <boost/json.hpp>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <string>
#include <system_error>

namespace fs = std::filesystem;
namespace bj = boost::json;
using namespace fav;

namespace {

constexpr int kSuccessExitCode = 0;
constexpr std::uint32_t kByteMask = 0xFFu;
constexpr unsigned int kOneByteShift = 8u;
constexpr unsigned int kTwoBytesShift = 16u;
constexpr unsigned int kThreeBytesShift = 24u;
constexpr std::size_t kScriptHeaderBytes = 4u;
constexpr std::size_t kNulTerminatorBytes = 1u;
constexpr std::uint8_t kNulTerminatorByte = 0x00u;
constexpr std::uint8_t kFuncHeaderOp = 0x01u;
constexpr std::uint8_t kReturnOp = 0x04u;
constexpr std::uint8_t kPushStringOp = 0x0Eu;
constexpr std::uint8_t kFaceGraphicOp = 0x10u;
constexpr std::uint8_t kFaceGraphicSlot = 0x01u;
constexpr std::uint8_t kUnknownOp = 0xFFu;
constexpr std::size_t kExpectedFiveExtractedStrings = 5u;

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

void append_hcb_u32(Bytes& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kOneByteShift) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kTwoBytesShift) & kByteMask));
    out.push_back(static_cast<std::uint8_t>((v >> kThreeBytesShift) & kByteMask));
}

void append_hcb_push_string(Bytes& out, const std::string& utf8) {
    const Bytes cp932 = utf8_to_cp932_replace(utf8);
    out.push_back(kPushStringOp);
    out.push_back(static_cast<std::uint8_t>(cp932.size() + kNulTerminatorBytes));
    out.insert(out.end(), cp932.begin(), cp932.end());
    out.push_back(kNulTerminatorByte);
}

bool has_tmp_files(const fs::path& dir) {
    for (const auto& entry : fs::recursive_directory_iterator(dir)) {
        if (entry.path().extension() == ".tmp") {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST(ExtractCorpus, HermeticMultiRecordBytecodeExtractionAndIdempotency) {
    const ScopedTempDir sandbox("fav_ct_extract_hermetic");
    const fs::path hcb_path = sandbox.path() / "Sakura.hcb";
    const fs::path out_path = sandbox.path() / "extracted_text.json";

    constexpr const char* kPlateKuro = "　クロ　";
    constexpr const char* kSpriteTag = "_制服_吹出L";
    constexpr const char* kAssetSpritePath = "graph_bs/CHR_クロ_基_私服ネコU";
    constexpr const char* kTrail0x40Kanji = "「星占いの噂を圭に聞いたよ」";
    constexpr const char* kRubyNarration = "　<桜|さくら>の下で[・|ぼ][・|く]は立ち止まった。";

    Bytes body;
    body.push_back(kFuncHeaderOp);
    body.push_back(kFaceGraphicSlot);
    body.push_back(kFaceGraphicSlot);
    body.push_back(kFaceGraphicOp);
    body.push_back(kFaceGraphicSlot);
    append_hcb_push_string(body, kPlateKuro);
    append_hcb_push_string(body, kSpriteTag);
    append_hcb_push_string(body, kAssetSpritePath);
    append_hcb_push_string(body, kTrail0x40Kanji);
    append_hcb_push_string(body, kRubyNarration);
    body.push_back(kReturnOp);

    Bytes hcb;
    append_hcb_u32(hcb, static_cast<std::uint32_t>(kScriptHeaderBytes + body.size()));
    hcb.insert(hcb.end(), body.begin(), body.end());
    write_file(hcb_path.u8string(), hcb);

    const Bytes original_hcb = read_file(hcb_path.u8string());
    ASSERT_EQ(extract::run_extract(hcb_path.u8string(), out_path.u8string()),
              kSuccessExitCode);
    EXPECT_EQ(read_file(hcb_path.u8string()), original_hcb);
    EXPECT_FALSE(has_tmp_files(sandbox.path()));

    const Bytes pass1_json = read_file(out_path.u8string());
    const bj::value root = json_parse_file(out_path.u8string());
    ASSERT_TRUE(root.is_object());
    ASSERT_NE(root.get_object().if_contains("Sakura.hcb"), nullptr);
    const bj::object& script = root.get_object().at("Sakura.hcb").as_object();
    EXPECT_EQ(std::string(script.at("name").as_string()), "Sakura.hcb");
    EXPECT_EQ(script.at("size").as_int64(), static_cast<std::int64_t>(original_hcb.size()));

    const bj::array& lines = script.at("lines").as_array();
    ASSERT_EQ(lines.size(), kExpectedFiveExtractedStrings);
    EXPECT_EQ(std::string(lines[0].as_object().at("content").as_string()), kPlateKuro);
    EXPECT_EQ(std::string(lines[1].as_object().at("content").as_string()), kSpriteTag);
    EXPECT_EQ(std::string(lines[2].as_object().at("content").as_string()), kAssetSpritePath);
    EXPECT_EQ(std::string(lines[3].as_object().at("content").as_string()), kTrail0x40Kanji);
    EXPECT_EQ(std::string(lines[4].as_object().at("content").as_string()), kRubyNarration);
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const bj::object& row = lines[i].as_object();
        EXPECT_EQ(row.at("idx").as_int64(), static_cast<std::int64_t>(i));
        EXPECT_EQ(std::string(row.at("type").as_string()), "STRING");
        if (i > 0u) {
            EXPECT_GT(row.at("offset").as_int64(),
                      lines[i - 1u].as_object().at("offset").as_int64());
        }
    }

    // Idempotent second pass produces byte-identical extracted_text.json.
    ASSERT_EQ(extract::run_extract(hcb_path.u8string(), out_path.u8string()),
              kSuccessExitCode);
    EXPECT_EQ(read_file(out_path.u8string()), pass1_json);
    EXPECT_FALSE(has_tmp_files(sandbox.path()));
}

TEST(ExtractCorpus, CorruptMidStreamBytecodeFailsWithoutClobberingExistingOutput) {
    const ScopedTempDir sandbox("fav_ct_extract_fault_rollback");
    const fs::path hcb_path = sandbox.path() / "Sakura.hcb";
    const fs::path out_path = sandbox.path() / "extracted_text.json";

    const std::string prior_sentinel = "{\"prior\": \"preserved\"}";
    write_file(out_path.u8string(), prior_sentinel);

    // Valid string push followed by corrupt unknown opcode mid-stream.
    Bytes body;
    append_hcb_push_string(body, "「最初の台詞」");
    body.push_back(kUnknownOp);
    Bytes hcb;
    append_hcb_u32(hcb, static_cast<std::uint32_t>(kScriptHeaderBytes + body.size()));
    hcb.insert(hcb.end(), body.begin(), body.end());
    write_file(hcb_path.u8string(), hcb);

    bool failed = false;
    try {
        failed = (extract::run_extract(hcb_path.u8string(), out_path.u8string()) !=
                  kSuccessExitCode);
    } catch (const std::exception&) {
        failed = true;
    }
    EXPECT_TRUE(failed);
    EXPECT_FALSE(has_tmp_files(sandbox.path()));

    const Bytes after = read_file(out_path.u8string());
    EXPECT_EQ(std::string(after.begin(), after.end()), prior_sentinel);
}
