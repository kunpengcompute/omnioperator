/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 * Description: SQL split vector function
 */

#pragma once
#include <limits>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>
#include <re2/re2.h>

#include "util/utf8_util.h"
#include "vector/array_vector.h"
#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::op;

class SplitFunction final : public VectorFunction {
public:
    explicit SplitFunction(bool hasLimit = true) : hasLimit_(hasLimit) {}

    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &, BaseVector *&result,
        ExecutionContext *) const override
    {
        auto limitArg = MakeVectorArgGuard(hasLimit_ ? args.top() : nullptr);
        if (hasLimit_) {
            args.pop();
        }
        auto delimiterArg = MakeVectorArgGuard(args.top());
        args.pop();
        auto inputArg = MakeVectorArgGuard(args.top());
        args.pop();

        const auto rowSize = inputArg->GetSize();
        auto output = std::make_unique<ArrayVector>(rowSize);
        std::vector<std::string_view> parts;
        const bool constantDelimiter = delimiterArg->GetEncoding() == OMNI_ENCODING_CONST;
        const re2::RE2 *constantRegex = nullptr;
        for (int32_t row = 0; row < rowSize; ++row) {
            if (IsRowNull(inputArg.get(), row) || IsRowNull(delimiterArg.get(), row) ||
                (limitArg && IsRowNull(limitArg.get(), row))) {
                output->SetNull(row);
                continue;
            }

            const auto input = VectorHelper::GetStringValueFromVector(inputArg.get(), row);
            const auto delimiter = VectorHelper::GetStringValueFromVector(delimiterArg.get(), row);
            const int32_t limit = limitArg ? VectorHelper::GetValueFromVector<int32_t>(limitArg.get(), row) : -1;
            const int32_t maxParts = limit > 0 ? limit : std::numeric_limits<int32_t>::max();
            if (delimiter.empty()) {
                SplitEmptyDelimiter(input, maxParts, parts);
            } else {
                const auto &regex = constantRegex != nullptr ? *constantRegex : GetRegex(delimiter);
                if (constantDelimiter) {
                    constantRegex = &regex;
                }
                // Resolve the regex even when the limit leaves no room for a split.
                if (maxParts == 1) {
                    parts.push_back(input);
                } else {
                    SplitRegex(input, regex, maxParts, parts);
                }
            }

            if (parts.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
                OMNI_USER_FAIL("Too many split elements");
            }
            output->SetNotNull(row);
            output->SetOffset(row + 1, static_cast<int32_t>(parts.size()));
        }

        // The input owns the views until the result has copied all split fields.
        const auto elementCount = static_cast<int32_t>(parts.size());
        auto elements = std::make_shared<Vector<LargeStringContainer<std::string_view>>>(elementCount);
        elements->SetValues(0, parts.data(), nullptr, elementCount);
        output->SetElementVector(std::move(elements));
        result = output.release();
    }

private:
    static bool IsRowNull(BaseVector *vector, int32_t row)
    {
        return vector->IsNull(vector->GetEncoding() == OMNI_ENCODING_CONST ? 0 : row);
    }

    static const re2::RE2 &GetRegex(std::string_view pattern)
    {
        constexpr size_t CACHE_SIZE = 8;
        static thread_local std::vector<std::unique_ptr<re2::RE2>> cache;
        for (auto entry = cache.rbegin(); entry != cache.rend(); ++entry) {
            if (std::string_view((*entry)->pattern()) == pattern) {
                return **entry;
            }
        }
        auto regex = std::make_unique<re2::RE2>(re2::StringPiece(pattern.data(), pattern.size()), re2::RE2::Quiet);
        if (!regex->ok()) {
            OMNI_USER_FAIL("Invalid split pattern '{}': {}", pattern, regex->error());
        }
        if (cache.size() == CACHE_SIZE) {
            cache.erase(cache.begin());
        }
        cache.push_back(std::move(regex));
        return *cache.back();
    }

    static size_t CharacterWidth(std::string_view input, size_t offset)
    {
        const int32_t expected = Utf8Util::LengthOfCodePoint(input[offset]);
        size_t width = 1;
        // Keep the continuation bytes of a truncated character with its leading byte.
        while (static_cast<int32_t>(width) < expected && width < input.size() - offset &&
            (static_cast<unsigned char>(input[offset + width]) & 0xc0) == 0x80) {
            ++width;
        }
        return width;
    }

    static void SplitEmptyDelimiter(std::string_view input, int32_t maxParts, std::vector<std::string_view> &parts)
    {
        size_t offset = 0;
        // Reserve the last field for the remainder, including a trailing empty field.
        for (int32_t count = 0; count < maxParts - 1 && offset < input.size(); ++count) {
            const auto width = CharacterWidth(input, offset);
            parts.push_back(input.substr(offset, width));
            offset += width;
        }
        parts.push_back(input.substr(offset));
    }

    static void SplitRegex(std::string_view input, const re2::RE2 &regex, int32_t maxParts,
        std::vector<std::string_view> &parts)
    {
        const auto *data = input.empty() ? "" : input.data();
        const re2::StringPiece text(data, input.size());
        size_t fieldStart = 0;
        size_t searchStart = 0;
        int32_t fieldCount = 0;
        re2::StringPiece match;
        while (fieldCount < maxParts - 1 &&
            regex.Match(text, searchStart, input.size(), RE2::UNANCHORED, &match, 1)) {
            const size_t matchStart = static_cast<size_t>(match.data() - data);
            const size_t matchEnd = matchStart + match.size();
            // Spark skips a zero-width match at the beginning without counting it toward the limit.
            if (matchStart != 0 || !match.empty()) {
                parts.push_back(input.substr(fieldStart, matchStart - fieldStart));
                fieldStart = matchEnd;
                ++fieldCount;
            }
            searchStart = matchEnd;
            if (match.empty()) {
                if (matchEnd == input.size()) {
                    break;
                }
                // Advance only the search. The next field still starts at the match boundary.
                searchStart += CharacterWidth(input, matchEnd);
            }
        }
        parts.push_back(input.substr(fieldStart));
    }

    const bool hasLimit_;
};
} // namespace omniruntime::vectorization
