// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "speaker_gate.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "fvp/fvp_hcb.h"
#include "translate/glossary.h"

namespace fav::translate {

namespace {

constexpr std::uint32_t kSpeakerSubLimit = 0x2000u;

const std::vector<std::string> CORE_HEROINES = {
    "クロ", "ハル", "千和", "姫織", "ましろ", "十夜", "あさひ", "あず咲", "ナナ"};
const std::string PROTAGONIST = "大雅";
const std::vector<std::string> REQUIRED_SURNAMES = {
    "奏大雅", "柊", "杏藤", "夜月", "冬月", "陽向井", "兎蛙"};

constexpr char ascii_upper(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ch;
}

bool gate_has_jp(const std::string& s) {
    std::size_t i = 0u;
    while (i < s.size()) {
        const char32_t cp = utf8_next(s, i);
        if (cp >= 0x3040 && cp <= 0x9FFF) return true;
    }
    return false;
}

bool contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

bool is_all_question_marks(const std::string& s) {
    if (s.empty()) {
        return false;
    }
    std::size_t i = 0u;
    while (i < s.size()) {
        const char32_t cp = utf8_next(s, i);
        if (cp != U'？' && cp != U'?') {
            return false;
        }
    }
    return true;
}

std::string strip_surrounding_question_marks(const std::string& s) {
    std::vector<std::pair<std::size_t, char32_t>> cps;
    std::size_t idx = 0u;
    while (idx < s.size()) {
        const std::size_t start = idx;
        const char32_t cp = utf8_next(s, idx);
        cps.emplace_back(start, cp);
    }
    std::size_t first = 0u;
    while (first < cps.size() &&
           (cps[first].second == U'？' || cps[first].second == U'?')) {
        ++first;
    }
    std::size_t keep = cps.size();
    while (keep > first &&
           (cps[keep - 1u].second == U'？' || cps[keep - 1u].second == U'?')) {
        --keep;
    }
    if (first == 0u && keep == cps.size()) {
        return s;
    }
    if (first >= keep) {
        return {};
    }
    const std::size_t byte_start = cps[first].first;
    const std::size_t byte_end =
        (keep == cps.size()) ? s.size() : cps[keep].first;
    return trim(s.substr(byte_start, byte_end - byte_start));
}

bool is_generic_sub_npc_label(std::string_view en) noexcept {
    return en.size() >= 5u && en.compare(0u, 4u, "Sub ") == 0;
}

std::string voice_speaker_from_token(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const std::size_t sep = s.find('_');
    if (sep == std::string_view::npos || sep == 0u) {
        return {};
    }
    std::string prefix;
    prefix.reserve(sep);
    for (std::size_t i = 0u; i < sep; ++i) {
        const char ch = s[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z'))) {
            return {};
        }
        prefix.push_back(ascii_upper(ch));
    }

    static const std::unordered_map<std::string, std::string> kVoicePrefixMap = {
        {"KURO", "Kuro"},
        {"HARU", "Haru"},
        {"CHIWA", "Chiwa"},
        {"HIMEORI", "Himeori"},
        {"MASHIRO", "Mashiro"},
        {"TOYA", "Toya"},
        {"ASAHI", "Asahi"},
        {"AZUSAKI", "Azusaki"},
        {"NANA", "Nana"},
        {"TOMOHITO", "Tomohito"},
        {"KAZUMA", "Kazuma"},
        {"TOOYA", "Tooya"},
        {"SOL", "Sol"},
        {"USAUSA", "Usausa"},
        {"TAIGA", "Taiga"},
        {"NACHT", "Nacht"},
    };
    const auto it = kVoicePrefixMap.find(prefix);
    return (it != kVoicePrefixMap.end()) ? it->second : std::string{};
}

std::string join(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& p : parts) out += (out.empty() ? "" : ", ") + p;
    return out;
}

SpeakerCheckReport fail(SpeakerCheckReport report, int check, std::string reason) {
    report.passed = false;
    report.failed_check = check;
    report.reason = std::move(reason);
    return report;
}

struct DecodedInsn {
    std::uint32_t offset = 0u;
    std::uint8_t op = 0u;
    bool has_int = false;
    std::int32_t int_val = 0;
    std::uint32_t u32_arg = 0u;
    std::string s_arg;
};

std::vector<DecodedInsn> decode_hcb_instructions(const Bytes& hcb) {
    std::vector<DecodedInsn> insns;
    if (hcb.size() < 4u) {
        return insns;
    }

    const std::uint32_t script_len =
        static_cast<std::uint32_t>(hcb[0]) |
        (static_cast<std::uint32_t>(hcb[1]) << 8u) |
        (static_cast<std::uint32_t>(hcb[2]) << 16u) |
        (static_cast<std::uint32_t>(hcb[3]) << 24u);
    const std::size_t end = std::min<std::size_t>(script_len, hcb.size());

    std::size_t pos = 4u;
    while (pos < end) {
        const auto instr_off = static_cast<std::uint32_t>(pos);
        const std::uint8_t op = hcb[pos];
        const std::vector<fvp::Arg>* args = fvp::opcode_args(op);
        if (args == nullptr) {
            break;
        }
        ++pos;

        DecodedInsn insn;
        insn.offset = instr_off;
        insn.op = op;
        if (op == 0x08u) {
            insn.has_int = true;
            insn.int_val = 0;
        } else if (op == 0x09u) {
            insn.has_int = true;
            insn.int_val = 1;
        }

        bool truncated = false;
        for (const fvp::Arg a : *args) {
            switch (a) {
            case fvp::Arg::B:
                if (pos + 1u > end) {
                    truncated = true;
                    pos = end;
                    break;
                }
                if (op == 0x0Cu) {
                    insn.has_int = true;
                    insn.int_val = static_cast<std::int32_t>(static_cast<std::int8_t>(hcb[pos]));
                }
                pos += 1u;
                break;
            case fvp::Arg::W:
                if (pos + 2u > end) {
                    truncated = true;
                    pos = end;
                    break;
                }
                {
                    const std::uint16_t w =
                        static_cast<std::uint16_t>(hcb[pos]) |
                        static_cast<std::uint16_t>(static_cast<std::uint16_t>(hcb[pos + 1u]) << 8u);
                    insn.u32_arg = w;
                    if (op == 0x0Bu) {
                        insn.has_int = true;
                        insn.int_val = static_cast<std::int32_t>(static_cast<std::int16_t>(w));
                    }
                }
                pos += 2u;
                break;
            case fvp::Arg::D:
                if (pos + 4u > end) {
                    truncated = true;
                    pos = end;
                    break;
                }
                {
                    const std::uint32_t d =
                        static_cast<std::uint32_t>(hcb[pos]) |
                        (static_cast<std::uint32_t>(hcb[pos + 1u]) << 8u) |
                        (static_cast<std::uint32_t>(hcb[pos + 2u]) << 16u) |
                        (static_cast<std::uint32_t>(hcb[pos + 3u]) << 24u);
                    insn.u32_arg = d;
                    if (op == 0x0Au) {
                        insn.has_int = true;
                        insn.int_val = static_cast<std::int32_t>(d);
                    }
                }
                pos += 4u;
                break;
            case fvp::Arg::S: {
                if (pos >= end) {
                    truncated = true;
                    break;
                }
                const std::size_t str_len = hcb[pos];
                ++pos;
                if (pos + str_len > end) {
                    const std::size_t avail = end - pos;
                    const std::size_t take = (str_len > 0u) ? std::min(str_len - 1u, avail) : 0u;
                    if (auto s = cp932_to_utf8_strict(hcb.data() + pos, take)) {
                        insn.s_arg = std::move(*s);
                    }
                    pos = end;
                    truncated = true;
                    break;
                }
                const std::size_t take = (str_len > 0u) ? (str_len - 1u) : 0u;
                if (auto s = cp932_to_utf8_strict(hcb.data() + pos, take)) {
                    insn.s_arg = std::move(*s);
                }
                pos += str_len;
                break;
            }
            }
            if (truncated) {
                break;
            }
        }
        insns.push_back(std::move(insn));
        if (truncated) {
            break;
        }
    }
    return insns;
}

}  // namespace

