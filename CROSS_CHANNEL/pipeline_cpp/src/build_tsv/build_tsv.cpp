// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "build_tsv/build_tsv.h"

#include "common/util.h"
#include "translate/glossary.h"

#include <boost/json.hpp>

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crc::build_tsv {

namespace bj = boost::json;
namespace fs = std::filesystem;

namespace {

constexpr char32_t kAsciiSpace = 0x20;
constexpr char32_t kAsciiPrintableMin = 0x21;
constexpr char32_t kAsciiPrintableMax = 0x7E;
constexpr char32_t kAsciiLimit = 0x80;
constexpr char32_t kPuaFirst = 0xE000;
constexpr char32_t kPuaLast = 0xF8FF;
constexpr char32_t kFullwidthAsciiFirst = 0xFF01;
constexpr char32_t kFullwidthAsciiLast = 0xFF5E;
constexpr char32_t kFullwidthAsciiOffset = 0xFEE0;
constexpr char32_t kCircledOne = 0x2460;
constexpr char32_t kCircledTwenty = 0x2473;
constexpr std::size_t kShortEllipsisRunMax = 2;
constexpr std::size_t kMediumEllipsisRunMax = 4;
constexpr std::size_t kMediumDashRunMax = 4;

bool is_ellipsis_cp(char32_t cp) noexcept {
    return cp == U'\u2026' || cp == U'\u22EF';
}

bool is_dash_cp(char32_t cp) noexcept {
    return cp == U'\u2014' || cp == U'\u2015' || cp == U'\u2500';
}

bool is_closing_or_space_cp(char32_t cp) noexcept {
    return cp == U' ' || cp == U'\u3000' || cp == U'」' || cp == U'』' ||
           cp == U'）' || cp == U')' || cp == U'。' || cp == U'！' ||
           cp == U'？';
}

bool is_pure_printable_ascii_with_content(std::string_view s) noexcept {
    bool has_visible = false;
    for (const char ch : s) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte >= kAsciiLimit) {
            return false;
        }
        if (byte >= kAsciiPrintableMin && byte <= kAsciiPrintableMax) {
            has_visible = true;
        }
    }
    return has_visible;
}

void append_ellipsis_run(const std::string& jp, std::size_t& idx, std::string& out) {
    std::size_t run = 1;
    while (idx < jp.size()) {
        std::size_t peek = idx;
        if (!is_ellipsis_cp(utf8_next(jp, peek))) {
            break;
        }
        idx = peek;
        ++run;
    }
    if (run <= kShortEllipsisRunMax) {
        out += "...";
    } else if (run <= kMediumEllipsisRunMax) {
        out += "......";
    } else {
        out += ".........";
    }
    // Drop a trailing Japanese full stop immediately after an ellipsis.
    if (idx < jp.size()) {
        std::size_t peek = idx;
        if (utf8_next(jp, peek) == U'。') {
            idx = peek;
        }
    }
}

void append_dash_run(const std::string& jp, std::size_t& idx, std::string& out) {
    std::size_t run = 1;
    while (idx < jp.size()) {
        std::size_t peek = idx;
        if (!is_dash_cp(utf8_next(jp, peek))) {
            break;
        }
        idx = peek;
        ++run;
    }
    if (run == 1) {
        out += "--";
        return;
    }
    out += (run <= kMediumDashRunMax) ? "---" : "------";
}

