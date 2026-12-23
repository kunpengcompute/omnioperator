/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */

#pragma once
#include "vectorization/VectorFunction.h"
#include "vector/map_vector.h"
#include "vector/large_string_container.h"
#include <algorithm>
#include <vector>
#include <string>
#include <string_view>
#include <unordered_set>
#include <memory>
#include <memory_resource>
#include <re2/re2.h>

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::op;

class StrToMapFunction final : public VectorFunction {
public:
    explicit StrToMapFunction() {}

    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *context) const override
    {
        auto kvDelimiterArg = args.top();
        args.pop();
        auto entryDelimiterArg = args.top();
        args.pop();
        auto inputArg = args.top();
        args.pop();

        // Delimiter checks and duplicate-key detection throw; guards release the args on those paths too.
        using VectorGuard = std::unique_ptr<BaseVector, void (*)(BaseVector *)>;
        auto deleter = [](BaseVector *v) {
            if (!v->GetIsField()) {
                delete v;
            }
        };
        VectorGuard kvDelimiterGuard(kvDelimiterArg, deleter);
        VectorGuard entryDelimiterGuard(entryDelimiterArg, deleter);
        VectorGuard inputGuard(inputArg, deleter);

        Delimiter entryDelimiter;
        Delimiter kvDelimiter;
        const bool constant = entryDelimiterArg->GetEncoding() == OMNI_ENCODING_CONST &&
            kvDelimiterArg->GetEncoding() == OMNI_ENCODING_CONST;
        bool initialized = false;
        int32_t rowSize = inputArg->GetSize();
        std::vector<std::string_view> allKeys;
        std::vector<std::string_view> allValues;
        std::vector<bool> valueNulls;
        std::vector<int32_t> offsets = {0};
        std::vector<bool> rowNulls(rowSize);

        for (int32_t row = 0; row < rowSize; ++row) {
            if (IsNull(inputArg, row) || (!initialized && (IsNull(entryDelimiterArg, row) ||
                IsNull(kvDelimiterArg, row)))) {
                rowNulls[row] = true;
                offsets.push_back(offsets.back());
                continue;
            }
            rowNulls[row] = false;

            if (!initialized) {
                entryDelimiter.Set(GetStringValue(entryDelimiterArg, row));
                kvDelimiter.Set(GetStringValue(kvDelimiterArg, row));
                initialized = constant;
            }
            const auto input = GetStringValue(inputArg, row);
            const auto firstKey = allKeys.size();
            // Release all hash nodes together at the end of the row. Oversized maps spill to the heap.
            std::byte storage[4096];
            std::pmr::monotonic_buffer_resource arena(storage, sizeof(storage));
            std::pmr::unordered_set<std::string_view> keySet(&arena);
            auto append = [&](std::string_view entry, Match split) {
                const auto key = entry.substr(0, split.start);
                const auto count = allKeys.size() - firstKey;
                // Small maps can check the existing output slice without allocating hash nodes.
                constexpr size_t linearLimit = 8;
                bool duplicate;
                if (count < linearLimit) {
                    duplicate = std::find(allKeys.begin() + firstKey, allKeys.end(), key) != allKeys.end();
                } else {
                    if (count == linearLimit) {
                        keySet.reserve(32);
                        keySet.insert(allKeys.begin() + firstKey, allKeys.end());
                    }
                    duplicate = !keySet.insert(key).second;
                }
                if (duplicate) {
                    OMNI_THROW("StrToMap Error:", "Duplicate keys are not allowed.");
                }
                const bool missing = split.start == std::string_view::npos;
                allKeys.push_back(key);
                allValues.push_back(missing ? std::string_view() : entry.substr(split.end));
                valueNulls.push_back(missing);
            };
            if (entryDelimiter.SingleByte() && kvDelimiter.SingleByte()) {
                const char separator = entryDelimiter.Byte();
                const char kv = kvDelimiter.Byte();
                size_t pos = 0;
                do {
                    const auto end = input.find(separator, pos);
                    const auto entry = input.substr(pos, end - pos);
                    const auto split = entry.find(kv);
                    append(entry, {split, split + 1});
                    pos = end == std::string_view::npos ? end : end + 1;
                } while (pos != std::string_view::npos);
            } else {
                size_t pos = 0;
                size_t search = 0;
                do {
                    const auto match = entryDelimiter.Find(input, search);
                    const auto entry = input.substr(pos, match.start - pos);
                    append(entry, kvDelimiter.Find(entry, 0));
                    if (match.start == std::string_view::npos) {
                        pos = std::string_view::npos;
                    } else {
                        pos = match.end;
                        search = match.start == pos ? Advance(input, pos) : pos;
                    }
                } while (pos != std::string_view::npos);
            }
            offsets.push_back(static_cast<int32_t>(allKeys.size()));
        }

        result = new MapVector(rowSize);
        auto *mapResult = static_cast<MapVector *>(result);

        auto keyVector = std::make_shared<Vector<LargeStringContainer<std::string_view>>>(allKeys.size());
        auto valueVector = std::make_shared<Vector<LargeStringContainer<std::string_view>>>(allValues.size());

        for (int32_t i = 0; i < static_cast<int32_t>(allKeys.size()); ++i) {
            keyVector->SetValue(i, allKeys[i]);
            if (valueNulls[i]) {
                valueVector->SetNull(i);
            } else {
                valueVector->SetValue(i, allValues[i]);
            }
        }

        mapResult->SetKeyVector(keyVector);
        mapResult->SetValueVector(valueVector);

        for (int32_t i = 0; i < static_cast<int32_t>(offsets.size()); ++i) {
            mapResult->SetOffset(i, offsets[i]);
        }

        for (int32_t row = 0; row < rowSize; ++row) {
            if (rowNulls[row]) {
                mapResult->SetNull(row);
            } else {
                mapResult->SetNotNull(row);
            }
        }
    }