std::map<std::string, int> cast_registry(const Bytes& hcb) {
    const std::vector<fvp::Event> events = fvp::walk_events(hcb);
    std::map<std::string, int> cast;
    for (std::size_t i = 0u; i + 1u < events.size(); ++i) {
        if (events[i].op != 0x10u || events[i + 1u].op != 0x0Eu) continue;
        const auto& payload = events[i + 1u].payload;
        if (!payload || payload->empty()) continue;
        const std::string& s = *payload;
        if (s.rfind("_", 0u) == 0u || s.find('/') != std::string::npos) continue;
        const std::string stripped = trim(s);
        if (stripped.empty() || is_all_question_marks(stripped)) continue;
        const std::string base = strip_surrounding_question_marks(stripped);
        if (base.empty() || !gate_has_jp(base)) continue;
        ++cast[base];
    }
    return cast;
}

HcbMetadata analyze_hcb_metadata(const Bytes& hcb) {
    HcbMetadata meta;
    const std::vector<DecodedInsn> insns = decode_hcb_instructions(hcb);
    if (insns.empty()) {
        return meta;
    }

    const auto& dict = speaker_nameplate_translations();
    std::unordered_set<std::uint32_t> called_targets;
    for (const DecodedInsn& insn : insns) {
        if (insn.op == 0x02u) {
            called_targets.insert(insn.u32_arg);
        }
    }

    std::unordered_map<std::uint32_t, std::string> unambiguous_sub_speaker;
    std::unordered_map<std::uint32_t, std::vector<std::string>> shared_sub_candidates;

    std::uint32_t cur_func = 0u;
    bool in_func = false;
    bool cur_func_is_called_sub = false;
    std::vector<std::string> cur_jp_plates;

    auto flush_func = [&]() {
        if (!in_func || !cur_func_is_called_sub ||
            cur_func >= kSpeakerSubLimit || cur_jp_plates.empty()) {
            return;
        }
        std::vector<std::string> candidates;
        auto add_candidate = [&](const std::string& cand) {
            if (!cand.empty() &&
                std::find(candidates.begin(), candidates.end(), cand) == candidates.end()) {
                candidates.push_back(cand);
            }
        };

        for (const std::string& raw_plate : cur_jp_plates) {
            if (is_all_question_marks(raw_plate)) {
                continue;
            }
            const std::string base = strip_surrounding_question_marks(raw_plate);
            if (base.empty()) {
                continue;
            }
            if (base == "ぼく" || base == "大雅" || base == "奏大雅") {
                add_candidate("Taiga");
                continue;
            }
            const auto it = dict.find(base);
            if (it == dict.end()) {
                add_candidate("<unknown:" + base + ">");
                continue;
            }
            if (it->second == "???") {
                continue;
            }
            add_candidate(it->second);
        }

        if (candidates.size() == 1u) {
            const std::string& only = candidates.front();
            if (only.rfind("<unknown:", 0u) != 0u && !is_generic_sub_npc_label(only)) {
                unambiguous_sub_speaker.emplace(cur_func, only);
            }
        } else if (candidates.size() > 1u) {
            shared_sub_candidates.emplace(cur_func, std::move(candidates));
        }
    };

    std::unordered_map<std::int32_t, std::string> explicit_voice_map;
    std::unordered_map<std::int32_t, std::string> seq_voice_map;
    std::int32_t seq_voice_idx = 0;

    for (std::size_t i = 0u; i < insns.size(); ++i) {
        const DecodedInsn& insn = insns[i];
        if (insn.op == 0x01u) {
            flush_func();
            cur_func = insn.offset;
            in_func = true;
            cur_func_is_called_sub = (called_targets.find(cur_func) != called_targets.end());
            cur_jp_plates.clear();
            continue;
        }
        if (insn.op != 0x0Eu) {
            continue;
        }

        if (in_func) {
            meta.line_scenes.emplace(insn.offset, cur_func);
        }

        if (const std::string vspk = voice_speaker_from_token(insn.s_arg); !vspk.empty()) {
            seq_voice_map.emplace(seq_voice_idx++, vspk);
            if (i > 0u && insns[i - 1u].has_int && insns[i - 1u].int_val >= 0) {
                explicit_voice_map[insns[i - 1u].int_val] = vspk;
            } else if (i + 1u < insns.size() && insns[i + 1u].has_int &&
                       insns[i + 1u].int_val >= 0) {
                explicit_voice_map[insns[i + 1u].int_val] = vspk;
            }
            continue;
        }

        const bool preceded_by_face_op = (i > 0u && insns[i - 1u].op == 0x10u);
        if (in_func && cur_func < kSpeakerSubLimit &&
            (cur_func_is_called_sub || preceded_by_face_op)) {
            if (insn.s_arg.rfind("_", 0u) == 0u ||
                insn.s_arg.find('/') != std::string::npos) {
                continue;
            }
            const std::string stripped = trim(insn.s_arg);
            if (stripped.empty() ||
                stripped.rfind("\xE3\x80\x8C", 0u) == 0u ||
                stripped.rfind("\xE3\x80\x8E", 0u) == 0u) {
                continue;
            }
            if (resolve_speaker_nameplate(stripped).has_value() || gate_has_jp(stripped)) {
                meta.speaker_plate_offsets.insert(insn.offset);
                cur_jp_plates.push_back(stripped);
            }
        }
    }
    flush_func();

    const auto& voice_map =
        !explicit_voice_map.empty() ? explicit_voice_map : seq_voice_map;

    std::optional<std::uint32_t> pending_speaker_sub;
    std::vector<std::int32_t> turn_ints;
    std::string turn_voice_speaker;

    auto reset_turn = [&]() {
        pending_speaker_sub.reset();
        turn_ints.clear();
        turn_voice_speaker.clear();
    };

    for (const DecodedInsn& insn : insns) {
        if (insn.op == 0x01u || insn.op == 0x04u || insn.op == 0x05u ||
            insn.op == 0x06u || insn.op == 0x07u) {
            reset_turn();
            continue;
        }
        if (insn.has_int) {
            turn_ints.push_back(insn.int_val);
            continue;
        }
        if (insn.op == 0x02u) {
            if (unambiguous_sub_speaker.count(insn.u32_arg) != 0u ||
                shared_sub_candidates.count(insn.u32_arg) != 0u) {
                pending_speaker_sub = insn.u32_arg;
            }
            continue;
        }
        if (insn.op != 0x0Eu) {
            continue;
        }

        if (meta.speaker_plate_offsets.count(insn.offset) != 0u) {
            continue;
        }
        if (const std::string vspk = voice_speaker_from_token(insn.s_arg); !vspk.empty()) {
            turn_voice_speaker = vspk;
            continue;
        }
        if (insn.s_arg.rfind("_", 0u) == 0u ||
            insn.s_arg.find('/') != std::string::npos) {
            continue;
        }

        if (pending_speaker_sub.has_value()) {
            const std::uint32_t sub_off = *pending_speaker_sub;
            std::string resolved;
            if (const auto uit = unambiguous_sub_speaker.find(sub_off);
                uit != unambiguous_sub_speaker.end()) {
                resolved = uit->second;
            } else if (const auto sit = shared_sub_candidates.find(sub_off);
                       sit != shared_sub_candidates.end()) {
                const auto& cands = sit->second;
                auto in_cands = [&](const std::string& spk) {
                    return !spk.empty() && !is_generic_sub_npc_label(spk) &&
                           spk.rfind("<unknown:", 0u) != 0u &&
                           std::find(cands.begin(), cands.end(), spk) != cands.end();
                };
                if (in_cands(turn_voice_speaker)) {
                    resolved = turn_voice_speaker;
                } else {
                    for (auto rit = turn_ints.rbegin(); rit != turn_ints.rend(); ++rit) {
                        if (*rit <= 0) {
                            continue;
                        }
                        if (const auto vit = voice_map.find(*rit); vit != voice_map.end() &&
                                                                   in_cands(vit->second)) {
                            resolved = vit->second;
                            break;
                        }
                    }
                }
            }
            if (!resolved.empty()) {
                meta.line_speakers.emplace(insn.offset, std::move(resolved));
            }
        }
        reset_turn();
    }

    return meta;
}

