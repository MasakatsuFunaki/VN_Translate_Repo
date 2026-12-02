// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki

#include "translate/translate_core.h"

#include "build_tsv/build_tsv.h"
#include "common/util.h"
#include "translate/glossary.h"
#include "translate/speaker_gate.h"
#include "vn/llm/text_guard.h"

#include <boost/json.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <unordered_set>

namespace oretsuba::translate {

namespace {

constexpr std::uint32_t kIdeographicSpace = 0x3000U;
constexpr std::uint32_t kHiraganaStart = 0x3040U;
constexpr std::uint32_t kKatakanaEnd = 0x30FFU;
constexpr std::uint32_t kCjkUnifiedStart = 0x4E00U;
constexpr std::uint32_t kCjkUnifiedEnd = 0x9FFFU;
constexpr std::uint32_t kHalfwidthKatakanaStart = 0xFF66U;
constexpr std::uint32_t kHalfwidthKatakanaEnd = 0xFF9FU;
constexpr std::uint32_t kFullwidthDigitZero = 0xFF10U;
constexpr std::uint32_t kFullwidthDigitNine = 0xFF19U;

constexpr unsigned char kUtf8AsciiMax = 0x7FU;
constexpr unsigned char kUtf8TwoByteMask = 0xE0U;
constexpr unsigned char kUtf8TwoBytePrefix = 0xC0U;
constexpr unsigned char kUtf8ThreeByteMask = 0xF0U;
constexpr unsigned char kUtf8ThreeBytePrefix = 0xE0U;
constexpr unsigned char kUtf8FourByteMask = 0xF8U;
constexpr unsigned char kUtf8FourBytePrefix = 0xF0U;
constexpr unsigned char kUtf8PayloadMask = 0x3FU;
constexpr unsigned char kUtf8TwoByteLeadMask = 0x1FU;
constexpr unsigned char kUtf8ThreeByteLeadMask = 0x0FU;
constexpr unsigned char kUtf8FourByteLeadMask = 0x07U;

constexpr int kJsonIndentSpaces = 2;

std::vector<std::uint32_t> DecodeCodepoints(std::string_view utf8) {
    std::vector<std::uint32_t> out;
    out.reserve(utf8.size());
    std::size_t i = 0;
    while (i < utf8.size()) {
        const auto c = static_cast<unsigned char>(utf8[i]);
        if (c <= kUtf8AsciiMax) {
            out.push_back(c);
            ++i;
            continue;
        }
        if ((c & kUtf8TwoByteMask) == kUtf8TwoBytePrefix && i + 1 < utf8.size()) {
            const std::uint32_t cp =
                ((static_cast<std::uint32_t>(c & kUtf8TwoByteLeadMask) << 6U) |
                 static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 1]) & kUtf8PayloadMask));
            out.push_back(cp);
            i += 2;
            continue;
        }
        if ((c & kUtf8ThreeByteMask) == kUtf8ThreeBytePrefix && i + 2 < utf8.size()) {
            const std::uint32_t cp =
                ((static_cast<std::uint32_t>(c & kUtf8ThreeByteLeadMask) << 12U) |
                 (static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 1]) & kUtf8PayloadMask) << 6U) |
                 static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 2]) & kUtf8PayloadMask));
            out.push_back(cp);
            i += 3;
            continue;
        }
        if ((c & kUtf8FourByteMask) == kUtf8FourBytePrefix && i + 3 < utf8.size()) {
            const std::uint32_t cp =
                ((static_cast<std::uint32_t>(c & kUtf8FourByteLeadMask) << 18U) |
                 (static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 1]) & kUtf8PayloadMask) << 12U) |
                 (static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 2]) & kUtf8PayloadMask) << 6U) |
                 static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 3]) & kUtf8PayloadMask));
            out.push_back(cp);
            i += 4;
            continue;
        }
        out.push_back(c);
        ++i;
    }
    return out;
}

bool IsJapaneseChar(std::uint32_t cp) {
    if (cp >= kHiraganaStart && cp <= kKatakanaEnd) {
        return true;
    }
    if (cp >= kCjkUnifiedStart && cp <= kCjkUnifiedEnd) {
        return true;
    }
    if (cp >= kHalfwidthKatakanaStart && cp <= kHalfwidthKatakanaEnd) {
        return true;
    }
    return false;
}

bool IsNumericOrWhitespace(std::uint32_t cp) {
    if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' || cp == kIdeographicSpace) {
        return true;
    }
    if (cp >= '0' && cp <= '9') {
        return true;
    }
    if (cp >= kFullwidthDigitZero && cp <= kFullwidthDigitNine) {
        return true;
    }
    return false;
}

std::string ReplaceSoftDenchiWrapBackslash(std::string_view text) {
    std::string out(text);
    std::replace(out.begin(), out.end(), '\\', ' ');
    return out;
}

struct OretsubaGuardCatalog {
    std::vector<vn::llm::GlossaryGuardRule> rules;
    std::vector<std::string> owned_proper_nouns;
    std::vector<std::string_view> known_proper_nouns;
};

