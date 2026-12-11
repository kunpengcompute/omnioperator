/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink REGEXP function
 */

#include "FlinkRegexp.h"

#include <memory>
#include <string>
#include <re2/re2.h>
#include <unicode/regex.h>

namespace omniruntime::vectorization {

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
    thread_local std::string cachedPattern;
    thread_local std::unique_ptr<RE2> cachedRegex;
    thread_local std::unique_ptr<icu::RegexPattern> extendedRegex;
    thread_local bool triedExtendedRegex = false;
    if (cachedPattern != pattern) {
        cachedPattern.assign(pattern);
        cachedRegex = std::make_unique<RE2>(re2::StringPiece(pattern.data(), pattern.size()), RE2::Quiet);
        extendedRegex.reset();
        triedExtendedRegex = false;
    }
    // RE2 treats malformed repetitions such as "{}" as literals. Flink's Java pattern rejects them.
    const bool validateRepetition = pattern.find('{') != std::string_view::npos;
    if (cachedRegex->ok() && !validateRepetition) {
        result = RE2::PartialMatch(re2::StringPiece(text.data(), text.size()), *cachedRegex);
        return;
    }
    // Java accepts constructs such as lookarounds and backreferences that RE2 rejects.
    UErrorCode status = U_ZERO_ERROR;
    if (!triedExtendedRegex) {
        triedExtendedRegex = true;
        const auto unicodePattern = icu::UnicodeString::fromUTF8(
            icu::StringPiece(pattern.data(), static_cast<int32_t>(pattern.size())));
        extendedRegex.reset(icu::RegexPattern::compile(unicodePattern, 0, status));
        if (U_FAILURE(status)) {
            extendedRegex.reset();
        }
    }
    if (!extendedRegex) {
        result = false;
        return;
    }
    if (cachedRegex->ok()) {
        result = RE2::PartialMatch(re2::StringPiece(text.data(), text.size()), *cachedRegex);
        return;
    }
    const auto unicodeText = icu::UnicodeString::fromUTF8(
        icu::StringPiece(text.data(), static_cast<int32_t>(text.size())));
    std::unique_ptr<icu::RegexMatcher> matcher(extendedRegex->matcher(unicodeText, status));
    result = U_SUCCESS(status) && matcher && matcher->find(status) && U_SUCCESS(status);
}

} // namespace omniruntime::vectorization
