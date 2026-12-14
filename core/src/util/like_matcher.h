/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "util/omni_exception.h"

namespace omniruntime::like {

inline bool IsAscii(std::string_view value)
{
    return std::all_of(value.begin(), value.end(), [](unsigned char c) { return c < 0x80; });
}

// Requires a valid UTF-8 leading byte.
inline size_t Utf8SequenceLength(unsigned char lead)
{
    if (lead < 0x80) {
        return 1;
    }
    if (lead < 0xe0) {
        return 2;
    }
    return lead < 0xf0 ? 3 : 4;
}

inline std::optional<size_t> Utf8CodePointCount(std::string_view value)
{
    if (IsAscii(value)) {
        return value.size();
    }

    size_t count = 0;
    for (size_t offset = 0; offset < value.size(); ++count) {
        const auto lead = static_cast<unsigned char>(value[offset]);
        if (lead < 0x80) {
            ++offset;
            continue;
        }
        if (lead < 0xc2 || lead > 0xf4) {
            return std::nullopt;
        }
        const size_t length = Utf8SequenceLength(lead);
        if (value.size() - offset < length) {
            return std::nullopt;
        }
        const auto second = static_cast<unsigned char>(value[offset + 1]);
        if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second >= 0xa0) ||
            (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second >= 0x90)) {
            return std::nullopt;
        }
        for (size_t i = 1; i < length; ++i) {
            if ((static_cast<unsigned char>(value[offset + i]) & 0xc0) != 0x80) {
                return std::nullopt;
            }
        }
        offset += length;
    }
    return count;
}

inline std::string_view NormalizeEscape(std::string_view escape)
{
    // Preserve a literal space and accept the trailing padding used for CHAR escapes.
    if (escape != " ") {
        while (!escape.empty() && escape.back() == ' ') {
            escape.remove_suffix(1);
        }
    }
    if (Utf8CodePointCount(escape) != 1) {
        OMNI_USER_FAIL("Escape string must be a single character");
    }
    return escape;
}

inline void ValidatePatternEscapes(std::string_view pattern, std::string_view escape)
{
    for (size_t pos = pattern.find(escape); pos != std::string_view::npos; pos = pattern.find(escape, pos)) {
        pos += escape.size();
        if (pos == pattern.size()) {
            OMNI_USER_FAIL("Escape character must not be the last character in a LIKE pattern");
        }
        if (pattern.substr(pos, escape.size()) == escape) {
            pos += escape.size();
        } else if (pattern[pos] == '%' || pattern[pos] == '_') {
            ++pos;
        } else {
            OMNI_USER_FAIL("Escape character must be followed by '%', '_' or the escape character itself");
        }
    }
}

// Each segment must match after the previous one, with any anchored ends reserved up front.
template <typename SegmentAt>
bool MatchLiteralSegments(std::string_view value, size_t count, bool leadingPercent, bool trailingPercent,
    SegmentAt segmentAt)
{
    if (count == 0) {
        return leadingPercent || value.empty();
    }
    if (count == 1 && !leadingPercent && !trailingPercent) {
        return value == segmentAt(0);
    }

    size_t begin = 0;
    size_t end = count;
    if (!leadingPercent) {
        const auto prefix = segmentAt(begin++);
        if (value.substr(0, prefix.size()) != prefix) {
            return false;
        }
        value.remove_prefix(prefix.size());
    }
    if (!trailingPercent) {
        const auto suffix = segmentAt(--end);
        if (value.size() < suffix.size() || value.substr(value.size() - suffix.size()) != suffix) {
            return false;
        }
        value.remove_suffix(suffix.size());
    }
    for (size_t i = begin; i < end; ++i) {
        const auto literal = segmentAt(i);
        const size_t match = value.find(literal);
        if (match == std::string_view::npos) {
            return false;
        }
        value.remove_prefix(match + literal.size());
    }
    return true;
}

struct EscapedLiteralPattern {
    std::string literals;
    std::vector<std::pair<size_t, size_t>> segments;
    bool leadingPercent = false;
    bool trailingPercent = false;

    bool Match(std::string_view value) const
    {
        return MatchLiteralSegments(value, segments.size(), leadingPercent, trailingPercent, [this](size_t i) {
            return std::string_view(literals).substr(segments[i].first, segments[i].second);
        });
    }
};