const OretsubaGuardCatalog& GetOretsubaGuardCatalog() {
    static const OretsubaGuardCatalog kCatalog = [] {
        OretsubaGuardCatalog cat;
        cat.rules = {
            {"グレタガルド", {"Gretagik"}, {"Gretagard", "Gretagald"}, {}, false},
            {"針生", {"Hariu", "Kurando"}, {"Karuo", "Haruo", "Hariya"}, {"狩男"}, true},
            {"蔵人", {"Kurando", "Hariu"}, {"Karuo", "Kuroto", "Kurato"}, {"狩男"}, true},
            {"羽田", {"Haneda", "Takashi", "Kobato", "Yoji"}, {"Hata", "Hadano"}, {}, true},
            {"鷹志", {"Takashi", "Haneda"}, {"Takeshi", "Takagi"}, {}, true},
            {"小鳩", {"Kobato", "Haneda"}, {"Kohato"}, {}, true},
            {"千歳", {"Chitose", "Shuusuke"}, {"Chitosegawa"}, {}, true},
            {"鷲介", {"Shuusuke", "Chitose", "Karube"}, {"Shunsuke", "Syusuke"}, {}, true},
            {"成田", {"Narita", "Hayato"}, {"Noda"}, {}, true},
            {"隼人", {"Hayato", "Narita", "Dora"}, {"Hayate"}, {}, true},
            {"渡来", {"Watarai", "Asuka"}, {"Watanabe", "Watari", "Watarabe"}, {}, true},
            {"明日香", {"Asuka", "Watarai"}, {"Ashuka"}, {}, true},
            {"玉泉", {"Tamaizumi", "Hiyoko"}, {"Tamami", "Gyokusen"}, {}, true},
            {"日和子", {"Hiyoko", "Tamaizumi"}, {"Hinako", "Biyoko"}, {}, true},
            {"鳳鳴", {"Naru", "Ootori", "Otori"}, {"Houmei"}, {}, true},
            {"鳳翔", {"Kakeru", "Ootori", "Otori"}, {"Houshou"}, {}, true},
            {"山科", {"Yamashina", "Kyo"}, {"Yamashita", "Yamashiro", "Miyako"}, {}, true},
            {"香田", {"Kohda", "Koda", "Ai"}, {"Kouda", "Kanda"}, {}, true},
            {"亜衣", {"Ai", "Kohda", "Koda"}, {"Aoi"}, {}, true},
            {"日野", {"Hino", "Eriko"}, {"Hina"}, {}, true},
            {"英里子", {"Eriko", "Hino"}, {"Erika"}, {}, true},
            {"望月", {"Mochizuki", "Kinako"}, {"Mochida"}, {}, true},
            {"紀奈子", {"Kinako", "Mochizuki"}, {"Kanako"}, {}, true},
            {"森里", {"Morisato", "Kazuma"}, {"Morishita", "Morioka"}, {}, true},
            {"和馬", {"Kazuma", "Morisato"}, {"Kazuya"}, {}, true},
            {"軽部", {"Karube", "Karuo", "Master", "Shuusuke"}, {"Karibe"}, {}, true},
            {"狩男", {"Karuo", "Karube", "Master"}, {"Kario"}, {}, true},
            {"春日", {"Kasuga", "Harue"}, {"Haruhi"}, {}, true},
            {"春恵", {"Harue", "Kasuga", "Haru"}, {"Haruka"}, {}, true},
            {"米田", {"Yoneda", "Yu"}, {"Komeda", "Yonezawa"}, {}, true},
            {"香坂", {"Kousaka", "Kosaka", "Karura"}, {"Kouzaka"}, {}, true},
            {"伽楼羅", {"Karura", "Kousaka", "Kosaka"}, {"Garuda"}, {"ガルーダ"}, true},
            {"柳原", {"Yanagihara"}, {"Yanagiwara", "Yanagibara"}, {}, true},
            {"美空学園", {"Misora"}, {"Miku"}, {}, true},
            {"アレキサンドリア", {"Alexandria"}, {"Alexandrea"}, {}, true},
            {"ベルツモンド", {"Belzmond"}, {"Belmond", "Beltsmond"}, {}, true},
            {"ウィングロード", {"Wing"}, {"Wingload"}, {}, true},
        };

        Glossary defaults;
        for (const auto& [jp, en] : defaults.OrderedSpeakerTranslations()) {
            (void)jp;
            cat.owned_proper_nouns.push_back(en);
        }
        const char* const kExtraSettingNouns[] = {
            "Yanagihara", "Gretagik", "Misora", "Academy", "Alexandria",
            "Belzmond",   "Abbey",    "Pareto", "Principle", "Morning",
            "Star",       "Wing",     "Road",   "Hawk",    "Pegasus",
            "Garuda",     "Dora",     "Chari",  "Master",  "Ootori",
            "Otori",      "Haneda",   "Chitose","Narita",  "Watarai",
            "Tamaizumi",  "Yamashina","Kohda",  "Hino",    "Mochizuki",
            "Morisato",   "Hariu",    "Karube", "Kasuga",  "Yoneda",
            "Kousaka",
        };
        for (const char* noun : kExtraSettingNouns) {
            cat.owned_proper_nouns.emplace_back(noun);
        }
        cat.known_proper_nouns.reserve(cat.owned_proper_nouns.size());
        for (const std::string& s : cat.owned_proper_nouns) {
            cat.known_proper_nouns.emplace_back(s);
        }
        return cat;
    }();
    return kCatalog;
}