bool append_mapped_symbol_cp(char32_t cp,
                             const std::string& jp,
                             std::size_t& idx,
                             std::string& out) {
    if (is_ellipsis_cp(cp)) {
        append_ellipsis_run(jp, idx, out);
        return true;
    }
    if (is_dash_cp(cp)) {
        append_dash_run(jp, idx, out);
        return true;
    }
    if (cp >= kFullwidthAsciiFirst && cp <= kFullwidthAsciiLast) {
        out.push_back(static_cast<char>(cp - kFullwidthAsciiOffset));
        return true;
    }
    if (cp >= kCircledOne && cp <= kCircledTwenty) {
        out.push_back('(');
        out += std::to_string(static_cast<unsigned>(cp - kCircledOne + 1));
        out.push_back(')');
        return true;
    }

    switch (cp) {
    case U'\u3000':
        out.push_back(' ');
        return true;
    case U'、': {
        out.push_back(',');
        if (idx < jp.size()) {
            std::size_t peek = idx;
            if (!is_closing_or_space_cp(utf8_next(jp, peek))) {
                out.push_back(' ');
            }
        }
        return true;
    }
    case U'。':
        out.push_back('.');
        return true;
    case U'「':
    case U'」':
        out.push_back('"');
        return true;
    case U'『':
    case U'』':
        out.push_back('\'');
        return true;
    case U'\u301C':
    case U'♪':
        out.push_back('~');
        return true;
    case U'￥':
        out.push_back('\\');
        return true;
    case U'†':
        out.push_back('+');
        return true;
    case U'×':
        out.push_back('x');
        return true;
    case U'←':
        out += "Left";
        return true;
    case U'↑':
        out += "Up";
        return true;
    case U'→':
        out += "Right";
        return true;
    case U'↓':
        out += "Down";
        return true;
    case U'√':
    case U'▽':
        out.push_back('V');
        return true;
    case U'ﾍ':
        out.push_back('^');
        return true;
    case U'ﾚ':
        out.push_back('v');
        return true;
    case U'○':
        out.push_back('O');
        return true;
    case U'□':
        out.push_back('#');
        return true;
    default:
        return false;
    }
}

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    std::string out;
    out.reserve(s.size());
    std::size_t pos = 0;
    for (;;) {
        const std::size_t hit = s.find(from, pos);
        if (hit == std::string::npos) {
            out.append(s, pos, std::string::npos);
            return out;
        }
        out.append(s, pos, hit - pos);
        out += to;
        pos = hit + from.size();
    }
}

std::string json_str(const bj::object& o, const char* key) {
    if (auto* v = o.if_contains(key))
        if (v->is_string()) return std::string(v->get_string());
    return {};
}

// Insertion-ordered jp -> en.  Insertion order is load-bearing: it IS the
// TSV's row order.  A repeat JP key updates the value in place without moving,
// so last EN wins and first position wins.
class OrderedMap {
public:
    bool contains(const std::string& k) const { return index_.count(k) != 0; }
    void set(const std::string& k, const std::string& v) {
        auto it = index_.find(k);
        if (it != index_.end()) order_[it->second].second = v;
        else {
            index_.emplace(k, order_.size());
            order_.emplace_back(k, v);
        }
    }
    const std::string& at(const std::string& k) const { return order_[index_.at(k)].second; }
    std::size_t size() const { return order_.size(); }
    const std::vector<std::pair<std::string, std::string>>& items() const { return order_; }

private:
    std::vector<std::pair<std::string, std::string>> order_;
    std::map<std::string, std::size_t> index_;
};

}  // namespace

std::string esc(const std::string& s) {
    std::string out = replace_all(s, "\\", "\\\\");
    out = replace_all(out, "\t", "\\t");
    out = replace_all(out, "\r", "\\r");
    out = replace_all(out, "\n", "\\n");
    return out;
}

std::optional<std::string> normalize_symbol_line_to_ascii(const std::string& jp) {
    if (jp.empty() || is_jp(jp)) {
        return std::nullopt;
    }

    std::string out;
    out.reserve(jp.size());
    std::size_t idx = 0;

    while (idx < jp.size()) {
        const char32_t cp = utf8_next(jp, idx);

        if (cp >= kPuaFirst && cp <= kPuaLast) {
            return std::nullopt;
        }
        if (cp < kAsciiSpace) {
            if (cp == '\r' || cp == '\n') {
                out.push_back(static_cast<char>(cp));
                continue;
            }
            return std::nullopt;
        }
        if (cp <= kAsciiPrintableMax) {
            out.push_back(static_cast<char>(cp));
            continue;
        }
        if (cp < kAsciiLimit) {
            return std::nullopt;
        }
        if (!append_mapped_symbol_cp(cp, jp, idx, out)) {
            return std::nullopt;
        }
    }

    out = trim(out);
    if (out.empty() || out == jp || !is_pure_printable_ascii_with_content(out)) {
        return std::nullopt;
    }
    return out;
}

