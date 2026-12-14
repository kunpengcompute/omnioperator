/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#pragma once

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <re2/re2.h>

#include "util/omni_exception.h"

namespace omniruntime::stringImpl {

class PreparedRLike {
public:
    explicit PreparedRLike(std::string_view pattern) : pattern_(pattern)
    {
        // Let RE2 validate non-ASCII patterns, even when they contain no metacharacters.
        if (pattern.find_first_of(R"(\.^$|?*+()[]{})") != std::string_view::npos ||
            std::any_of(pattern.begin(), pattern.end(), [](unsigned char c) { return c >= 128; })) {
            regex_ = std::make_unique<RE2>(re2::StringPiece(pattern_.data(), pattern_.size()), RE2::Quiet);
            if (!regex_->ok()) {
                OMNI_USER_FAIL("Invalid regular expression '{}': {}", pattern_, regex_->error());
            }
        }
    }

    bool HasPattern(std::string_view pattern) const
    {
        return pattern_ == pattern;
    }

    bool Matches(std::string_view input) const
    {
        if (!regex_) {
            return input.find(pattern_) != std::string_view::npos;
        }
        return RE2::PartialMatch(re2::StringPiece(input.empty() ? "" : input.data(), input.size()), *regex_);
    }

private:
    std::string pattern_;
    std::unique_ptr<RE2> regex_;
};

// Keep the returned reference only until the next cache lookup on this thread.
inline const PreparedRLike &GetPreparedRLike(std::string_view pattern)
{
    constexpr size_t CAPACITY = 8;
    static thread_local std::vector<PreparedRLike> cache;
    for (auto entry = cache.rbegin(); entry != cache.rend(); ++entry) {
        if (entry->HasPattern(pattern)) {
            return *entry;
        }
    }

    PreparedRLike prepared(pattern);
    if (cache.size() == CAPACITY) {
        cache.erase(cache.begin());
    }
    cache.push_back(std::move(prepared));
    return cache.back();
}

} // namespace omniruntime::stringImpl