vn::llm::PreCacheGuardOptions BuildOretsubaGuardOptions(std::string_view clean_jp) {
    const OretsubaGuardCatalog& cat = GetOretsubaGuardCatalog();
    vn::llm::PreCacheGuardOptions opts;
    if (clean_jp.find("お兄ちゃん") != std::string_view::npos) {
        opts.allowed_romaji_tokens.push_back("onii-chan");
    }
    if (clean_jp.find("お嬢") != std::string_view::npos) {
        opts.allowed_romaji_tokens.push_back("ojou-sama");
    }
    opts.glossary_rules = cat.rules;
    opts.known_proper_nouns = cat.known_proper_nouns;
    opts.reject_fullwidth_ascii = true;
    opts.allow_outer_corner_quotes = false;
    opts.allow_leading_fullwidth_space = false;

    opts.parity.check_percent_tokens = true;
    opts.parity.check_dollar_tokens = true;
    opts.parity.check_bracket_tags = true;
    // SoftDenchi flattens CR/LF and uses literal '\' for 56-column line wrapping.
    opts.parity.check_newline_parity = false;
    opts.parity.check_backslash_at = false;
    opts.parity.check_siglus_namae = false;
    opts.parity.check_angle_n_token = true;
    opts.parity.check_balanced_ascii_quotes = true;
    opts.parity.require_outer_quotes_when_jp_bracketed = true;
    opts.parity.allow_outer_corner_quotes = false;
    return opts;
}

std::string ReadWholeFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void WriteFileAtomic(const std::filesystem::path& path, std::string_view content) {
    if (path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    const std::filesystem::path tmp_path =
        std::filesystem::u8path(path.u8string() + ".tmp");
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            throw std::runtime_error(
                "Cannot open temporary file for writing: " + tmp_path.u8string());
        }
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    std::error_code ec;
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp_path, path, ec);
        if (ec) {
            throw std::runtime_error(
                "Failed to rename temporary file to " + path.u8string() +
                ": " + ec.message());
        }
    }
}

void WriteJsonObjectOrdered(
    std::ostream& out,
    const std::vector<std::string>& order,
    const std::unordered_map<std::string, std::string>& values) {
    out << "{\n";
    bool first = true;
    for (const auto& k : order) {
        const auto it = values.find(k);
        if (it == values.end()) {
            continue;
        }
        if (!first) {
            out << ",\n";
        }
        first = false;
        out << "  " << boost::json::serialize(boost::json::value(k)) << ": "
            << boost::json::serialize(boost::json::value(it->second));
    }
    out << "\n}\n";
}

