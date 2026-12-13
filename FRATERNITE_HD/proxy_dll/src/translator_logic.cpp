// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "translator_logic.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace translator_logic {

namespace {

constexpr UINT          kCp932CodePage               = 932u;
constexpr unsigned char kCp932LeadRange1Min          = 0x81u;
constexpr unsigned char kCp932LeadRange1Max          = 0x9Fu;
constexpr unsigned char kCp932LeadRange2Min          = 0xE0u;
constexpr unsigned char kCp932LeadRange2Max          = 0xFCu;
constexpr unsigned char kAsciiPrintableMin           = 0x20u;
constexpr unsigned char kAsciiPrintableMax           = 0x7Eu;
constexpr unsigned char kBuf3cSingleByteTextOpcode   = 0x31u;
constexpr unsigned char kBuf3cDoubleByteTextOpcode   = 0x32u;
constexpr std::size_t   kCp932CharBytes              = 2u;
constexpr std::size_t   kMinSpeakerQuoteBytes        = 4u;
constexpr std::size_t   kSpeakerQuoteReserveDivisor  = 8u;
constexpr std::size_t   kResplitReserveMultiplier    = 2u;
constexpr std::size_t   kMinSpeakerPlusBodySegments  = 2u;
constexpr std::size_t   kOutOfRangeBlankWidth        = 2u;
constexpr int           kGapSegmentIndex             = -1;

//Pinned CP932 0x81-block punctuation wire constants (zero runtime NLS dependency).
constexpr unsigned char kCp932PunctLead              = 0x81u;
constexpr unsigned char kTrailIdeographicSpace       = 0x40u;  // 　
constexpr unsigned char kTrailIdeographicComma       = 0x41u;  // 、
constexpr unsigned char kTrailPeriod                 = 0x42u;  // 。
constexpr unsigned char kTrailFullwidthQuestion      = 0x48u;  // ？
constexpr unsigned char kTrailFullwidthExclamation   = 0x49u;  // ！
constexpr unsigned char kTrailHorizontalBar          = 0x5Cu;  // ― (U+2015 / em-dash)
constexpr unsigned char kTrailHyphen                 = 0x5Du;  // ‐ (U+2010)
constexpr unsigned char kTrailFullwidthSlash         = 0x5Eu;  // ／ (U+FF0F)
constexpr unsigned char kTrailWaveDash               = 0x60u;  // ～ (U+FF5E)
constexpr unsigned char kTrailEllipsis               = 0x63u;  // … (U+2026)
constexpr unsigned char kTrailTwoDotLeader           = 0x64u;  // ‥ (U+2025)
constexpr unsigned char kTrailLeftSingleQuote        = 0x65u;  // ‘ (U+2018)
constexpr unsigned char kTrailRightSingleQuote       = 0x66u;  // ’ (U+2019)
constexpr unsigned char kTrailLeftDoubleQuote        = 0x67u;  // “ (U+201C)
constexpr unsigned char kTrailRightDoubleQuote       = 0x68u;  // ” (U+201D)
constexpr unsigned char kTrailOpenCornerQuote        = 0x75u;  // 「 (U+300C)
constexpr unsigned char kTrailCloseCornerQuote       = 0x76u;  // 」 (U+300D)
constexpr unsigned char kTrailOpenHollowQuote        = 0x77u;  // 『 (U+300E)
constexpr unsigned char kTrailCloseHollowQuote       = 0x78u;  // 』 (U+300F)
constexpr unsigned char kTrailFullwidthMinus         = 0x7Cu;  // － (U+FF0D)

// Calibrated dialogue-box fractions from native 1728x1080 in-game HUD geometry.
constexpr double kOvlBodyLeftFrac  = 0.18;
constexpr double kOvlBodyRightFrac = 0.84;
constexpr double kOvlBodyTopFrac   = 0.78;
constexpr double kOvlBodyBotFrac   = 0.97;
constexpr double kOvlBodyFontFrac  = 0.032;
constexpr double kOvlSpkTopFrac    = 0.725;

struct Cp932Pair {
    unsigned char lead;
    unsigned char trail;
};

constexpr Cp932Pair kOpenQuotePair      {kCp932PunctLead, kTrailOpenCornerQuote};
constexpr Cp932Pair kCloseQuotePair     {kCp932PunctLead, kTrailCloseCornerQuote};
constexpr Cp932Pair kPeriodPair         {kCp932PunctLead, kTrailPeriod};
constexpr Cp932Pair kQuestionPair       {kCp932PunctLead, kTrailFullwidthQuestion};
constexpr Cp932Pair kExclamationPair    {kCp932PunctLead, kTrailFullwidthExclamation};
constexpr Cp932Pair kEllipsisPair       {kCp932PunctLead, kTrailEllipsis};
constexpr Cp932Pair kIdeographicSpace   {kCp932PunctLead, kTrailIdeographicSpace};
constexpr Cp932Pair kFullwidthSlashPair {kCp932PunctLead, kTrailFullwidthSlash};

constexpr char kOpenQuoteBytes[3]  = {'\x81', '\x75', '\0'};
constexpr char kCloseQuoteBytes[3] = {'\x81', '\x76', '\0'};

constexpr bool MatchesCp932Pair(unsigned char a, unsigned char b, Cp932Pair p) noexcept {
    return a == p.lead && b == p.trail;
}

bool StartsWithCp932Pair(const std::string& s, Cp932Pair p) noexcept {
    return s.size() >= kCp932CharBytes &&
           static_cast<unsigned char>(s[0]) == p.lead &&
           static_cast<unsigned char>(s[1]) == p.trail;
}

std::uint32_t Fnv1a32(const void* data, std::size_t n) noexcept {
    std::uint32_t h = 0x811C9DC5u;
    const auto* p = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x01000193u;
    }
    return h ? h : 1u;
}

