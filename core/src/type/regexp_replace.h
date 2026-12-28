/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "type/string_Impl.h"

namespace omniruntime::stringImpl {

// Spark measures the start position in UTF-16 code units. Decode the prefix
// instead of indexing UTF-8 bytes. If the position bisects a supplementary
// character, begin at the next UTF-8 boundary.
inline std::optional<size_t> RegexpReplaceStart(std::string_view input, int32_t position)
{
    // Spark 3.2 skips replacement when the start is beyond the last character.
    if (input.empty()) {
        return std::nullopt;
    }
    if (position == 1) {
        return 0;
    }
    size_t remaining = static_cast<size_t>(position - 1);
    size_t offset = 0;
    while (remaining && offset < input.size()) {
        int width = 0;
        const int32_t codePoint = utf8proc_codepoint(input.data() + offset, input.data() + input.size(), width);
        offset += width > 0 ? static_cast<size_t>(width) : 1;
        const size_t units = codePoint > 0xffff ? 2 : 1;
        remaining -= std::min(remaining, units);
    }
    if (offset == input.size()) {
        return std::nullopt;
    }
    return offset;
}

class PreparedRegexpReplace {
public:
    explicit PreparedRegexpReplace(std::string_view pattern)
        : pattern_(pattern), literal_(!pattern.empty() &&
            pattern.find_first_of(R"(\.+*?^$()[]{}|)") == std::string_view::npos)
    {
    }

    bool HasPattern(std::string_view pattern) const
    {
        return pattern_ == pattern;
    }

    // The caller has already checked for NULL and for a start beyond the input.
    // An absent result means RE2 rejected the pattern.
    std::optional<std::string> Replace(std::string_view input, size_t start, std::string_view replacement,
        bool reuseReplacement)
    {
        if (literal_ && std::none_of(replacement.begin(), replacement.end(),
                [](char ch) { return ch == '$' || ch == '\\'; })) {
            return ReplaceLiteral(input, start, replacement);
        }

        if (!compiled_) {
            regex_ = GetOrCompile(pattern_);
            compiled_ = true;
        }
        if (!regex_) {
            return std::nullopt;
        }

        if (reuseReplacement && replacement_ && *replacement_ == replacement) {
            return ReplaceWithRewrite(input, start, rewrite_);
        }
        std::string rewrite;
        try {
            rewrite = PrepareRegexpReplaceReplacement(*regex_, replacement);
        } catch (const exception::OmniException &) {
            // A replacement reference is evaluated only if the input matches.
            if (!RE2::PartialMatch(toStringPiece(input.substr(start)), *regex_)) {
                return std::string(input);
            }
            throw;
        }
        if (reuseReplacement) {
            replacement_.emplace(replacement);
            rewrite_ = std::move(rewrite);
            return ReplaceWithRewrite(input, start, rewrite_);
        }
        return ReplaceWithRewrite(input, start, rewrite);
    }

private:
    static std::string RewriteNamedGroups(std::string pattern)
    {
        if (pattern.find("(?<") == std::string::npos) {
            return pattern;
        }

        std::string rewritten;
        size_t copied = 0;
        bool inCharClass = false;
        for (size_t offset = 0; offset < pattern.size(); ++offset) {
            const char ch = pattern[offset];
            if (ch == '\\' && offset + 1 < pattern.size()) {
                if (pattern[++offset] == 'Q') {
                    const auto quoteEnd = pattern.find(R"(\E)", offset + 1);
                    if (quoteEnd == std::string::npos) {
                        break;
                    }
                    offset = quoteEnd + 1;
                }
                continue;
            }
            if (inCharClass) {
                if (ch == '[' && pattern.compare(offset, 2, "[:") == 0) {
                    // The closing bracket of a POSIX class belongs to that class.
                    const auto end = pattern.find_first_of("[]", offset + 2);
                    if (end != std::string::npos && pattern[end] == ']' && pattern[end - 1] == ':') {
                        offset = end;
                    }
                } else if (ch == ']') {
                    inCharClass = false;
                }
                continue;
            }
            if (ch == '[') {
                inCharClass = true;
                if (offset + 1 < pattern.size() && pattern[offset + 1] == '^') {
                    ++offset;
                }
                // ']' is literal as the first member of a character class.
                if (offset + 1 < pattern.size() && pattern[offset + 1] == ']') {
                    ++offset;
                }
                continue;
            }
            if (ch == '(' && pattern.compare(offset, 3, "(?<") == 0 && offset + 3 < pattern.size() &&
                pattern[offset + 3] != '=' && pattern[offset + 3] != '!') {
                // Convert the group opener and let RE2 validate the group name.
                const size_t insertAt = offset + 2;
                rewritten.append(pattern, copied, insertAt - copied);
                rewritten.push_back('P');
                copied = insertAt;
            }
        }
        if (copied == 0) {
            return pattern;
        }
        rewritten.append(pattern, copied, std::string::npos);
        return rewritten;
    }

    // Cache the classification with the regex, including for per-row dynamic patterns.
    struct CompiledRegex final : RE2 {
        explicit CompiledRegex(const std::string &pattern)
            : RE2(toStringPiece(pattern), RE2::Quiet), mayMatchEmpty(ok() && CanMatchEmpty(pattern))
        {}

        const bool mayMatchEmpty;

