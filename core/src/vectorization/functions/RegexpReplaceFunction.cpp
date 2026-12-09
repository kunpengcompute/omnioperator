/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 * Description: RegexpReplace function implementation
 */

#include "RegexpReplaceFunction.h"
#include "type/regexp_replace.h"

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;

namespace {
void DeleteOwnedVector(BaseVector *vector)
{
    if (vector != nullptr && !vector->GetIsField()) {
        delete vector;
    }
}
} // namespace

void RegexpReplaceFunction::Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType,
    BaseVector *&result, ExecutionContext *context) const
{
    using VectorGuard = std::unique_ptr<BaseVector, void (*)(BaseVector *)>;
    VectorGuard position(args.top(), &DeleteOwnedVector);
    args.pop();
    VectorGuard replacement(args.top(), &DeleteOwnedVector);
    args.pop();
    VectorGuard pattern(args.top(), &DeleteOwnedVector);
    args.pop();
    VectorGuard input(args.top(), &DeleteOwnedVector);
    args.pop();

    ApplyRegexpReplace(input.get(), pattern.get(), replacement.get(), position.get(), result, outputType, context);
}

void RegexpReplaceFunction::ApplyRegexpReplace(BaseVector *strVec, BaseVector *patternVec,
    BaseVector *replacementVec, BaseVector *positionVec, BaseVector *&result, const DataTypePtr &outputType,
    ExecutionContext *context) const
{
    const auto size = context->GetResultRowSize();
    auto output = std::unique_ptr<BaseVector>(VectorHelper::CreateFlatVector(outputType->GetId(), size));
    auto *resultVec = static_cast<Vector<LargeStringContainer<std::string_view>> *>(output.get());

    const bool constPattern = patternVec->GetEncoding() == OMNI_ENCODING_CONST;
    const bool constReplacement = replacementVec->GetEncoding() == OMNI_ENCODING_CONST;
    std::optional<stringImpl::PreparedRegexpReplace> preparedPattern;

    for (int32_t row = 0; row < size; ++row) {
        if (strVec->IsNull(row) || patternVec->IsNull(row) || replacementVec->IsNull(row) || positionVec->IsNull(row)) {
            resultVec->SetNull(row);
            continue;
        }

        const auto input = VectorHelper::GetStringValueFromVector(strVec, row);
        const int32_t position = VectorHelper::GetValueFromVector<int32_t>(positionVec, row);
        if (position < 1) {
            OMNI_THROW("Invalid regexp_replace position", "regexp_replace requires a position >= 1");
        }
        const auto start = stringImpl::RegexpReplaceStart(input, position);
        if (!start) {
            resultVec->SetValue(row, input);
            continue;
        }

        const auto replacement = VectorHelper::GetStringValueFromVector(replacementVec, row);
        std::optional<std::string> replaced;
        if (constPattern) {
            if (!preparedPattern) {
                preparedPattern.emplace(VectorHelper::GetStringValueFromVector(patternVec, row));
            }
            replaced = preparedPattern->Replace(input, *start, replacement, constReplacement);
        } else {
            stringImpl::PreparedRegexpReplace rowPattern(VectorHelper::GetStringValueFromVector(patternVec, row));
            replaced = rowPattern.Replace(input, *start, replacement, false);
        }
        resultVec->SetValue(row, replaced ? std::string_view(*replaced) : input);
    }
    result = output.release();
}

} // namespace omniruntime::vectorization