bool Utf8ToWide(std::string_view utf8, std::wstring& out) {
    out.clear();
    if (utf8.empty()) {
        return false;
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
        static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return false;
    }
    out.resize(static_cast<std::size_t>(needed));
    const int written = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
        static_cast<int>(utf8.size()), out.data(), needed);
    return written == needed;
}

struct Region {
    int  seg_idx;
    bool is_hidden;
};

struct Layout {
    std::vector<Region>      regions;
    std::vector<std::size_t> seg_start;
    std::vector<std::size_t> seg_own_end;
};

Layout LayOutSegments(const std::string& jp,
                      const std::vector<Segment>& segs) {
    Layout L;
    std::size_t cursor = 0;
    std::size_t seg_idx = 0;
    while (cursor + 1 < jp.size()) {
        bool matched = false;
        if (seg_idx < segs.size()) {
            const auto& seg = segs[seg_idx];
            if (!seg.jp.empty() &&
                cursor + seg.jp.size() <= jp.size() &&
                std::memcmp(jp.data() + cursor, seg.jp.data(), seg.jp.size()) == 0) {
                const int n_slots = CountCp932Glyphs(seg.jp);
                if (n_slots > 0) {
                    const bool hidden = StartsWithCp932Pair(seg.jp, kFullwidthSlashPair);
                    for (int i = 0; i < n_slots; i++) {
                        L.regions.push_back({static_cast<int>(seg_idx), hidden});
                    }
                    cursor += seg.jp.size();
                    seg_idx++;
                    matched = true;
                }
            }
        }
        if (!matched) {
            const unsigned char a = static_cast<unsigned char>(jp[cursor]);
            if (IsCp932LeadByte(a)) {
                L.regions.push_back({kGapSegmentIndex, false});
                cursor += kCp932CharBytes;
            } else {
                cursor += 1;
            }
        }
    }
    L.seg_start.assign(segs.size(), SIZE_MAX);
    L.seg_own_end.assign(segs.size(), 0);
    for (std::size_t i = 0; i < L.regions.size(); i++) {
        const int s = L.regions[i].seg_idx;
        if (s >= 0) {
            if (L.seg_start[static_cast<std::size_t>(s)] == SIZE_MAX) {
                L.seg_start[static_cast<std::size_t>(s)] = i;
            }
            L.seg_own_end[static_cast<std::size_t>(s)] = i + 1;
        }
    }
    return L;
}

std::size_t ExtendedSlotsForSeg(const Layout& L, std::size_t s) {
    if (L.seg_start[s] == SIZE_MAX) {
        return 0;
    }
    std::size_t ext_end = L.seg_own_end[s];
    while (ext_end < L.regions.size() && L.regions[ext_end].seg_idx == kGapSegmentIndex) {
        ext_end++;
    }
    return ext_end - L.seg_start[s];
}

std::vector<PlacedSeg> ComputePackPlanInternal(
    const std::vector<Segment>& segs,
    const Layout& L,
    const TranslationMap& map,
    int chars_per_slot) {
    std::vector<PlacedSeg> out;
    if (chars_per_slot <= 0) {
        return out;
    }
    std::size_t cursor = 0;
    std::size_t placed_count = 0;
    std::size_t prev_placed_idx = SIZE_MAX;
    for (std::size_t s = 0; s < segs.size(); s++) {
        if (L.seg_start[s] == SIZE_MAX) {
            continue;
        }
        if (L.regions[L.seg_start[s]].is_hidden) {
            continue;
        }
        std::string en = FlattenEnToAscii(segs[s].en);
        while (!en.empty() && en.back() == ' ') {
            en.pop_back();
        }
        if (en.empty()) {
            continue;
        }
        if (placed_count == 0) {
            cursor = L.seg_start[s];
        }
        const bool starts_with_kakko = StartsWithCp932Pair(segs[s].jp, kOpenQuotePair);
        bool break_pack = false;
        if (placed_count == 1 && starts_with_kakko) {
            const Segment& prev = segs[prev_placed_idx];
            if (map.find(prev.jp) != map.end()) {
                break_pack = true;
            }
        }
        std::size_t place_at = 0;
        if (placed_count == 0) {
            place_at = cursor;
        } else if (break_pack) {
            place_at = std::max(cursor, L.seg_start[s]);
        } else {
            while (!en.empty() && en.front() == ' ') {
                en.erase(0, 1);
            }
            if (en.empty()) {
                continue;
            }
            en.insert(en.begin(), ' ');
            place_at = cursor;
        }
        const std::size_t en_slots =
            (en.size() + static_cast<std::size_t>(chars_per_slot) - 1) /
            static_cast<std::size_t>(chars_per_slot);
        out.push_back({s, std::move(en), place_at, en_slots});
        cursor = place_at + en_slots;
        prev_placed_idx = s;
        placed_count++;
    }
    return out;
}

bool PlanFits(const std::vector<PlacedSeg>& plan, std::size_t total_slots) noexcept {
    for (const auto& p : plan) {
        if (p.place_at + p.en_slots > total_slots) {
            return false;
        }
    }
    return true;
}

