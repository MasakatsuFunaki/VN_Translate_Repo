// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki

#include "translate/gemini_client.h"

#include "common/util.h"
#include "vn/llm/batch_text_codec.h"
#include "vn/llm/gemini_wire_codec.h"
#include "vn/llm/llm_client.h"
#include "vn/llm/llm_types.h"
#include "vn/llm/zero_thought_guard.h"

#include <boost/regex.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oretsuba::translate {

namespace {

namespace bj = boost::json;
namespace fs = std::filesystem;

constexpr std::size_t kBinarySplitDivisor = 2U;
constexpr int kNoActiveLineNumber = -1;
constexpr std::uint8_t kUtf8AsciiLimit = 0x80U;

constexpr std::string_view kFullwidthLeftBracketUtf8 = "\xEF\xBC\xBB";
constexpr std::string_view kReadOnlyContextMarker = "   [READ-ONLY CONTEXT] ";
constexpr std::string_view kNoNonThoughtTextFragment = "no non-thought text output";

std::string ReadKeyFromSettingsJson(const fs::path& settings_path) {
    std::error_code ec;
    if (!fs::is_regular_file(settings_path, ec)) {
        return {};
    }
    try {
        const bj::value val = JsonParseFile(settings_path.u8string());
        if (!val.is_object()) {
            return {};
        }
        const auto& obj = val.as_object();
        if (const auto* direct = obj.if_contains("GEMINI_API_KEY");
            direct != nullptr && direct->is_string()) {
            const std::string key = TrimUnicode(std::string(direct->as_string()));
            if (!key.empty()) {
                return key;
            }
        }
        if (const auto* env_val = obj.if_contains("env");
            env_val != nullptr && env_val->is_object()) {
            const auto& env_obj = env_val->as_object();
            if (const auto* nested = env_obj.if_contains("GEMINI_API_KEY");
                nested != nullptr && nested->is_string()) {
                const std::string key = TrimUnicode(std::string(nested->as_string()));
                if (!key.empty()) {
                    return key;
                }
            }
        }
    } catch (...) {
        return {};
    }
    return {};
}

bool IsKnownEnglishSpeakerLabel(std::string_view label) {
    if (label == "NARRATION") {
        return true;
    }
    static const std::set<std::string> kKnownLabels = [] {
        Glossary defaults;
        std::set<std::string> out;
        for (const auto& [jp, en] : defaults.OrderedSpeakerTranslations()) {
            (void)jp;
            out.insert(en);
        }
        return out;
    }();
    return kKnownLabels.find(std::string(label)) != kKnownLabels.end();
}

std::string ExtractSystemInstructionText(const bj::object& in_obj) {
    const auto* sys = in_obj.if_contains("system");
    if (sys == nullptr) {
        return {};
    }
    if (sys->is_string()) {
        return std::string(sys->get_string());
    }
    if (!sys->is_array()) {
        return {};
    }
    std::string sys_text;
    for (const auto& item : sys->get_array()) {
        if (!item.is_object()) {
            continue;
        }
        const auto* txt = item.get_object().if_contains("text");
        if (txt == nullptr || !txt->is_string()) {
            continue;
        }
        if (!sys_text.empty()) {
            sys_text += '\n';
        }
        sys_text += std::string(txt->get_string());
    }
    return sys_text;
}

std::string ExtractUserPromptText(const bj::object& in_obj) {
    const auto* msgs = in_obj.if_contains("messages");
    if (msgs == nullptr || !msgs->is_array()) {
        return {};
    }
    std::string user_text;
    for (const auto& mv : msgs->get_array()) {
        if (!mv.is_object()) {
            continue;
        }
        const auto& mobj = mv.get_object();
        const auto* content_v = mobj.if_contains("content");
        if (content_v == nullptr) {
            continue;
        }
        if (content_v->is_string()) {
            if (!user_text.empty()) {
                user_text += '\n';
            }
            user_text += std::string(content_v->get_string());
            continue;
        }
        if (!content_v->is_array()) {
            continue;
        }
        for (const auto& bv : content_v->get_array()) {
            if (!bv.is_object()) {
                continue;
            }
            const auto* txt = bv.get_object().if_contains("text");
            if (txt == nullptr || !txt->is_string()) {
                continue;
            }
            if (!user_text.empty()) {
                user_text += '\n';
            }
            user_text += std::string(txt->get_string());
        }
    }
    return user_text;
}

vn::llm::LlmRequest BuildLlmRequestFromJson(
    const bj::value& body,
    std::string_view fallback_model = vn::llm::kDefaultModel) {
    const bj::object empty_obj;
    const bj::object& in_obj = body.is_object() ? body.get_object() : empty_obj;

    vn::llm::LlmRequest req;
    req.model = std::string(fallback_model);
    if (const auto* mdl = in_obj.if_contains("model");
        mdl != nullptr && mdl->is_string() && !mdl->get_string().empty()) {
        req.model = std::string(mdl->get_string());
    }
    vn::llm::ensure_supported_model(req.model);

    req.system_prompt = ExtractSystemInstructionText(in_obj);
    req.user_prompt = ExtractUserPromptText(in_obj);

    req.max_output_tokens = vn::llm::kMaxOutputTokensCeiling;
    if (const auto* mt = in_obj.if_contains("max_tokens"); mt != nullptr) {
        std::int64_t requested = 0;
        if (mt->is_int64()) {
            requested = mt->get_int64();
        }
        if (mt->is_uint64()) {
            const std::uint64_t raw_u64 = mt->get_uint64();
            requested = raw_u64 > static_cast<std::uint64_t>(vn::llm::kMaxOutputTokensCeiling)
                            ? vn::llm::kMaxOutputTokensCeiling
                            : static_cast<std::int64_t>(raw_u64);
        }
        if (requested > 0) {
            req.max_output_tokens = requested;
        }
    }

    req.thinking_level = std::string(vn::llm::kDefaultThinkingLevel);
    if (const auto* tl = in_obj.if_contains("thinking_level");
        tl != nullptr && tl->is_string() && !tl->get_string().empty()) {
        req.thinking_level = std::string(tl->get_string());
    }
    req.enforce_min_output_floor = true;
    req.safety_block_none = true;
    return req;
}

std::string DetermineStopReason(const vn::llm::LlmResponse& resp) {
    if (resp.content_blocked) {
        return "refusal";
    }
    if (resp.finish_reason == "MAX_TOKENS") {
        return "max_tokens";
    }
    if (resp.finish_reason.empty() || resp.finish_reason == "STOP") {
        return "end_turn";
    }
    return resp.finish_reason;
}

bj::object ConvertLlmResponseToJson(const vn::llm::LlmResponse& llm_resp,
                                    GeminiUsage* usage_out) {
    GeminiUsage usage;
    usage.input_tokens = llm_resp.usage.prompt_tokens;
    usage.candidates_tokens = llm_resp.usage.candidate_tokens;
    usage.thoughts_tokens = llm_resp.usage.thought_tokens;
    usage.output_tokens = llm_resp.usage.total_output_tokens();
    usage.cache_read_input_tokens = llm_resp.usage.cached_tokens;
    usage.total_tokens = usage.input_tokens + usage.output_tokens;

    if (usage_out != nullptr) {
        *usage_out = usage;
    }

    bj::object out;
    out["content"] = bj::array{
        bj::object{{"type", "text"}, {"text", llm_resp.text}},
    };
    out["stop_reason"] = DetermineStopReason(llm_resp);
    out["usage"] = bj::object{
        {"input_tokens", usage.input_tokens},
        {"candidates_tokens", usage.candidates_tokens},
        {"thoughts_tokens", usage.thoughts_tokens},
        {"thoughtsTokenCount", usage.thoughts_tokens},
        {"output_tokens", usage.output_tokens},
        {"total_tokens", usage.total_tokens},
        {"cache_read_input_tokens", usage.cache_read_input_tokens},
        {"cache_creation_input_tokens", 0},
    };
    out["usageMetadata"] = bj::object{
        {"promptTokenCount", usage.input_tokens},
        {"candidatesTokenCount", usage.candidates_tokens},
        {"thoughtsTokenCount", usage.thoughts_tokens},
        {"cachedContentTokenCount", usage.cache_read_input_tokens},
        {"totalTokenCount", usage.total_tokens},
    };
    return out;
}

void AccumulateUsage(GeminiUsage& total, const GeminiUsage& delta) noexcept {
    total.input_tokens += delta.input_tokens;
    total.candidates_tokens += delta.candidates_tokens;
    total.thoughts_tokens += delta.thoughts_tokens;
    total.output_tokens += delta.output_tokens;
    total.cache_read_input_tokens += delta.cache_read_input_tokens;
    total.total_tokens += delta.total_tokens;
}

std::int64_t SelectBatchMaxOutputTokens(std::string_view thinking_level,
                                        std::size_t line_count) noexcept {
    if (thinking_level == "MEDIUM" || thinking_level == "HIGH" ||
        thinking_level == "medium" || thinking_level == "high") {
        return vn::llm::kMaxOutputTokensCeiling;
    }
    return vn::llm::compute_batch_max_output_tokens(line_count);
}

class CallbackRawHttpTransport final : public vn::llm::IRawHttpTransport {
public:
    explicit CallbackRawHttpTransport(HttpTransportFn fn)
        : fn_(std::move(fn)) {}