void PrettyWriteJson(std::ostream& out, const boost::json::value& val, int indent = 0) {
    const std::string pad(static_cast<std::size_t>(indent * kJsonIndentSpaces), ' ');
    const std::string inner_pad(
        static_cast<std::size_t>((indent + 1) * kJsonIndentSpaces), ' ');

    if (val.is_object()) {
        const auto& obj = val.as_object();
        if (obj.empty()) {
            out << "{}";
            return;
        }
        out << "{\n";
        std::size_t idx = 0;
        for (const auto& kv : obj) {
            out << inner_pad << boost::json::serialize(boost::json::value(kv.key())) << ": ";
            PrettyWriteJson(out, kv.value(), indent + 1);
            if (++idx < obj.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << pad << "}";
        return;
    }

    if (val.is_array()) {
        const auto& arr = val.as_array();
        if (arr.empty()) {
            out << "[]";
            return;
        }
        out << "[\n";
        for (std::size_t i = 0; i < arr.size(); ++i) {
            out << inner_pad;
            PrettyWriteJson(out, arr[i], indent + 1);
            if (i + 1 < arr.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << pad << "]";
        return;
    }

    out << boost::json::serialize(val);
}

struct ScriptLine {
    std::string jp_text;
    std::string clean_jp_text;
    std::string speaker;
    bool needs_translation = false;
};

struct ScriptBlock {
    std::string script_name;
    std::vector<ScriptLine> lines;
};

struct ScriptWindowBounds {
    std::size_t win_start = 0U;
    std::size_t win_end = 0U;
    std::size_t target_count = 0U;
};

std::string ResolveSpeakerDisplay(std::string_view speaker,
                                  const Glossary& glossary,
                                  const TranslationCache& cache) {
    if (speaker.empty()) {
        return {};
    }
    if (const auto from_glossary = glossary.LookupSpeaker(speaker); from_glossary.has_value()) {
        return *from_glossary;
    }
    if (const auto* from_cache = cache.Find(speaker); from_cache != nullptr) {
        return *from_cache;
    }
    return std::string(speaker);
}

std::string FormatSpeakerBracketTag(std::string_view speaker,
                                    const Glossary& glossary,
                                    const TranslationCache& cache) {
    const std::string speaker_display = ResolveSpeakerDisplay(speaker, glossary, cache);
    if (!speaker_display.empty()) {
        return "[" + speaker_display + "]";
    }
    return "[NARRATION]";
}

std::string FormatPromptLine(std::string_view speaker,
                             std::string_view text,
                             const Glossary& glossary,
                             const TranslationCache& cache) {
    return FormatSpeakerBracketTag(speaker, glossary, cache) + " " +
           EscapePromptNewlines(text);
}

std::optional<ScriptWindowBounds> SliceNextWindowInScript(
    const ScriptBlock& script,
    std::size_t start_cursor,
    std::size_t batch_sz,
    const TranslationCache& cache) {
    std::size_t cursor = start_cursor;
    while (cursor < script.lines.size() &&
           (!script.lines[cursor].needs_translation ||
            cache.Contains(script.lines[cursor].jp_text))) {
        ++cursor;
    }
    if (cursor >= script.lines.size()) {
        return std::nullopt;
    }

    ScriptWindowBounds bounds;
    bounds.win_start = cursor;
    bounds.win_end = cursor;
    bounds.target_count = 1U;

    std::size_t cached_gap = 0U;
    for (std::size_t scan = cursor + 1U;
         scan < script.lines.size() && bounds.target_count < batch_sz;
         ++scan) {
        const ScriptLine& ln = script.lines[scan];
        if (!ln.needs_translation) {
            continue;
        }
        if (cache.Contains(ln.jp_text)) {
            ++cached_gap;
            if (cached_gap > kContextAfterLines) {
                break;
            }
            continue;
        }
        bounds.win_end = scan;
        ++bounds.target_count;
        cached_gap = 0U;
    }
    return bounds;
}

std::size_t EstimatePlannedBatches(const std::vector<ScriptBlock>& scripts,
                                   std::size_t batch_sz,
                                   const TranslationCache& initial_cache) {
    TranslationCache simulated = initial_cache;
    std::size_t batches = 0U;
    for (const ScriptBlock& script : scripts) {
        std::size_t cursor = 0U;
        for (;;) {
            const auto bounds = SliceNextWindowInScript(script, cursor, batch_sz, simulated);
            if (!bounds.has_value()) {
                break;
            }
            ++batches;
            for (std::size_t i = bounds->win_start; i <= bounds->win_end; ++i) {
                if (script.lines[i].needs_translation &&
                    !simulated.Contains(script.lines[i].jp_text)) {
                    simulated.Set(script.lines[i].jp_text, "\"simulated\"");
                }
            }
            cursor = bounds->win_end + 1U;
        }
    }
    return batches;
}

void WriteTranslatedTextFile(const std::string& translated_file,
                             const boost::json::value& extracted_root,
                             const TranslationCache& cache,
                             const Glossary& glossary) {
    if (translated_file.empty()) {
        return;
    }
    boost::json::value out_val = extracted_root;
    if (out_val.is_object()) {
        auto* scripts_container = &out_val.as_object();
        if (auto* scripts_sub = scripts_container->if_contains("scripts");
            scripts_sub != nullptr && scripts_sub->is_object()) {
            scripts_container = &scripts_sub->as_object();
        }
        for (auto& kv : *scripts_container) {
            boost::json::array* entries_arr = nullptr;
            if (kv.value().is_array()) {
                entries_arr = &kv.value().as_array();
            } else if (kv.value().is_object()) {
                auto& file_obj = kv.value().as_object();
                if (auto* s_it = file_obj.if_contains("strings");
                    s_it != nullptr && s_it->is_array()) {
                    entries_arr = &s_it->as_array();
                } else if (auto* l_it = file_obj.if_contains("lines");
                           l_it != nullptr && l_it->is_array()) {
                    entries_arr = &l_it->as_array();
                }
            }
            if (entries_arr == nullptr) {
                continue;
            }
            for (auto& item : *entries_arr) {
                if (!item.is_object()) {
                    continue;
                }
                auto& obj = item.as_object();
                std::string text;
                if (const auto* t = obj.if_contains("text"); t != nullptr && t->is_string()) {
                    text = std::string(t->as_string());
                }
                if (const auto* cached = cache.Find(text); cached != nullptr) {
                    obj["translated"] = *cached;
                    obj["translation"] = *cached;
                } else {
                    obj["translated"] = text;
                    obj["translation"] = text;
                }
                if (const auto* sp = obj.if_contains("speaker");
                    sp != nullptr && sp->is_string() && !sp->as_string().empty()) {
                    const std::string sp_str(sp->as_string());
                    const std::string sp_en = ResolveSpeakerDisplay(sp_str, glossary, cache);
                    if (!sp_en.empty()) {
                        obj["speaker_en"] = sp_en;
                    }
                }
            }
        }
    }

    std::ostringstream ss;
    PrettyWriteJson(ss, out_val, 0);
    ss << "\n";
    WriteFileAtomic(std::filesystem::u8path(translated_file), ss.str());
}

void WriteLastBatchLog(const std::string& last_batch_log_file,
                       int batch_number,
                       int total_batches,
                       const std::vector<std::string>& batch_jp_keys,
                       const TranslationCache& cache) {
    if (last_batch_log_file.empty()) {
        return;
    }
    boost::json::array entries;
    for (const auto& jp : batch_jp_keys) {
        boost::json::object item;
        item["jp"] = jp;
        if (const auto* en = cache.Find(jp); en != nullptr) {
            item["en"] = *en;
        } else {
            item["en"] = "";
        }
        entries.push_back(std::move(item));
    }
    boost::json::object root;
    root["batch"] = batch_number;
    root["total_batches"] = total_batches;
    root["cache_size"] = static_cast<std::int64_t>(cache.Size());
    root["entries"] = std::move(entries);

    std::ostringstream ss;
    PrettyWriteJson(ss, root, 0);
    ss << "\n";
    WriteFileAtomic(std::filesystem::u8path(last_batch_log_file), ss.str());
}

}  // namespace

const std::string* TranslationCache::Find(std::string_view key) const {
    const auto it = values.find(std::string(key));
    if (it == values.end()) {
        return nullptr;
    }
    return &it->second;
}

void TranslationCache::Set(std::string key, std::string value) {
    const auto it = values.find(key);
    if (it == values.end()) {
        order.push_back(key);
        values.emplace(std::move(key), std::move(value));
        return;
    }
    it->second = std::move(value);
}

bool TranslationCache::Erase(std::string_view key) {
    const auto it = values.find(std::string(key));
    if (it == values.end()) {
        return false;
    }
    values.erase(it);
    order.erase(std::remove(order.begin(), order.end(), key), order.end());
    return true;
}

bool TranslationCache::Contains(std::string_view key) const {
    return values.find(std::string(key)) != values.end();
}

bool NeedsTranslation(std::string_view text) {
    const std::string trimmed = TrimUnicode(text);
    if (trimmed.empty()) {
        return false;
    }
    const auto cps = DecodeCodepoints(trimmed);
    bool all_digits = true;
    bool has_jp = false;
    for (const std::uint32_t cp : cps) {
        if (!IsNumericOrWhitespace(cp)) {
            all_digits = false;
        }
        if (IsJapaneseChar(cp)) {
            has_jp = true;
        }
    }
    if (all_digits) {
        return false;
    }
    return has_jp;
}

TranslationCache LoadCache(const std::string& cache_file) {
    TranslationCache cache;
    const std::string raw = ReadWholeFile(std::filesystem::u8path(cache_file));
    if (raw.empty()) {
        return cache;
    }
    boost::system::error_code ec;
    const boost::json::value val = boost::json::parse(raw, ec);
    if (ec || !val.is_object()) {
        return cache;
    }
    for (const auto& kv : val.as_object()) {
        if (!kv.value().is_string()) {
            continue;
        }
        cache.Set(std::string(kv.key()), std::string(kv.value().as_string()));
    }
    return cache;
}

void SaveCache(const std::string& cache_file, const TranslationCache& cache) {
    if (cache_file.empty()) {
        return;
    }
    std::ostringstream ss;
    WriteJsonObjectOrdered(ss, cache.order, cache.values);
    WriteFileAtomic(std::filesystem::u8path(cache_file), ss.str());
}

std::size_t CacheEntryCount(const std::string& cache_file) {
    return LoadCache(cache_file).Size();
}

bool RefuseCacheDiscard(const TranslateOptions& options,
                        std::size_t existing_entries,
                        std::string* reason_out) {
    if (!options.retranslate) {
        return false;
    }
    if (existing_entries == 0) {
        return false;
    }
    if (options.discard_cache) {
        return false;
    }
    if (reason_out != nullptr) {
        *reason_out = "Refusing to discard non-empty cache (" +
                      std::to_string(existing_entries) +
                      " entries) without --discard-cache";
    }
    return true;
}

bool IsFailedEntry(std::string_view key, std::string_view val) {
    const std::string trimmed_key = TrimUnicode(key);
    const std::string trimmed_val = TrimUnicode(val);
    if (!trimmed_key.empty() && trimmed_val.empty()) {
        return true;
    }
    if ((val == key || trimmed_val == trimmed_key) && NeedsTranslation(key)) {
        return true;
    }
    if (NeedsTranslation(val) || HasSobJapanese(val)) {
        return true;
    }
    if (!Utf8ToCp932Strict(val).has_value()) {
        return true;
    }

    SpeakerGate gate;
    std::string clean_jp = gate.DecomposeInlineControls(key).clean_text;
    if (clean_jp.empty()) {
        clean_jp = std::string(key);
    }

    const std::string norm_jp = ReplaceSoftDenchiWrapBackslash(clean_jp);
    const std::string norm_en = ReplaceSoftDenchiWrapBackslash(val);
    const vn::llm::PreCacheGuardOptions guard_opts = BuildOretsubaGuardOptions(norm_jp);
    const vn::llm::PreCacheVerdict verdict =
        vn::llm::check_pre_cache_line(norm_jp, norm_en, guard_opts);
    return !verdict.accepted;
}

std::size_t PurgeFailedEntries(TranslationCache& cache) {
    std::vector<std::string> to_remove;
    for (const auto& k : cache.order) {
        const auto it = cache.values.find(k);
        if (it != cache.values.end() && IsFailedEntry(k, it->second)) {
            to_remove.push_back(k);
        }
    }
    for (const auto& k : to_remove) {
        cache.Erase(k);
    }
    return to_remove.size();
}

bool ApplyLineResult(std::string_view jp_text,
                     const std::map<int, std::string>& batch_results,
                     int one_based_index,
                     TranslationCache& cache) {
    const auto it = batch_results.find(one_based_index);
    if (it == batch_results.end()) {
        return false;
    }
    SpeakerGate gate;
    std::string clean_jp = gate.DecomposeInlineControls(jp_text).clean_text;
    if (clean_jp.empty()) {
        clean_jp = std::string(jp_text);
    }

    const std::string cleaned =
        TrimUnicode(SanitizeAscii(StripSpeakerTags(it->second, clean_jp)));
    if (cleaned.empty() || cleaned == jp_text) {
        return false;
    }
    if (IsFailedEntry(jp_text, cleaned)) {
        return false;
    }
    cache.Set(std::string(jp_text), cleaned);
    return true;
}

void ValidateOptions(const TranslateOptions& options) {
    if (options.batch_size <= 0) {
        throw std::invalid_argument("batch_size must be positive");
    }
    if (options.max_batches < 0) {
        throw std::invalid_argument("max_batches must not be negative");
    }
    if (options.test_mode && options.test_batches <= 0) {
        throw std::invalid_argument("test_batches must be positive when test_mode is enabled");
    }
}

struct TranslateCore::Impl {
    ITranslationBackend* backend_override = nullptr;

    explicit Impl(ITranslationBackend* backend)
        : backend_override(backend) {}

    int Run(const TranslateOptions& options) {
        ValidateOptions(options);

        if (options.rebuild_table_only) {
            return build_tsv::RunBuild(options.translated_file, options.cache_file, options.tsv_file);
        }

        Glossary glossary;
        std::error_code tone_ec;
        if (!options.tone_file.empty() &&
            std::filesystem::exists(std::filesystem::u8path(options.tone_file), tone_ec)) {
            glossary.LoadFromToneFile(options.tone_file);
        }

        const std::string extracted_raw =
            ReadWholeFile(std::filesystem::u8path(options.extracted_file));
        if (extracted_raw.empty()) {
            std::cerr << "Error: Failed to read extracted_text.json at "
                      << options.extracted_file << "\n";
            return kExitError;
        }
        boost::system::error_code ec;
        const boost::json::value extracted_val = boost::json::parse(extracted_raw, ec);
        if (ec || !extracted_val.is_object()) {
            std::cerr << "Error: Invalid JSON in " << options.extracted_file << "\n";
            return kExitError;
        }

        SpeakerGate gate;
        const SpeakerCheckReport gate_report = gate.ValidateCorpus(extracted_val, glossary);
        if (!gate_report.passed) {
            std::cerr << "[SPEAKER-CHECK] FAIL (check " << gate_report.failed_check
                      << "): " << gate_report.reason << "\n";
            return kExitGateOrRefusal;
        }
        std::cout << "[SPEAKER-CHECK] PASS: " << gate_report.reason << "\n";

        const std::size_t existing_count = CacheEntryCount(options.cache_file);
        std::string refusal_reason;
        if (RefuseCacheDiscard(options, existing_count, &refusal_reason)) {
            std::cerr << refusal_reason << "\n";
            return kExitGateOrRefusal;
        }

        TranslationCache cache;
        if (!(options.retranslate && options.discard_cache)) {
            cache = LoadCache(options.cache_file);
            const std::size_t purged = PurgeFailedEntries(cache);
            if (purged > 0) {
                std::cout << "Purged " << purged << " failed entries from existing cache.\n";
                SaveCache(options.cache_file, cache);
            }
        }

        // Partition extracted corpus strictly by .sob script boundary so batches,
        // <previous_context>, and <context_after> never bleed across unrelated routes/files.
        std::vector<ScriptBlock> scripts;
        std::size_t total_corpus_lines = 0U;
        std::unordered_set<std::string> unique_uncached_jp;

        const auto* scripts_container = &extracted_val.as_object();
        if (const auto* scripts_sub = scripts_container->if_contains("scripts");
            scripts_sub != nullptr && scripts_sub->is_object()) {
            scripts_container = &scripts_sub->as_object();
        }
        for (const auto& kv : *scripts_container) {
            const boost::json::array* entries_arr = nullptr;
            if (kv.value().is_array()) {
                entries_arr = &kv.value().as_array();
            } else if (kv.value().is_object()) {
                const auto& file_obj = kv.value().as_object();
                if (const auto* s_it = file_obj.if_contains("strings");
                    s_it != nullptr && s_it->is_array()) {
                    entries_arr = &s_it->as_array();
                } else if (const auto* l_it = file_obj.if_contains("lines");
                           l_it != nullptr && l_it->is_array()) {
                    entries_arr = &l_it->as_array();
                }
            }
            if (entries_arr == nullptr) {
                continue;
            }
            ScriptBlock block;
            block.script_name = std::string(kv.key());
            const auto& arr = *entries_arr;
            block.lines.reserve(arr.size());
            for (std::size_t i = 0; i < arr.size(); ++i) {
                if (!arr[i].is_object()) {
                    continue;
                }
                const auto& obj = arr[i].as_object();
                ScriptLine line;
                if (const auto* t = obj.if_contains("text"); t != nullptr && t->is_string()) {
                    line.jp_text = std::string(t->as_string());
                }
                if (const auto* s = obj.if_contains("speaker"); s != nullptr && s->is_string()) {
                    line.speaker = std::string(s->as_string());
                }
                line.clean_jp_text = gate.DecomposeInlineControls(line.jp_text).clean_text;
                if (line.clean_jp_text.empty()) {
                    line.clean_jp_text = line.jp_text;
                }
                line.needs_translation = NeedsTranslation(line.jp_text);
                if (line.needs_translation && !cache.Contains(line.jp_text)) {
                    unique_uncached_jp.insert(line.jp_text);
                }
                block.lines.push_back(std::move(line));
                ++total_corpus_lines;
            }
            if (!block.lines.empty()) {
                scripts.push_back(std::move(block));
            }
        }

        int effective_max_batches = options.max_batches;
        if (options.test_mode) {
            effective_max_batches = std::max(1, options.test_batches);
        }

        const auto batch_sz = static_cast<std::size_t>(options.batch_size);
        std::size_t total_batches = EstimatePlannedBatches(scripts, batch_sz, cache);
        if (effective_max_batches > 0 &&
            total_batches > static_cast<std::size_t>(effective_max_batches)) {
            total_batches = static_cast<std::size_t>(effective_max_batches);
        }

        std::cout << "Total corpus lines: " << total_corpus_lines
                  << " | Scripts: " << scripts.size()
                  << " | Cached entries: " << cache.Size()
                  << " | Unique uncached lines: " << unique_uncached_jp.size()
                  << " | Batches to run: " << total_batches << "\n";

        std::unique_ptr<GeminiClient> owned_client;
        ITranslationBackend* backend = backend_override;
        if (backend == nullptr && total_batches > 0U) {
            const std::string api_key = LoadGeminiApiKey(options.project_dir);
            if (api_key.empty()) {
                std::cerr << "Error: GEMINI_API_KEY not found in environment or ~/.gemini/.env\n";
                return kExitError;
            }
            owned_client = std::make_unique<GeminiClient>(
                api_key, kDefaultModel, options.project_dir);
            backend = owned_client.get();
        }

        std::size_t batches_executed = 0U;
        const bool has_batch_cap = (effective_max_batches > 0);
        const auto batch_cap = static_cast<std::size_t>(std::max(0, effective_max_batches));

        for (const ScriptBlock& script : scripts) {
            if (has_batch_cap && batches_executed >= batch_cap) {
                break;
            }
            std::size_t cursor = 0U;
            while (!has_batch_cap || batches_executed < batch_cap) {
                const auto bounds = SliceNextWindowInScript(script, cursor, batch_sz, cache);
                if (!bounds.has_value()) {
                    break;
                }

                // <previous_context> strictly within this .sob script.
                std::vector<std::string> prev_context;
                for (std::size_t p = bounds->win_start; p > 0U && prev_context.size() < kContextWindowLines; --p) {
                    const ScriptLine& cref = script.lines[p - 1U];
                    if (!cref.needs_translation) {
                        continue;
                    }
                    const std::string spk_tag = FormatSpeakerBracketTag(cref.speaker, glossary, cache);
                    if (const auto* cached_en = cache.Find(cref.jp_text); cached_en != nullptr) {
                        prev_context.push_back(FormatBilingualContextLine(
                            spk_tag, cref.clean_jp_text, *cached_en));
                    } else {
                        prev_context.push_back(spk_tag + " " + EscapePromptNewlines(cref.clean_jp_text));
                    }
                }
                std::reverse(prev_context.begin(), prev_context.end());

                // Contiguous window [win_start..win_end]: uncached target turns + inline
                // [READ-ONLY CONTEXT] turns for mid-window cached dialogue.
                std::vector<WindowTurn> window;
                std::vector<std::size_t> target_line_indices;
                std::vector<std::string> batch_jp_keys;
                window.reserve(bounds->win_end - bounds->win_start + 1U);
                target_line_indices.reserve(bounds->target_count);
                batch_jp_keys.reserve(bounds->target_count);

                for (std::size_t w = bounds->win_start; w <= bounds->win_end; ++w) {
                    const ScriptLine& lref = script.lines[w];
                    if (!lref.needs_translation) {
                        continue;
                    }
                    WindowTurn turn;
                    turn.speaker_tag = FormatSpeakerBracketTag(lref.speaker, glossary, cache);
                    turn.clean_jp = EscapePromptNewlines(lref.clean_jp_text);
                    turn.prompt_line = turn.speaker_tag + " " + turn.clean_jp;
                    if (const auto* cached_en = cache.Find(lref.jp_text); cached_en != nullptr) {
                        turn.is_target = false;
                        turn.resolved_en = *cached_en;
                    } else {
                        turn.is_target = true;
                        target_line_indices.push_back(w);
                        batch_jp_keys.push_back(lref.jp_text);
                    }
                    window.push_back(std::move(turn));
                }

                // <context_after> strictly within this .sob script.
                std::vector<std::string> ctx_after;
                for (std::size_t a = bounds->win_end + 1U;
                     a < script.lines.size() && ctx_after.size() < kContextAfterLines;
                     ++a) {
                    const ScriptLine& aref = script.lines[a];
                    if (!aref.needs_translation) {
                        continue;
                    }
                    ctx_after.push_back(
                        FormatPromptLine(aref.speaker, aref.clean_jp_text, glossary, cache));
                }

                std::map<int, std::string> results;
                try {
                    results = TranslateWindowTwoTrack(*backend, window, prev_context, ctx_after);
                } catch (const ZeroThoughtError& err) {
                    SaveCache(options.cache_file, cache);
                    std::cerr << "Error: Zero-thought circuit breaker tripped: " << err.what() << "\n";
                    return kExitError;
                } catch (const RateLimitError& err) {
                    if (batches_executed > 0U) {
                        SaveCache(options.cache_file, cache);
                    }
                    std::cerr << "Error: Rate limit retries exhausted: " << err.what() << "\n";
                    return kExitError;
                } catch (const ApiError& err) {
                    if (batches_executed > 0U) {
                        SaveCache(options.cache_file, cache);
                    }
                    std::cerr << "Error: API request failed: " << err.what() << "\n";
                    return kExitError;
                }

                std::size_t applied_in_batch = 0U;
                for (std::size_t idx = 0U; idx < target_line_indices.size(); ++idx) {
                    const ScriptLine& ref = script.lines[target_line_indices[idx]];
                    if (ApplyLineResult(
                            ref.jp_text, results, static_cast<int>(idx + 1U), cache)) {
                        ++applied_in_batch;
                    }
                }

                ++batches_executed;
                const std::size_t display_total = std::max(total_batches, batches_executed);
                SaveCache(options.cache_file, cache);
                WriteLastBatchLog(options.last_batch_log_file,
                                  static_cast<int>(batches_executed),
                                  static_cast<int>(display_total),
                                  batch_jp_keys,
                                  cache);

                std::cout << "[" << script.script_name << " | Batch " << batches_executed
                          << "/" << display_total << "] Applied " << applied_in_batch
                          << "/" << target_line_indices.size()
                          << " lines | Cache total: " << cache.Size() << "\n";

                cursor = bounds->win_end + 1U;
            }
        }

        if (batches_executed == 0U) {
            SaveCache(options.cache_file, cache);
        }
        // Write translated_text.json once after batch loop completion to avoid O(B*N) I/O amplification.
        WriteTranslatedTextFile(options.translated_file, extracted_val, cache, glossary);

        if (!options.tsv_file.empty()) {
            const int tsv_rc = build_tsv::RunBuild(
                options.translated_file, options.cache_file, options.tsv_file);
            if (tsv_rc != 0) {
                return tsv_rc;
            }
        }

        return kExitOk;
    }
};

TranslateCore::TranslateCore()
    : impl_(std::make_unique<Impl>(nullptr)) {}

TranslateCore::TranslateCore(ITranslationBackend* backend_override)
    : impl_(std::make_unique<Impl>(backend_override)) {}

TranslateCore::TranslateCore(TranslateCore&& other) noexcept = default;
TranslateCore& TranslateCore::operator=(TranslateCore&& other) noexcept = default;
TranslateCore::~TranslateCore() = default;

int TranslateCore::Run(const TranslateOptions& options) {
    if (!impl_) {
        throw std::logic_error("TranslateCore is moved-from");
    }
    return impl_->Run(options);
}

int TranslateAll(const TranslateOptions& options,
                 ITranslationBackend* backend_override) {
    TranslateCore core(backend_override);
    return core.Run(options);
}

}  // namespace oretsuba::translate