std::string CollapseSpaces(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prev_space = true;
    for (char c : s) {
        const bool is_space = (c == ' ');
        if (is_space && prev_space) {
            continue;
        }
        out += c;
        prev_space = is_space;
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

}  // namespace

bool IsCp932LeadByte(unsigned char b) noexcept {
    return (b >= kCp932LeadRange1Min && b <= kCp932LeadRange1Max) ||
           (b >= kCp932LeadRange2Min && b <= kCp932LeadRange2Max);
}

bool IsCp932Terminator(unsigned char a, unsigned char b) noexcept {
    return MatchesCp932Pair(a, b, kPeriodPair) ||
           MatchesCp932Pair(a, b, kQuestionPair) ||
           MatchesCp932Pair(a, b, kExclamationPair) ||
           MatchesCp932Pair(a, b, kCloseQuotePair) ||
           MatchesCp932Pair(a, b, kEllipsisPair);
}

bool IsCp932EntryStart(unsigned char a, unsigned char b) noexcept {
    if (MatchesCp932Pair(a, b, kOpenQuotePair) ||
        MatchesCp932Pair(a, b, kIdeographicSpace)) {
        return true;
    }
    return a == '\n';
}

void UnescapeInPlace(std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); i++) {
        const unsigned char lead = static_cast<unsigned char>(s[i]);
        if (IsCp932LeadByte(lead) && i + 1 < s.size()) {
            out += s[i];
            out += s[i + 1];
            ++i;
            continue;
        }
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char c = s[i + 1];
            if (c == 'r')  { out += '\r'; ++i; continue; }
            if (c == 'n')  { out += '\n'; ++i; continue; }
            if (c == 't')  { out += '\t'; ++i; continue; }
            if (c == '\\') { out += '\\'; ++i; continue; }
        }
        out += s[i];
    }
    s = std::move(out);
}

int ParseTsvBuffer(const char* data, std::size_t len, TranslationMap& out) {
    if (data == nullptr || len == 0u) {
        return 0;
    }
    int count = 0;
    std::size_t i = 0;
    while (i < len) {
        const std::size_t line_start = i;
        while (i < len && data[i] != '\n' && data[i] != '\r') {
            i++;
        }
        const std::size_t line_end = i;
        while (i < len && (data[i] == '\r' || data[i] == '\n')) {
            i++;
        }

        std::size_t tab = line_start;
        while (tab < line_end && data[tab] != '\t') {
            tab++;
        }
        if (tab == line_start || tab >= line_end) {
            continue;
        }

        std::string jp(data + line_start, tab - line_start);
        std::string en(data + tab + 1, line_end - (tab + 1));
        UnescapeInPlace(jp);
        UnescapeInPlace(en);
        if (jp.empty() || en.empty() || en == "(garbled data)") {
            continue;
        }
        out[std::move(jp)] = std::move(en);
        count++;
    }
    return count;
}

bool LoadTsvFile(const std::string& path, TranslationMap& out) {
    std::wstring wpath;
    if (!Utf8ToWide(path, wpath)) {
        return false;
    }
    std::unique_ptr<FILE, decltype(&std::fclose)> file(
        _wfopen(wpath.c_str(), L"rb"), &std::fclose);
    if (!file) {
        return false;
    }
    if (std::fseek(file.get(), 0, SEEK_END) != 0) {
        return false;
    }
    const long sz = std::ftell(file.get());
    if (sz <= 0) {
        return false;
    }
    if (std::fseek(file.get(), 0, SEEK_SET) != 0) {
        return false;
    }
    std::vector<char> buf(static_cast<std::size_t>(sz));
    const std::size_t n = std::fread(buf.data(), 1, buf.size(), file.get());
    if (n == 0) {
        return false;
    }
    TranslationMap staged;
    const int added = ParseTsvBuffer(buf.data(), n, staged);
    if (added <= 0) {
        return false;
    }
    out = std::move(staged);
    return true;
}

int SplitSpeakerQuote(TranslationMap& map) {
    const std::string_view kaku_open(kOpenQuoteBytes, kCp932CharBytes);
    const std::string_view kaku_close(kCloseQuoteBytes, kCp932CharBytes);

    std::vector<std::pair<std::string, std::string>> adds;
    adds.reserve(map.size() / kSpeakerQuoteReserveDivisor);

    for (const auto& kv : map) {
        const std::string& jp = kv.first;
        const std::string& en = kv.second;
        if (jp.size() < kMinSpeakerQuoteBytes || en.size() < kMinSpeakerQuoteBytes) {
            continue;
        }

        const std::size_t jpOpen = jp.find(kaku_open);
        if (jpOpen == std::string::npos || jpOpen == 0) {
            continue;
        }
        if (std::string_view(jp).substr(jp.size() - kCp932CharBytes) != kaku_close) {
            continue;
        }

        const std::size_t enOpen = en.find(kaku_open);
        if (enOpen == std::string::npos || enOpen == 0) {
            continue;
        }
        if (std::string_view(en).substr(en.size() - kCp932CharBytes) != kaku_close) {
            continue;
        }

        adds.emplace_back(jp.substr(0, jpOpen), en.substr(0, enOpen));
        adds.emplace_back(jp.substr(jpOpen), en.substr(enOpen));
    }

    int added = 0;
    for (auto& p : adds) {
        if (p.first.empty() || p.second.empty()) {
            continue;
        }
        if (map.emplace(std::move(p.first), std::move(p.second)).second) {
            added++;
        }
    }
    return added;
}