    private:
        bool CanMatchEmpty(std::string_view pattern) const
        {
            // Skip the extra RE2 match on cache misses for simple consuming patterns such as [0-9]+.
            if (pattern.find_first_of(R"(*?{|(^$\)") == std::string_view::npos) {
                return false;
            }
            // A word boundary may require surrounding text even for a zero-length match.
            return pattern.find(R"(\b)") != std::string_view::npos || RE2::FullMatch("", *this);
        }
    };

    static std::shared_ptr<const CompiledRegex> GetOrCompile(std::string pattern)
    {
        pattern = RewriteNamedGroups(std::move(pattern));

        static std::unordered_map<std::string, std::shared_ptr<const CompiledRegex>> cache;
        static std::shared_mutex mutex;
        constexpr size_t kMaxCacheSize = 128;
        {
            std::shared_lock lock(mutex);
            const auto cached = cache.find(pattern);
            if (cached != cache.end()) {
                return cached->second;
            }
        }
        std::unique_lock lock(mutex);
        const auto cached = cache.find(pattern);
        if (cached != cache.end()) {
            return cached->second;
        }
        auto compiled = std::make_shared<const CompiledRegex>(pattern);
        if (!compiled->ok()) {
            return nullptr;
        }
        if (cache.size() == kMaxCacheSize) {
            cache.clear();
        }
        cache.emplace(std::move(pattern), compiled);
        return compiled;
    }

    std::string ReplaceLiteral(std::string_view input, size_t start, std::string_view replacement) const
    {
        size_t match = input.find(pattern_, start);
        if (match == std::string_view::npos) {
            return std::string(input);
        }
        // Include the first replacement in the reservation when it grows the string.
        std::string result;
        result.reserve(input.size() - pattern_.size() + replacement.size());
        size_t previous = 0;
        for (; match != std::string_view::npos; match = input.find(pattern_, previous)) {
            result.append(input.substr(previous, match - previous));
            result.append(replacement);
            previous = match + pattern_.size();
        }
        result.append(input.substr(previous));
        return result;
    }

    std::string ReplaceNullablePattern(std::string_view input, size_t start, const std::string &rewrite) const
    {
        const auto text = toStringPiece(input.substr(start));
        // PrepareRegexpReplaceReplacement supports single-digit references only.
        re2::StringPiece groups[10];
        const int count = RE2::MaxSubmatch(rewrite) + 1;
        std::string result(input.substr(0, start));
        size_t copied = 0;
        size_t search = 0;
        while (regex_->Match(text, search, text.size(), RE2::UNANCHORED, groups, count)) {
            const size_t begin = groups[0].data() - text.data();
            result.append(text.data() + copied, begin - copied);
            regex_->Rewrite(&result, rewrite, groups, count);
            copied = begin + groups[0].size();
            search = copied;
            // Matcher.find() advances one UTF-16 unit only after an empty match.
            if (begin != copied) {
                continue;
            }
            if (search == text.size()) {
                break;
            }
            int width = 0;
            const auto cp = utf8proc_codepoint(text.data() + search, text.data() + text.size(), width);
            if (cp > 0xffff && !rewrite.empty()) {
                // Test only the empty match between the two non-word surrogate halves.
                std::string insertion;
                if (regex_->Match(text, search + 1, search + 1, RE2::ANCHOR_START, groups, count)) {
                    regex_->Rewrite(&insertion, rewrite, groups, count);
                }
                if (!insertion.empty()) {
                    result.push_back('?');
                    result.append(insertion);
                    result.push_back('?');
                    copied += width;
                }
            }
            search += width > 0 ? static_cast<size_t>(width) : 1;
        }
        result.append(text.data() + copied, text.size() - copied);
        return result;
    }

    std::string ReplaceWithRewrite(std::string_view input, size_t start, const std::string &rewrite) const
    {
        if (pattern_.empty()) {
            std::string insertion;
            RE2::Replace(&insertion, *regex_, rewrite);
            if (insertion.empty()) {
                return std::string(input);
            }

            // Java finds an empty match between every pair of UTF-16 code units.
            // If a nonempty insertion splits a surrogate pair, Java's UTF-8
            // encoder emits '?' for each unpaired surrogate.
            std::string result(input.substr(0, start));
            result.append(insertion);
            for (size_t offset = start; offset < input.size();) {
                int width = 0;
                const auto codePoint = utf8proc_codepoint(input.data() + offset, input.data() + input.size(), width);
                const size_t bytes = width > 0 ? static_cast<size_t>(width) : 1;
                if (codePoint > 0xffff) {
                    result.push_back('?');
                    result.append(insertion);
                    result.push_back('?');
                } else {
                    result.append(input.substr(offset, bytes));
                }
                result.append(insertion);
                offset += bytes;
            }
            return result;
        }

        if (regex_->mayMatchEmpty) {
            return ReplaceNullablePattern(input, start, rewrite);
        }
        std::string target(input.substr(start));
        RE2::GlobalReplace(&target, *regex_, rewrite);
        if (start != 0) {
            target.insert(0, input.substr(0, start));
        }
        return target;
    }

    std::string pattern_;
    bool literal_;
    bool compiled_ = false;
    std::shared_ptr<const CompiledRegex> regex_;
    std::optional<std::string> replacement_;
    std::string rewrite_;
};

} // namespace omniruntime::stringImpl