    vn::llm::RawHttpResponse post_json(std::string_view target_path,
                                       std::string_view json_body,
                                       int /*connect_timeout_sec*/,
                                       int read_timeout_sec) override {
        const HttpResponse res = fn_(target_path, json_body, read_timeout_sec);
        return vn::llm::RawHttpResponse{
            static_cast<int>(res.status_code),
            res.body,
        };
    }

private:
    HttpTransportFn fn_;
};

struct ParsedPromptSpeakerLine {
    std::string speaker_tag;
    std::string clean_jp;
};

ParsedPromptSpeakerLine SplitPromptSpeakerLine(std::string_view prompt_line) {
    if (!prompt_line.empty() && prompt_line.front() == '[') {
        const std::size_t close = prompt_line.find(']');
        if (close != std::string_view::npos) {
            std::size_t text_start = close + 1U;
            while (text_start < prompt_line.size() && prompt_line[text_start] == ' ') {
                ++text_start;
            }
            return ParsedPromptSpeakerLine{
                std::string(prompt_line.substr(0U, close + 1U)),
                std::string(prompt_line.substr(text_start)),
            };
        }
    }
    return ParsedPromptSpeakerLine{"[NARRATION]", std::string(prompt_line)};
}

}  // namespace

ITranslationBackend::~ITranslationBackend() = default;

BatchSliceOutcome ITranslationBackend::ExecuteSlice(const BatchSliceRequest& request) {
    auto res = TranslateBatch(
        request.prompt_lines,
        request.previous_context,
        request.context_after,
        request.use_neutral_prompt);

    if (WasLastBatchZeroThoughtRefused()) {
        return BatchSliceOutcome{BatchStopKind::ZeroThoughtRefused, {}, "STOP"};
    }
    if (WasLastBatchContentBlocked()) {
        return BatchSliceOutcome{BatchStopKind::ContentBlocked, {}, "PROHIBITED_CONTENT"};
    }

    if (res.size() == request.prompt_lines.size()) {
        bool all_contiguous = true;
        for (std::size_t i = 0U; i < request.prompt_lines.size(); ++i) {
            const auto it = res.find(static_cast<int>(i + 1U));
            if (it == res.end() || TrimUnicode(it->second).empty()) {
                all_contiguous = false;
                break;
            }
        }
        if (all_contiguous) {
            return BatchSliceOutcome{BatchStopKind::Completed, std::move(res), "STOP"};
        }
    }
    return BatchSliceOutcome{BatchStopKind::UnusableUnblocked, {}, "STOP"};
}