std::vector<Segment> SegmentMessage(const std::string& msg,
                                    const TranslationMap& map) {
    std::vector<Segment> out;
    std::size_t pos = 0;
    while (pos < msg.size()) {
        if (auto full_it = map.find(msg.substr(pos)); full_it != map.end()) {
            out.push_back({msg.substr(pos), full_it->second});
            break;
        }

        std::size_t hitLen = 0;
        const std::string* hitEn = nullptr;
        const std::size_t rem = msg.size() - pos;

        if (rem > kCp932CharBytes) {
            for (std::size_t len = (rem - 1u) & ~static_cast<std::size_t>(1u);
                 len >= kCp932CharBytes;
                 len -= kCp932CharBytes) {
                auto it = map.find(msg.substr(pos, len));
                if (it == map.end()) {
                    continue;
                }

                const bool endsAtTerminator =
                    IsCp932Terminator(
                        static_cast<unsigned char>(msg[pos + len - kCp932CharBytes]),
                        static_cast<unsigned char>(msg[pos + len - 1]));
                const bool followedByEntryStart =
                    (pos + len + kCp932CharBytes <= msg.size()) &&
                    IsCp932EntryStart(static_cast<unsigned char>(msg[pos + len]),
                                      static_cast<unsigned char>(msg[pos + len + 1]));
                const bool followedByTerminator =
                    (pos + len + kCp932CharBytes <= msg.size()) &&
                    IsCp932Terminator(static_cast<unsigned char>(msg[pos + len]),
                                      static_cast<unsigned char>(msg[pos + len + 1]));
                if (!endsAtTerminator && !followedByEntryStart && !followedByTerminator) {
                    continue;
                }

                hitLen = len;
                hitEn = &it->second;
                break;
            }
        }

        if (hitLen == 0) {
            const unsigned char b = static_cast<unsigned char>(msg[pos]);
            pos += (IsCp932LeadByte(b) && pos + 1u < msg.size()) ? kCp932CharBytes : 1u;
            continue;
        }
        out.push_back({msg.substr(pos, hitLen), *hitEn});
        pos += hitLen;
    }
    return out;
}

std::string ReconstructJpFromBuffers(const char* buf38, std::size_t buf38_cap,
                                     const char* buf3c, std::size_t buf3c_cap,
                                     int opcount) {
    std::string jp;
    if (!buf38 || !buf3c || opcount <= 0) {
        return jp;
    }
    if (static_cast<std::size_t>(opcount) > buf3c_cap) {
        return jp;
    }
    jp.reserve(static_cast<std::size_t>(opcount) * kCp932CharBytes);
    std::size_t byte_pos = 0;
    for (int i = 0; i < opcount; i++) {
        const unsigned char op = static_cast<unsigned char>(buf3c[i]);
        if (op == kBuf3cSingleByteTextOpcode) {
            if (byte_pos >= buf38_cap) {
                break;
            }
            jp.push_back(buf38[byte_pos++]);
            continue;
        }
        if (op == kBuf3cDoubleByteTextOpcode) {
            if (byte_pos + 1 >= buf38_cap) {
                break;
            }
            jp.push_back(buf38[byte_pos]);
            jp.push_back(buf38[byte_pos + 1]);
            byte_pos += kCp932CharBytes;
        }
    }
    return jp;
}

int CountCp932Glyphs(const std::string& s) noexcept {
    int n = 0;
    for (std::size_t i = 0; i + 1 < s.size();) {
        const unsigned char a = static_cast<unsigned char>(s[i]);
        if (IsCp932LeadByte(a)) {
            n++;
            i += kCp932CharBytes;
        } else {
            i += 1;
        }
    }
    return n;
}

std::string FlattenEnToAscii(const std::string& en) {
    std::string out;
    out.reserve(en.size());
    for (std::size_t i = 0; i < en.size(); i++) {
        const unsigned char c = static_cast<unsigned char>(en[i]);
        if (c >= kAsciiPrintableMin && c <= kAsciiPrintableMax) {
            out += static_cast<char>(c);
            continue;
        }
        if (c == kCp932PunctLead && i + 1 < en.size()) {
            const unsigned char c2 = static_cast<unsigned char>(en[i + 1]);
            switch (c2) {
            case kTrailOpenCornerQuote:
            case kTrailCloseCornerQuote:
            case kTrailOpenHollowQuote:
            case kTrailCloseHollowQuote:
            case kTrailLeftDoubleQuote:
            case kTrailRightDoubleQuote:
                out += '"';
                break;
            case kTrailLeftSingleQuote:
            case kTrailRightSingleQuote:
                out += '\'';
                break;
            case kTrailPeriod:
                out += '.';
                break;
            case kTrailIdeographicComma:
                out += ',';
                break;
            case kTrailFullwidthExclamation:
                out += '!';
                break;
            case kTrailFullwidthQuestion:
                out += '?';
                break;
            case kTrailWaveDash:
                out += '~';
                break;
            case kTrailEllipsis:
                out += "...";
                break;
            case kTrailTwoDotLeader:
                out += "..";
                break;
            case kTrailHorizontalBar:
                out += "--";
                break;
            case kTrailFullwidthMinus:
            case kTrailHyphen:
                out += '-';
                break;
            case kTrailIdeographicSpace:
            default:
                out += ' ';
                break;
            }
            i++;
            continue;
        }
        if (IsCp932LeadByte(c) && i + 1 < en.size()) {
            i++;
        }
    }
    return out;
}

