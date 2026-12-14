/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: RegexpExtractAll function implementation
 */
#include <limits>
#include <memory>
#include <re2/re2.h>

#include "RegexpExtractAll.h"
#include "vector/vector.h"
#include "type/string_Impl.h"
#include "vector/vector_helper.h"

namespace omniruntime::vectorization {
    using namespace omniruntime::type;
    using namespace omniruntime::vec;

namespace {
constexpr size_t MAX_CACHED_REGEXES = 8;

const re2::RE2 &GetCachedRegex(std::string_view pattern)
{
    // Keep compiled regexes and their lazily populated DFA caches thread-local.
    static thread_local std::vector<std::unique_ptr<re2::RE2>> cache;
    for (auto entry = cache.rbegin(); entry != cache.rend(); ++entry) {
        if (std::string_view((*entry)->pattern()) == pattern) {
            return **entry;
        }
    }

    auto regex = std::make_unique<re2::RE2>(stringImpl::toStringPiece(pattern), re2::RE2::Quiet);
    if (!regex->ok()) {
        OMNI_THROW("RegexpExtractAll regex compile failed, pattern: ", std::string(pattern));
    }
    if (cache.size() >= MAX_CACHED_REGEXES) {
        cache.erase(cache.begin());
    }
    cache.push_back(std::move(regex));
    return *cache.back();
}

int CaptureCount(const re2::RE2 &regex, int64_t group)
{
    return group >= 0 && group <= regex.NumberOfCapturingGroups() ? static_cast<int>(group) + 1 : 0;
}

size_t Utf8Step(std::string_view input, size_t pos)
{
    const int width = stringImpl::utf8proc_char_length(input.data() + pos);
    return width > 0 && static_cast<size_t>(width) <= input.size() - pos ? width : 1;
}

void ExtractAllMatches(std::string_view input, const re2::RE2 &regex, int captureCount, int64_t group,
                       std::vector<re2::StringPiece> &captures, std::vector<std::string_view> &matches)
{
    const re2::StringPiece text(input.empty() ? "" : input.data(), input.size());
    if (captureCount == 0) {
        // Spark validates the group only once Matcher.find() succeeds.
        if (regex.Match(text, 0, text.size(), RE2::UNANCHORED, nullptr, 0)) {
            OMNI_THROW("RegexpExtractAll function Error", "Invalid capture group index " + std::to_string(group) +
                " for pattern with " + std::to_string(regex.NumberOfCapturingGroups()) + " capture groups");
        }
        return;
    }

    if (regex.pattern().empty()) {
        // An empty Java regex matches each UTF-16 boundary, including the end.
        matches.emplace_back();
        for (size_t pos = 0; pos < input.size();) {
            const auto width = Utf8Step(input, pos);
            matches.emplace_back();
            if (width == 4) {
                matches.emplace_back();
            }
            pos += width;
        }
        return;
    }

    captures.resize(captureCount);
    size_t pos = 0;
    while (regex.Match(text, pos, text.size(), RE2::UNANCHORED, captures.data(), captureCount)) {
        const auto &value = captures[captureCount - 1];
        matches.emplace_back(value.data() == nullptr ? std::string_view() :
                                                       std::string_view(value.data(), value.size()));
        const auto &fullMatch = captures.front();
        pos = fullMatch.data() + fullMatch.size() - text.data();
        if (fullMatch.empty()) {
            if (pos == text.size()) {
                break;
            }
            pos += Utf8Step(input, pos);
        }
    }
}
}

void RegexpExtractAllFunction::Apply(std::stack<BaseVector *> &args, const DataTypePtr &,
                                     BaseVector *&result, ExecutionContext *) const {
    int32_t argCnt = args.size();
    if (argCnt != 2 && argCnt != 3) {
        OMNI_THROW("RegexpExtractAll function Error", "Requires 2 or 3 arguments, got " + std::to_string(argCnt));
    }

    BaseVector *groupIdxVec = nullptr;
    BaseVector *patternVec = nullptr;
    BaseVector *strVec = nullptr;

    if (argCnt == 3) {
        groupIdxVec = args.top();
        args.pop();
    }
    patternVec = args.top();
    args.pop();
    strVec = args.top();
    args.pop();

    ApplyRegexpExtractAll(strVec, patternVec, groupIdxVec, result);
}

void RegexpExtractAllFunction::ApplyRegexpExtractAll(BaseVector *strVec, BaseVector *patternVec,
                                                     BaseVector *groupIdxVec, BaseVector *&result) const {
    auto rowSize = strVec->GetSize();
    auto arrayResult = std::make_unique<ArrayVector>(rowSize);
    const bool constantPattern = patternVec->GetEncoding() == OMNI_ENCODING_CONST;
    const bool constantGroup = groupIdxVec == nullptr || groupIdxVec->GetEncoding() == OMNI_ENCODING_CONST;
    const re2::RE2 *preparedPattern = nullptr;
    int preparedCaptureCount = 0;
    std::vector<re2::StringPiece> captures;
    // The input vector stays alive until the final string vector has copied these views.
    std::vector<std::string_view> matches;
    auto getGroup = [&](int32_t row) -> int64_t {
        if (groupIdxVec == nullptr) {
            return 0;
        }
        return groupIdxVec->GetTypeId() == OMNI_LONG ? GetLongValueFromVector(groupIdxVec, row) :
                                                      GetIntValueFromVector(groupIdxVec, row);
    };
    const int64_t preparedGroup = constantGroup && groupIdxVec != nullptr && rowSize > 0 &&
        !groupIdxVec->IsNull(0) ? getGroup(0) : 0;

    for (int32_t row = 0; row < rowSize; ++row) {
        if (strVec->IsNull(row) || patternVec->IsNull(row) ||
            (groupIdxVec != nullptr && groupIdxVec->IsNull(row))) {
            arrayResult->SetNull(row);
            continue;
        }

        // Prepare constants on the first non-null row to preserve null short-circuiting.
        if (constantPattern && preparedPattern == nullptr) {
            preparedPattern = &GetCachedRegex(GetStringValueFromVector(patternVec, row));
            if (constantGroup) {
                preparedCaptureCount = CaptureCount(*preparedPattern, preparedGroup);
            }
        }
        const auto &regex = preparedPattern != nullptr ? *preparedPattern :
                            GetCachedRegex(GetStringValueFromVector(patternVec, row));
        const int64_t group = constantGroup ? preparedGroup : getGroup(row);
        const int captureCount = constantPattern && constantGroup ? preparedCaptureCount : CaptureCount(regex, group);
        ExtractAllMatches(GetStringValueFromVector(strVec, row), regex, captureCount, group, captures, matches);
        if (matches.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
            OMNI_THROW("RegexpExtractAll function Error", "Too many extracted elements");
        }
        arrayResult->SetNotNull(row);
        arrayResult->SetOffset(row + 1, static_cast<int32_t>(matches.size()));
    }

    auto elementVector = std::make_shared<Vector<LargeStringContainer<std::string_view>>>(
        static_cast<int32_t>(matches.size()));
    elementVector->SetValues(0, matches.data(), nullptr, static_cast<int32_t>(matches.size()));
    arrayResult->SetElementVector(std::move(elementVector));
    result = arrayResult.release();
}

std::string_view RegexpExtractAllFunction::GetStringValueFromVector(BaseVector *vec, int32_t row) const {
    Encoding encoding = vec->GetEncoding();
    if (encoding == OMNI_ENCODING_CONST) {
        auto *constVec = static_cast<ConstVector<std::string_view> *>(vec);
        return constVec->GetConstValue();
    }
    if (encoding == OMNI_FLAT) {
        auto *flatVec = static_cast<Vector<LargeStringContainer<std::string_view>> *>(vec);
        return flatVec->GetValue(row);
    }
    if (encoding == OMNI_DICTIONARY) {
        auto *dictVec = static_cast<Vector<DictionaryContainer<std::string_view, LargeStringContainer>> *>(vec);
        return dictVec->GetValue(row);
    }
    OMNI_THROW("RegexpExtractAll function Error", "Unsupported encoding type for string");
}

int32_t RegexpExtractAllFunction::GetIntValueFromVector(BaseVector *vec, int32_t row) const {
    Encoding encoding = vec->GetEncoding();
    if (encoding == OMNI_ENCODING_CONST) {
        auto *constVec = static_cast<ConstVector<int32_t> *>(vec);
        return constVec->GetConstValue();
    }
    if (encoding == OMNI_FLAT) {
        auto *flatVec = static_cast<Vector<int32_t> *>(vec);
        return flatVec->GetValue(row);
    }
    if (encoding == OMNI_DICTIONARY) {
        auto *dictVec = static_cast<Vector<DictionaryContainer<int32_t>> *>(vec);
        return dictVec->GetValue(row);
    }
    OMNI_THROW("RegexpExtractAll function Error", "Unsupported encoding type for integer");
}

int64_t RegexpExtractAllFunction::GetLongValueFromVector(BaseVector *vec, int32_t row) const {
    Encoding encoding = vec->GetEncoding();
    if (encoding == OMNI_ENCODING_CONST) {
        auto *constVec = static_cast<ConstVector<int64_t> *>(vec);
        return constVec->GetConstValue();
    }
    if (encoding == OMNI_FLAT) {
        auto *flatVec = static_cast<Vector<int64_t> *>(vec);
        return flatVec->GetValue(row);
    }
    if (encoding == OMNI_DICTIONARY) {
        auto *dictVec = static_cast<Vector<DictionaryContainer<int64_t>> *>(vec);
        return dictVec->GetValue(row);
    }
    OMNI_THROW("RegexpExtractAll function Error", "Unsupported encoding type for bigint");
}
}