private:
    static bool IsNull(BaseVector *arg, int32_t row)
    {
        return arg->IsNull(arg->GetEncoding() == OMNI_ENCODING_CONST ? 0 : row);
    }

    static size_t Advance(std::string_view input, size_t pos)
    {
        // Advance the search, not the field, after an empty match.
        ++pos;
        while (pos < input.size() && (static_cast<unsigned char>(input[pos]) & 0xc0) == 0x80) {
            ++pos;
        }
        return pos;
    }

    struct Match {
        size_t start;
        size_t end;
    };

    class Delimiter {
    public:
        void Set(std::string_view pattern)
        {
            if (ready && pattern == text) {
                return;
            }
            text = pattern;
            ready = true;
            regex.reset();
            if (pattern.empty() || pattern.find_first_of(R"(\.^$|?*+()[]{})") != std::string_view::npos) {
                regex = std::make_unique<re2::RE2>(std::string(pattern), re2::RE2::Quiet);
                if (!regex->ok()) {
                    OMNI_USER_FAIL("Invalid str_to_map delimiter '{}': {}", pattern, regex->error());
                }
            }
        }

        bool SingleByte() const { return !regex && text.size() == 1; }
        char Byte() const { return text.front(); }

        Match Find(std::string_view input, size_t search) const
        {
            if (!regex) {
                auto pos = text.size() == 1 ? input.find(text.front(), search) : input.find(text, search);
                return {pos, pos == std::string_view::npos ? pos : pos + text.size()};
            }
            const char *data = input.empty() ? "" : input.data();
            re2::StringPiece source(data, input.size());
            re2::StringPiece match;
            while (search <= input.size() &&
                regex->Match(source, search, input.size(), re2::RE2::UNANCHORED, &match, 1)) {
                auto start = static_cast<size_t>(match.data() - data);
                if (start != 0 || !match.empty()) {
                    return {start, start + match.size()};
                }
                // Java split ignores a zero-width match at the start of the string.
                search = Advance(input, 0);
            }
            return {std::string_view::npos, 0};
        }

    private:
        bool ready = false;
        std::string_view text;
        std::unique_ptr<re2::RE2> regex;
    };

    std::string_view GetStringValue(BaseVector *vector, int32_t row) const
    {
        switch (vector->GetEncoding()) {
            case OMNI_FLAT: {
                auto *stringVector = static_cast<Vector<LargeStringContainer<std::string_view>> *>(vector);
                return stringVector->GetValue(row);
            }
            case OMNI_DICTIONARY: {
                auto *dictVector = static_cast<Vector<DictionaryContainer<std::string_view, LargeStringContainer>> *>(
                    vector);
                return dictVector->GetValue(row);
            }
            case OMNI_ENCODING_CONST: {
                auto *constVector = static_cast<ConstVector<std::string_view> *>(vector);
                return constVector->GetConstValue();
            }
            default: OMNI_THROW("StrToMap Error:", "Unsupported encoding type");
        }
    }
};
}
