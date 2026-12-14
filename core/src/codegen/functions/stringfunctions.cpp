/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2025. All rights reserved.
 * Description: registry  function  implementation
 */

#include <cstdint>
#include <limits>
#include <list>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <re2/re2.h>
#include <shared_mutex>
#include "stringfunctions.h"
#include "md5.h"
#include "dtoa.h"
#include "type/string_Impl.h"
#include "type/regexp_replace.h"
#include "type/rlike.h"
#include "type/TimestampConversion.h"
#include "util/like_matcher.h"

namespace omniruntime::codegen::function {

namespace {

// Recognize common LIKE shapes and cache the compiled fallback per thread.
enum class FastLikeKind : uint8_t {
    EXACT,
    PREFIX,
    SUFFIX,
    CONTAINS,
    REGEX
};

constexpr size_t CODEGEN_LIKE_CACHE_SIZE = 8;
// ECMAScript std::wregex has no dot-all option. This class matches one character,
// including line terminators, in both lowered and generated LIKE regexes.
constexpr std::string_view kLikeAnyCharacter = R"([\s\S])";

bool StartsWith(std::string_view value, std::string_view prefix)
{
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(std::string_view value, std::string_view suffix)
{
    return value.size() >= suffix.size() &&
        value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool IsRegexMeta(char c)
{
    switch (c) {
        case '\\':
        case '.':
        case '^':
        case '$':
        case '[':
        case ']':
        case '(':
        case ')':
        case '*':
        case '+':
        case '?':
        case '{':
        case '}':
        case '|':
            return true;
        default:
            return false;
    }
}

bool TryBuildFastLike(std::string_view pattern, FastLikeKind &kind, std::string &literal)
{
    // regex_match anchors both ends; remove any explicit unescaped anchor pair.
    if (!pattern.empty() && pattern.front() == '^') {
        pattern.remove_prefix(1);
    }
    if (!pattern.empty() && pattern.back() == '$' &&
        (pattern.size() < 2 || pattern[pattern.size() - 2] != '\\')) {
        pattern.remove_suffix(1);
    }

    bool leadingMany = false;
    bool trailingMany = false;
    while (StartsWith(pattern, ".*")) {
        leadingMany = true;
        pattern.remove_prefix(2);
    }
    while (EndsWith(pattern, ".*")) {
        trailingMany = true;
        pattern.remove_suffix(2);
    }

    literal.clear();
    literal.reserve(pattern.size());
    for (size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (c == '\\') {
            if (i + 1 >= pattern.size() || !IsRegexMeta(pattern[i + 1])) {
                // Keep regex escapes such as \d on the generic path.
                return false;
            }
            literal.push_back(pattern[++i]);
            continue;
        }
        if (IsRegexMeta(c)) {
            return false;
        }
        literal.push_back(c);
    }

    if (leadingMany && trailingMany) {
        kind = FastLikeKind::CONTAINS;
    } else if (leadingMany) {
        kind = FastLikeKind::SUFFIX;
    } else if (trailingMany) {
        kind = FastLikeKind::PREFIX;
    } else {
        kind = FastLikeKind::EXACT;
    }
    return true;
}

std::string EnableLikeRegexDotAll(std::string_view pattern)
{
    std::string regex;
    regex.reserve(pattern.size());
    bool inClass = false;
    for (size_t i = 0; i < pattern.size(); ++i) {
        const char token = pattern[i];
        if (token == '\\' && i + 1 < pattern.size()) {
            regex += token;
            regex += pattern[++i];
            continue;
        }
        if (inClass && token == '[' && i + 1 < pattern.size()) {
            // POSIX character classes, collating elements and equivalence classes
            // have an inner closing bracket that doesn't end the character class.
            const char marker = pattern[i + 1];
            if (marker == ':' || marker == '.' || marker == '=') {
                const char closing[] = {marker, ']'};
                const auto end = pattern.find(std::string_view(closing, sizeof(closing)), i + 2);
                if (end != std::string_view::npos) {
                    regex += pattern.substr(i, end + sizeof(closing) - i);
                    i = end + sizeof(closing) - 1;
                    continue;
                }
            }
        }
        if (token == '.' && !inClass) {
            regex += kLikeAnyCharacter;
            continue;
        }
        if (token == '[') {
            inClass = true;
        } else if (token == ']') {
            inClass = false;
        }
        regex += token;
    }
    return regex;
}

struct CachedLikeMatcher {
    explicit CachedLikeMatcher(std::string_view regexPattern) : pattern(regexPattern)
    {
        if (!TryBuildFastLike(pattern, kind, literal)) {
            kind = FastLikeKind::REGEX;
            regex = std::make_unique<std::wregex>(StringUtil::ToWideString(EnableLikeRegexDotAll(pattern)));
        }
    }

    bool Match(std::string_view value) const
    {
        switch (kind) {
            case FastLikeKind::EXACT:
                return value == literal;
            case FastLikeKind::PREFIX:
                return StartsWith(value, literal);
            case FastLikeKind::SUFFIX:
                return EndsWith(value, literal);
            case FastLikeKind::CONTAINS:
                return value.find(literal) != std::string_view::npos;
            case FastLikeKind::REGEX:
                return std::regex_match(StringUtil::ToWideString(std::string(value)), *regex);
        }
        return false;
    }

    std::string pattern;
    std::string literal;
    FastLikeKind kind = FastLikeKind::REGEX;
    std::unique_ptr<std::wregex> regex;
};

thread_local std::vector<CachedLikeMatcher> tls_like_cache;

const CachedLikeMatcher &GetLikeMatcher(std::string_view pattern)
{
    for (const auto &entry : tls_like_cache) {
        if (entry.pattern.size() == pattern.size() &&
            memcmp(entry.pattern.data(), pattern.data(), pattern.size()) == 0) {
            return entry;
        }
    }
    if (tls_like_cache.size() >= CODEGEN_LIKE_CACHE_SIZE) {
        tls_like_cache.erase(tls_like_cache.begin());
    }
    tls_like_cache.emplace_back(pattern);
    return tls_like_cache.back();
}

bool MatchCodegenLike(std::string_view value, std::string_view pattern)
{
    return GetLikeMatcher(pattern).Match(value);
}

} // namespace

const char *INT64_MIN_STR = "-9223372036854775808";

constexpr int32_t INT64_MAX_LEN = 20;

extern "C" DLLEXPORT int64_t CountChar(const char *str, int32_t strLen, const char *target, int32_t targetWidth, int32_t targetLen, bool isNull)
{
    if (isNull) {
        return 0;
    }
    char chr = target[0];
    int64_t count = std::count(str, str + strLen, chr);
    return count;
}

extern "C" DLLEXPORT const char* SplitIndexRetNull(const char *str, int32_t strLen, bool strIsNull, const char *target,
                                                   int32_t targetWidth, int32_t targetLen, bool targetIsNull, int32_t index,
                                                   bool indexIsNull, bool *outIsNull, int32_t *outLen)
{
    if (strIsNull || targetIsNull || indexIsNull) {
        *outIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    size_t start = 0;
    size_t currentIndex = 0;

    for (size_t i = 0; i <= strLen; ++i) {
        if (i == strLen || str[i] == *target) {
            if (currentIndex == index) {
                *outIsNull = false;
                *outLen = i - start;
                return str + start;
            }
            start = i + 1;
            ++currentIndex;
        }
    }
    *outIsNull = true;
    *outLen = 0;
    return nullptr;
}

/**
 * This function is only called when apLen is equal to bpLen. When apLen and bpLen are different,
 * it will directly return false instead of calling StrEquals.
 */
extern "C" DLLEXPORT bool StrEquals(const char *ap, int32_t apLen, const char *bp, int32_t bpLen)
{
    for (int i = 0; i < apLen; ++i) {
        if (ap[i] != bp[i]) {
            return false;
        }
    }
    return true;
}

extern "C" DLLEXPORT int32_t StrCompare(const char *ap, int32_t apLen, const char *bp, int32_t bpLen)
{
    int min = bpLen;
    if (apLen < min) {
        min = apLen;
    }

    int32_t result = memcmp(ap, bp, min);
    if (result != 0) {
        return result;
    } else {
        return apLen - bpLen;
    }
}

extern "C" DLLEXPORT bool LikeStr(const char *str, int32_t strLen, const char *regexToMatch, int32_t regexLen,
    bool isNull)
{
    if (isNull) {
        return false;
    }
    return MatchCodegenLike(std::string_view(str, static_cast<size_t>(strLen)),
        std::string_view(regexToMatch, static_cast<size_t>(regexLen)));
}

extern "C" DLLEXPORT bool LikeChar(const char *str, int32_t strWidth, int32_t strLen, const char *regexToMatch,
    int32_t regexLen, bool isNull)
{
    int32_t paddingCount = strWidth - omniruntime::Utf8Util::CountCodePoints(str, strLen);
    std::string originalStr;
    originalStr.reserve(strLen + paddingCount);
    originalStr.append(str, strLen);
    for (int i = 0; i < paddingCount; i++) {
        originalStr.append(" ");
    }
    return MatchCodegenLike(originalStr,
        std::string_view(regexToMatch, static_cast<size_t>(regexLen)));
}

namespace {
constexpr char kLikeWildcardMany = '%';
constexpr char kLikeWildcardOne = '_';

void AppendLikeRegexEscaped(char c, std::string &out)
{
    if (c == '\\' || c == '.' || c == '^' || c == '$' || c == '[' || c == ']' || c == '(' || c == ')' || c == '*' ||
        c == '+' || c == '?' || c == '{' || c == '}' || c == '|') {
        out += '\\';
    }
    out += c;
}

int32_t LikeUtf8LiteralLen(const char *p, size_t remaining)
{
    if (remaining == 0) {
        return 0;
    }
    int32_t len = omniruntime::Utf8Util::LengthOfCodePoint(*p);
    if (len < 1) {
        return 1;
    }
    if (static_cast<size_t>(len) > remaining) {
        return static_cast<int32_t>(remaining);
    }
    return len;
}

/// Convert SQL LIKE wildcards to newline-inclusive regex atoms.
std::string BuildLikeRegex(const std::string_view &pattern, const std::string_view &escapeSeq)
{
    std::string regexStr;
    regexStr.reserve(pattern.size() * 2 + 4);
    regexStr += '^';
    size_t i = 0;
    while (i < pattern.size()) {
        if (!escapeSeq.empty() && i + escapeSeq.size() <= pattern.size() &&
            pattern.compare(i, escapeSeq.size(), escapeSeq) == 0) {
            if (i + escapeSeq.size() >= pattern.size()) {
                for (size_t j = 0; j < escapeSeq.size(); ++j) {
                    AppendLikeRegexEscaped(pattern[i + j], regexStr);
                }
                i += escapeSeq.size();
                continue;
            }
            i += escapeSeq.size();
            int32_t litLen = LikeUtf8LiteralLen(pattern.data() + i, pattern.size() - i);
            for (int32_t k = 0; k < litLen; ++k) {
                AppendLikeRegexEscaped(pattern[i + static_cast<size_t>(k)], regexStr);
            }
            i += static_cast<size_t>(litLen);
            continue;
        }
        char c = pattern[i];
        if (c == kLikeWildcardMany) {
            regexStr += kLikeAnyCharacter;
            regexStr += '*';
        } else if (c == kLikeWildcardOne) {
            regexStr += kLikeAnyCharacter;
        } else {
            AppendLikeRegexEscaped(c, regexStr);
        }
        ++i;
    }
    regexStr += '$';
    return regexStr;
}

struct CachedEscapedLike {
    CachedEscapedLike(std::string_view pattern, std::string_view escape)
        : pattern(pattern), escape(escape), regex(StringUtil::ToWideString(BuildLikeRegex(pattern, escape)))
    {
    }

    std::string pattern;
    std::string escape;
    std::wregex regex;
};

const std::wregex &GetEscapedLikeRegex(std::string_view pattern, std::string_view escape)
{
    static thread_local std::vector<CachedEscapedLike> cache;
    for (const auto &entry : cache) {
        if (entry.pattern == pattern && entry.escape == escape) {
            return entry.regex;
        }
    }
    if (cache.size() >= CODEGEN_LIKE_CACHE_SIZE) {
        cache.erase(cache.begin());
    }
    return cache.emplace_back(pattern, escape).regex;
}
} // namespace

bool MatchLikePattern(const std::string_view &str, const std::string_view &pattern, const std::string_view &escapeSeq)
{
    const auto escape = like::NormalizeEscape(escapeSeq);
    if (const auto matched = like::TryMatchPlain(str, pattern, escape); matched.has_value()) {
        return *matched;
    }
    const auto &regex = GetEscapedLikeRegex(pattern, escape);
    return std::regex_match(StringUtil::ToWideString(std::string(str)), regex);
}

static bool MatchLikeWithContext(int64_t contextPtr, std::string_view str, std::string_view pattern,
    std::string_view escape)
{
    try {
        return MatchLikePattern(str, pattern, escape);
    } catch (const exception::OmniException &error) {
        if (contextPtr == 0) {
            throw;
        }
        SetError(contextPtr, error.what());
        return false;
    }
}

extern "C" DLLEXPORT bool LikeStrWithEscape(const char *str, int32_t strLen, const char *pattern, int32_t patternLen,
    const char *escape, int32_t escapeLen, bool isNull)
{
    return LikeStrWithEscapeContext(0, str, strLen, pattern, patternLen, escape, escapeLen, isNull);
}

extern "C" DLLEXPORT bool LikeStrWithEscapeContext(int64_t contextPtr, const char *str, int32_t strLen,
    const char *pattern, int32_t patternLen, const char *escape, int32_t escapeLen, bool isNull)
{
    if (isNull) {
        return false;
    }
    return MatchLikeWithContext(contextPtr, std::string_view(str, strLen), std::string_view(pattern, patternLen),
        std::string_view(escape, escapeLen));
}

extern "C" DLLEXPORT bool LikeCharWithEscape(const char *str, int32_t strWidth, int32_t strLen, const char *pattern,
    int32_t patternLen, const char *escape, int32_t escapeLen, bool isNull)
{
    return LikeCharWithEscapeContext(0, str, strWidth, strLen, pattern, patternLen, escape, escapeLen, isNull);
}

extern "C" DLLEXPORT bool LikeCharWithEscapeContext(int64_t contextPtr, const char *str, int32_t strWidth,
    int32_t strLen, const char *pattern, int32_t patternLen, const char *escape, int32_t escapeLen, bool isNull)
{
    if (isNull) {
        return false;
    }
    int32_t paddingCount = strWidth - omniruntime::Utf8Util::CountCodePoints(str, strLen);
    std::string originalStr;
    originalStr.reserve(strLen + (paddingCount > 0 ? paddingCount : 0));
    originalStr.append(str, strLen);
    for (int i = 0; i < paddingCount; i++) {
        originalStr.append(" ");
    }
    return MatchLikeWithContext(contextPtr, originalStr, std::string_view(pattern, patternLen),
        std::string_view(escape, escapeLen));
}

extern "C" DLLEXPORT const char *ConcatStrStr(int64_t contextPtr, const char *ap, int32_t apLen, const char *bp,
    int32_t bpLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }

    bool hasErr = false;
    const char *ret = StringUtil::ConcatStrDiffWidths(contextPtr, ap, apLen, bp, bpLen, &hasErr, outLen);
    if (hasErr) {
        SetError(contextPtr, CONCAT_ERR_MSG);
        return nullptr;
    }
    return ret;
}

extern "C" DLLEXPORT const char *ConcatCharChar(int64_t contextPtr, const char *ap, int32_t aWidth, int32_t apLen,
    const char *bp, int32_t bWidth, int32_t bpLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    bool hasErr = false;
    const char *ret = StringUtil::ConcatCharDiffWidths(contextPtr, ap, aWidth, apLen, bp, bpLen, &hasErr, outLen);
    if (hasErr) {
        SetError(contextPtr, CONCAT_ERR_MSG);
        return nullptr;
    }
    return ret;
}

extern "C" DLLEXPORT const char* RegexpExtractRetNull(int64_t contextPtr, const char *str, int32_t strLen, bool strIsNull,
                                                      const char *regexToMatch, int32_t regexWidth, int32_t regexLen,
                                                      bool regexIsNull, int32_t group, bool groupIsNull, bool *outIsNull, int32_t *outLen)
{
    if (strIsNull || regexIsNull || groupIsNull) {
        *outIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    std::string s = std::string(str, strLen);
    std::string r = std::string(regexToMatch, regexLen);

    std::wregex re(StringUtil::ToWideString(r));
    std::wstring ws = StringUtil::ToWideString(s);
    std::wsmatch match; // Wide string match results

    if (std::regex_search(ws, match, re) && match.size() > group) {
        int startIdx = match.position(group); // Get start position of group 2
        *outLen = match.length(group);
        auto ret = ArenaAllocatorMalloc(contextPtr, *outLen + 1);
        memcpy(ret, str + startIdx, *outLen + 1);
        return ret;
    } else {
        *outIsNull = true;
        *outLen = 0;
        return nullptr;
    }
}

extern "C" DLLEXPORT const char *ConcatCharStr(int64_t contextPtr, const char *ap, int32_t aWidth, int32_t apLen,
    const char *bp, int32_t bpLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    bool hasErr = false;
    const char *ret = StringUtil::ConcatCharDiffWidths(contextPtr, ap, aWidth, apLen, bp, bpLen, &hasErr, outLen);
    if (hasErr) {
        SetError(contextPtr, CONCAT_ERR_MSG);
        return nullptr;
    }
    return ret;
}

extern "C" DLLEXPORT const char *ConcatStrChar(int64_t contextPtr, const char *ap, int32_t apLen, const char *bp,
    int32_t bWidth, int32_t bpLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }

    bool hasErr = false;
    const char *ret = StringUtil::ConcatStrDiffWidths(contextPtr, ap, apLen, bp, bpLen, &hasErr, outLen);
    if (hasErr) {
        SetError(contextPtr, CONCAT_ERR_MSG);
        return nullptr;
    }
    return ret;
}

extern "C" DLLEXPORT const char *ConcatWsWithoutStr(int64_t contextPtr, const char *separator, int32_t separatorLen,
    bool separatorIsNull, bool *retIsNull, int32_t *outLen)
{
    if (separatorIsNull) {
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    *retIsNull = false;
    *outLen = 0;
    return reinterpret_cast<const char *>(EMPTY);
}

extern "C" DLLEXPORT const char *ConcatWsWith1Str(int64_t contextPtr, const char *separator, int32_t separatorLen,
    bool separatorIsNull, const char *s1, int32_t s1Len, bool s1IsNull, bool *retIsNull, int32_t *outLen)
{
    if (separatorIsNull) {
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    *retIsNull = false;
    if (s1IsNull) {
        *outLen = 0;
        return reinterpret_cast<const char *>(EMPTY);
    }
    *outLen = s1Len;
    return s1;
}

extern "C" DLLEXPORT const char *ConcatWsStr(int64_t contextPtr, const char *separator, int32_t separatorLen,
    bool separatorIsNull, const char *s1, int32_t s1Len, bool s1IsNull, const char *s2, int32_t s2Len, bool s2IsNull,
    bool *retIsNull, int32_t *outLen)
{
    if (separatorIsNull) {
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    *retIsNull = false;

    if (s1IsNull && s2IsNull) {
        *outLen = 0;
        return reinterpret_cast<const char *>(EMPTY);
    }
    if (s1IsNull) {
        *outLen = s2Len;
        return s2;
    }
    if (s2IsNull) {
        *outLen = s1Len;
        return s1;
    }

    bool hasErr = false;
    const char *ret = StringUtil::ConcatWsStrDiffWidths(
        contextPtr, separator, separatorLen, s1, s1Len, s2, s2Len, &hasErr, outLen);
    if (hasErr) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    return ret;
}

extern "C" DLLEXPORT const char *ConcatWs3Str(int64_t contextPtr, const char *separator, int32_t separatorLen,
    bool separatorIsNull, const char *s1, int32_t s1Len, bool s1IsNull, const char *s2, int32_t s2Len, bool s2IsNull,
    const char *s3, int32_t s3Len, bool s3IsNull, bool *retIsNull, int32_t *outLen)
{
    if (separatorIsNull) {
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    *retIsNull = false;

    if (s1IsNull && s2IsNull && s3IsNull) {
        *outLen = 0;
        return reinterpret_cast<const char *>(EMPTY);
    }

    bool hasErr = false;
    const char *tmp = nullptr;
    int32_t tmpLen = 0;
    bool tmpSet = false;

    if (!s1IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s1, s1Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    if (!s2IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s2, s2Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    if (!s3IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s3, s3Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    *outLen = tmpLen;
    return tmp;
}

extern "C" DLLEXPORT const char *ConcatWs4Str(int64_t contextPtr, const char *separator, int32_t separatorLen,
    bool separatorIsNull, const char *s1, int32_t s1Len, bool s1IsNull, const char *s2, int32_t s2Len, bool s2IsNull,
    const char *s3, int32_t s3Len, bool s3IsNull, const char *s4, int32_t s4Len, bool s4IsNull, bool *retIsNull,
    int32_t *outLen)
{
    if (separatorIsNull) {
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    *retIsNull = false;

    bool hasErr = false;
    if (s1IsNull && s2IsNull && s3IsNull && s4IsNull) {
        *outLen = 0;
        return reinterpret_cast<const char *>(EMPTY);
    }

    const char *tmp = nullptr;
    int32_t tmpLen = 0;
    bool tmpSet = false;

    if (!s1IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s1, s1Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    if (!s2IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s2, s2Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    if (!s3IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s3, s3Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    if (!s4IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s4, s4Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    *outLen = tmpLen;
    return tmp;
}

extern "C" DLLEXPORT const char *ConcatWs5Str(int64_t contextPtr, const char *separator, int32_t separatorLen,
    bool separatorIsNull, const char *s1, int32_t s1Len, bool s1IsNull, const char *s2, int32_t s2Len, bool s2IsNull,
    const char *s3, int32_t s3Len, bool s3IsNull, const char *s4, int32_t s4Len, bool s4IsNull, const char *s5,
    int32_t s5Len, bool s5IsNull, bool *retIsNull, int32_t *outLen)
{
    if (separatorIsNull) {
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    bool hasErr = false;
    *retIsNull = false;

    if (s1IsNull && s2IsNull && s3IsNull && s4IsNull && s5IsNull) {
        *outLen = 0;
        return reinterpret_cast<const char *>(EMPTY);
    }

    const char *tmp = nullptr;
    int32_t tmpLen = 0;
    bool tmpSet = false;

    if (!s1IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s1, s1Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    if (!s2IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s2, s2Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    if (!s3IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s3, s3Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    if (!s4IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s4, s4Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    if (!s5IsNull &&
        !StringUtil::ConcatWsAppend(contextPtr, separator, separatorLen, tmp, tmpLen, tmpSet, s5, s5Len, &hasErr, outLen)) {
        SetError(contextPtr, CONCAT_WS_ERR_MSG);
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    *outLen = tmpLen;
    return tmp;
}

extern "C" DLLEXPORT int32_t CastStringToDateNotAllowReducePrecison(int64_t contextPtr, const char *str, int32_t strLen,
    bool isNull)
{
    if (isNull) {
        return 0;
    }
    // Date is in the format 1996-02-28
    // Doesn't account for leap seconds or daylight savings
    // Should be ok just for dates
    int64_t result = 0;
    std::string s(str, strLen);
    StringUtil::TrimString(s);
    if (!regex_match(s, g_dateRegex)) {
        SetError(contextPtr, "Only support cast date\'YYYY-MM-DD\' to integer");
        return -1;
    }
    if (Date32::StringToDate32(str, strLen, result) != Status::CONVERT_SUCCESS) {
        SetError(contextPtr, "Value cannot be cast to date: " + std::string(str, strLen));
        return -1;
    }
    return static_cast<int32_t >(result);
}

extern "C" DLLEXPORT int32_t CastStringToDateAllowReducePrecison(int64_t contextPtr, const char *str, int32_t strLen,
    bool isNull)
{
    if (isNull) {
        return 0;
    }
    // Date is in the format 1996-02-28
    // Doesn't account for leap seconds or daylight savings
    // Should be ok just for dates
    int64_t result = 0;
    if (Date32::StringToDate32(str, strLen, result) != Status::CONVERT_SUCCESS) {
        SetError(contextPtr, "Value cannot be cast to date: " + std::string(str, strLen));
        return -1;
    }
    return static_cast<int32_t >(result);
}

extern "C" DLLEXPORT const char *ToUpperStr(int64_t contextPtr, const char *str, int32_t strLen, bool isNull,
    int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    auto ret = ArenaAllocatorMalloc(contextPtr, strLen);
    for (int32_t i = 0; i < strLen; i++) {
        auto currItem = *(str + i);
        if (currItem >= static_cast<int>('a') && currItem <= static_cast<int>('z')) {
            *(ret + i) = static_cast<char>(currItem - STEP);
        } else {
            *(ret + i) = currItem;
        }
    }
    *outLen = strLen;
    return ret;
}

extern "C" DLLEXPORT const char *ToUpperChar(int64_t contextPtr, const char *str, int32_t width, int32_t strLen,
    bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    return ToUpperStr(contextPtr, str, strLen, isNull, outLen);
}

extern "C" DLLEXPORT const char *ToLowerStr(int64_t contextPtr, const char *str, int32_t strLen, bool isNull,
    int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    auto ret = ArenaAllocatorMalloc(contextPtr, strLen);
    for (int32_t i = 0; i < strLen; i++) {
        auto currItem = *(str + i);
        if (currItem >= static_cast<int>('A') && currItem <= static_cast<int>('Z')) {
            *(ret + i) = static_cast<char>(currItem + STEP);
        } else {
            *(ret + i) = currItem;
        }
    }
    *outLen = strLen;
    return ret;
}

extern "C" DLLEXPORT const char *ToLowerChar(int64_t contextPtr, const char *str, int32_t width, int32_t strLen,
    bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    return ToLowerStr(contextPtr, str, strLen, isNull, outLen);
}

extern "C" DLLEXPORT int64_t LengthChar(const char *str, int32_t width, int32_t strLen, bool isNull)
{
    return isNull ? 0 : width;
}

extern "C" DLLEXPORT int32_t LengthCharReturnInt32(const char *str, int32_t width, int32_t strLen, bool isNull)
{
    return isNull ? 0 : width;
}

extern "C" DLLEXPORT int32_t LengthStrReturnInt32(const char *str, int32_t strLen, bool isNull)
{
    return isNull ? 0 : omniruntime::Utf8Util::CountCodePoints(str, strLen);
}

extern "C" DLLEXPORT int64_t LengthStr(const char *str, int32_t strLen, bool isNull)
{
    return isNull ? 0 : omniruntime::Utf8Util::CountCodePoints(str, strLen);
}

extern "C" DLLEXPORT const char *ReplaceStrStrStrWithRepNotReplace(int64_t contextPtr, const char *str, int32_t strLen,
    const char *searchStr, int32_t searchLen, const char *replaceStr, int32_t replaceLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }

    bool hasErr = false;
    char *ret;
    if (searchLen == 0) {
        *outLen = strLen;
        ret = const_cast<char *>(str);
    } else {
        auto result = StringUtil::ReplaceWithSearchNotEmpty(contextPtr, str, strLen, searchStr, searchLen, replaceStr,
            replaceLen, &hasErr, outLen);
        ret = const_cast<char *>(result);
    }

    if (hasErr) {
        SetError(contextPtr, REPLACE_ERR_MSG);
    }
    return ret;
}

extern "C" DLLEXPORT const char *ReplaceStrStrStrWithRepReplace(int64_t contextPtr, const char *str, int32_t strLen,
    const char *searchStr, int32_t searchLen, const char *replaceStr, int32_t replaceLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }

    bool hasErr = false;
    char *ret;
    if (searchLen == 0) {
        auto result =
            StringUtil::ReplaceWithSearchEmpty(contextPtr, str, strLen, replaceStr, replaceLen, &hasErr, outLen);
        ret = (const_cast<char *>(result));
    } else {
        auto result = StringUtil::ReplaceWithSearchNotEmpty(contextPtr, str, strLen, searchStr, searchLen, replaceStr,
            replaceLen, &hasErr, outLen);
        ret = const_cast<char *>(result);
    }

    if (hasErr) {
        SetError(contextPtr, REPLACE_ERR_MSG);
    }
    return ret;
}

extern "C" DLLEXPORT const char *ReplaceStrStrWithoutRepNotReplace(int64_t contextPtr, const char *str, int32_t strLen,
    const char *searchStr, int32_t searchLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    return ReplaceStrStrStrWithRepNotReplace(contextPtr, str, strLen, searchStr, searchLen, "", 0, isNull, outLen);
}

extern "C" DLLEXPORT const char *ReplaceStrStrWithoutRepReplace(int64_t contextPtr, const char *str, int32_t strLen,
    const char *searchStr, int32_t searchLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    return ReplaceStrStrStrWithRepReplace(contextPtr, str, strLen, searchStr, searchLen, "", 0, isNull, outLen);
}

// Cast numeric type to std::string
extern "C" DLLEXPORT const char *CastIntToString(int64_t contextPtr, int32_t value, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    std::string str = std::to_string(value);
    *outLen = static_cast<int32_t>(str.size());
    auto ret = ArenaAllocatorMalloc(contextPtr, *outLen);
    memcpy(ret, str.c_str(), *outLen);

    return ret;
}

extern "C" DLLEXPORT const char *CastInt16ToString(int64_t contextPtr, int16_t value, bool isNull, int32_t *outLen)
{
    return CastIntToString(contextPtr, static_cast<int32_t>(value), isNull, outLen);
}

extern "C" DLLEXPORT const char *CastInt8ToString(int64_t contextPtr, int8_t value, bool isNull, int32_t *outLen)
{
    return CastIntToString(contextPtr, static_cast<int32_t>(value), isNull, outLen);
}

extern "C" DLLEXPORT const char *CastLongToString(int64_t contextPtr, int64_t value, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    if (value == std::numeric_limits<int64_t>::min()) {
        *outLen = INT64_MAX_LEN;
        return INT64_MIN_STR;
    }
    const uint8_t *continualBuf = nullptr;
    auto buf = ArenaAllocatorContinualMem(contextPtr, continualBuf, INT64_MAX_LEN);
    *outLen = StringUtil::toString(value, buf);
    ArenaAllocatorRollBackContinualMem(contextPtr);
    return buf;
}

extern "C" DLLEXPORT const char *CastDoubleToString(int64_t contextPtr, double value, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    auto ret = ArenaAllocatorMalloc(contextPtr, MAX_DATA_LENGTH);
    *outLen = static_cast<int32_t >(DoubleToString::DoubleToStringConverter(value, ret));
    return ret;
}

extern "C" DLLEXPORT const char *CastDecimal64ToString(int64_t contextPtr, int64_t x, int32_t precision, int32_t scale,
    bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    std::string str = Decimal64(x).SetScale(scale).ToString();
    *outLen = static_cast<int32_t>(str.size());
    auto ret = ArenaAllocatorMalloc(contextPtr, *outLen);
    memcpy(ret, str.c_str(), *outLen);
    return ret;
}

extern "C" DLLEXPORT const char *CastDecimal128ToString(int64_t contextPtr, int64_t high, uint64_t low,
    int32_t precision, int32_t scale, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    std::string stringDecimal = Decimal128Wrapper(high, low).SetScale(scale).ToString();
    *outLen = static_cast<int32_t>(stringDecimal.length());
    auto ret = ArenaAllocatorMalloc(contextPtr, *outLen);
    memcpy(ret, stringDecimal.c_str(), *outLen);
    return ret;
}

extern "C" DLLEXPORT const char *CastStrWithDiffWidths(int64_t contextPtr, const char *srcStr, int32_t srcLen,
    int32_t srcWidth, bool isNull, int32_t dstWidth, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    bool hasErr = false;
    const char *ret = StringUtil::CastStrStr(&hasErr, srcStr, srcWidth, srcLen, outLen, dstWidth);
    if (hasErr) {
        std::ostringstream errorMessage;
        errorMessage << "cast varchar[" << srcWidth << "] to varchar[" << dstWidth << "] failed.";
        SetError(contextPtr, errorMessage.str());
    }
    return ret;
}

// Cast std::string to numeric type
extern "C" DLLEXPORT int16_t CastStringToShort(int64_t contextPtr, const char *str, int32_t strLen, bool isNull)
{
    if (isNull) {
        return 0;
    }
    int16_t result;
    Status status = ConvertStringToInteger<int16_t, false>(result, str, strLen);
    if (status == Status::IS_NOT_A_NUMBER) {
        std::string s(str, strLen);
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast '" << s << "' to INTEGER. Value is not a number.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }

    if (status == Status::CONVERT_OVERFLOW) {
        std::string s(str, strLen);
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast '" << s << "' to INTEGER. Value too large or too small.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }
    return result;
}

extern "C" DLLEXPORT const char *CastStringToBinary(int64_t contextPtr, const char *str, int32_t strLen, bool isNull,
    int32_t *outLen)
{
    *outLen = strLen;
    auto ret = ArenaAllocatorMalloc(contextPtr, *outLen);
    memcpy(ret, str, *outLen);
    return ret;
}

extern "C" DLLEXPORT int8_t CastStringToByte(int64_t contextPtr, const char *str, int32_t strLen, bool isNull)
{
    if (isNull) {
        return 0;
    }
    int8_t result = 0;
    Status status = ConvertStringToInteger<int8_t, false>(result, str, strLen);
    if (status == Status::IS_NOT_A_NUMBER) {
        std::string s(str, strLen);
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast '" << s << "' to BYTE. Value is not a number.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }

    if (status == Status::CONVERT_OVERFLOW) {
        std::string s(str, strLen);
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast '" << s << "' to BYTE. Value too large or too small.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }

    return result;
}

extern "C" DLLEXPORT int32_t CastStringToInt(int64_t contextPtr, const char *str, int32_t strLen, bool isNull)
{
    if (isNull) {
        return 0;
    }
    int32_t result;
    Status status = ConvertStringToInteger<int32_t, false>(result, str, strLen);
    if (status == Status::IS_NOT_A_NUMBER) {
        std::string s(str, strLen);
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast '" << s << "' to INTEGER. Value is not a number.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }

    if (status == Status::CONVERT_OVERFLOW) {
        std::string s(str, strLen);
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast '" << s << "' to INTEGER. Value too large or too small.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }
    return result;
}

extern "C" DLLEXPORT int64_t CastStringToLong(int64_t contextPtr, const char *str, int32_t strLen, bool isNull)
{
    if (isNull) {
        return 0;
    }
    int64_t result;
    Status status = ConvertStringToInteger<int64_t, false>(result, str, strLen);
    if (status == Status::IS_NOT_A_NUMBER) {
        std::string s = std::string(str, strLen);
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast '" << s << "' to BIGINT. Value is not a number.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }

    if (status == Status::CONVERT_OVERFLOW) {
        std::string s = std::string(str, strLen);
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast '" << s << "' to BIGINT. Value too large or too small.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }

    return result;
}

extern "C" DLLEXPORT double CastStringToDouble(int64_t contextPtr, const char *str, int32_t strLen, bool isNull)
{
    if (isNull) {
        return 0;
    }

    double result;
    Status status = ConvertStringToDouble(result, str, strLen);
    if (status == Status::IS_NOT_A_NUMBER) {
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast '" << std::string(str, strLen) << "' to DOUBLE. Value is not a number.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }
    if (status == Status::CONVERT_OVERFLOW) {
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast '" << std::string(str, strLen) << "' to DOUBLE. Value is not a number.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }
    return result;
}

extern "C" DLLEXPORT int64_t CastStringToDecimal64(int64_t contextPtr, const char *str, int32_t strLen, bool isNull,
    int32_t outPrecision, int32_t outScale)
{
    if (isNull) {
        return 0;
    }
    std::string s = std::string(str, strLen);
    StringUtil::TrimString(s);
    if (!regex_match(s, g_decimalRegex)) {
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast VARCHAR '" << s << "' to DECIMAL(" << outPrecision << ", " << outScale <<
            "). Value is not a number.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }
    Decimal64 result(s);
    result.ReScale(outScale);
    if (result.IsOverflow(outPrecision) != OpStatus::SUCCESS) {
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast VARCHAR '" << std::string(str, strLen) << "' to DECIMAL(" << outPrecision <<
            ", " << outScale << "). Value too large.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }
    return result.GetValue();
}

extern "C" DLLEXPORT int64_t CastStringToDecimal64RoundUp(int64_t contextPtr, const char *str, int32_t strLen,
    bool isNull, int32_t outPrecision, int32_t outScale)
{
    if (isNull) {
        return 0;
    }
    std::string s = std::string(str, strLen);
    Decimal64<true> result(s);
    result.ReScale(outScale);
    if (result.IsOverflow(outPrecision) == OpStatus::OP_OVERFLOW) {
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast VARCHAR '" << std::string(str, strLen) << "' to DECIMAL(" << outPrecision <<
            ", " << outScale << "). Value too large.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }
    if (result.IsOverflow(outPrecision) == OpStatus::FAIL) {
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast VARCHAR '" << s << "' to DECIMAL(" << outPrecision << ", " << outScale <<
            "). Value is not a number.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }
    return result.GetValue();
}

extern "C" DLLEXPORT void CastStringToDecimal128(int64_t contextPtr, const char *str, int32_t strLen, bool isNull,
    int32_t outPrecision, int32_t outScale, int64_t *outHighPtr, uint64_t *outLowPtr)
{
    if (isNull) {
        return;
    }
    std::string s = std::string(str, strLen);
    StringUtil::TrimString(s);
    if (!regex_match(s, g_decimalRegex)) {
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast VARCHAR '" << s << "' to DECIMAL(" << outPrecision << ", " << outScale <<
            "). Value is not a number.";
        SetError(contextPtr, errorMessage.str());
        return;
    }
    Decimal128Wrapper result(s.c_str());
    result.ReScale(outScale);
    OpStatus status = result.IsOverflow(outPrecision);
    if (status != OpStatus::SUCCESS) {
        SetError(contextPtr, CastErrorMessage(OMNI_VARCHAR, OMNI_DECIMAL128, std::string(str, strLen).c_str(), status,
            outPrecision, outScale));
        return;
    }
    *outHighPtr = result.HighBits();
    *outLowPtr = result.LowBits();
}

extern "C" DLLEXPORT void CastStringToDecimal128RoundUp(int64_t contextPtr, const char *str, int32_t strLen,
    bool isNull, int32_t outPrecision, int32_t outScale, int64_t *outHighPtr, uint64_t *outLowPtr)
{
    if (isNull) {
        return;
    }
    std::string s = std::string(str, strLen);
    StringUtil::TrimString(s);
    if (!regex_match(s, g_decimalRegex)) {
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast VARCHAR '" << s << "' to DECIMAL(" << outPrecision << ", " << outScale <<
            "). Value is not a number.";
        SetError(contextPtr, errorMessage.str());
        return;
    }
    Decimal128Wrapper<true> result(s.c_str());
    result.ReScale(outScale);
    OpStatus status = result.IsOverflow(outPrecision);
    if (status != OpStatus::SUCCESS) {
        SetError(contextPtr, CastErrorMessage(OMNI_VARCHAR, OMNI_DECIMAL128, std::string(str, strLen).c_str(), status,
            outPrecision, outScale));
        return;
    }
    *outHighPtr = result.HighBits();
    *outLowPtr = result.LowBits();
}

extern "C" DLLEXPORT const char *ConcatStrStrRetNull(int64_t contextPtr, bool *isNull, const char *ap, int32_t apLen,
    const char *bp, int32_t bpLen, int32_t *outLen)
{
    return StringUtil::ConcatStrDiffWidths(contextPtr, ap, apLen, bp, bpLen, isNull, outLen);
}

extern "C" DLLEXPORT const char *ConcatCharCharRetNull(int64_t contextPtr, bool *isNull, const char *ap, int32_t aWidth,
    int32_t apLen, const char *bp, int32_t bWidth, int32_t bpLen, int32_t *outLen)
{
    return StringUtil::ConcatCharDiffWidths(contextPtr, ap, aWidth, apLen, bp, bpLen, isNull, outLen);
}

extern "C" DLLEXPORT const char *ConcatCharStrRetNull(int64_t contextPtr, bool *isNull, const char *ap, int32_t aWidth,
    int32_t apLen, const char *bp, int32_t bpLen, int32_t *outLen)
{
    return StringUtil::ConcatCharDiffWidths(contextPtr, ap, aWidth, apLen, bp, bpLen, isNull, outLen);
}

extern "C" DLLEXPORT const char *ConcatStrCharRetNull(int64_t contextPtr, bool *isNull, const char *ap, int32_t apLen,
    const char *bp, int32_t bWidth, int32_t bpLen, int32_t *outLen)
{
    return StringUtil::ConcatStrDiffWidths(contextPtr, ap, apLen, bp, bpLen, isNull, outLen);
}

extern "C" DLLEXPORT int32_t CastStringToDateRetNullNotAllowReducePrecison(bool *isNull, const char *str,
    int32_t strLen)
{
    // Date is in the format 1996-02-28
    // Doesn't account for leap seconds or daylight savings
    // Should be ok just for dates
    int64_t result = 0;
    std::string s(str, strLen);
    StringUtil::TrimString(s);
    if (!regex_match(s, g_dateRegex)) {
        *isNull = true;
        return -1;
    }
    if (Date32::StringToDate32(str, strLen, result) != Status::CONVERT_SUCCESS) {
        *isNull = true;
        return -1;
    }
    return static_cast<int32_t >(result);
}

extern "C" DLLEXPORT int32_t CastStringToDateRetNullAllowReducePrecison(bool *isNull, const char *str, int32_t strLen)
{
    // Date is in the format 1996-02-28
    // Doesn't account for leap seconds or daylight savings
    // Should be ok just for dates
    int64_t result = 0;
    if (Date32::StringToDate32(str, strLen, result) != Status::CONVERT_SUCCESS) {
        *isNull = true;
        return -1;
    }
    return static_cast<int32_t >(result);
}

extern "C" DLLEXPORT const char *CastIntToStringRetNull(int64_t contextPtr, bool *isNull, int32_t value,
    int32_t *outLen)
{
    std::string str = std::to_string(value);
    *outLen = static_cast<int32_t>(str.size());
    auto ret = ArenaAllocatorMalloc(contextPtr, *outLen);
    memcpy(ret, str.c_str(), *outLen);

    return ret;
}

extern "C" DLLEXPORT const char *CastInt16ToStringRetNull(int64_t contextPtr, bool *isNull, int16_t value,
    int32_t *outLen)
{
    return CastIntToStringRetNull(contextPtr, isNull, static_cast<int32_t>(value), outLen);
}

extern "C" DLLEXPORT const char *CastInt8ToStringRetNull(int64_t contextPtr, bool *isNull, int8_t value,
    int32_t *outLen)
{
    return CastIntToStringRetNull(contextPtr, isNull, static_cast<int32_t>(value), outLen);
}

extern "C" DLLEXPORT const char *CastLongToStringRetNull(int64_t contextPtr, bool *isNull, int64_t value,
    int32_t *outLen)
{
    if (value == std::numeric_limits<int64_t>::min()) {
        *outLen = INT64_MAX_LEN;
        return INT64_MIN_STR;
    }
    const uint8_t *continualBuf = nullptr;
    auto buf = ArenaAllocatorContinualMem(contextPtr, continualBuf, INT64_MAX_LEN);
    *outLen = StringUtil::toString(value, buf);
    ArenaAllocatorRollBackContinualMem(contextPtr);
    return buf;
}

extern "C" DLLEXPORT const char *CastDoubleToStringRetNull(int64_t contextPtr, bool *isNull, double value,
    int32_t *outLen)
{
    auto ret = ArenaAllocatorMalloc(contextPtr, MAX_DATA_LENGTH);
    *outLen = static_cast<int32_t >(DoubleToString::DoubleToStringConverter(value, ret));
    return ret;
}

extern "C" DLLEXPORT const char *CastDecimal64ToStringRetNull(int64_t contextPtr, bool *isNull, int64_t x,
    int32_t precision, int32_t scale, int32_t *outLen)
{
    std::string str = Decimal64(x).SetScale(scale).ToString();
    *outLen = static_cast<int32_t>(str.size());
    auto ret = ArenaAllocatorMalloc(contextPtr, *outLen);
    memcpy(ret, str.c_str(), *outLen);
    return ret;
}

extern "C" DLLEXPORT const char *CastDecimal128ToStringRetNull(int64_t contextPtr, bool *isNull, int64_t high,
    uint64_t low, int32_t precision, int32_t scale, int32_t *outLen)
{
    Decimal128Wrapper inputDecimal(high, low);
    std::string stringDecimal = inputDecimal.SetScale(scale).ToString();
    *outLen = static_cast<int32_t>(stringDecimal.length());
    auto ret = ArenaAllocatorMalloc(contextPtr, *outLen); 
    memcpy(ret, stringDecimal.c_str(), *outLen);
    return ret;
}

extern "C" DLLEXPORT int8_t CastStringToByteRetNull(bool *isNull, const char *str, int32_t strLen)
{
    int8_t result = -6;
    Status status = ConvertStringToInteger<int8_t>(result, str, strLen);
    *isNull = status != Status::CONVERT_SUCCESS;
    return result;
}

extern "C" DLLEXPORT int16_t CastStringToShortRetNull(bool *isNull, const char *str, int32_t strLen)
{
    int16_t result = 0;
    Status status = ConvertStringToInteger<int16_t>(result, str, strLen);
    *isNull = status != Status::CONVERT_SUCCESS;
    return result;
}

extern "C" DLLEXPORT int32_t CastStringToIntRetNull(bool *isNull, const char *str, int32_t strLen)
{
    int32_t result = 0;
    Status status = ConvertStringToInteger<int32_t>(result, str, strLen);
    *isNull = status != Status::CONVERT_SUCCESS;
    return result;
}

extern "C" DLLEXPORT int64_t CastStringToLongRetNull(bool *isNull, const char *str, int32_t strLen)
{
    int64_t result = 0;
    Status status = ConvertStringToInteger<int64_t>(result, str, strLen);
    *isNull = status != Status::CONVERT_SUCCESS;
    return result;
}

extern "C" DLLEXPORT double CastStringToDoubleRetNull(bool *isNull, const char *str, int32_t strLen)
{
    double result;
    Status status = ConvertStringToDouble(result, str, strLen);
    if (status != Status::CONVERT_SUCCESS) {
        *isNull = true;
        return 0;
    }
    return result;
}

extern "C" DLLEXPORT int64_t CastStringToDecimal64RetNull(bool *isNull, const char *str, int32_t strLen,
    int32_t outPrecision, int32_t outScale)
{
    std::string s = std::string(str, strLen);
    StringUtil::TrimString(s);
    if (!regex_match(s, g_decimalRegex)) {
        *isNull = true;
        return 0;
    }
    Decimal64 result(std::string(str, strLen));
    result.ReScale(outScale);
    if (result.IsOverflow(outPrecision) != OpStatus::SUCCESS) {
        *isNull = true;
        return 0;
    }
    return result.GetValue();
}

extern "C" DLLEXPORT int64_t CastStringToDecimal64RoundUpRetNull(bool *isNull, const char *str, int32_t strLen,
    int32_t outPrecision, int32_t outScale)
{
    std::string s = std::string(str, strLen);
    Decimal64<true> result(std::string(str, strLen));
    result.ReScale(outScale);
    if (result.IsOverflow(outPrecision) != OpStatus::SUCCESS) {
        *isNull = true;
        return 0;
    }
    return result.GetValue();
}

extern "C" DLLEXPORT void CastStringToDecimal128RetNull(bool *isNull, const char *str, int32_t strLen,
    int32_t outPrecision, int32_t outScale, int64_t *outHighPtr, uint64_t *outLowPtr)
{
    std::string s = std::string(str, strLen);
    StringUtil::TrimString(s);
    if (!regex_match(s, g_decimalRegex)) {
        *isNull = true;
        return;
    }
    Decimal128Wrapper result(s.c_str());
    result.ReScale(outScale);
    if (result.IsOverflow(outPrecision) != OpStatus::SUCCESS) {
        *isNull = true;
        return;
    }
    *outHighPtr = result.HighBits();
    *outLowPtr = result.LowBits();
}

extern "C" DLLEXPORT void CastStringToDecimal128RoundUpRetNull(bool *isNull, const char *str, int32_t strLen,
    int32_t outPrecision, int32_t outScale, int64_t *outHighPtr, uint64_t *outLowPtr)
{
    std::string s = std::string(str, strLen);
    StringUtil::TrimString(s);
    if (!regex_match(s, g_decimalRegex)) {
        *isNull = true;
        return;
    }
    Decimal128Wrapper<true> result(s.c_str());
    result.ReScale(outScale);
    if (result.IsOverflow(outPrecision) != OpStatus::SUCCESS) {
        *isNull = true;
        return;
    }
    *outHighPtr = result.HighBits();
    *outLowPtr = result.LowBits();
}

extern "C" DLLEXPORT const char *CastStrWithDiffWidthsRetNull(int64_t contextPtr, bool *isNull, const char *srcStr,
    int32_t srcLen, int32_t srcWidth, int32_t dstWidth, int32_t *outLen)
{
    return StringUtil::CastStrStr(isNull, srcStr, srcWidth, srcLen, outLen, dstWidth);
}

extern "C" DLLEXPORT int32_t InStr(const char *srcStr, int32_t srcLen, const char *subStr, int32_t subLen, bool isNull)
{
    // currently return 0 if not found that means 1-based
    if (isNull || subLen > srcLen) {
        return 0;
    }
    if (subLen == 0) {
        return 1;
    }

    int32_t tailPos = srcLen - subLen;
    int32_t cmpLen = subLen - 1;
    for (int32_t pos = 0; pos <= tailPos; ++pos) {
        if (srcStr[pos] == subStr[0] && memcmp(srcStr + pos + 1, subStr + 1, cmpLen) == 0) {
            auto result = omniruntime::Utf8Util::CountCodePoints(srcStr, pos);
            return (result + 1);
        }
    }
    return 0;
}

extern "C" DLLEXPORT bool StartsWithStr(const char *srcStr, int32_t srcLen, const char *matchStr, int32_t matchLen,
    bool isNull)
{
    if (isNull || matchLen > srcLen) {
        return false;
    }
    if (matchLen == 0) {
        return true;
    }
    return memcmp(srcStr, matchStr, matchLen) == 0;
}

extern "C" DLLEXPORT bool EndsWithStr(const char *srcStr, int32_t srcLen, const char *matchStr, int32_t matchLen,
    bool isNull)
{
    if (isNull || matchLen > srcLen) {
        return false;
    }
    if (matchLen == 0) {
        return true;
    }
    return memcmp(srcStr + srcLen - matchLen, matchStr, matchLen) == 0;
}

extern "C" DLLEXPORT bool RLikeStr(const char *str, int32_t strLen, const char *regexToMatch, int32_t regexLen,
    bool isNull)
{
    if (isNull) {
        return false;
    }
    const auto pattern = regexLen == 0 ? std::string_view() : std::string_view(regexToMatch, regexLen);
    const auto input = strLen == 0 ? std::string_view() : std::string_view(str, strLen);
    return stringImpl::GetPreparedRLike(pattern).Matches(input);
}

extern "C" DLLEXPORT bool RegexMatch(const char *srcStr, int32_t srcLen, const char *matchStr, int32_t matchLen,
    bool isNull)
{
    return RegexMatchWithContext(0, srcStr, srcLen, matchStr, matchLen, isNull);
}

extern "C" DLLEXPORT bool RegexMatchWithContext(int64_t contextPtr, const char *srcStr, int32_t srcLen,
    const char *matchStr, int32_t matchLen, bool isNull)
{
    try {
        return RLikeStr(srcStr, srcLen, matchStr, matchLen, isNull);
    } catch (const exception::OmniException &error) {
        if (contextPtr != 0) {
            SetError(contextPtr, error.what());
        }
        return false;
    }
}

extern "C" DLLEXPORT const char *CastDateToStringRetNull(int64_t contextPtr, bool *isNull, int32_t value,
    int32_t *outLen)
{
    Date32 date(value);
    auto ret = ArenaAllocatorMalloc(contextPtr, MAX_DAY_ONLY_LENGTH);
    *outLen = static_cast<int32_t>(date.ToString(ret, MAX_DAY_ONLY_LENGTH));
    return ret;
}

extern "C" DLLEXPORT const char *CastDateToString(int64_t contextPtr, int32_t value, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    Date32 date(value);
    auto ret = ArenaAllocatorMalloc(contextPtr, MAX_DAY_ONLY_LENGTH);
    *outLen = static_cast<int32_t>(date.ToString(ret, MAX_DAY_ONLY_LENGTH));
    return ret;
}

extern "C" DLLEXPORT char *Md5Str(int64_t contextPtr, const char *str, int32_t len, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    Md5Function md5(str, len);
    *outLen = 32;
    char *mdString = ArenaAllocatorMalloc(contextPtr, *outLen);
    md5.FinishHex(mdString);
    return mdString;
}

extern "C" DLLEXPORT bool ContainsStr(const char *srcStr, int32_t srcLen, const char *matchStr, int32_t matchLen,
    bool isNull)
{
    if (isNull || matchLen > srcLen) {
        return false;
    }
    if (matchLen == 0) {
        return true;
    }
    return StringUtil::StrContainsStr(srcStr, srcLen, matchStr, matchLen);
}

extern "C" DLLEXPORT const char *GreatestStr(const char *lValue, int32_t lLen, bool lIsNull, const char *rValue,
    int32_t rLen, bool rIsNull, bool *retIsNull, int32_t *outLen)
{
    if (lIsNull && rIsNull) {
        *retIsNull = true;
        *outLen = 0;
        return nullptr;
    }
    if (lIsNull) {
        *outLen = rLen;
        return rValue;
    }
    if (!rIsNull) {
        int32_t cmpRet = memcmp(lValue, rValue, std::min(lLen, rLen));
        if (cmpRet < 0 || (cmpRet == 0 && rLen > lLen)) {
            *outLen = rLen;
            return rValue;
        }
    }
    *outLen = lLen;
    return lValue;
}

extern "C" DLLEXPORT const char *EmptyToNull(const char *str, int32_t len, bool isNull, int32_t *outLen)
{
    if (len == 0 || isNull) {
        *outLen = 0;
        return nullptr;
    }

    *outLen = len;
    return str;
}

extern "C" DLLEXPORT const char *StaticInvokeVarcharTypeWriteSideCheck(int64_t contextPtr, const char *str, int32_t len,
    int32_t limit, bool isNull, int32_t *outLen)
{
    if (isNull) {
        *outLen = 0;
        return nullptr;
    }
    int32_t ssLen = StringUtil::NumChars(str, len);
    if (ssLen <= limit) {
        *outLen = len;
        return str;
    }
    int32_t numTailSpacesToTrim = ssLen - limit;
    int32_t endIdx = len - 1;
    int32_t trimTo = len - numTailSpacesToTrim;
    while (endIdx >= trimTo && str[endIdx] == 0x20) {
        endIdx--;
    }
    int32_t outByteNum = endIdx + 1;
    ssLen = StringUtil::NumChars(str, outByteNum);
    if (ssLen > limit) {
        std::ostringstream errorMessage;
        errorMessage << "Exceeds varchar type length limitation: " << limit;
        SetError(contextPtr, errorMessage.str());
        *outLen = 0;
        return nullptr;
    }

    auto padded = ArenaAllocatorMalloc(contextPtr, outByteNum + 1);
    memcpy(padded, str, outByteNum);
    padded[outByteNum] = '\0';
    *outLen = outByteNum;
    return padded;
}

extern "C" DLLEXPORT const char *StaticInvokeCharTypeWriteSideCheck(int64_t contextPtr, const char *str, int32_t len,
    int32_t limit, bool isNull, int32_t *outLen)
{
    if (isNull) {
        *outLen = 0;
        return nullptr;
    }
    int32_t ssLen = StringUtil::NumChars(str, len);
    if (ssLen == limit) {
        *outLen = len;
        return str;
    }
    if (ssLen < limit) {
        int32_t numTailSpacesToAdd = limit - ssLen;
        *outLen = len + numTailSpacesToAdd;
        auto resStr = ArenaAllocatorMalloc(contextPtr, *outLen + 1);
        memcpy(resStr, str, len);
        memset(resStr + len, ' ', numTailSpacesToAdd);
        resStr[*outLen] = '\0';
        return resStr;
    }
    int32_t numTailSpacesToTrim = ssLen - limit;
    int32_t endIdx = len - 1;
    int32_t trimTo = len - numTailSpacesToTrim;
    while (endIdx >= trimTo && str[endIdx] == 0x20) {
        endIdx--;
    }
    int32_t outByteNum = endIdx + 1;
    ssLen = StringUtil::NumChars(str, outByteNum);
    if (ssLen > limit) {
        std::ostringstream errorMessage;
        errorMessage << "Exceeds char type length limitation: " << limit;
        SetError(contextPtr, errorMessage.str());
        *outLen = 0;
        return nullptr;
    }

    auto padded = ArenaAllocatorMalloc(contextPtr, outByteNum + 1);
    memcpy(padded, str, outByteNum);
    padded[outByteNum] = '\0';
    *outLen = outByteNum;
    return padded;
}

extern "C" DLLEXPORT const char *StaticInvokeCharReadPadding(int64_t contextPtr, const char *str, int32_t len,
    int32_t limit, bool isNull, int32_t *outLen)
{
    if (isNull) {
        *outLen = 0;
        return nullptr;
    }
    int32_t ssLen = StringUtil::NumChars(str, len);
    if (ssLen >= limit) {
        *outLen = len;
        return str;
    }
    int32_t diff = limit - ssLen;
    int32_t outByteNum = len + diff + 1;
    auto padded = ArenaAllocatorMalloc(contextPtr, outByteNum);
    if (len > 0) {
        memcpy(padded, str, len);
    }
    memset(padded + len, ' ', diff);
    padded[outByteNum - 1] = '\0';
    *outLen = outByteNum - 1;
    return padded;
}

extern "C" DLLEXPORT const char *SubstringIndex(int64_t contextPtr, const char *str, int32_t strLen, const char *delim,
    int32_t delimLen, int32_t count, bool isNull, int32_t *outLen)
{
    if (count == 0 || isNull) {
        *outLen = 0;
        return nullptr;
    }

    int64_t index;
    if (count > 0) {
        index = stringImpl::StringPosition<true, true>(std::string_view(str, strLen), std::string_view(delim, delimLen),
            count);
    } else {
        index = stringImpl::StringPosition<true, false>(std::string_view(str, strLen),
            std::string_view(delim, delimLen), -count);
    }

    // If 'delim' is not found or found fewer than 'count' times,
    // return the input string directly.
    if (index == 0) {
        auto result = ArenaAllocatorMalloc(contextPtr, strLen);
        memcpy(result, str, strLen);
        *outLen = strLen;
        return result;
    }

    auto start = 0;
    auto length = strLen;
    const auto delimLength = delimLen;
    if (count > 0) {
        length = index - 1;
    } else {
        start = index + delimLength - 1;
        length -= start;
    }

    auto result = ArenaAllocatorMalloc(contextPtr, length);
    memcpy(result, str + start, length);
    *outLen = length;
    return result;
}


// Byte-accounting constants for compiled regexes. RE2::ProgramSize() returns an approximate
// instruction count, not a byte count, and it covers neither the reverse program, the lazily
// built DFA cache, the RE2 object itself, nor our own container nodes. Give every entry a
// conservative estimate on top of an explicitly bounded DFA budget so MAX_CACHE_BYTES is a
// genuine ceiling instead of an entry-count heuristic.
static constexpr size_t RE2_BYTES_PER_PROGRAM_INST = 32;
static constexpr int64_t RE2_MAX_MEM_PER_REGEX = 256 * 1024;
static constexpr size_t RE2_ENTRY_FIXED_BYTES = 2048;

// Bounded LRU cache for compiled regexes used by regexp_extract.
// The old implementation called clear() once the map filled up, so a single cold pattern wiped
// every hot entry and triggered a recompile storm. A real LRU keeps the frequently used patterns
// resident and only evicts the least recently used entry.
class Re2LruCache {
    struct Entry {
        std::shared_ptr<const re2::RE2> re;
        size_t bytes;
        std::list<std::string>::iterator pos;
    };

public:
    // Read-only probe for the shared-lock fast path. It intentionally does not refresh the
    // recency order, so concurrent readers never need the exclusive lock; the eviction order is
    // therefore approximate, which is the right trade-off for a compile cache.
    std::shared_ptr<const re2::RE2> Peek(const std::string &key) const
    {
        auto iter = index_.find(key);
        return iter == index_.end() ? nullptr : iter->second.re;
    }

    std::shared_ptr<const re2::RE2> Get(const std::string &key)
    {
        auto iter = index_.find(key);
        if (iter == index_.end()) {
            return nullptr;
        }
        order_.splice(order_.begin(), order_, iter->second.pos);
        return iter->second.re;
    }

    void Put(const std::string &key, std::shared_ptr<const re2::RE2> re)
    {
        const size_t entryBytes = EstimateEntryBytes(*re, key.size());
        // A single regex whose estimate exceeds the whole budget must not be pinned: caching it
        // would either break the ceiling or evict everything else and guarantee thrashing.
        if (entryBytes > MAX_CACHE_BYTES) {
            return;
        }
        auto iter = index_.find(key);
        if (iter != index_.end()) {
            bytes_ -= iter->second.bytes;
            iter->second.re = std::move(re);
            iter->second.bytes = entryBytes;
            bytes_ += entryBytes;
            order_.splice(order_.begin(), order_, iter->second.pos);
            return;
        }
        while (!order_.empty() &&
               (index_.size() >= MAX_CACHE_SIZE || bytes_ + entryBytes > MAX_CACHE_BYTES)) {
            EvictLeastRecent();
        }
        order_.push_front(key);
        bytes_ += entryBytes;
        index_.emplace(key, Entry{std::move(re), entryBytes, order_.begin()});
    }

private:
    static size_t EstimateEntryBytes(const re2::RE2 &re, size_t keyBytes)
    {
        const int progSize = re.ProgramSize();
        const size_t instCount = progSize > 0 ? static_cast<size_t>(progSize) : 0;
        // Forward + reverse program, the DFA budget, the object and our own nodes.
        return keyBytes + sizeof(Entry) + RE2_ENTRY_FIXED_BYTES +
            2 * instCount * RE2_BYTES_PER_PROGRAM_INST + static_cast<size_t>(RE2_MAX_MEM_PER_REGEX);
    }

    // Sized so a whole analytic batch of distinct patterns stays resident; the memory cost is a
    // few MB in the worst case, far below what a recompile storm costs in CPU time.
    static constexpr size_t MAX_CACHE_SIZE = 1024;
    // Hard ceiling on resident compiled-regex memory: every entry accounts for its program
    // estimate plus the per-regex DFA budget, so this bound is enforceable rather than nominal.
    static constexpr size_t MAX_CACHE_BYTES = 64ULL * 1024 * 1024;

    void EvictLeastRecent()
    {
        auto victim = index_.find(order_.back());
        bytes_ -= victim->second.bytes;
        index_.erase(victim);
        order_.pop_back();
    }

    std::list<std::string> order_; // front = most recently used
    std::unordered_map<std::string, Entry> index_;
    size_t bytes_ = 0;
};

static Re2LruCache re2_cache;
static std::shared_mutex re2_mutex;

static constexpr std::array<bool, 128> GetMetaCharTable() {
    std::array<bool, 128> arr{};
    const char meta[] = R"(\.+*?^$()[]{}|)";
    for (char c : meta) {
        arr[static_cast<uint8_t>(c)] = true;
    }
    return arr;
}
static constexpr std::array<bool, 128> g_re_meta_chars = GetMetaCharTable();

namespace {

// Per-thread hot cache for compiled regexes. The common analytic case applies the same
// handful of patterns to every row, so a tiny thread-local cache lets us skip the global
// shared_mutex and the per-row std::string construction entirely on the hot path.
constexpr size_t TLS_RE2_CACHE_SIZE = 8;

struct TlsRe2Entry {
    std::string key;
    // weak_ptr so the thread-local cache never keeps a regex alive that the global LRU has
    // already evicted; otherwise 8 stale entries per thread could pin memory outside the budget.
    std::weak_ptr<const re2::RE2> re;
};

static thread_local std::vector<TlsRe2Entry> tls_re2_cache;

// Reused across rows to avoid a heap allocation per call. regexp_extract is a leaf call,
// so re-entrancy on the same thread cannot happen.
static thread_local std::vector<re2::StringPiece> tls_submatch;

std::shared_ptr<const re2::RE2> CompileRe2(const std::string &key)
{
    // Options are spelled out instead of RE2::Quiet so the per-regex DFA budget matches what
    // Re2LruCache accounts for.
    re2::RE2::Options options;
    options.set_log_errors(false);
    options.set_max_mem(RE2_MAX_MEM_PER_REGEX);
    return std::make_shared<re2::RE2>(stringImpl::toStringPiece(key), options);
}

std::shared_ptr<const re2::RE2> GetOrCompileRe2(int64_t contextPtr, const char *pattern, int32_t patternLen)
{
    for (auto iter = tls_re2_cache.begin(); iter != tls_re2_cache.end(); ++iter) {
        if (iter->key.size() == static_cast<size_t>(patternLen) &&
            memcmp(iter->key.data(), pattern, patternLen) == 0) {
            if (auto re = iter->re.lock()) {
                return re;
            }
            // The global LRU evicted it; drop the dead entry and fall through to re-resolve.
            tls_re2_cache.erase(iter);
            break;
        }
    }

    std::string key(pattern, patternLen);
    std::shared_ptr<const re2::RE2> re_sp;
    {
        // Read-only probe under a shared lock: threads with distinct patterns can resolve cache
        // hits in parallel instead of serialising on the exclusive lock.
        std::shared_lock<std::shared_mutex> lock(re2_mutex);
        re_sp = re2_cache.Peek(key);
    }
    if (!re_sp) {
        std::unique_lock<std::shared_mutex> lock(re2_mutex);
        // Re-check under the exclusive lock: another thread may have compiled it meanwhile.
        re_sp = re2_cache.Get(key);
        if (!re_sp) {
            auto re_uptr = CompileRe2(key);
            if (!re_uptr->ok()) {
                SetError(contextPtr, "Regex compile failed: " + key);
                return nullptr;
            }
            re_sp = re_uptr;
            re2_cache.Put(key, std::move(re_uptr));
        }
    }

    if (tls_re2_cache.size() >= TLS_RE2_CACHE_SIZE) {
        tls_re2_cache.erase(tls_re2_cache.begin());
    }
    tls_re2_cache.push_back(TlsRe2Entry{key, re_sp});
    return re_sp;
}

} // namespace

extern "C" DLLEXPORT const char *Re2SearchAndExtract(int64_t contextPtr, const char *str, int32_t strLen,
    const char *pattern, int32_t patternLen, int32_t idx, bool isNull, int32_t *outLen)
{
    *outLen = 0;
    if (isNull) {
        return nullptr;
    }
    if (patternLen < 0) {
        SetError(contextPtr, "Regex compile failed: invalid pattern length");
        return nullptr;
    }

    const auto patternView = patternLen == 0 ? std::string_view("") : std::string_view(pattern, patternLen);
    const auto input = str == nullptr || strLen <= 0 ? std::string_view("") : std::string_view(str, strLen);
    const auto *empty = reinterpret_cast<const char *>(EMPTY);
    const auto invalidGroup = [&] {
        SetError(contextPtr, "No group " + std::to_string(idx) + " in regex '" + std::string(patternView) + "'");
        return nullptr;
    };

    // Literal patterns, including the empty pattern, only have group 0.
    bool isLiteral = true;
    for (unsigned char byte : patternView) {
        // Only ASCII may take the literal fast path: a non-ASCII byte can be part of an invalid
        // UTF-8 pattern that RE2 would reject, while find() would happily match it.
        if (byte >= 128 || g_re_meta_chars[byte]) {
            isLiteral = false;
            break;
        }
    }
    if (isLiteral) {
        const auto position = input.find(patternView);
        if (position == std::string_view::npos) {
            return empty;
        }
        if (idx != 0) {
            return invalidGroup();
        }
        if (patternView.empty()) {
            return empty;
        }
        // Return a view into the input, which stays alive while the result is consumed.
        *outLen = patternLen;
        return input.data() + position;
    }

    auto re_sp = GetOrCompileRe2(contextPtr, pattern, patternLen);
    if (!re_sp) {
        return nullptr;
    }
    const re2::RE2 &re = *re_sp;
    const auto text = stringImpl::toStringPiece(input);
    if (idx < 0 || idx > re.NumberOfCapturingGroups()) {
        // Spark validates the group after a match. Search without allocating capture slots.
        if (re.Match(text, 0, text.size(), RE2::UNANCHORED, nullptr, 0)) {
            return invalidGroup();
        }
        return empty;
    }
    const size_t groupCount = static_cast<size_t>(idx) + 1;
    if (tls_submatch.size() < groupCount) {
        tls_submatch.resize(groupCount);
    }
    re2::StringPiece *groups = tls_submatch.data();
    // Reset reused slots so a non-participating group never carries a stale value forward.
    for (size_t i = 0; i < groupCount; ++i) {
        groups[i] = re2::StringPiece();
    }

    if (!re.Match(text, 0, text.size(), RE2::UNANCHORED, groups, static_cast<int>(groupCount))) {
        return empty;
    }
    const re2::StringPiece extracted = groups[idx];
    // A non-participating optional group yields an empty piece whose data() may be null.
    if (extracted.empty()) {
        return empty;
    }
    *outLen = static_cast<int32_t>(extracted.size());
    // RE2's StringPiece points into `str`; avoid an arena allocation and a
    // redundant copy.  Downstream string expressions consume this view before
    // the input vector is released, the same lifetime contract used by substr.
    return extracted.data();
}

extern "C" DLLEXPORT const char *RegexpReplace(int64_t contextPtr, const char *stringInput, int32_t stringInputLen,
    const char *pattern, int32_t patternLen, const char *replacement, int32_t replacementLen, int32_t position,
    bool isNull, int32_t *outLen)
{
    *outLen = 0;
    if (isNull || stringInputLen < 0 || patternLen < 0 || replacementLen < 0 ||
        (stringInputLen > 0 && stringInput == nullptr) || (patternLen > 0 && pattern == nullptr)) {
        return nullptr;
    }
    if (position < 1) {
        SetError(contextPtr, "regexp_replace requires a position >= 1");
        return nullptr;
    }

    const auto input = stringInputLen == 0 ? std::string_view() : std::string_view(stringInput, stringInputLen);
    const auto start = stringImpl::RegexpReplaceStart(input, position);
    std::optional<std::string> replaced;
    if (start) {
        const auto patternView = patternLen == 0 ? std::string_view() : std::string_view(pattern, patternLen);
        const auto replacementView = replacement == nullptr || replacementLen == 0
            ? std::string_view() : std::string_view(replacement, replacementLen);
        static thread_local std::optional<stringImpl::PreparedRegexpReplace> prepared;
        if (!prepared || !prepared->HasPattern(patternView)) {
            prepared.emplace(patternView);
        }
        try {
            replaced = prepared->Replace(input, *start, replacementView, true);
        } catch (const omniruntime::exception::OmniException &error) {
            SetError(contextPtr, error.what());
            return nullptr;
        }
        if (!replaced) {
            SetError(contextPtr, ("Regex compile failed: " + std::string(patternView)).c_str());
            return nullptr;
        }
    }

    const auto output = replaced ? std::string_view(*replaced) : input;
    if (output.empty()) {
        return reinterpret_cast<const char *>(EMPTY);
    }
    if (output.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        SetError(contextPtr, "regexp_replace result is too long");
        return nullptr;
    }
    auto result = ArenaAllocatorMalloc(contextPtr, output.size());
    if (result != nullptr) {
        memcpy(result, output.data(), output.size());
        *outLen = static_cast<int32_t>(output.size());
    }
    return result;
}
extern "C" DLLEXPORT const char *TrimStr(int64_t contextPtr, const char *trimStr, int32_t trimStrLen,
    const char *srcStr, int32_t srcStrLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    bool hasErr = false;
    const char *ret = StringUtil::Trim(contextPtr, srcStr, srcStrLen, trimStr, trimStrLen, &hasErr, outLen);
    if (hasErr) {
        SetError(contextPtr, " trim failed ");
        return nullptr;
    }
    return ret;
}

extern "C" DLLEXPORT const char *Trim1Str(int64_t contextPtr, const char *srcStr, int32_t srcStrLen, bool isNull,
    int32_t *outLen)
{
    *outLen = 0;
    if (isNull || srcStr == nullptr || srcStrLen <= 0) {
        return nullptr;
    }
    const char trimChar = ' ';
    int32_t start = 0;
    while (start < srcStrLen && srcStr[start] == trimChar) {
        start++;
    }
    int32_t end = srcStrLen - 1;
    while (end >= start && srcStr[end] == trimChar) {
        end--;
    }
    if (start > end) {
        return nullptr;
    }
    *outLen = end - start + 1;
    char *ret = static_cast<char*>(ArenaAllocatorMalloc(contextPtr, *outLen + 1));
    if (ret == nullptr) {
        SetError(contextPtr, "Trim: malloc failed");
        return nullptr;
    }
    memcpy(ret, srcStr + start, *outLen);
    return ret;
}

extern "C" DLLEXPORT const char *LeftTrimStr(int64_t contextPtr, const char *trimStr, int32_t trimStrLen,
    const char *srcStr, int32_t srcStrLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    bool hasErr = false;
    const char *ret = StringUtil::LTrim(contextPtr, srcStr, srcStrLen, trimStr, trimStrLen, &hasErr, outLen);
    if (hasErr) {
        SetError(contextPtr, " ltrim failed ");
        return nullptr;
    }
    return ret;
}

extern "C" DLLEXPORT const char *RightTrimStr(int64_t contextPtr, const char *trimStr, int32_t trimStrLen,
    const char *srcStr, int32_t srcStrLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        return nullptr;
    }
    bool hasErr = false;
    const char *ret = StringUtil::RTrim(contextPtr, srcStr, srcStrLen, trimStr, trimStrLen, &hasErr, outLen);
    if (hasErr) {
        SetError(contextPtr, " rtrim failed ");
        return nullptr;
    }
    return ret;
}

extern "C" DLLEXPORT int64_t CastStringToTimestamp(int64_t contextPtr, const char *str, int32_t strLen, bool isNull)
{
    if (isNull) {
        return 0;
    }
    std::string_view view(str, strLen);
    auto conversionResult = omniruntime::type::util::fromTimestampWithTimezoneString(view.data(), view.size());
    if (conversionResult.hasError()) {
        std::string s(str, strLen);
        std::ostringstream errorMessage;
        errorMessage << "Cannot cast '" << s << "' to Timestamp.";
        SetError(contextPtr, errorMessage.str());
        return 0;
    }

    auto sessionTimezone = tz::locateZone("Asia/Shanghai");
    return omniruntime::type::util::fromParsedTimestampWithTimeZone(conversionResult.value(), sessionTimezone).toMicros();
}

extern "C" DLLEXPORT int64_t CastStringToTimestampReturnNull(bool *isNull, const char *str, int32_t strLen)
{
    std::string_view view(str, strLen);
    auto conversionResult = omniruntime::type::util::fromTimestampWithTimezoneString(view.data(), view.size());
    if (conversionResult.hasError()) {
        *isNull = true;
        return 0;
    }
    *isNull = false;
    auto sessionTimezone = tz::locateZone("Asia/Shanghai");
    return omniruntime::type::util::fromParsedTimestampWithTimeZone(conversionResult.value(), sessionTimezone).toMicros();
}
}