std::string LoadGeminiApiKey(const std::string& project_dir) {
    if (std::string resolved = vn::llm::resolve_gemini_api_key(); !resolved.empty()) {
        return resolved;
    }

    std::vector<fs::path> settings_candidates;
    if (!project_dir.empty()) {
        settings_candidates.push_back(fs::u8path(project_dir) / ".claude" / "settings.json");
        settings_candidates.push_back(
            fs::u8path(project_dir).parent_path() / ".claude" / "settings.json");
    }
    settings_candidates.push_back(fs::u8path(".claude/settings.json"));

    if (const wchar_t* wide_home = ::_wgetenv(L"USERPROFILE");
        wide_home != nullptr && *wide_home != L'\0') {
        const fs::path home_dir(wide_home);
        settings_candidates.push_back(home_dir / ".claude_vn" / "settings.json");
        settings_candidates.push_back(home_dir / ".claude" / "settings.json");
    }

    for (const auto& candidate : settings_candidates) {
        if (std::string key = ReadKeyFromSettingsJson(candidate); !key.empty()) {
            return key;
        }
    }
    return {};
}

std::string SanitizeAscii(std::string_view text) {
    std::string s;
    s.reserve(text.size());
    std::size_t idx = 0U;
    while (idx < text.size()) {
        const std::size_t start = idx;
        char32_t cp = 0;
        if (!vn::llm::try_decode_utf8_codepoint(text, idx, cp)) {
            s.push_back(text[idx]);
            ++idx;
            continue;
        }
        if (cp < kUtf8AsciiLimit) {
            s.push_back(static_cast<char>(cp));
            continue;
        }
        if (vn::llm::append_folded_latin_diacritic(cp, s) ||
            vn::llm::append_folded_common_typography(cp, s)) {
            continue;
        }
        switch (cp) {
        case U'\u300E':
        case U'\u300F':
            s.push_back('\'');
            break;
        case U'\u226A':
        case U'\u226B':
        case U'\u300C':
        case U'\u300D':
            s.push_back('"');
            break;
        case U'\u2022':
        case U'\u2023':
        case U'\u2219':
            s.push_back('*');
            break;
        case U'\u2025':
            s += "..";
            break;
        case U'\u2103':
            s += " C";
            break;
        case U'\u2109':
            s += " F";
            break;
        default:
            s.append(text, start, idx - start);
            break;
        }
    }

    static const boost::regex kSquareRubyRe(R"re(\[([^|\]]+)\|([^\]]+)\])re");
    s = boost::regex_replace(s, kSquareRubyRe, "$2");

    static const boost::regex kAngleRubyRe(R"re(<"([^"|]+)\|([^"]+)">)re");
    s = boost::regex_replace(s, kAngleRubyRe, "$1");

    return s;
}

std::string StripSpeakerTags(std::string_view text, std::string_view source_jp) {
    std::string trimmed = TrimUnicode(text);
    const std::string trimmed_jp = TrimUnicode(source_jp);
    const bool jp_starts_with_bracket =
        !trimmed_jp.empty() &&
        (trimmed_jp.front() == '[' ||
         trimmed_jp.rfind(kFullwidthLeftBracketUtf8, 0) == 0);

    if (jp_starts_with_bracket) {
        while (!trimmed.empty() && trimmed.front() == '[') {
            const std::size_t close = trimmed.find(']');
            if (close == std::string::npos) {
                break;
            }
            const std::string_view label =
                std::string_view(trimmed).substr(1U, close - 1U);
            if (!IsKnownEnglishSpeakerLabel(label)) {
                break;
            }
            trimmed = TrimUnicode(std::string_view(trimmed).substr(close + 1U));
        }
        return TrimUnicode(SanitizeAscii(trimmed));
    }

    static const boost::regex kSpeakerTagRe(
        R"re(^(?:\[(?:NARRATION|[A-Za-z0-9\s()'"?&$.,!_/-]+)\]\s*)+)re");
    return TrimUnicode(SanitizeAscii(boost::regex_replace(trimmed, kSpeakerTagRe, "")));
}

