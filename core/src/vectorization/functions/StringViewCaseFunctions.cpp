/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: lower/upper SV-in / SV-out (materialized StringView output) — implementation.
 */

#include "StringViewCaseFunctions.h"

#include <string>

#include "util/debug.h"
#include "vectorization/functions/String.h" // LowerFunction / UpperFunction

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;

void LowerUpperStringViewFunction::Apply(std::stack<BaseVector*>& args, const DataTypePtr& outputType,
                                         BaseVector*& result, ExecutionContext* context) const
{
    if (args.empty()) {
        OMNI_THROW("Lower/Upper function Error", "Lower/Upper requires 1 argument");
    }
    BaseVector* stringVec = args.top();
    args.pop();

    const int32_t size = context->GetResultRowSize();
    auto* out = new Vector<StringView>(size);

    for (int32_t row = 0; row < size; ++row) {
        const int32_t nullCheckIdx = (stringVec->GetEncoding() == OMNI_ENCODING_CONST) ? 0 : row;
        if (stringVec->IsNull(nullCheckIdx)) {
            out->SetNull(row);
            continue;
        }

        // `input` must stay alive while `inputView` is used: for an inline (<=12B) payload the bytes
        // live inside the 16B descriptor itself, so a view of a temporary copy would dangle.
        const StringView input = GetStringValueFromVector(stringVec, row);
        const std::string_view inputView(input.data(), input.size());
        std::string converted;
        if (kind_ == Kind::Lower) {
            LowerFunction<std::string_view>{}.call(converted, inputView);
        } else {
            UpperFunction<std::string_view>{}.call(converted, inputView);
        }
        out->SetValue(row, StringView(converted));
    }

    result = out;
    delete stringVec;
}

StringView LowerUpperStringViewFunction::GetStringValueFromVector(BaseVector* vec, int32_t row)
{
    const Encoding encoding = vec->GetEncoding();

    if (vec->GetTypeId() == OMNI_STRING_VIEW) {
        if (encoding == OMNI_ENCODING_CONST) {
            return static_cast<ConstVector<StringView>*>(vec)->GetConstValueRef();
        }
        if (encoding == OMNI_FLAT) {
            return static_cast<Vector<StringView>*>(vec)->GetValueRef(row);
        }
        if (encoding == OMNI_DICTIONARY) {
            return static_cast<Vector<DictionaryContainer<StringView>>*>(vec)->GetValue(row);
        }
        OMNI_THROW("Lower/Upper function Error", "Unsupported encoding type for StringView string");
    }

    std::string_view value;
    if (encoding == OMNI_ENCODING_CONST) {
        value = static_cast<ConstVector<std::string_view>*>(vec)->GetConstValue();
    } else if (encoding == OMNI_FLAT) {
        value = static_cast<Vector<LargeStringContainer<std::string_view>>*>(vec)->GetValue(row);
    } else if (encoding == OMNI_DICTIONARY) {
        value = static_cast<Vector<DictionaryContainer<std::string_view, LargeStringContainer>>*>(vec)->GetValue(row);
    } else {
        OMNI_THROW("Lower/Upper function Error", "Unsupported encoding type for string");
    }
    return StringView(value.data(), static_cast<int32_t>(value.size()));
}

} // namespace omniruntime::vectorization
