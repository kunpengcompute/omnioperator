/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 * Description: RLike function implementation
 */

#include "RLike.h"
#include "type/rlike.h"

namespace omniruntime::vectorization {
using namespace omniruntime::vec;

void RLikeFunction::Apply(std::stack<BaseVector *> &args, const type::DataTypePtr &outputType,
                          BaseVector *&result, op::ExecutionContext *) const
{
    auto release = [](BaseVector *vector) {
        if (!vector->GetIsField()) {
            delete vector;
        }
    };
    VectorArgGuard patternVec(args.top(), release);
    args.pop();
    VectorArgGuard strVec(args.top(), release);
    args.pop();

    const auto size = strVec->GetSize();
    auto output = std::unique_ptr<BaseVector>(VectorHelper::CreateFlatVector(outputType->GetId(), size));
    auto *booleans = static_cast<Vector<bool> *>(output.get());

    const bool constantPattern = patternVec->GetEncoding() == OMNI_ENCODING_CONST;
    const stringImpl::PreparedRLike *prepared = nullptr;
    for (int32_t row = 0; row < size; ++row) {
        const int32_t patternRow = constantPattern ? 0 : row;
        if (strVec->IsNull(row) || patternVec->IsNull(patternRow)) {
            booleans->SetNull(row);
            continue;
        }
        // With a constant pattern, reuse the same matcher for the rest of the batch.
        if (!prepared || !constantPattern) {
            prepared = &stringImpl::GetPreparedRLike(VectorHelper::GetStringValueFromVector(patternVec.get(), patternRow));
        }
        booleans->SetValue(row, prepared->Matches(VectorHelper::GetStringValueFromVector(strVec.get(), row)));
    }
    result = output.release();
}

} // namespace omniruntime::vectorization