void SpreadEnAcrossSlots(const std::string& en, int slots, int chars_per_slot,
                         std::vector<std::string>& out) {
    if (slots <= 0 || chars_per_slot <= 0) {
        return;
    }
    const int budget = slots * chars_per_slot;
    const int take = static_cast<int>(en.size()) < budget
                         ? static_cast<int>(en.size())
                         : budget;
    int produced = 0;
    for (int i = 0; i + chars_per_slot <= take; i += chars_per_slot) {
        out.emplace_back(en.substr(static_cast<std::size_t>(i),
                                   static_cast<std::size_t>(chars_per_slot)));
        produced++;
    }
    const int leftover = take - produced * chars_per_slot;
    if (leftover > 0) {
        std::string last = en.substr(static_cast<std::size_t>(produced * chars_per_slot),
                                     static_cast<std::size_t>(leftover));
        last.append(static_cast<std::size_t>(chars_per_slot - leftover), ' ');
        out.push_back(std::move(last));
        produced++;
    }
    const std::string pad(static_cast<std::size_t>(chars_per_slot), ' ');
    for (int i = produced; i < slots; i++) {
        out.push_back(pad);
    }
}

void ResplitSpeakerQuote(std::vector<Segment>& segs,
                         const TranslationMap& map) {
    const std::string_view kaku_open(kOpenQuoteBytes, kCp932CharBytes);
    std::vector<Segment> out;
    out.reserve(segs.size() * kResplitReserveMultiplier);
    for (auto& seg : segs) {
        const std::size_t open = seg.jp.find(kaku_open);
        if (open == std::string::npos || open == 0) {
            out.push_back(std::move(seg));
            continue;
        }
        std::string speaker_jp = seg.jp.substr(0, open);
        std::string quote_jp = seg.jp.substr(open);

        // 1. Authoritative per-line split when seg.en carries `「` framing:
        //    preserves both homograph speaker names ("Ai" vs prose "Love") and
        //    context-specific translations of identical short quotes ("「え？」").
        const std::size_t en_kaku = seg.en.find(kaku_open);
        if (en_kaku != std::string::npos && en_kaku > 0u) {
            out.push_back({std::move(speaker_jp), seg.en.substr(0u, en_kaku)});
            out.push_back({std::move(quote_jp), seg.en.substr(en_kaku)});
            continue;
        }

        // 2. Known speaker prefix at the start of seg.en (e.g. `Mio "Morning."`).
        auto sit = map.find(speaker_jp);
        if (sit != map.end() && !sit->second.empty() &&
            seg.en.rfind(sit->second, 0u) == 0u) {
            std::string quote_en = seg.en.substr(sit->second.size());
            if (!quote_en.empty()) {
                out.push_back({std::move(speaker_jp), sit->second});
                out.push_back({std::move(quote_jp), std::move(quote_en)});
                continue;
            }
        }

        // 3. ASCII quote delimiter fallback (`Mystery"Who's there?"`).
        const std::size_t en_quote = seg.en.find('"');
        if (en_quote != std::string::npos && en_quote > 0u) {
            out.push_back({std::move(speaker_jp), seg.en.substr(0u, en_quote)});
            out.push_back({std::move(quote_jp), seg.en.substr(en_quote)});
            continue;
        }

        // 4. Last-resort independent map lookup when seg.en lacks quote markers.
        auto qit = map.find(quote_jp);
        if (sit != map.end() && qit != map.end()) {
            out.push_back({std::move(speaker_jp), sit->second});
            out.push_back({std::move(quote_jp), qit->second});
            continue;
        }

        out.push_back(std::move(seg));
    }
    segs = std::move(out);
}

std::vector<PlacedSeg>
ComputePackPlan(const std::string& jp, const TranslationMap& map,
                int chars_per_slot) {
    if (chars_per_slot <= 0) {
        return {};
    }
    auto segs = SegmentMessage(jp, map);
    ResplitSpeakerQuote(segs, map);
    Layout L = LayOutSegments(jp, segs);
    return ComputePackPlanInternal(segs, L, map, chars_per_slot);
}

void BuildRenderPlan(const std::string& jp, const TranslationMap& map,
                     int chars_per_slot,
                     std::vector<std::string>& chunks) {
    chunks.clear();
    if (chars_per_slot <= 0) {
        return;
    }
    auto segs = SegmentMessage(jp, map);
    ResplitSpeakerQuote(segs, map);

    Layout L = LayOutSegments(jp, segs);

    const std::string blank(static_cast<std::size_t>(chars_per_slot), ' ');
    chunks.assign(L.regions.size(), blank);

    auto plan = ComputePackPlanInternal(segs, L, map, chars_per_slot);
    if (PlanFits(plan, L.regions.size()) && !plan.empty()) {
        for (const auto& p : plan) {
            std::vector<std::string> spread;
            SpreadEnAcrossSlots(p.en, static_cast<int>(p.en_slots), chars_per_slot, spread);
            for (std::size_t i = 0; i < spread.size() && p.place_at + i < chunks.size(); i++) {
                chunks[p.place_at + i] = std::move(spread[i]);
            }
        }
        return;
    }

    for (std::size_t s = 0; s < segs.size(); s++) {
        if (L.seg_start[s] == SIZE_MAX) {
            continue;
        }
        const std::size_t start = L.seg_start[s];
        const std::size_t ext_slots = ExtendedSlotsForSeg(L, s);
        if (L.regions[start].is_hidden) {
            continue;
        }
        std::string en = FlattenEnToAscii(segs[s].en);
        std::vector<std::string> spread;
        SpreadEnAcrossSlots(en, static_cast<int>(ext_slots), chars_per_slot, spread);
        for (std::size_t i = 0; i < spread.size() && i < ext_slots; i++) {
            chunks[start + i] = std::move(spread[i]);
        }
    }
}

