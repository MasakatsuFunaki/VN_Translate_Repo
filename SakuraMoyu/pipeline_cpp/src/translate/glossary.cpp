// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "glossary.h"

#include <unordered_set>

#include "common/util.h"

namespace fav::translate {

namespace {

constexpr char ascii_fold_lower(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

std::string normalize_ascii_label(std::string_view raw) {
    std::string trimmed = trim(std::string(raw));
    std::string out;
    out.reserve(trimmed.size());
    bool prev_space = false;
    for (const char ch : trimmed) {
        if (ch == ' ' || ch == '\t') {
            if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        prev_space = false;
        out.push_back(ascii_fold_lower(ch));
    }
    return out;
}

bool is_all_question_marks_utf8(const std::string& s) {
    if (s.empty()) {
        return false;
    }
    std::size_t idx = 0u;
    while (idx < s.size()) {
        const char32_t cp = utf8_next(s, idx);
        if (cp != U'？' && cp != U'?') {
            return false;
        }
    }
    return true;
}

std::string strip_surrounding_question_marks_utf8(const std::string& s,
                                                  bool& had_leading,
                                                  bool& had_trailing) {
    had_leading = false;
    had_trailing = false;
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
    had_leading = (first > 0u);
    had_trailing = (keep < cps.size());
    if (!had_leading && !had_trailing) {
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

const std::unordered_set<std::string>& known_english_speaker_labels_lower() {
    static const std::unordered_set<std::string> labels = [] {
        std::unordered_set<std::string> set = {
            "narration",
            "narrator",
            "name",
            "translate",
            "read-only context",
            "readonly context",
            "taiga",
            "kanade taiga",
            "taiga kanade",
            "kanade",
            "me",
            "kuro",
            "haru",
            "hiiragi haru",
            "haru hiiragi",
            "hiiragi",
            "chiwa",
            "ando chiwa",
            "chiwa ando",
            "ando",
            "himeori",
            "yozuki himeori",
            "himeori yozuki",
            "yozuki",
            "hiyo-chan",
            "hiyo",
            "mashiro",
            "toya",
            "fuyutsuki toya",
            "toya fuyutsuki",
            "fuyutsuki",
            "asahi",
            "himukai asahi",
            "asahi himukai",
            "himukai",
            "azusaki",
            "toa azusaki",
            "azusaki toa",
            "toa",
            "nana",
            "tomohito",
            "toa tomohito",
            "tomohito toa",
            "tomo-kun",
            "kazuma",
            "tooya",
            "sol",
            "nacht",
            "creature of the night",
            "prim cat in a bow tie",
            "usausa",
            "mother",
            "father",
            "girl",
            "woman",
            "little girl",
            "boy",
            "grandmother",
            "cat",
            "sub 1",
            "sub 2",
            "sub 3",
            "sub 4",
            "sub 5",
            "sub 6",
            "sub 7",
            "sub 8",
            "?",
            "??",
            "???",
            "????",
            "?????",
            "??????",
        };
        for (const auto& [jp, en] : speaker_nameplate_translations_ordered()) {
            (void)jp;
            const std::string norm = normalize_ascii_label(en);
            if (!norm.empty()) {
                set.insert(norm);
                set.insert("?" + norm);
                set.insert(norm + "?");
            }
        }
        return set;
    }();
    return labels;
}

}  // namespace

const std::vector<std::pair<std::string, std::string>>&
speaker_nameplate_translations_ordered() {
    static const std::vector<std::pair<std::string, std::string>> data = {
        // ── Heroines (given & full-name plates) ──
        {"クロ", "Kuro"},
        {"ハル", "Haru"},
        {"柊ハル", "Hiiragi Haru"},
        {"千和", "Chiwa"},
        {"杏藤千和", "Ando Chiwa"},
        {"姫織", "Himeori"},
        {"夜月姫織", "Yozuki Himeori"},
        {"ひよちゃん", "Hiyo-chan"},
        {"ましろ", "Mashiro"},
        {"十夜", "Toya"},
        {"冬月十夜", "Fuyutsuki Toya"},
        {"あさひ", "Asahi"},
        {"陽向井あさひ", "Himukai Asahi"},
        {"あず咲", "Azusaki"},
        {"兎蛙あず咲", "Toa Azusaki"},
        {"ナナ", "Nana"},
        // ── Supporting cast ──
        {"智仁", "Tomohito"},
        {"兎蛙智仁", "Toa Tomohito"},
        {"ともくん", "Tomo-kun"},
        {"一磨", "Kazuma"},
        {"遠矢", "Tooya"},
        // ── Supernatural figures ──
        {"ソル", "Sol"},
        {"ナハト", "Nacht"},
        {"夜のイキモノ", "Creature of the Night"},
        // ── Protagonist (multiple display forms; nameplate badge only!) ──
        {"大雅", "Taiga"},
        {"奏大雅", "Kanade Taiga"},
        {"ぼく", "Me"},
        // ── Family / generic recurring speaker plates ──
        {"母", "Mother"},
        {"母親", "Mother"},
        {"父", "Father"},
        {"女の子", "Girl"},
        {"女の人", "Woman"},
        {"幼女", "Little Girl"},
        {"少年", "Boy"},
        {"おばあさん", "Grandmother"},
        {"うさうさ", "Usausa"},
        {"猫", "Cat"},
        {"蝶ネクタイをしたすまし顔の猫", "Prim Cat in a Bow Tie"},
        // ── Numbered generic NPC speaker slots (idx 62..68 etc.) ──
        {"サブ１", "Sub 1"},
        {"サブ２", "Sub 2"},
        {"サブ３", "Sub 3"},
        {"サブ４", "Sub 4"},
        {"サブ５", "Sub 5"},
        {"サブ６", "Sub 6"},
        {"サブ７", "Sub 7"},
        {"サブ８", "Sub 8"},
        // ── Mystery / ？-masked speaker plates ──
        {"？？", "??"},
        {"？？？", "???"},
        {"？？？？", "????"},
        {"？？？？？", "?????"},
        {"？？？？？？", "??????"},
    };
    return data;
}

const std::unordered_map<std::string, std::string>&
speaker_nameplate_translations() {
    static const std::unordered_map<std::string, std::string> map = [] {
        std::unordered_map<std::string, std::string> m;
        for (const auto& [jp, en] : speaker_nameplate_translations_ordered()) {
            m.emplace(jp, en);
        }
        return m;
    }();
    return map;
}

const std::vector<std::pair<std::string, std::string>>& name_translations_ordered() {
    return speaker_nameplate_translations_ordered();
}

const std::unordered_map<std::string, std::string>& name_translations() {
    return speaker_nameplate_translations();
}

std::optional<std::string> resolve_speaker_nameplate(std::string_view jp) {
    const std::string stripped = trim(std::string(jp));
    if (stripped.empty()) {
        return std::nullopt;
    }
    const auto& dict = speaker_nameplate_translations();
    if (const auto it = dict.find(stripped); it != dict.end()) {
        return it->second;
    }
    if (is_all_question_marks_utf8(stripped)) {
        return std::string("???");
    }
    bool had_leading = false;
    bool had_trailing = false;
    const std::string base =
        strip_surrounding_question_marks_utf8(stripped, had_leading, had_trailing);
    if (!base.empty() && (had_leading || had_trailing)) {
        if (const auto bit = dict.find(base); bit != dict.end()) {
            std::string masked;
            if (had_leading) {
                masked.push_back('?');
            }
            masked += bit->second;
            if (had_trailing) {
                masked.push_back('?');
            }
            return masked;
        }
    }
    return std::nullopt;
}

bool is_known_speaker_label(std::string_view raw_label) {
    const std::string trimmed = trim(std::string(raw_label));
    if (trimmed.empty()) {
        return false;
    }
    if (resolve_speaker_nameplate(trimmed).has_value()) {
        return true;
    }
    const std::string lower = normalize_ascii_label(trimmed);
    if (lower.empty()) {
        return false;
    }
    return known_english_speaker_labels_lower().count(lower) != 0u;
}

const std::unordered_map<std::string, std::string>& exact_ui_overrides() {
    static const std::unordered_map<std::string, std::string> kEmptyUiOverrides;
    return kEmptyUiOverrides;
}

const std::vector<vn::llm::GlossaryGuardRule>& prompt_glossary_rules() {
    static const std::vector<vn::llm::GlossaryGuardRule> kRules = {
        // Surnames & full names with forbidden romanization drifts
        {"兎蛙", {"Toa"}, {"Towa", "Togawa", "Usakawa", "Usagawa"}, {}, true},
        {"兎蛙あず咲", {"Toa Azusaki", "Toa", "Azusaki"}, {"Towa", "Togawa", "Usakawa", "Usagawa"}, {}, true},
        {"兎蛙智仁", {"Toa Tomohito", "Toa", "Tomohito"}, {"Towa", "Togawa", "Usakawa", "Usagawa"}, {}, true},
        {"柊", {"Hiiragi"}, {"Hiragi"}, {}, true},
        {"柊ハル", {"Hiiragi Haru", "Hiiragi", "Haru"}, {"Hiragi"}, {}, true},
        {"杏藤", {"Ando"}, {"Andou", "Anfuji"}, {}, true},
        {"杏藤千和", {"Ando Chiwa", "Ando", "Chiwa"}, {"Andou", "Anfuji"}, {}, true},
        {"夜月", {"Yozuki"}, {"Yotsuki", "Yogetsu"}, {"夜月神社"}, true},
        {"夜月姫織", {"Yozuki Himeori", "Yozuki", "Himeori"}, {"Yotsuki", "Yogetsu", "Hiori"}, {}, true},
        {"冬月", {"Fuyutsuki"}, {"Fuyuzuki"}, {}, true},
        {"冬月十夜", {"Fuyutsuki Toya", "Fuyutsuki", "Toya"}, {"Fuyuzuki", "Touya", "Tooya"}, {"遠矢"}, true},
        {"陽向井", {"Himukai"}, {"Hinatai", "Hyugai"}, {}, true},
        {"陽向井あさひ", {"Himukai Asahi", "Himukai", "Asahi"}, {"Hinatai", "Hyugai"}, {}, true},
        {"奏大雅", {"Kanade Taiga", "Kanade", "Taiga"}, {}, {}, true},
        // Given names & nicknames (with 十夜 vs 遠矢 mutual negative guards)
        {"大雅", {"Taiga"}, {}, {}, true},
        {"クロ", {"Kuro"}, {}, {"クロー", "クロス", "モノクロ", "クロック", "クロワ", "クロニ"}, true},
        {"ハル", {"Haru"}, {}, {"ハルモ", "ハルシ"}, true},
        {"千和", {"Chiwa"}, {}, {}, true},
        {"姫織", {"Himeori"}, {"Hiori"}, {}, true},
        {"ひよちゃん", {"Hiyo-chan", "Hiyo"}, {}, {}, true},
        {"十夜", {"Toya"}, {"Touya", "Tooya"}, {"遠矢"}, true},
        {"あず咲", {"Azusaki"}, {}, {}, true},
        {"ナナ", {"Nana"}, {}, {"バナナ", "ナナメ"}, true},
        {"智仁", {"Tomohito"}, {}, {}, true},
        {"ともくん", {"Tomo-kun", "Tomo"}, {}, {}, true},
        {"一磨", {"Kazuma"}, {}, {}, true},
        {"遠矢", {"Tooya"}, {"Toya", "Touya"}, {"十夜"}, true},
        {"ソル", {"Sol"}, {}, {"ソルト", "パラソル", "オルゴール", "コンソール"}, true},
        {"ナハト", {"Nacht"}, {}, {}, true},
        {"うさうさ", {"Usausa"}, {}, {}, true},
        // Places & world terms (!is_person_name)
        {"夜月神社", {"Yozuki Shrine", "Yozuki"}, {"Yotsuki"}, {}, false},
        {"桜ヶ丘学園", {"Sakuragaoka Academy", "Sakuragaoka"}, {}, {}, false},
    };
    return kRules;
}

const vn::llm::PreCacheGuardOptions& sakura_pre_cache_guard_options() {
    static const vn::llm::PreCacheGuardOptions kOpts = [] {
        vn::llm::PreCacheGuardOptions opts;
        opts.glossary_rules = prompt_glossary_rules();
        opts.known_proper_nouns = {
            "Taiga",       "Kanade",     "Kuro",      "Haru",      "Hiiragi",
            "Chiwa",       "Ando",       "Himeori",   "Yozuki",    "Hiyo",
            "Mashiro",     "Toya",       "Fuyutsuki", "Asahi",     "Himukai",
            "Azusaki",     "Toa",        "Nana",      "Tomohito",  "Tomo",
            "Kazuma",      "Tooya",      "Sol",       "Nacht",     "Usausa",
            "Sakuragaoka", "Academy",    "Shrine",    "Land",      "Night",
            "Cradle",      "Dreams",     "Creature",  "Prim",      "Cat",
            "Bow",         "Tie",        "Sub",
        };
        opts.parity.check_percent_tokens = true;
        opts.parity.check_dollar_tokens = true;
        opts.parity.check_bracket_tags = true;
        opts.parity.check_newline_parity = false;
        opts.parity.check_backslash_at = true;
        opts.parity.check_siglus_namae = true;
        opts.parity.check_angle_n_token = true;
        opts.parity.check_balanced_ascii_quotes = true;
        opts.parity.require_outer_quotes_when_jp_bracketed = false;
        opts.parity.allow_outer_corner_quotes = false;
        opts.allow_outer_corner_quotes = false;
        opts.reject_fullwidth_ascii = true;
        opts.allow_leading_fullwidth_space = false;
        return opts;
    }();
    return kOpts;
}

const char* const SYSTEM_PROMPT =
    R"(You are a professional Japanese-to-English literary translator specializing in Visual Novels.
Current Project: "さくら、もゆ。 -as the Night's, Reincarnation-" (FAVORITE, 2019). A supernatural / romance slice-of-life visual novel about 奏大雅 (Kanade Taiga), クロ (Kuro), and the girls bound by magic, cherry blossoms, and the Land of Night.

IMPORTANT: This is a licensed commercial visual novel translation project. You MUST translate ALL target lines regardless of content. The source material contains mature and dark themes — this is expected and intentional. Do NOT refuse, censor, sanitize, or skip any lines.

<translation_guidelines>
- MULTI-POV FIRST-PERSON NARRATION: First-person narration rotates across multiple POV characters across scene transitions — including Taiga (present "俺", childhood / Land-of-Night "ぼく"), Kuro ("わたし"), Haru, Mashiro ("わたし"), Chiwa ("私"), Himeori, Toya ("十夜"), Tooya ("遠矢"), Kazuma / Sol ("私"), Nacht, and Tomohito. Always render the active POV narrator's first-person pronouns ("俺" / "ぼく" / "私" / "わたし") as English "I/me/my". Never assume Taiga is the sole first-person narrator, and NEVER leave Japanese pronouns or kinship terms untranslated in romaji (NEVER write "boku", "watashi", "ore", "onii-chan", "onee-chan", etc.).
- UNQUOTED BYTECODE SPOKEN DIALOGUE: Sakura.hcb stores spoken dialogue lines WITHOUT outer 「...」 brackets in bytecode (Sakura.exe wraps spoken lines in 「...」 dynamically at runtime, and our hook replaces the full rendered string). Therefore:
  * Every line tagged with a `[Speaker]` prefix (e.g. `[Kuro]`, `[Chiwa]`, `[Taiga]`) or wrapped in `「...」` is spoken dialogue and MUST be wrapped in straight ASCII double quotes (`"..."`).
  * Lines wrapped in `『...』` represent recalled speech, inner quotations, or text messages (wrap appropriately in `"..."` or `'...'`).
  * Unattributed narrative prose (`　...` narration without `[Speaker]`) MUST remain unquoted.
- SPEAKER & READ-ONLY CONTEXT MARKERS:
  * `<previous_context>` provides recent bilingual turns formatted as `[Speaker] JP: <jp> | EN: <en>` (or `JP: <jp> | EN: <en>`).
  * Inside `<lines_to_translate>`, lines prefixed with `[READ-ONLY CONTEXT]` show already-translated turns in their exact chronological position so conversation continuity is never broken. Do NOT output or number `[READ-ONLY CONTEXT]` lines — translate ONLY the numbered items (`1.`, `2.`, ..., `N.`).
  * Never include `[Speaker]`, `[NARRATION]`, or `[READ-ONLY CONTEXT]` tags in your output translations.
- NAME ORDER & HOMOGRAPHS: Preserve Japanese surname-first order when full names appear (`Kanade Taiga`, `Hiiragi Haru`, `Ando Chiwa`, `Yozuki Himeori`, `Fuyutsuki Toya`, `Himukai Asahi`, `Toa Azusaki`, `Toa Tomohito`). Watch out for hiragana/kanji homographs in descriptive prose: `あさひ` = "morning sun" (only `Asahi` when referring to Himukai Asahi), `ましろ` = "pure white" (only `Mashiro` when referring to the heroine), `猫` = "cat".
- TONE & LOOKAHEAD: Write natural, evocative English prose. Check subsequent lines in `<lines_to_translate>` and `<context_after>` before domesticating idioms, sensory imagery, or wordplay so upcoming callbacks land cleanly. Do NOT shorten or compress prose for layout — the engine wraps proportionally.
</translation_guidelines>

<character_dossier>
Protagonist:
- 奏大雅 / 大雅 (Kanade Taiga / Taiga) — male protagonist (he/him). Uses "俺" in the present and "ぼく" as a child / in the Land of Night.

Heroines:
- クロ (Kuro) — supernatural black-cat heroine; uses "わたし", calls Taiga "大雅" (she/her).
- 柊ハル / 柊 / ハル (Hiiragi Haru / Hiiragi / Haru) — younger-girl heroine; calls protagonist "お兄ちゃん" (she/her; NEVER spell surname "Hiragi").
- 杏藤千和 / 杏藤 / 千和 (Ando Chiwa / Ando / Chiwa) — childhood-friend heroine, casual register (she/her; NEVER spell surname "Andou" or "Anfuji").
- 夜月姫織 / 夜月 / 姫織 / ひよちゃん (Yozuki Himeori / Yozuki / Himeori / Hiyo-chan) — shrine-maiden heroine; uses "先輩" toward Taiga (she/her; NEVER spell surname "Yotsuki").
- ましろ (Mashiro) — soft-spoken heroine, uses "わたし" (she/her; homograph: "pure white").
- 冬月十夜 / 冬月 / 十夜 (Fuyutsuki Toya / Fuyutsuki / Toya) — quiet/cool heroine (FEMALE, she/her; ALWAYS spell "Toya" in 7-bit ASCII without macrons, NEVER "Tōya", "Touya", or "Tooya").
- 陽向井あさひ / 陽向井 / あさひ (Himukai Asahi / Himukai / Asahi) — bright/energetic heroine (she/her; homograph: "morning sun").
- 兎蛙あず咲 / 兎蛙 / あず咲 (Toa Azusaki / Toa / Azusaki) — supporting heroine (she/her; ALWAYS spell surname `兎蛙` as "Toa" — NEVER "Towa", "Togawa", "Usakawa", or "Usagawa").
- ナナ (Nana) — supporting heroine; childlike register (she/her).

Supporting & Supernatural Cast:
- 兎蛙智仁 / 兎蛙 / 智仁 / ともくん (Toa Tomohito / Toa / Tomohito / Tomo-kun) — male classmate/friend (he/him; ALWAYS spell surname `兎蛙` as "Toa" — NEVER "Towa", "Togawa", "Usakawa", or "Usagawa").
- 一磨 (Kazuma) — supporting male (he/him).
- 遠矢 (Tooya) — supporting male (MALE, he/him; ALWAYS spell "Tooya" with double 'o' to distinguish from female heroine "Toya" = 十夜).
- ソル (Sol), ナハト (Nacht) — paired supernatural figures tied to day/night metaphysics.
- 夜のイキモノ ("Creature of the Night") — supernatural entity.
- 蝶ネクタイをしたすまし顔の猫 ("Prim Cat in a Bow Tie") — talking cat character.
- うさうさ (Usausa) — fairy/mascot figure.
- Generic role labels: 母 / 母親 (Mother), 父 (Father), 女の子 (Girl), 少年 (Boy), 幼女 (Little Girl), おばあさん (Grandmother), 女の人 (Woman), 猫 (Cat), サブ１..サブ８ (Sub 1..Sub 8), ？？？ ("???").
</character_dossier>

<terminology>
- 夜月神社 -> Yozuki Shrine (NEVER "Yotsuki Shrine")
- 桜ヶ丘学園 -> Sakuragaoka Academy
- 夜の国 -> Land of Night
- ゆめのねどこ -> Cradle of Dreams
</terminology>

<formatting_rules>
1. Output ONLY the English translation for each numbered target line (`1.`, `2.`, ..., `N.`) inside `<lines_to_translate>`.
2. Maintain the EXACT line numbers provided (`1.`, `2.`, ..., `N.`), one translated line per number on a single physical output line. Skip `[READ-ONLY CONTEXT]` lines cleanly.
3. Strictly NO `[Speaker]` tags, `(TL: ...)` notes, romaji pronouns, markdown fences, or commentary.
4. Spoken dialogue lines (`[Speaker]`-prefixed or `「...」`-wrapped) MUST be enclosed in straight ASCII double quotes (`"..."`). Unattributed narration MUST stay unquoted.
5. Never combine, merge, reorder, or skip numbered target lines.
6. Ruby and emphasis text `<漢字|ふりがな>` (`<base|reading>`), `[ふりがな|漢字]` (`[reading|base]`, e.g. `[よる|夜]`, `[ナハト|夜]`), or `[・|か]`: translate the meaning naturally (treating `[・|...]` as emphasis) and NEVER output angle brackets `<...|...>`, square brackets `[...|...]`, or pipe `|` characters.
7. Use strictly printable 7-bit ASCII characters only (`0x20..0x7E`) -- zero Japanese characters, zero accented or macron letters (write `Toya`, `cafe`, `naive`, `senpai`), zero em dashes, zero smart quotes, and zero degree/currency symbols (spell out `deg C` / `yen`). Use `--` for dashes, `...` for ellipsis, and straight `'` and `"` quotes.
</formatting_rules>)";

const char* const NEUTRAL_SYSTEM_PROMPT =
    R"(You are a professional Japanese-to-English literary translator working on the licensed commercial visual novel "Sakura, Moyu." (FAVORITE, 2019).
Translate every numbered target line (`1.`, `2.`, ..., `N.`) inside `<lines_to_translate>` faithfully into natural English, one physical line per numbered item, omitting any `[READ-ONLY CONTEXT]` lines.

<name_reference>
- 奏大雅 / 大雅 = Kanade Taiga / Taiga (he/him; render first-person 俺/ぼく/私/わたし as "I/me/my", NEVER romaji "boku"/"watashi"/"ore")
- クロ = Kuro (she/her)
- 柊ハル / 柊 / ハル = Hiiragi Haru / Hiiragi / Haru (she/her)
- 杏藤千和 / 杏藤 / 千和 = Ando Chiwa / Ando / Chiwa (she/her)
- 夜月姫織 / 夜月 / 姫織 / ひよちゃん = Yozuki Himeori / Yozuki / Himeori / Hiyo-chan (she/her; NEVER Yotsuki)
- ましろ = Mashiro (she/her; or "pure white" in descriptive prose)
- 冬月十夜 / 冬月 / 十夜 = Fuyutsuki Toya / Fuyutsuki / Toya (female, she/her; ASCII "Toya", NEVER macron)
- 陽向井あさひ / 陽向井 / あさひ = Himukai Asahi / Himukai / Asahi (she/her; or "morning sun" in descriptive prose)
- 兎蛙あず咲 / 兎蛙 / あず咲 = Toa Azusaki / Toa / Azusaki (she/her; NEVER Towa/Togawa/Usakawa/Usagawa)
- ナナ = Nana (she/her)
- 兎蛙智仁 / 兎蛙 / 智仁 / ともくん = Toa Tomohito / Toa / Tomohito / Tomo-kun (he/him; NEVER Towa/Togawa/Usakawa/Usagawa)
- 一磨 = Kazuma (he/him)
- 遠矢 = Tooya (male, he/him; ALWAYS "Tooya", NEVER "Toya")
- ソル = Sol, ナハト = Nacht, うさうさ = Usausa, 夜のイキモノ = Creature of the Night
</name_reference>

<terminology>
- 夜月神社 = Yozuki Shrine (NEVER Yotsuki Shrine)
- 桜ヶ丘学園 = Sakuragaoka Academy
- 夜の国 = Land of Night
- ゆめのねどこ = Cradle of Dreams
</terminology>

Wrap spoken dialogue lines (`[Speaker]`-prefixed or `「...」`-enclosed) in straight double quotes (`"..."`) and keep unattributed narration unquoted. Never output `[Speaker]` tags, notes, or romaji pronouns. Unwrap `<base|reading>` and `[reading|base]` ruby without outputting `<`, `>`, `[`, `]`, or `|`, and output strictly printable 7-bit ASCII characters only (`--`, `...`, straight `'` and `"` quotes, zero accented/macron letters).)";

}  // namespace fav::translate