int run_build(const std::string& translated_file, const std::string& out_tsv,
              const std::string& game_tsv) {
    if (!fs::exists(fs::u8path(translated_file))) {
        log_info("ERROR: " + translated_file + " not found");
        log_info("Run 02_build_tsv first.");
        return 1;
    }

    log_info("Loading " + translated_file + "...");
    bj::value data = json_parse_file(translated_file);

    const bj::object* sn = nullptr;
    if (data.is_object())
        if (auto* v = data.get_object().if_contains("sn.bin"))
            if (v->is_object() && v->get_object().if_contains("strings")) sn = &v->get_object();
    if (!sn) {
        log_info("ERROR: unexpected translated_text.json schema (no sn.bin.strings)");
        return 1;
    }

    OrderedMap seen;
    long long untranslated = 0;
    long long symbols_normalized = 0;
    long long skipped_pairs = 0;
    for (const auto& sv : sn->at("strings").get_array()) {
        const auto& s = sv.get_object();
        const std::string jp = json_str(s, "text");
        const std::string en = json_str(s, "translated");
        if (jp.empty()) continue;
        // A passthrough row would make the runtime hook substitute jp -> jp.
        if (en == jp || en.empty()) {
            if (seen.contains(jp)) continue;
            if (const auto ascii = normalize_symbol_line_to_ascii(jp)) {
                seen.set(jp, *ascii);
                ++symbols_normalized;
                continue;
            }
            ++untranslated;
            continue;
        }
        if (seen.contains(jp) && seen.at(jp) != en) ++skipped_pairs;
        seen.set(jp, en);
    }

    // Speaker names live in their own null-terminated slots in sn.bin (opcode
    // 47 0D 00) and never appear in a dialogue `text` field, so they have to be
    // added explicitly.  The DLL anchors on \0...\0, so 太一 -> Taichi only
    // matches the name plate, never the substring inside 「……太一」.
    long long names_added = 0;
    for (const auto& [jp, en] : translate::name_translations_ordered()) {
        if (jp.empty() || en.empty() || jp == en) continue;
        if (seen.contains(jp)) continue;  // dialogue translation already covers it
        seen.set(jp, en);
        ++names_added;
    }

    const fs::path out_path = fs::u8path(out_tsv);
    if (out_path.has_parent_path()) fs::create_directories(out_path.parent_path());

    std::string tsv;
    for (const auto& [jp, en] : seen.items()) tsv += esc(jp) + "\t" + esc(en) + "\n";
    // Bare LF: the one text file here that is not CRLF (see build_tsv.h).
    write_file(out_tsv, tsv);

    log_info("Wrote " + out_tsv + " (" +
             comma(static_cast<long long>(fs::file_size(out_path))) + " bytes)");
    log_info("  Translated entries:  " + comma(static_cast<long long>(seen.size())));
    log_info("  Symbol-only ASCII:   " + comma(symbols_normalized) + "  (deterministic)");
    log_info("  Speaker names added: " + comma(names_added) + "  (from NAME_TRANSLATIONS)");
    log_info("  Untranslated (skip): " + comma(untranslated));
    log_info("  Conflicting pairs:   " + comma(skipped_pairs) + "  (last EN kept)");

    if (!game_tsv.empty()) {
        const fs::path game_path = fs::u8path(game_tsv);
        if (!fs::is_directory(game_path.parent_path())) {
            log_info("WARN: game dir not found, skipping deploy: " + game_tsv);
        } else {
            fs::copy_file(out_path, game_path, fs::copy_options::overwrite_existing);
            log_info("Deployed -> " + game_tsv);
        }
    }
    return 0;
}

}  // namespace crc::build_tsv