// Called only when the pattern contains the escape sequence. Unescaped '_' mixed with
// literals still uses the caller's general matcher.
inline std::optional<EscapedLiteralPattern> PrepareEscapedLiterals(std::string_view pattern, std::string_view escape)
{
    if (escape.empty() || !Utf8CodePointCount(pattern) || !Utf8CodePointCount(escape)) {
        return std::nullopt;
    }
    EscapedLiteralPattern prepared;
    prepared.literals.reserve(pattern.size());
    size_t segmentStart = 0;
    auto finishSegment = [&] {
        if (segmentStart != prepared.literals.size()) {
            prepared.segments.emplace_back(segmentStart, prepared.literals.size() - segmentStart);
            segmentStart = prepared.literals.size();
        }
    };
    for (size_t i = 0; i < pattern.size();) {
        if (pattern.substr(i, escape.size()) == escape) {
            i += escape.size();
            if (i == pattern.size()) {
                prepared.literals += escape;
                prepared.trailingPercent = false;
                break;
            }
            const size_t length = Utf8SequenceLength(static_cast<unsigned char>(pattern[i]));
            prepared.literals += pattern.substr(i, length);
            i += length;
            prepared.trailingPercent = false;
        } else if (pattern[i] == '%') {
            finishSegment();
            prepared.leadingPercent |= i == 0;
            prepared.trailingPercent = true;
            ++i;
        } else if (pattern[i] == '_') {
            return std::nullopt;
        } else {
            prepared.literals += pattern[i++];
            prepared.trailingPercent = false;
        }
    }
    finishSegment();
    return prepared;
}

inline const std::optional<EscapedLiteralPattern>& GetEscapedLiterals(std::string_view pattern, std::string_view escape)
{
    struct Entry {
        std::string pattern;
        std::string escape;
        std::optional<EscapedLiteralPattern> prepared;
    };
    constexpr size_t kCacheSize = 8;
    static thread_local std::vector<Entry> cache;
    for (const auto& entry : cache) {
        if (entry.pattern == pattern && entry.escape == escape) {
            return entry.prepared;
        }
    }
    auto prepared = PrepareEscapedLiterals(pattern, escape);
    if (cache.size() == kCacheSize) {
        cache.erase(cache.begin());
    }
    return cache.emplace_back(Entry{std::string(pattern), std::string(escape), std::move(prepared)}).prepared;
}

// The optional result preserves the caller's regex path for unsupported shapes or invalid UTF-8.
inline std::optional<bool> TryMatchPlain(std::string_view value, std::string_view pattern,
    std::string_view escape)
{
    using std::string_view;
    if (!escape.empty() && pattern.find(escape) != string_view::npos) {
        ValidatePatternEscapes(pattern, escape);
        const auto& prepared = GetEscapedLiterals(pattern, escape);
        if (!prepared || !Utf8CodePointCount(value)) {
            return std::nullopt;
        }
        return prepared->Match(value);
    }

    const size_t firstPercent = pattern.find('%');
    const size_t firstSingle = pattern.find('_');
    if (firstSingle != string_view::npos && pattern.find_first_not_of("_%") != string_view::npos) {
        return std::nullopt;
    }
    const auto length = Utf8CodePointCount(value);
    if (!length || !Utf8CodePointCount(pattern)) {
        return std::nullopt;
    }
    if (firstPercent == string_view::npos && firstSingle == string_view::npos) {
        return value == pattern;
    }
    if (firstSingle != string_view::npos) {
        const size_t required = std::count(pattern.begin(), pattern.end(), '_');
        return firstPercent == string_view::npos ? *length == required : *length >= required;
    }

    const size_t suffixStart = pattern.rfind('%') + 1;
    const auto prefix = pattern.substr(0, firstPercent);
    const auto suffix = pattern.substr(suffixStart);
    if (value.size() < prefix.size() + suffix.size() || value.substr(0, prefix.size()) != prefix ||
        value.substr(value.size() - suffix.size()) != suffix) {
        return false;
    }
    value.remove_prefix(prefix.size());
    value.remove_suffix(suffix.size());

    auto middle = pattern.substr(firstPercent, suffixStart - firstPercent);
    size_t start = middle.find_first_not_of('%');
    while (start != string_view::npos) {
        // The last '%' is still part of middle, so every literal has a delimiter.
        const size_t end = middle.find('%', start);
        const auto literal = middle.substr(start, end - start);
        const size_t match = value.find(literal);
        if (match == string_view::npos) {
            return false;
        }
        value.remove_prefix(match + literal.size());
        start = middle.find_first_not_of('%', end);
    }
    return true;
}

} // namespace omniruntime::like