std::string EscapePromptNewlines(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0U; i < text.size(); ++i) {
        if (text[i] == '\r') {
            if (i + 1U < text.size() && text[i + 1U] == '\n') {
                ++i;
            }
            out += "\\n";
            continue;
        }
        if (text[i] == '\n') {
            out += "\\n";
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

std::string FormatBilingualContextLine(std::string_view speaker_tag,
                                       std::string_view clean_jp,
                                       std::string_view clean_en) {
    const std::string tag = speaker_tag.empty() ? "[NARRATION]" : std::string(speaker_tag);
    return tag + " JP: " + EscapePromptNewlines(clean_jp) +
           " | EN: " + EscapePromptNewlines(clean_en);
}

std::string BuildUserPromptWithInlineContext(
    const std::vector<std::string>& batch_lines,
    const std::vector<InlineContextLine>& inline_context,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after) {
    std::string user_prompt;
    if (!previous_context.empty()) {
        user_prompt += "<previous_context>\n";
        const std::size_t start =
            previous_context.size() > kContextWindowLines
                ? previous_context.size() - kContextWindowLines
                : 0U;
        for (std::size_t i = start; i < previous_context.size(); ++i) {
            user_prompt += previous_context[i] + "\n";
        }
        user_prompt += "</previous_context>\n\n";
    }

    user_prompt += "<lines_to_translate>\n";
    std::size_t inline_cursor = 0U;
    for (std::size_t i = 0U; i < batch_lines.size(); ++i) {
        while (inline_cursor < inline_context.size() &&
               inline_context[inline_cursor].before_target_index <= i) {
            user_prompt += std::string(kReadOnlyContextMarker) +
                           inline_context[inline_cursor].formatted_line + "\n";
            ++inline_cursor;
        }
        user_prompt += std::to_string(i + 1U) + ". " + batch_lines[i] + "\n";
    }
    while (inline_cursor < inline_context.size()) {
        user_prompt += std::string(kReadOnlyContextMarker) +
                       inline_context[inline_cursor].formatted_line + "\n";
        ++inline_cursor;
    }
    user_prompt += "</lines_to_translate>\n\n";

    if (!context_after.empty()) {
        user_prompt += "<context_after>\n";
        const std::size_t take = std::min(context_after.size(), kContextAfterLines);
        for (std::size_t i = 0U; i < take; ++i) {
            user_prompt += context_after[i] + "\n";
        }
        user_prompt += "</context_after>\n\n";
    }

    user_prompt +=
        "Translate the " + std::to_string(batch_lines.size()) +
        " numbered lines inside <lines_to_translate> to English. ";
    if (!inline_context.empty()) {
        user_prompt +=
            "Lines marked [READ-ONLY CONTEXT] are already translated for continuity -- "
            "do NOT translate or renumber them. ";
    }
    if (!previous_context.empty() && !context_after.empty()) {
        user_prompt +=
            "Use <previous_context> for scene continuity and "
            "<context_after> for lookahead context, but do NOT translate them. ";
    } else if (!previous_context.empty()) {
        user_prompt +=
            "Use <previous_context> for scene continuity, but do NOT translate it. ";
    } else if (!context_after.empty()) {
        user_prompt +=
            "Use <context_after> for lookahead context, but do NOT translate it. ";
    }
    user_prompt +=
        "Never include [Speaker] tags in your output. "
        "Output EXACTLY " + std::to_string(batch_lines.size()) +
        " numbered translations (1.." + std::to_string(batch_lines.size()) +
        "), one per line.";
    return user_prompt;
}

std::string BuildUserPrompt(const std::vector<std::string>& batch_lines,
                            const std::vector<std::string>& previous_context,
                            const std::vector<std::string>& context_after) {
    return BuildUserPromptWithInlineContext(batch_lines, {}, previous_context, context_after);
}

std::map<int, std::string> ParseNumberedResponse(std::string_view response_text) {
    const std::string_view unwrapped =
        vn::llm::unwrap_markdown_code_fence(response_text);
    std::map<int, std::string> translations;
    int current_num = kNoActiveLineNumber;
    std::vector<std::string> current_parts;

    auto flush_current = [&]() {
        if (current_num < 0) {
            return;
        }
        std::string joined;
        for (std::size_t i = 0U; i < current_parts.size(); ++i) {
            if (i > 0U) {
                joined += ' ';
            }
            joined += current_parts[i];
        }
        const std::string cleaned = StripSpeakerTags(TrimUnicode(joined));
        if (!cleaned.empty()) {
            translations[current_num] = cleaned;
        }
    };

    std::size_t pos = 0U;
    while (pos <= unwrapped.size()) {
        const std::size_t nl = unwrapped.find('\n', pos);
        const std::string_view slice =
            (nl == std::string_view::npos) ? unwrapped.substr(pos)
                                           : unwrapped.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? unwrapped.size() + 1U : nl + 1U;

        const std::string line = TrimUnicode(slice);
        if (line.empty()) {
            continue;
        }
        const vn::llm::ParsedNumberedOpener hdr =
            vn::llm::parse_numbered_line_opener(line);
        if (hdr.kind == vn::llm::NumberedOpenerKind::ValidItem ||
            hdr.kind == vn::llm::NumberedOpenerKind::BareOpenerOnly) {
            flush_current();
            current_num = hdr.number;
            const std::string clean_part = StripSpeakerTags(TrimUnicode(hdr.body));
            current_parts.clear();
            if (!clean_part.empty()) {
                current_parts.push_back(clean_part);
            }
            continue;
        }
        if (hdr.kind == vn::llm::NumberedOpenerKind::Continuation &&
            current_num >= 0) {
            current_parts.push_back(line);
        }
    }
    flush_current();
    return translations;
}

StrictParsedBatch ParseNumberedResponseStrict(std::string_view response_text,
                                              int expected) {
    StrictParsedBatch result;
    if (expected <= 0) {
        return result;
    }

    int active_num = kNoActiveLineNumber;
    std::vector<std::string> active_parts;
    std::set<int> poisoned_indices;

    auto flush_active = [&]() {
        if (active_num < 1) {
            active_parts.clear();
            return;
        }
        std::string joined;
        for (std::size_t i = 0U; i < active_parts.size(); ++i) {
            if (i > 0U) {
                joined += ' ';
            }
            joined += active_parts[i];
        }
        const std::string cleaned = StripSpeakerTags(TrimUnicode(joined));
        if (cleaned.empty()) {
            ++result.rejected;
        } else {
            result.entries[active_num] = cleaned;
            result.final_tail = cleaned;
        }
        active_num = kNoActiveLineNumber;
        active_parts.clear();
    };

    std::size_t pos = 0U;
    while (pos <= response_text.size()) {
        const std::size_t nl = response_text.find('\n', pos);
        const std::string_view slice =
            (nl == std::string_view::npos)
                ? response_text.substr(pos)
                : response_text.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? response_text.size() + 1U : nl + 1U;

        const std::string line = TrimUnicode(slice);
        if (line.empty()) {
            continue;
        }

        const vn::llm::ParsedNumberedOpener hdr =
            vn::llm::parse_numbered_line_opener(line);
        if (hdr.kind == vn::llm::NumberedOpenerKind::MalformedOpener) {
            flush_active();
            ++result.rejected;
            continue;
        }
        if (hdr.kind == vn::llm::NumberedOpenerKind::ValidItem ||
            hdr.kind == vn::llm::NumberedOpenerKind::BareOpenerOnly) {
            flush_active();
            if (hdr.number < 1 || hdr.number > expected) {
                ++result.rejected;
                continue;
            }
            if (poisoned_indices.find(hdr.number) != poisoned_indices.end() ||
                result.entries.find(hdr.number) != result.entries.end()) {
                result.entries.erase(hdr.number);
                poisoned_indices.insert(hdr.number);
                ++result.rejected;
                continue;
            }
            active_num = hdr.number;
            const std::string clean_part = StripSpeakerTags(TrimUnicode(hdr.body));
            if (!clean_part.empty()) {
                active_parts.push_back(clean_part);
            }
            continue;
        }

        if (active_num >= 1) {
            active_parts.push_back(line);
        } else {
            ++result.rejected;
        }
    }
    flush_active();
    return result;
}

BatchSliceOutcome ExtractUsableBatchTranslations(std::string_view response_text,
                                                 std::string_view finish_reason,
                                                 std::size_t requested) {
    BatchSliceOutcome outcome;
    outcome.finish_reason = std::string(finish_reason);
    if (requested == 0U) {
        outcome.kind = BatchStopKind::Completed;
        return outcome;
    }

    const bool is_max_tokens = (finish_reason == "MAX_TOKENS");
    const std::string_view unwrapped =
        vn::llm::unwrap_markdown_code_fence(response_text);
    StrictParsedBatch strict =
        ParseNumberedResponseStrict(unwrapped, static_cast<int>(requested));

    if (!is_max_tokens) {
        if (strict.rejected == 0 && strict.entries.size() == requested) {
            bool contiguous = true;
            for (std::size_t i = 1U; i <= requested; ++i) {
                if (strict.entries.find(static_cast<int>(i)) == strict.entries.end()) {
                    contiguous = false;
                    break;
                }
            }
            if (contiguous) {
                outcome.kind = BatchStopKind::Completed;
                outcome.translations = std::move(strict.entries);
                return outcome;
            }
        }
        outcome.kind = BatchStopKind::UnusableUnblocked;
        return outcome;
    }

    // MAX_TOKENS truncation: salvage strictly contiguous 1..(M-1) completed
    // prefix, dropping the final in-flight line M that may have cut off mid-sentence.
    int contiguous_count = 0;
    while (contiguous_count < static_cast<int>(requested) &&
           strict.entries.find(contiguous_count + 1) != strict.entries.end()) {
        ++contiguous_count;
    }

    const int salvage_count = (contiguous_count >= 2) ? (contiguous_count - 1) : 0;
    for (int idx = 1; idx <= salvage_count; ++idx) {
        outcome.translations[idx] = std::move(strict.entries[idx]);
    }
    outcome.kind = BatchStopKind::MaxTokensPartial;
    return outcome;
}

std::map<int, std::string> TranslateWindowTwoTrack(
    ITranslationBackend& backend,
    std::vector<WindowTurn>& window,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after) {
    std::vector<std::size_t> target_positions;
    target_positions.reserve(window.size());
    for (std::size_t i = 0U; i < window.size(); ++i) {
        if (window[i].is_target) {
            target_positions.push_back(i);
        }
    }
    if (target_positions.empty()) {
        return {};
    }

    std::map<int, std::string> combined_results;

    auto build_sliding_prev = [&](std::size_t win_first) {
        std::vector<std::string> sub_prev = previous_context;
        for (std::size_t w = 0U; w < win_first; ++w) {
            const WindowTurn& turn = window[w];
            if (turn.blocked) {
                continue;
            }
            if (!turn.resolved_en.empty()) {
                sub_prev.push_back(FormatBilingualContextLine(
                    turn.speaker_tag, turn.clean_jp, turn.resolved_en));
            } else if (!turn.prompt_line.empty()) {
                sub_prev.push_back(turn.prompt_line);
            }
        }
        if (sub_prev.size() > kContextWindowLines) {
            sub_prev.erase(
                sub_prev.begin(),
                sub_prev.begin() +
                    static_cast<std::ptrdiff_t>(sub_prev.size() - kContextWindowLines));
        }
        return sub_prev;
    };

    auto build_sliding_after = [&](std::size_t win_last) {
        std::vector<std::string> sub_after;
        sub_after.reserve(kContextAfterLines);
        for (std::size_t w = win_last + 1U;
             w < window.size() && sub_after.size() < kContextAfterLines;
             ++w) {
            const WindowTurn& turn = window[w];
            if (turn.blocked || turn.prompt_line.empty()) {
                continue;
            }
            sub_after.push_back(turn.prompt_line);
        }
        for (std::size_t i = 0U;
             i < context_after.size() && sub_after.size() < kContextAfterLines;
             ++i) {
            sub_after.push_back(context_after[i]);
        }
        return sub_after;
    };

    auto commit_slice_entry = [&](std::size_t target_idx, const std::string& raw_en) {
        WindowTurn& turn = window[target_positions[target_idx]];
        const std::string cleaned = StripSpeakerTags(raw_en, turn.clean_jp);
        if (!cleaned.empty()) {
            turn.resolved_en = cleaned;
            combined_results[static_cast<int>(target_idx + 1U)] = cleaned;
        }
    };

    // Single Two-Track recursive combinator:
    // - Track A (!ContentBlocked): keeps 100% sliding (sub_prev, sub_after) + full SYSTEM_PROMPT.
    // - Track B (ContentBlocked): bisects WITH sliding context + SYSTEM_PROMPT down to size == 1,
    //   stripping context ({}) + NeutralSystemPrompt ONLY on a confirmed size == 1 refused leaf.
    std::function<void(std::size_t, std::size_t, bool, bool)> resolve_slice =
        [&](std::size_t target_lo,
            std::size_t target_hi,
            bool is_top_level,
            bool retried_single_unblocked) {
            if (target_lo >= target_hi) {
                return;
            }
            const std::size_t slice_len = target_hi - target_lo;
            const std::size_t win_first = target_positions[target_lo];
            const std::size_t win_last = target_positions[target_hi - 1U];

            BatchSliceRequest req;
            req.prompt_lines.reserve(slice_len);
            req.previous_context = build_sliding_prev(win_first);
            req.context_after = build_sliding_after(win_last);
            req.use_neutral_prompt = false;
            req.is_top_level = is_top_level;

            std::size_t local_target = 0U;
            for (std::size_t w = win_first; w <= win_last; ++w) {
                const WindowTurn& turn = window[w];
                if (turn.is_target) {
                    req.prompt_lines.push_back(turn.prompt_line);
                    ++local_target;
                } else if (!turn.blocked && !turn.resolved_en.empty()) {
                    req.inline_context.push_back(InlineContextLine{
                        local_target,
                        FormatBilingualContextLine(
                            turn.speaker_tag, turn.clean_jp, turn.resolved_en),
                    });
                }
            }

            const BatchSliceOutcome outcome = backend.ExecuteSlice(req);
            switch (outcome.kind) {
            case BatchStopKind::Completed:
                for (std::size_t k = 0U; k < slice_len; ++k) {
                    const auto it = outcome.translations.find(static_cast<int>(k + 1U));
                    if (it != outcome.translations.end()) {
                        commit_slice_entry(target_lo + k, it->second);
                    }
                }
                return;

            case BatchStopKind::ZeroThoughtRefused:
                return;

            case BatchStopKind::MaxTokensPartial: {
                std::size_t salvaged = 0U;
                while (salvaged < slice_len) {
                    const auto it = outcome.translations.find(static_cast<int>(salvaged + 1U));
                    if (it == outcome.translations.end()) {
                        break;
                    }
                    commit_slice_entry(target_lo + salvaged, it->second);
                    ++salvaged;
                }
                if (salvaged > 0U) {
                    LogInfo("    MAX_TOKENS salvaged " + std::to_string(salvaged) + "/" +
                            std::to_string(slice_len) +
                            " lines -- continuing suffix with full context");
                    resolve_slice(target_lo + salvaged, target_hi, false, false);
                    return;
                }
                if (slice_len > 1U) {
                    const std::size_t mid = target_lo + slice_len / kBinarySplitDivisor;
                    LogInfo("    MAX_TOKENS with 0 salvaged lines -- splitting " +
                            std::to_string(slice_len) + " lines with full context");
                    resolve_slice(target_lo, mid, false, false);
                    resolve_slice(mid, target_hi, false, false);
                }
                return;
            }

            case BatchStopKind::UnusableUnblocked:
                if (slice_len > 1U) {
                    const std::size_t mid = target_lo + slice_len / kBinarySplitDivisor;
                    LogInfo("    Unblocked count/parse mismatch -- splitting " +
                            std::to_string(slice_len) +
                            " lines into contextual sub-slices");
                    resolve_slice(target_lo, mid, false, false);
                    resolve_slice(mid, target_hi, false, false);
                    return;
                }
                if (!retried_single_unblocked) {
                    resolve_slice(target_lo, target_hi, false, true);
                }
                return;

            case BatchStopKind::ContentBlocked: {
                if (slice_len > 1U) {
                    const std::size_t mid = target_lo + slice_len / kBinarySplitDivisor;
                    LogInfo("    Content blocked (" + outcome.finish_reason +
                            ") -- bisecting " + std::to_string(slice_len) +
                            " lines with sliding context");
                    resolve_slice(target_lo, mid, false, false);
                    resolve_slice(mid, target_hi, false, false);
                    return;
                }

                // Confirmed size == 1 refused leaf: clip from sibling context and
                // attempt last-resort isolated neutral prompt (retaining SFW <name_reference>).
                window[win_first].blocked = true;
                LogInfo("    Isolated blocked leaf -- retrying size == 1 with neutral prompt");
                BatchSliceRequest leaf_req;
                leaf_req.prompt_lines = {window[win_first].prompt_line};
                leaf_req.use_neutral_prompt = true;
                leaf_req.is_top_level = false;
                const BatchSliceOutcome leaf_out = backend.ExecuteSlice(leaf_req);
                if (leaf_out.kind == BatchStopKind::Completed) {
                    const auto it = leaf_out.translations.find(1);
                    if (it != leaf_out.translations.end()) {
                        commit_slice_entry(target_lo, it->second);
                    }
                }
                return;
            }
            }
        };

    resolve_slice(0U, target_positions.size(), true, false);
    return combined_results;
}

std::map<int, std::string> TranslateBatchWithFallback(
    ITranslationBackend& backend,
    const std::vector<std::string>& prompt_lines,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after) {
    if (prompt_lines.empty()) {
        return {};
    }
    std::vector<WindowTurn> window;
    window.reserve(prompt_lines.size());
    for (const std::string& pline : prompt_lines) {
        const ParsedPromptSpeakerLine split = SplitPromptSpeakerLine(pline);
        WindowTurn turn;
        turn.prompt_line = pline;
        turn.speaker_tag = split.speaker_tag;
        turn.clean_jp = split.clean_jp;
        turn.is_target = true;
        window.push_back(std::move(turn));
    }
    return TranslateWindowTwoTrack(backend, window, previous_context, context_after);
}

boost::json::object BuildGenerateContentRequest(const boost::json::value& body) {
    try {
        const vn::llm::LlmRequest req = BuildLlmRequestFromJson(body);
        return bj::parse(vn::llm::build_gemini_request_json(req)).as_object();
    } catch (const vn::llm::LlmError& ex) {
        throw ApiError(ex.what());
    }
}

boost::json::object ParseGenerateContentResponse(
    const boost::json::value& gemini_response,
    GeminiUsage* usage_out) {
    try {
        const std::string raw_json = bj::serialize(gemini_response);
        const vn::llm::LlmResponse parsed =
            vn::llm::parse_gemini_response_json(raw_json, vn::llm::kHttpStatusOk);
        return ConvertLlmResponseToJson(parsed, usage_out);
    } catch (const vn::llm::LlmRateLimitError& ex) {
        throw RateLimitError(ex.what());
    } catch (const vn::llm::LlmError& ex) {
        throw ApiError(ex.what());
    }
}

struct GeminiClient::Impl {
    std::string api_key;
    std::string model;
    Glossary glossary;
    std::unique_ptr<CallbackRawHttpTransport> transport_adapter;
    std::unique_ptr<vn::llm::ILlmClient> llm_client;
    vn::llm::ZeroThoughtCircuitBreaker thought_guard;
    bool last_batch_zero_thought_refused = false;
    bool last_batch_content_blocked = false;
    GeminiUsage last_usage;
    GeminiUsage cumulative_usage;

    explicit Impl(GeminiClientOptions options)
        : api_key(std::move(options.api_key)),
          model(std::move(options.model)) {
        try {
            vn::llm::ensure_supported_model(model);
        } catch (const vn::llm::LlmError& ex) {
            throw ApiError(ex.what());
        }
        if (!options.project_dir.empty()) {
            const fs::path tone_path = fs::u8path(options.project_dir) / "TONE_OF_NOVEL.md";
            glossary.LoadFromToneFile(tone_path.u8string());
        }
        if (api_key.empty()) {
            api_key = LoadGeminiApiKey(options.project_dir);
        }
        if (api_key.empty()) {
            throw ApiError(
                "GEMINI_API_KEY not set in environment, ~/.gemini/.env, HKCU\\Environment, "
                "or .claude/settings.json");
        }
        if (model.empty()) {
            model = std::string(vn::llm::kDefaultModel);
        }

        vn::llm::LlmClientOptions opts;
        opts.provider = vn::llm::LlmProvider::Gemini;
        opts.api_key = api_key;
        opts.default_model = model;
        opts.read_timeout_seconds = kDefaultTimeoutSec;
        opts.zero_thought_max_retries = options.zero_thought_max_retries;
        opts.sleep_fn = std::move(options.sleep_fn);
        opts.log_fn = [](std::string_view msg) { LogInfo(msg); };
        if (options.transport_override) {
            transport_adapter =
                std::make_unique<CallbackRawHttpTransport>(std::move(options.transport_override));
            opts.raw_transport = transport_adapter.get();
            opts.max_retries = 0;
        }
        try {
            llm_client = vn::llm::create_llm_client(std::move(opts));
        } catch (const vn::llm::LlmError& ex) {
            throw ApiError(ex.what());
        }
    }

    vn::llm::LlmResponse ExecuteLlmRequest(const vn::llm::LlmRequest& req,
                                           bool is_top_level_batch,
                                           std::size_t slice_size) {
        try {
            const std::string_view active_model =
                req.model.empty() ? std::string_view(model) : std::string_view(req.model);
            vn::llm::LlmResponse resp = llm_client->generate(req);
            LogInfo("    Tokens: in=" + std::to_string(resp.usage.prompt_tokens) +
                    " out=" + std::to_string(resp.usage.total_output_tokens()) +
                    " thoughts=" + std::to_string(resp.usage.thought_tokens) +
                    " candidates=" + std::to_string(resp.usage.candidate_tokens) +
                    " cache_read=" + std::to_string(resp.usage.cached_tokens) +
                    " finish=" + resp.finish_reason);
            thought_guard.check_response(
                active_model,
                req.thinking_level,
                is_top_level_batch,
                slice_size,
                resp.content_blocked,
                resp.usage.thought_tokens);

            GeminiUsage call_usage;
            ConvertLlmResponseToJson(resp, &call_usage);
            last_usage = call_usage;
            AccumulateUsage(cumulative_usage, call_usage);
            return resp;
        } catch (const vn::llm::LlmZeroThoughtError& ex) {
            throw ZeroThoughtError(ex.what());
        } catch (const vn::llm::LlmRateLimitError& ex) {
            throw RateLimitError(ex.what());
        } catch (const vn::llm::LlmError& ex) {
            throw ApiError(ex.what());
        } catch (const std::exception& ex) {
            throw ApiError(std::string("transport error: ") + ex.what());
        }
    }

    bj::value MessagesImpl(const bj::value& body, int /*timeout_sec*/) {
        vn::llm::LlmRequest req;
        try {
            req = BuildLlmRequestFromJson(body, model);
        } catch (const vn::llm::LlmError& ex) {
            throw ApiError(ex.what());
        }
        const vn::llm::LlmResponse resp = ExecuteLlmRequest(req, false, 0U);
        return ConvertLlmResponseToJson(resp, nullptr);
    }

    BatchSliceOutcome ExecuteSliceImpl(const BatchSliceRequest& request) {
        last_batch_zero_thought_refused = false;
        last_batch_content_blocked = false;
        if (request.prompt_lines.empty()) {
            return BatchSliceOutcome{BatchStopKind::Completed, {}, "STOP"};
        }

        const bool is_top_level = request.is_top_level && !request.use_neutral_prompt;

        vn::llm::LlmRequest req;
        req.model = model;
        req.system_prompt = request.use_neutral_prompt
                                ? glossary.NeutralSystemPrompt()
                                : glossary.SystemPrompt();
        req.user_prompt = BuildUserPromptWithInlineContext(
            request.prompt_lines,
            request.inline_context,
            request.previous_context,
            request.context_after);
        req.thinking_level = std::string(vn::llm::kDefaultThinkingLevel);
        req.max_output_tokens =
            SelectBatchMaxOutputTokens(req.thinking_level, request.prompt_lines.size());
        req.enforce_min_output_floor = true;
        req.safety_block_none = true;
        req.retry_on_zero_thoughts =
            is_top_level &&
            request.prompt_lines.size() >= vn::llm::kMinInitialBatchSliceForThoughtCheck;

        vn::llm::LlmResponse resp;
        try {
            resp = ExecuteLlmRequest(req, is_top_level, request.prompt_lines.size());
        } catch (const ApiError& ex) {
            const std::string_view msg(ex.what());
            if (msg.find(kNoNonThoughtTextFragment) != std::string_view::npos) {
                LogInfo("    Thought budget exhausted candidate output -- splitting slice");
                return BatchSliceOutcome{BatchStopKind::UnusableUnblocked, {}, "MAX_TOKENS"};
            }
            throw;
        }

        if (resp.content_blocked) {
            last_batch_content_blocked = true;
            return BatchSliceOutcome{BatchStopKind::ContentBlocked, {}, resp.finish_reason};
        }

        const std::string_view active_model =
            req.model.empty() ? std::string_view(model) : std::string_view(req.model);
        if (is_top_level &&
            request.prompt_lines.size() >= vn::llm::kMinSubsequentBatchSliceForThoughtCheck &&
            vn::llm::is_guarded_thinking_mode(active_model, req.thinking_level) &&
            resp.usage.thought_tokens <= 0) {
            last_batch_zero_thought_refused = true;
            LogInfo("    Refusing to cache 0-thought top-level batch (strike " +
                    std::to_string(thought_guard.consecutive_top_level_zero_thoughts()) +
                    "/" +
                    std::to_string(vn::llm::kConsecutiveZeroThoughtBatchLimit) +
                    ") -- keeping lines uncached");
            return BatchSliceOutcome{BatchStopKind::ZeroThoughtRefused, {}, resp.finish_reason};
        }

        BatchSliceOutcome outcome = ExtractUsableBatchTranslations(
            resp.text, resp.finish_reason, request.prompt_lines.size());
        if (is_top_level && outcome.kind == BatchStopKind::Completed) {
            thought_guard.record_top_level_batch_completed();
        }
        return outcome;
    }

    std::map<int, std::string> TranslateBatchImpl(
        const std::vector<std::string>& prompt_lines,
        const std::vector<std::string>& previous_context,
        const std::vector<std::string>& context_after,
        bool use_neutral_prompt) {
        BatchSliceRequest req;
        req.prompt_lines = prompt_lines;
        req.previous_context = previous_context;
        req.context_after = context_after;
        req.use_neutral_prompt = use_neutral_prompt;
        req.is_top_level = !use_neutral_prompt;
        return ExecuteSliceImpl(req).translations;
    }
};

GeminiClient::GeminiClient(std::string api_key,
                           std::string model,
                           std::string project_dir) {
    GeminiClientOptions opts;
    opts.api_key = std::move(api_key);
    opts.model = std::move(model);
    opts.project_dir = std::move(project_dir);
    impl_ = std::make_unique<Impl>(std::move(opts));
}

GeminiClient::GeminiClient(std::string api_key,
                           std::string model,
                           std::string project_dir,
                           HttpTransportFn transport_override) {
    GeminiClientOptions opts;
    opts.api_key = std::move(api_key);
    opts.model = std::move(model);
    opts.project_dir = std::move(project_dir);
    opts.transport_override = std::move(transport_override);
    impl_ = std::make_unique<Impl>(std::move(opts));
}

GeminiClient::GeminiClient(GeminiClientOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

GeminiClient::GeminiClient(GeminiClient&& other) noexcept = default;
GeminiClient& GeminiClient::operator=(GeminiClient&& other) noexcept = default;
GeminiClient::~GeminiClient() = default;

std::map<int, std::string> GeminiClient::TranslateBatch(
    const std::vector<std::string>& prompt_lines,
    const std::vector<std::string>& previous_context,
    const std::vector<std::string>& context_after,
    bool use_neutral_prompt) {
    if (!impl_) {
        throw ApiError("GeminiClient is moved-from");
    }
    return impl_->TranslateBatchImpl(
        prompt_lines, previous_context, context_after, use_neutral_prompt);
}

BatchSliceOutcome GeminiClient::ExecuteSlice(const BatchSliceRequest& request) {
    if (!impl_) {
        throw ApiError("GeminiClient is moved-from");
    }
    return impl_->ExecuteSliceImpl(request);
}

bool GeminiClient::WasLastBatchZeroThoughtRefused() const noexcept {
    return impl_ ? impl_->last_batch_zero_thought_refused : false;
}

bool GeminiClient::WasLastBatchContentBlocked() const noexcept {
    return impl_ ? impl_->last_batch_content_blocked : false;
}

boost::json::value GeminiClient::Messages(const boost::json::value& body, int timeout_sec) {
    if (!impl_) {
        throw ApiError("GeminiClient is moved-from");
    }
    return impl_->MessagesImpl(body, timeout_sec);
}

const std::string& GeminiClient::Model() const {
    static const std::string kEmptyModel;
    return impl_ ? impl_->model : kEmptyModel;
}

GeminiUsage GeminiClient::LastUsage() const noexcept {
    return impl_ ? impl_->last_usage : GeminiUsage{};
}

GeminiUsage GeminiClient::CumulativeUsage() const noexcept {
    return impl_ ? impl_->cumulative_usage : GeminiUsage{};
}

}  // namespace oretsuba::translate