std::vector<OverflowedSegment>
DetectOverflows(const std::string& jp, const TranslationMap& map,
                int chars_per_slot) {
    std::vector<OverflowedSegment> out;
    if (chars_per_slot <= 0) {
        return out;
    }
    auto segs = SegmentMessage(jp, map);
    ResplitSpeakerQuote(segs, map);

    Layout L = LayOutSegments(jp, segs);

    auto plan = ComputePackPlanInternal(segs, L, map, chars_per_slot);
    if (PlanFits(plan, L.regions.size())) {
        return out;
    }

    for (std::size_t s = 0; s < segs.size(); s++) {
        if (L.seg_start[s] == SIZE_MAX) {
            continue;
        }
        if (L.regions[L.seg_start[s]].is_hidden) {
            continue;
        }
        const std::size_t ext_slots = ExtendedSlotsForSeg(L, s);
        std::string en = FlattenEnToAscii(segs[s].en);
        const int needed = static_cast<int>(en.size());
        const int budget = static_cast<int>(ext_slots) * chars_per_slot;
        if (needed > budget) {
            out.push_back({segs[s].jp, std::move(en),
                           static_cast<int>(ext_slots),
                           needed});
        }
    }
    return out;
}

int ComputeAutoFitCharsPerSlot(const std::string& jp,
                               const TranslationMap& map,
                               int min_cps, int max_cps) {
    if (max_cps < min_cps) {
        return min_cps;
    }
    for (int cps = min_cps; cps <= max_cps; cps++) {
        if (DetectOverflows(jp, map, cps).empty()) {
            return cps;
        }
    }
    return max_cps;
}

EnglishLine ReconstructEnglish(const std::string& jp, const TranslationMap& map) {
    EnglishLine out;
    auto segs = SegmentMessage(jp, map);
    ResplitSpeakerQuote(segs, map);
    if (segs.empty()) {
        return out;
    }

    std::size_t body_start = 0;
    if (segs.size() >= kMinSpeakerPlusBodySegments &&
        map.find(segs[0].jp) != map.end() &&
        StartsWithCp932Pair(segs[1].jp, kOpenQuotePair)) {
        out.speaker       = CollapseSpaces(FlattenEnToAscii(segs[0].en));
        out.speaker_slots = CountCp932Glyphs(segs[0].jp);
        body_start        = 1;
    }

    std::string body;
    for (std::size_t i = body_start; i < segs.size(); i++) {
        std::string e = FlattenEnToAscii(segs[i].en);
        if (e.empty()) {
            continue;
        }
        if (!body.empty()) {
            body += ' ';
        }
        body += e;
    }
    out.body  = CollapseSpaces(body);
    out.valid = !out.body.empty();
    return out;
}

// ── Calibrated Overlay Geometry & Dynamic Font Fitting ────────────────

OverlayBoxMetrics ComputeOverlayBoxMetrics(int client_w, int client_h) noexcept {
    const int safe_w = std::max(0, client_w);
    const int safe_h = std::max(0, client_h);
    OverlayBoxMetrics m;
    m.speaker_left   = static_cast<int>(kOvlBodyLeftFrac * safe_w);
    m.speaker_right  = static_cast<int>(kOvlBodyRightFrac * safe_w);
    m.speaker_top    = static_cast<int>(kOvlSpkTopFrac * safe_h);
    m.speaker_bottom = static_cast<int>(kOvlBodyTopFrac * safe_h);
    m.body_left      = m.speaker_left;
    m.body_right     = m.speaker_right;
    m.body_top       = m.speaker_bottom;
    m.body_bottom    = static_cast<int>(kOvlBodyBotFrac * safe_h);
    m.min_font_px    = OverlayFontBank::kMinFontPx;
    const int raw_px = static_cast<int>(kOvlBodyFontFrac * safe_h + 0.5);
    m.base_font_px   = std::clamp(
        raw_px, OverlayFontBank::kMinFontPx, OverlayFontBank::kMaxFontPx);
    return m;
}