std::unordered_map<std::uint32_t, std::string> map_line_speakers(const Bytes& hcb) {
    return analyze_hcb_metadata(hcb).line_speakers;
}

SpeakerCheckReport run_speaker_checks(const Bytes& hcb) {
    SpeakerCheckReport report;
    const auto& name_dict = speaker_nameplate_translations();
    const std::string sys_prompt = SYSTEM_PROMPT;
    report.glossary_entries = name_dict.size();

    // -- Check 1: non-empty bytecode registry & every registered cast name mapped --
    std::map<std::string, int> cast = cast_registry(hcb);
    report.registry_names = cast.size();
    print_line("[1/4] Bytecode name-window registry: " + std::to_string(cast.size()) +
               " distinct cast names");
    print_line("      SPEAKER_NAMEPLATES entries:   " + std::to_string(name_dict.size()));
    if (cast.empty()) {
        print_line("      FAIL: bytecode registered 0 cast names (empty or corrupt .hcb).");
        return fail(report, 1, "bytecode registered 0 cast names");
    }

    std::vector<std::string> missing;
    for (const auto& [jp, n] : cast) {
        (void)n;
        if (!name_dict.count(jp)) missing.push_back(jp);
    }
    if (!missing.empty()) {
        print_line("      FAIL: " + std::to_string(missing.size()) +
                   " registered cast names not in SPEAKER_NAMEPLATES:");
        std::sort(missing.begin(), missing.end(),
                  [&](const std::string& a, const std::string& b) {
                      return cast[a] != cast[b] ? cast[a] > cast[b] : a < b;
                  });
        for (const auto& jp : missing)
            print_line("          '" + jp + "': '???',  # appeared " +
                       std::to_string(cast[jp]) + "x in registry");
        return fail(report, 1,
                    std::to_string(missing.size()) +
                        " registered cast name(s) have no translation: " + join(missing));
    }
    print_line("      OK - every registered cast name has a translation.");

    // -- Check 2: dict integrity (no empty values and no romaji 'boku') --
    std::vector<std::string> bad;
    for (const auto& [jp, en] : speaker_nameplate_translations_ordered()) {
        if (trim(en).empty() || en == "boku") bad.push_back(jp);
    }
    print_line("[2/4] SPEAKER_NAMEPLATES integrity check:");
    if (!bad.empty()) {
        print_line("      FAIL: " + std::to_string(bad.size()) +
                   " entries with invalid/empty translations:");
        for (std::size_t i = 0; i < bad.size() && i < 10; ++i)
            print_line("          '" + bad[i] + "'");
        return fail(report, 2,
                    std::to_string(bad.size()) + " glossary entries are invalid: " + join(bad));
    }
    print_line("      OK - all " + std::to_string(name_dict.size()) +
               " entries have valid string translations.");

    // -- Check 3: protagonist + core heroines all present --
    std::vector<std::string> cast_missing;
    if (!name_dict.count(PROTAGONIST)) cast_missing.push_back(PROTAGONIST);
    for (const auto& c : CORE_HEROINES)
        if (!name_dict.count(c)) cast_missing.push_back(c);
    print_line("[3/4] Protagonist + core heroines in SPEAKER_NAMEPLATES:");
    if (!cast_missing.empty()) {
        print_line("      FAIL: " + join(cast_missing) + " missing from SPEAKER_NAMEPLATES.");
        return fail(report, 3,
                    "core cast missing from SPEAKER_NAMEPLATES: " + join(cast_missing));
    }
    print_line("      OK - '" + PROTAGONIST + "' (protagonist) and " +
               std::to_string(CORE_HEROINES.size()) + " core heroines all present.");

    // -- Check 4: core cast + full surnames referenced in <character_dossier> --
    const std::size_t start = sys_prompt.find("<character_dossier>");
    const std::size_t end = sys_prompt.find("</character_dossier>");
    if (start == std::string::npos || end == std::string::npos || end <= start) {
        print_line("[4/4] FAIL: SYSTEM_PROMPT has no valid <character_dossier> section.");
        return fail(report, 4, "SYSTEM_PROMPT has no valid <character_dossier> section");
    }
    const std::string dossier = sys_prompt.substr(start, end - start);
    std::vector<std::string> not_in_dossier;
    if (!contains(dossier, PROTAGONIST)) not_in_dossier.push_back(PROTAGONIST);
    for (const auto& c : CORE_HEROINES)
        if (!contains(dossier, c)) not_in_dossier.push_back(c);
    for (const auto& s : REQUIRED_SURNAMES)
        if (!contains(dossier, s)) not_in_dossier.push_back(s);
    print_line("[4/4] Core cast + surnames referenced in <character_dossier>:");
    if (!not_in_dossier.empty()) {
        print_line("      FAIL: " + join(not_in_dossier) +
                   " not mentioned in <character_dossier>.");
        return fail(report, 4,
                    "cast/surnames missing from <character_dossier>: " + join(not_in_dossier));
    }
    print_line("      OK - protagonist, core heroines, and all surnames named in the dossier.");

    print_line("");
    print_line("  All checks passed.  Cast roster is healthy - safe to translate.");

    report.passed = true;
    return report;
}

}  // namespace fav::translate
