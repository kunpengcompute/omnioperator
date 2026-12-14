/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink REGEXP function
 */

#include "FlinkRegexp.h"

#include <memory>
#include <string>
#include <vector>
#include <re2/re2.h>
#include <unicode/regex.h>

namespace omniruntime::vectorization {

namespace {
// Java's default predefined classes are ASCII. ICU's are Unicode even without (?U).
std::string_view AsciiClass(char escape)
{
    switch (escape) {
        case 'd': return "[0-9]";
        case 'D': return "[^0-9]";
        case 'w': return "[a-zA-Z_0-9]";
        case 'W': return "[^a-zA-Z_0-9]";
        case 's': return R"([\x09-\x0d\x20])";
        case 'S': return R"([^\x09-\x0d\x20])";
        default: return {};
    }
}

struct PatternFlags {
    bool unicodeClasses = false;
    bool comments = false;
    bool multiline = false;
};

// Translate Java's U flag (Unicode character classes) to ICU's implicit Unicode mode.
// Keep the other inline flags, including scoped forms such as (?m:...).
size_t AppendFlags(std::string_view pattern, size_t begin, std::string &out, PatternFlags &flags)
{
    if (pattern.substr(begin, 2) != "(?") {
        return begin;
    }
    const size_t end = pattern.find_first_not_of("idmsuxU-", begin + 2);
    if (end == begin + 2 || end == pattern.npos || (pattern[end] != ')' && pattern[end] != ':')) {
        return begin;
    }
    out += "(?";
    bool enabled = true;
    for (size_t j = begin + 2; j < end; ++j) {
        const char flag = pattern[j];
        if (flag == '-') {
            enabled = false;
        } else if (flag == 'U') {
            flags.unicodeClasses = enabled;
        } else if (flag == 'x') {
            flags.comments = enabled;
        } else if (flag == 'm') {
            flags.multiline = enabled;
        }
        out += flag == 'U' ? 'u' : flag;
    }
    out += pattern[end];
    return end;
}

// Only route genuine end anchors to ICU. Preserve escaped, quoted and character-class dollars.
bool BuildAnchoredPattern(std::string_view pattern, std::string &out)
{
    if (pattern.find('$') == std::string_view::npos) {
        return false;
    }
    bool hasAnchor = false;
    bool quoted = false;
    PatternFlags flags;
    std::vector<PatternFlags> enclosingFlags;
    size_t classDepth = 0;
    size_t firstClassElement = 0;
    for (size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (quoted) {
            out += c;
            if (c == '\\' && i + 1 < pattern.size() && pattern[i + 1] == 'E') {
                out += pattern[++i];
                quoted = false;
            }
        } else if (flags.comments && c == '#') {
            const auto end = pattern.find_first_of("\r\n", i);
            out.append(pattern.substr(i, end - i));
            if (end == pattern.npos) {
                break;
            }
            i = end - 1;
        } else if (c == '\\' && i + 1 < pattern.size()) {
            const char escape = pattern[++i];
            quoted = escape == 'Q';
            const auto ascii = AsciiClass(escape);
            if (ascii.empty() || flags.unicodeClasses) {
                out.append(pattern.substr(i - 1, 2));
            } else {
                out.append(ascii);
            }
        } else if (c == '[') {
            ++classDepth;
            firstClassElement = i + 1;
            if (firstClassElement < pattern.size() && pattern[firstClassElement] == '^') {
                ++firstClassElement;
            }
            out += c;
        } else if (classDepth != 0) {
            if (c == ']' && i != firstClassElement) {
                --classDepth;
            }
            out += c;
        } else if (c == '(') {
            auto nested = flags;
            const size_t end = AppendFlags(pattern, i, out, nested);
            if (end == i || pattern[end] == ':') {
                enclosingFlags.push_back(flags);
            }
            if (end == i) {
                out += c;
            }
            flags = nested;
            i = end;
        } else if (c == ')' && !enclosingFlags.empty()) {
            flags = enclosingFlags.back();
            enclosingFlags.pop_back();
            out += c;
        } else if (c == '$') {
            // ICU also treats VT and FF as line endings; Java allows only LF, CR, CRLF, NEL, LS and PS.
            out += R"((?:$(?![\x0b\x0c])))";
            hasAnchor = true;
        } else if (c == '.') {
            out += R"((?:.|[\x0b\x0c]))";
        } else if (c == '^') {
            // Java multiline ^ requires a character after the line start, including for empty input.
            out += flags.multiline ? R"((?:^(?<![\x0b\x0c])(?!\z)))" : "^";
        } else {
            out += c;
        }
    }
    return hasAnchor;
}

class CachedFlinkRegex {
public:
    bool Find(std::string_view text, std::string_view pattern)
    {
        if (pattern_ != pattern) {
            Compile(pattern);
        }
        if (re2_) {
            return RE2::PartialMatch(re2::StringPiece(text.data(), text.size()), *re2_);
        }
        if (!icu_) {
            return false;
        }
        UErrorCode status = U_ZERO_ERROR;
        const auto input = icu::UnicodeString::fromUTF8(text);
        std::unique_ptr<icu::RegexMatcher> matcher(icu_->matcher(input, status));
        return U_SUCCESS(status) && matcher && matcher->find(status) && U_SUCCESS(status);
    }

private:
    void Compile(std::string_view pattern)
    {
        pattern_.assign(pattern);
        re2_.reset();
        icu_.reset();
        std::string anchored;
        if (BuildAnchoredPattern(pattern, anchored)) {
            pattern = anchored;
        } else {
            re2_ = std::make_unique<RE2>(re2::StringPiece(pattern.data(), pattern.size()), RE2::Quiet);
            if (!re2_->ok()) {
                re2_.reset();
            } else if (pattern.find('{') == pattern.npos) {
                return;
            }
            // Validate repetitions with ICU: RE2 accepts malformed repetitions such as "{}".
        }
        UErrorCode status = U_ZERO_ERROR;
        std::unique_ptr<icu::RegexPattern> compiled(
            icu::RegexPattern::compile(icu::UnicodeString::fromUTF8(pattern), 0, status));
        if (U_FAILURE(status) || !compiled) {
            re2_.reset();
        } else if (!re2_) {
            icu_ = std::move(compiled);
        }
    }

    std::string pattern_;
    std::unique_ptr<RE2> re2_;
    std::unique_ptr<icu::RegexPattern> icu_;
};
} // namespace

void FlinkRegexpSearch::call(bool &result, std::string_view text, std::string_view pattern)
{
    if (pattern.empty()) {
        result = false;
        return;
    }
    if (pattern.find_first_of(R"(\.^$|()[]{}*+?)") == std::string_view::npos) {
        result = text.find(pattern) != std::string_view::npos;
        return;
    }
    thread_local CachedFlinkRegex regex;
    result = regex.Find(text, pattern);
}

} // namespace omniruntime::vectorization
