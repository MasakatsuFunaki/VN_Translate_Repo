// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

// FAVORITE 3-table cast glossary + Gemini system prompts.
//
// Game: さくら、もゆ。 -as the Night's, Reincarnation- (FAVORITE / FVP, 2019).
//
// Reference data is strictly partitioned into three disjoint tables:
//   1. PromptGlossary: SYSTEM_PROMPT (<character_dossier> + <terminology>),
//      NEUTRAL_SYSTEM_PROMPT (retaining SFW <name_reference> + <terminology>),
//      and structured proper-noun anti-drift rules -- prompt/guard-only, NEVER
//      seeded into the dialogue translation cache.
//   2. SpeakerNameplateTable (`speaker_nameplate_translations*`): used ONLY for
//      FVP speaker-badge / 0x10->0x0E registry resolution (mapping badge "ぼく"
//      -> "Me", NEVER "boku", and registering "サブ１..サブ８" + ？-masked plates).
//   3. ExactUiOverrides (`exact_ui_overrides`): deterministic non-colliding
//      system UI strings only (never pronouns, bare names, common nouns, or
//      bare punctuation).
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "vn/llm/llm_types.h"
#include "vn/llm/text_guard.h"

namespace fav::translate {

// Table 2: Insertion-ordered speaker-nameplate (JP, EN) pairs for FVP's
// TextBuff 8 speaker badge and bytecode subroutine attribution.
const std::vector<std::pair<std::string, std::string>>&
speaker_nameplate_translations_ordered();

// JP -> EN lookup map over `speaker_nameplate_translations_ordered()`.
const std::unordered_map<std::string, std::string>&
speaker_nameplate_translations();

// Backward-compatible aliases forwarding to `speaker_nameplate_translations*()`.
const std::vector<std::pair<std::string, std::string>>& name_translations_ordered();
const std::unordered_map<std::string, std::string>& name_translations();

// Resolve a trimmed Japanese speaker nameplate (including pure `？`/`?` masks
// and leading `？<CastName>` or trailing `<CastName>？` masked plates) to its
// English badge text, or `nullopt` if `jp` is not a recognized speaker nameplate.
std::optional<std::string> resolve_speaker_nameplate(std::string_view jp);

// True iff `raw_label` is a removable echoed speaker/role marker (`NARRATION`,
// `NAME`, `READ-ONLY CONTEXT`, `TRANSLATE`, or a known JP/EN cast or role name
// from the SakuraMoyu roster) rather than genuine bracketed prose (`[April 15]`,
// `[Chapter 1]`, `[Phone]`).
bool is_known_speaker_label(std::string_view raw_label);

// Table 3: Deterministic system UI overrides safe from prose collisions.
const std::unordered_map<std::string, std::string>& exact_ui_overrides();

// Table 1 (Guard View): Cast surname/given-name/nickname and place anti-drift
// rules consumed by `vn::llm::check_pre_cache_line`.
const std::vector<vn::llm::GlossaryGuardRule>& prompt_glossary_rules();

// Preconfigured `vn::llm::PreCacheGuardOptions` for SakuraMoyu (Guards 1-4).
const vn::llm::PreCacheGuardOptions& sakura_pre_cache_guard_options();

extern const char* const SYSTEM_PROMPT;
extern const char* const NEUTRAL_SYSTEM_PROMPT;

// ── Model ──
inline const std::string MODEL{vn::llm::kDefaultModel};

constexpr int CONTEXT_WINDOW = 40;  // previous [Speaker] JP | EN turns for continuity
constexpr int CONTEXT_AFTER = 20;   // upcoming JP lines for lookahead

}  // namespace fav::translate