std::wstring Cp932ToWideString(std::string_view cp932) {
    if (cp932.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        kCp932CodePage, 0, cp932.data(), static_cast<int>(cp932.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    const int written = MultiByteToWideChar(
        kCp932CodePage, 0, cp932.data(), static_cast<int>(cp932.size()),
        wide.data(), needed);
    if (written <= 0) {
        return {};
    }
    wide.resize(static_cast<std::size_t>(written));
    return wide;
}

struct OverlayFontBank::Impl {
    std::array<HFONT, static_cast<std::size_t>(kMaxFontPx - kMinFontPx + 1)> fonts{};

    ~Impl() { Clear(); }

    void Clear() noexcept {
        for (HFONT& hf : fonts) {
            if (hf != nullptr) {
                DeleteObject(hf);
                hf = nullptr;
            }
        }
    }

    HFONT Get(int px) noexcept {
        const int clamped = std::clamp(px, kMinFontPx, kMaxFontPx);
        const auto idx = static_cast<std::size_t>(clamped - kMinFontPx);
        if (fonts[idx] != nullptr) {
            return fonts[idx];
        }
        LOGFONTW lf{};
        lf.lfHeight = -clamped;
        lf.lfWeight = FW_BOLD;
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfOutPrecision = OUT_TT_PRECIS;
        lf.lfClipPrecision = CLIP_DEFAULT_PRECIS;
        lf.lfQuality = ANTIALIASED_QUALITY;
        lf.lfPitchAndFamily = VARIABLE_PITCH | FF_SWISS;
        wcscpy_s(lf.lfFaceName, L"Segoe UI");
        fonts[idx] = CreateFontIndirectW(&lf);
        return fonts[idx];
    }
};

OverlayFontBank::OverlayFontBank() : impl_(std::make_unique<Impl>()) {}
OverlayFontBank::~OverlayFontBank() = default;
OverlayFontBank::OverlayFontBank(OverlayFontBank&&) noexcept = default;
OverlayFontBank& OverlayFontBank::operator=(OverlayFontBank&&) noexcept = default;

void OverlayFontBank::Clear() noexcept {
    if (impl_) {
        impl_->Clear();
    }
}

HFONT OverlayFontBank::GetFont(int em_height_px) noexcept {
    return impl_ ? impl_->Get(em_height_px) : nullptr;
}

int OverlayFontBank::FitBodyFontPx(HDC measure_dc,
                                   std::wstring_view body_wide,
                                   int client_w,
                                   int client_h,
                                   int* out_measured_height_px) noexcept {
    const OverlayBoxMetrics m = ComputeOverlayBoxMetrics(client_w, client_h);
    const int box_w = m.body_right - m.body_left;
    const int box_h = m.body_bottom - m.body_top;
    if (!impl_ || measure_dc == nullptr || body_wide.empty() || box_w <= 0 || box_h <= 0) {
        if (out_measured_height_px != nullptr) {
            *out_measured_height_px = 0;
        }
        return m.base_font_px;
    }

    constexpr UINT kMeasureFmt = DT_CALCRECT | DT_WORDBREAK | DT_LEFT | DT_TOP |
                                 DT_NOPREFIX | DT_EXTERNALLEADING;

    auto measure_at = [&](int px) -> int {
        HFONT hf = impl_->Get(px);
        HGDIOBJ saved = hf ? SelectObject(measure_dc, hf) : nullptr;
        RECT rc{0, 0, box_w, 0};
        const int drawn_h = DrawTextW(
            measure_dc, body_wide.data(), static_cast<int>(body_wide.size()),
            &rc, kMeasureFmt);
        if (saved != nullptr) {
            SelectObject(measure_dc, saved);
        }
        return std::max(drawn_h, static_cast<int>(rc.bottom - rc.top));
    };

    const int base_measured = measure_at(m.base_font_px);
    if (base_measured <= box_h) {
        if (out_measured_height_px != nullptr) {
            *out_measured_height_px = base_measured;
        }
        return m.base_font_px;
    }

    int lo = m.min_font_px;
    int hi = m.base_font_px - 1;
    int best_px = m.min_font_px;
    int best_h = measure_at(m.min_font_px);
    while (lo <= hi) {
        const int mid = lo + (hi - lo) / 2;
        const int mh = measure_at(mid);
        if (mh <= box_h) {
            best_px = mid;
            best_h = mh;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    if (out_measured_height_px != nullptr) {
        *out_measured_height_px = best_h;
    }
    return best_px;
}

// ── TranslationSession (PIMPL) ─────────────────────────────────────────

struct TranslationSession::Impl {
    int                      passes_per_glyph  = kDefaultPassesPerGlyph;
    int                      min_cps           = kDefaultMinCharsPerSlot;
    int                      max_cps           = kDefaultMaxCharsPerSlot;
    TranslationMap           map;
    bool                     loaded            = false;
    SessionStats             stats{};

    std::uint32_t            cur_hash          = 0u;
    int                      cur_call_count    = 0;
    int                      cur_cps           = kDefaultMinCharsPerSlot;
    int                      cur_max_idx       = -1;
    int                      cur_oor_glyphs    = 0;
    bool                     cur_has_overlay   = false;
    int                      cur_speaker_slots = 0;
    std::string              cur_jp;
    std::string              cur_speaker;
    std::string              cur_body;
    std::vector<std::string> cur_chunks;

    void ResetTurn() noexcept {
        cur_hash          = 0u;
        cur_call_count    = 0;
        cur_cps           = min_cps;
        cur_max_idx       = -1;
        cur_oor_glyphs    = 0;
        cur_has_overlay   = false;
        cur_speaker_slots = 0;
        cur_jp.clear();
        cur_speaker.clear();
        cur_body.clear();
        cur_chunks.clear();
    }
};

TranslationSession::TranslationSession(int passes_per_glyph,
                                       int min_chars_per_slot,
                                       int max_chars_per_slot)
    : impl_(std::make_unique<Impl>()) {
    impl_->passes_per_glyph = std::max(1, passes_per_glyph);
    impl_->min_cps          = std::max(1, min_chars_per_slot);
    impl_->max_cps          = std::max(impl_->min_cps, max_chars_per_slot);
    impl_->cur_cps          = impl_->min_cps;
}

TranslationSession::~TranslationSession() = default;
TranslationSession::TranslationSession(TranslationSession&&) noexcept = default;
TranslationSession& TranslationSession::operator=(TranslationSession&&) noexcept = default;

bool TranslationSession::LoadTsvFile(const std::string& utf8_path) {
    if (!impl_) {
        return false;
    }
    TranslationMap staged;
    if (!translator_logic::LoadTsvFile(utf8_path, staged)) {
        return false;
    }
    const int base_entries = static_cast<int>(staged.size());
    const int splits = SplitSpeakerQuote(staged);
    impl_->map = std::move(staged);
    impl_->loaded = !impl_->map.empty();
    impl_->stats = {};
    impl_->stats.loaded_entries = base_entries;
    impl_->stats.speaker_quote_splits = splits;
    impl_->ResetTurn();
    return impl_->loaded;
}

bool TranslationSession::LoadTsvBuffer(const char* data, std::size_t len) {
    if (!impl_ || data == nullptr || len == 0u) {
        return false;
    }
    TranslationMap staged;
    const int parsed = ParseTsvBuffer(data, len, staged);
    if (parsed <= 0 || staged.empty()) {
        return false;
    }
    const int splits = SplitSpeakerQuote(staged);
    impl_->map = std::move(staged);
    impl_->loaded = true;
    impl_->stats = {};
    impl_->stats.loaded_entries = parsed;
    impl_->stats.speaker_quote_splits = splits;
    impl_->ResetTurn();
    return true;
}

void TranslationSession::Clear() noexcept {
    if (!impl_) {
        return;
    }
    impl_->map.clear();
    impl_->loaded = false;
    impl_->stats = {};
    impl_->ResetTurn();
}

void TranslationSession::ResetTurnState() noexcept {
    if (impl_) {
        impl_->ResetTurn();
    }
}

bool TranslationSession::IsLoaded() const noexcept {
    return impl_ && impl_->loaded;
}

std::size_t TranslationSession::EntryCount() const noexcept {
    return impl_ ? impl_->map.size() : 0u;
}

SessionStats TranslationSession::GetStats() const noexcept {
    return impl_ ? impl_->stats : SessionStats{};
}

GlyphDecision TranslationSession::OnCp932Glyph(const char* buf38,
                                               std::size_t msg_len,
                                               const char* buf3c,
                                               std::size_t opc_len) {
    GlyphDecision dec;
    if (!impl_ || !impl_->loaded || !buf38 || !buf3c ||
        msg_len == 0u || opc_len == 0u) {
        return dec;
    }

    const std::uint32_t raw_h = Fnv1a32(buf38, msg_len) ^
                                Fnv1a32(buf3c, opc_len) ^
                                static_cast<std::uint32_t>(opc_len);
    const std::uint32_t h = raw_h ? raw_h : 1u;

    if (h != impl_->cur_hash) {
        dec.is_new_message = true;
        if (impl_->cur_hash != 0u) {
            dec.prev_had_message     = true;
            dec.prev_had_translation = impl_->cur_has_overlay;
            dec.prev_max_slot_index  = impl_->cur_max_idx;
            dec.prev_total_slots     = static_cast<int>(impl_->cur_chunks.size());
            dec.prev_oor_glyphs      = impl_->cur_oor_glyphs;
        }

        impl_->cur_hash       = h;
        impl_->cur_call_count = 0;
        impl_->cur_max_idx    = -1;
        impl_->cur_oor_glyphs = 0;

        impl_->cur_jp = ReconstructJpFromBuffers(
            buf38, msg_len, buf3c, opc_len, static_cast<int>(opc_len));
        impl_->cur_cps = ComputeAutoFitCharsPerSlot(
            impl_->cur_jp, impl_->map, impl_->min_cps, impl_->max_cps);
        BuildRenderPlan(
            impl_->cur_jp, impl_->map, impl_->cur_cps, impl_->cur_chunks);

        const EnglishLine el = ReconstructEnglish(impl_->cur_jp, impl_->map);
        impl_->cur_has_overlay   = el.valid;
        impl_->cur_speaker_slots = el.speaker_slots;
        impl_->cur_speaker       = el.speaker;
        impl_->cur_body          = el.body;

        if (el.valid) {
            impl_->stats.plan_builds++;
        } else {
            impl_->stats.plan_misses++;
        }

        dec.reconstructed_jp = impl_->cur_jp;
        dec.speaker_en       = impl_->cur_speaker;
        dec.body_en          = impl_->cur_body;
        dec.plan_chunks      = impl_->cur_chunks;
    }

    impl_->cur_call_count++;
    const int idx = (impl_->cur_call_count - 1) / impl_->passes_per_glyph;
    if (idx > impl_->cur_max_idx) {
        impl_->cur_max_idx = idx;
    }

    dec.message_hash    = impl_->cur_hash;
    dec.slot_index      = idx;
    dec.total_slots     = static_cast<int>(impl_->cur_chunks.size());
    dec.chars_per_slot  = impl_->cur_cps;
    dec.has_translation = impl_->cur_has_overlay;
    dec.speaker_slots   = impl_->cur_speaker_slots;

    if (!impl_->cur_has_overlay) {
        dec.blank_width = 0u;
        return dec;
    }

    if (impl_->cur_chunks.empty() || idx < 0 ||
        static_cast<std::size_t>(idx) >= impl_->cur_chunks.size()) {
        impl_->cur_oor_glyphs++;
        impl_->stats.out_of_range_glyphs++;
        dec.blank_width = kOutOfRangeBlankWidth;
        return dec;
    }

    const std::string& chunk = impl_->cur_chunks[static_cast<std::size_t>(idx)];
    if (chunk.empty()) {
        dec.blank_width = 0u;
        return dec;
    }

    impl_->stats.glyph_substitutions++;
    dec.blank_width = chunk.size();
    return dec;
}

}  // namespace translator_logic
