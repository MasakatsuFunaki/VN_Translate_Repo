// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "build_tsv.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/json.hpp>

#include "common/util.h"
#include "translate/glossary.h"
#include "translate/translate_core.h"

namespace fav::build_tsv {

namespace bj = boost::json;
namespace fs = std::filesystem;

namespace {

constexpr std::int64_t kSpeakerSubroutineOffsetLimit = 0x2000;
constexpr std::int64_t kMaxSpeakerRegistryIndex = 115;
constexpr std::string_view kKagiOpen = "\xE3\x80\x8C";   // 「
constexpr std::string_view kKagiClose = "\xE3\x80\x8D";  // 」
constexpr std::string_view kNijuuOpen = "\xE3\x80\x8E";  // 『
constexpr std::string_view kNijuuClose = "\xE3\x80\x8F"; // 』

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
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

std::string strip_newlines_only(const std::string& text) {
    std::string s = replace_all(text, "\r\n", " ");
    s = replace_all(std::move(s), "\r", " ");
    s = replace_all(std::move(s), "\n", " ");
    return s;
}

bool starts_with(std::string_view s, std::string_view prefix) noexcept {
    return s.size() >= prefix.size() && s.compare(0u, prefix.size(), prefix) == 0;
}

bool ends_with(std::string_view s, std::string_view suffix) noexcept {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool has_both_sides_unicode_padding(const std::string& s) {
    if (s.empty()) {
        return false;
    }
    std::size_t idx = 0u;
    const char32_t first_cp = utf8_next(s, idx);
    if (!is_unicode_space(first_cp)) {
        return false;
    }
    char32_t last_cp = first_cp;
    while (idx < s.size()) {
        last_cp = utf8_next(s, idx);
    }
    return is_unicode_space(last_cp);
}

struct Occurrence {
    std::string prev_norm;
    std::string en_c;
};

struct ProseGroup {
    std::string jp_c;
    std::string cur_norm;
    std::vector<Occurrence> occurrences;
};

struct NameplateCandidate {
    std::string raw_no_nl;
    std::string jp_c;
    std::string plate_en;
};

std::string pick_most_frequent_en(const std::vector<Occurrence>& occurrences) {
    struct FreqStat {
        std::size_t count = 0u;
        std::size_t first_pos = 0u;
    };
    std::unordered_map<std::string, FreqStat> stats;
    for (std::size_t i = 0u; i < occurrences.size(); ++i) {
        const std::string& en = occurrences[i].en_c;
        auto [it, inserted] = stats.emplace(en, FreqStat{1u, i});
        if (!inserted) {
            ++it->second.count;
        }
    }

    std::string best_en;
    std::size_t best_count = 0u;
    std::size_t best_first = 0u;
    for (const auto& [en, st] : stats) {
        if (st.count > best_count ||
            (st.count == best_count && st.first_pos < best_first)) {
            best_en = en;
            best_count = st.count;
            best_first = st.first_pos;
        }
    }
    return best_en;
}

bool has_multiple_distinct_en(const std::vector<Occurrence>& occurrences,
                              std::string_view default_en) noexcept {
    for (const Occurrence& occ : occurrences) {
        if (occ.en_c != default_en) {
            return true;
        }
    }
    return false;
}

}  // namespace

std::string flatten(const std::string& text) {
    return trim(strip_newlines_only(text));
}

std::string normalize_lookup_key(const std::string& text) {
    std::string s = flatten(text);
    const bool kagi = starts_with(s, kKagiOpen) && ends_with(s, kKagiClose) &&
                      s.size() >= (kKagiOpen.size() + kKagiClose.size());
    const bool nijuu = starts_with(s, kNijuuOpen) && ends_with(s, kNijuuClose) &&
                       s.size() >= (kNijuuOpen.size() + kNijuuClose.size());
    if (kagi) {
        s = trim(s.substr(kKagiOpen.size(),
                          s.size() - kKagiOpen.size() - kKagiClose.size()));
    } else if (nijuu) {
        s = trim(s.substr(kNijuuOpen.size(),
                          s.size() - kNijuuOpen.size() - kNijuuClose.size()));
    }
    return s;
}

std::string escape_for_tsv(const std::string& text) {
    return replace_all(replace_all(text, "\\", "\\\\"), "\t", "\\t");
}

int run_build(const std::string& translated_file, const std::string& cache_file,
              const std::string& out_tsv) {
    log_info("Loading " + translated_file + "...");
    bj::value root = json_parse_file(translated_file);

    std::unordered_map<std::string, std::string> cache;
    if (!cache_file.empty() && fs::exists(fs::u8path(cache_file))) {
        bj::value cv = json_parse_file(cache_file);
        for (const auto& kv : cv.get_object()) {
            if (!kv.value().is_string()) {
                continue;
            }
            const std::string key(kv.key());
            const std::string val(kv.value().get_string());
            if (!translate::is_failed_entry(key, val)) {
                cache.emplace(key, val);
            }
        }
        log_info("  Cache: " + comma(static_cast<long long>(cache.size())) + " entries");
    }

    std::vector<ProseGroup> groups;
    std::unordered_map<std::string, std::size_t> group_index;
    std::vector<NameplateCandidate> nameplates;
    long long conflicts = 0;
    long long context_rows = 0;
    long long cache_fills = 0;

    for (const auto& fkv : root.get_object()) {
        if (!fkv.value().is_object()) continue;
        const auto& fdata = fkv.value().get_object();
        auto lines_it = fdata.find("lines");
        if (lines_it == fdata.end() || !lines_it->value().is_array()) continue;

        std::string prev_jp_norm;
        for (const auto& lv : lines_it->value().get_array()) {
            if (!lv.is_object()) continue;
            const auto& ln = lv.get_object();
            std::string jp;
            std::string en;
            if (const auto* c = ln.if_contains("content"); c != nullptr && c->is_string()) {
                jp = std::string(c->get_string());
            }
            if (const auto* t = ln.if_contains("translated"); t != nullptr && t->is_string()) {
                en = std::string(t->get_string());
            }
            if (jp.empty()) continue;

            bool has_idx = false;
            std::int64_t idx_val = -1;
            if (const auto* iv = ln.if_contains("idx"); iv != nullptr) {
                if (iv->is_int64()) {
                    has_idx = true;
                    idx_val = iv->get_int64();
                } else if (iv->is_uint64()) {
                    has_idx = true;
                    idx_val = static_cast<std::int64_t>(iv->get_uint64());
                }
            }

            bool has_offset = false;
            std::int64_t offset_val = -1;
            if (const auto* ov = ln.if_contains("offset"); ov != nullptr) {
                if (ov->is_int64()) {
                    has_offset = true;
                    offset_val = ov->get_int64();
                } else if (ov->is_uint64()) {
                    has_offset = true;
                    offset_val = static_cast<std::int64_t>(ov->get_uint64());
                }
            }

            const std::string raw_no_nl = strip_newlines_only(jp);
            const std::string jp_c = trim(raw_no_nl);
            if (jp_c.empty() || jp_c.front() == '_' || jp_c.find('/') != std::string::npos) {
                continue;
            }

            const bool in_speaker_subroutine_band =
                (has_offset && offset_val >= 0 && offset_val < kSpeakerSubroutineOffsetLimit &&
                 (!has_idx || idx_val <= kMaxSpeakerRegistryIndex)) ||
                (has_idx && !has_offset && idx_val >= 0 && idx_val <= kMaxSpeakerRegistryIndex);
            const bool has_badge_envelope =
                has_both_sides_unicode_padding(raw_no_nl) &&
                !starts_with(jp_c, kKagiOpen) && !starts_with(jp_c, kNijuuOpen);

            if (has_badge_envelope &&
                (in_speaker_subroutine_band || (!has_offset && !has_idx))) {
                std::string plate_en;
                if (const auto canonical_plate = translate::resolve_speaker_nameplate(jp_c)) {
                    plate_en = *canonical_plate;
                } else if (!en.empty() && en != jp) {
                    const std::string cand = flatten(en);
                    if (!cand.empty() && cand != jp_c && !translate::is_failed_entry(jp_c, cand)) {
                        plate_en = cand;
                    }
                } else {
                    auto cit = cache.find(jp);
                    if (cit == cache.end() || translate::is_failed_entry(jp_c, cit->second)) {
                        cit = cache.find(jp_c);
                    }
                    if (cit != cache.end() && cit->second != jp && cit->second != jp_c &&
                        !translate::is_failed_entry(jp_c, cit->second)) {
                        plate_en = flatten(cit->second);
                    }
                }

                if (!plate_en.empty() && !translate::is_failed_entry(jp_c, plate_en)) {
                    nameplates.push_back(NameplateCandidate{raw_no_nl, jp_c, std::move(plate_en)});
                    continue;
                }
                if (in_speaker_subroutine_band) {
                    continue;
                }
            }

            const bool json_en_unusable =
                en.empty() || en == jp || translate::is_failed_entry(jp_c, en);
            if (json_en_unusable) {
                en.clear();
                auto cit = cache.find(jp);
                if (cit == cache.end() || cit->second == jp ||
                    translate::is_failed_entry(jp_c, cit->second)) {
                    cit = cache.find(jp_c);
                }
                if (cit != cache.end() && cit->second != jp && cit->second != jp_c &&
                    !translate::is_failed_entry(jp_c, cit->second)) {
                    en = cit->second;
                    ++cache_fills;
                }
            }

            const std::string cur_norm = normalize_lookup_key(jp_c);
            if (!en.empty() && en != jp) {
                const std::string en_c = flatten(en);
                if (!en_c.empty() && en_c != jp_c && !translate::is_failed_entry(jp_c, en_c)) {
                    auto [it, inserted] = group_index.emplace(jp_c, groups.size());
                    if (inserted) {
                        groups.push_back(ProseGroup{jp_c, cur_norm, {}});
                    }
                    groups[it->second].occurrences.push_back(Occurrence{prev_jp_norm, en_c});
                    if (!cur_norm.empty()) {
                        prev_jp_norm = cur_norm;
                    }
                    continue;
                }
            }

            if (is_jp(jp_c) && !cur_norm.empty()) {
                prev_jp_norm = cur_norm;
            }
        }
    }

    std::vector<std::pair<std::string, std::string>> order;
    std::unordered_set<std::string> emitted_keys;
    order.reserve(groups.size() + nameplates.size());

    std::vector<std::string> group_defaults(groups.size());
    for (std::size_t i = 0u; i < groups.size(); ++i) {
        const ProseGroup& g = groups[i];
        std::string default_en = pick_most_frequent_en(g.occurrences);
        for (const Occurrence& occ : g.occurrences) {
            if (occ.en_c != default_en) {
                ++conflicts;
            }
        }
        if (emitted_keys.insert(g.jp_c).second) {
            order.emplace_back(g.jp_c, default_en);
        }
        group_defaults[i] = std::move(default_en);
    }

    for (std::size_t i = 0u; i < groups.size(); ++i) {
        const ProseGroup& g = groups[i];
        const std::string& default_en = group_defaults[i];
        if (g.cur_norm.empty() || !has_multiple_distinct_en(g.occurrences, default_en)) {
            continue;
        }

        std::vector<std::string> prev_order;
        std::unordered_map<std::string, std::vector<Occurrence>> by_prev;
        for (const Occurrence& occ : g.occurrences) {
            if (occ.prev_norm.empty()) {
                continue;
            }
            auto [it, inserted] = by_prev.emplace(occ.prev_norm, std::vector<Occurrence>{});
            if (inserted) {
                prev_order.push_back(occ.prev_norm);
            }
            it->second.push_back(occ);
        }

        for (const std::string& prev_norm : prev_order) {
            const std::string pair_en = pick_most_frequent_en(by_prev.at(prev_norm));
            if (pair_en == default_en) {
                continue;
            }
            std::string comp_key;
            comp_key.reserve(prev_norm.size() + 1u + g.cur_norm.size());
            comp_key += prev_norm;
            comp_key.push_back(kContextSeparator);
            comp_key += g.cur_norm;
            if (emitted_keys.insert(comp_key).second) {
                order.emplace_back(std::move(comp_key), pair_en);
                ++context_rows;
            }
        }
    }

    for (const NameplateCandidate& np : nameplates) {
        if (emitted_keys.insert(np.jp_c).second) {
            order.emplace_back(np.jp_c, np.plate_en);
        } else if (np.raw_no_nl != np.jp_c && emitted_keys.insert(np.raw_no_nl).second) {
            order.emplace_back(np.raw_no_nl, np.plate_en);
        }
    }

    const fs::path parent = fs::u8path(out_tsv).parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent);
    }
    std::string out;
    for (const auto& [jp_key, en_val] : order) {
        out += escape_for_tsv(jp_key) + "\t" + escape_for_tsv(en_val) + "\n";
    }
    write_file_atomic(out_tsv, out);

    log_info("Generated " + out_tsv);
    log_info("  Entries:      " + comma(static_cast<long long>(order.size())));
    log_info("  Context rows: " + comma(context_rows) +
             "  (predecessor-qualified homograph disambiguations)");
    log_info("  Cache-fill:   " + comma(cache_fills) +
             "  (translated_text.json was stale, cache used)");
    log_info("  Variants:     " + comma(conflicts) +
             "  (non-default homograph occurrences)");
    log_info("  File size:    " +
             comma(static_cast<long long>(fs::file_size(fs::u8path(out_tsv)))) + " bytes");
    return 0;
}

}  // namespace fav::build_tsv
