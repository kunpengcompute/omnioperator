/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Sequence function implementation
 */

#include "SequenceFunction.h"
#include "vector/vector_helper.h"

#include <limits>

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::op;

static bool IsSeqVecNull(BaseVector *vec, int32_t row)
{
    if (vec == nullptr) {
        return true;
    }
    if (vec->GetEncoding() == OMNI_ENCODING_CONST) {
        return vec->IsNull(0);
    }
    return vec->IsNull(row);
}

template <typename T>
static int64_t ReadSeqValue(BaseVector *vec, int32_t row)
{
    if (vec->GetEncoding() == OMNI_ENCODING_CONST) {
        return static_cast<int64_t>(static_cast<ConstVector<T> *>(vec)->GetConstValue());
    }
    return static_cast<int64_t>(static_cast<Vector<T> *>(vec)->GetValue(row));
}

void SequenceFunction::Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
    ExecutionContext *context) const
{
    if (args.size() != 2 && args.size() != 3) {
        OMNI_THROW("SequenceFunction Error:", "Expected 2 or 3 arguments (start, stop[, step])");
    }

    BaseVector *stepVec = nullptr;
    bool hasStep = false;
    if (args.size() == 3) {
        stepVec = args.top();
        args.pop();
        hasStep = true;
    }
    auto *stopVec = args.top();
    args.pop();
    auto *startVec = args.top();
    args.pop();

    int32_t rowSize = context->GetResultRowSize();
    DataTypeId typeId = startVec != nullptr ? startVec->GetTypeId() : OMNI_NONE;

    // One day in micros, the default step for timestamp inputs.
    constexpr int64_t ONE_DAY_MICROS = 86400000000LL;

    switch (typeId) {
        case OMNI_BYTE:
            ProcessSequence<int8_t>(startVec, stopVec, stepVec, 1, result, rowSize);
            break;
        case OMNI_SHORT:
            ProcessSequence<int16_t>(startVec, stopVec, stepVec, 1, result, rowSize);
            break;
        case OMNI_INT:
        case OMNI_DATE32:
            ProcessSequence<int32_t>(startVec, stopVec, stepVec, 1, result, rowSize);
            break;
        case OMNI_LONG:
            ProcessSequence<int64_t>(startVec, stopVec, stepVec, 1, result, rowSize);
            break;
        case OMNI_TIMESTAMP:
            ProcessSequence<int64_t>(startVec, stopVec, stepVec, ONE_DAY_MICROS, result, rowSize);
            break;
        case OMNI_NONE:
            ProcessAllNull(hasStep ? 3 : 2, result, rowSize);
            break;
        default:
            delete startVec;
            delete stopVec;
            if (hasStep) {
                delete stepVec;
            }
            OMNI_THROW("SequenceFunction Error:", "Unsupported type: " + std::to_string(typeId));
    }

    delete startVec;
    delete stopVec;
    if (hasStep) {
        delete stepVec;
    }
}

template <typename T>
void SequenceFunction::ProcessSequence(BaseVector *startVec, BaseVector *stopVec, BaseVector *stepVec,
    int64_t defaultStepAbs, BaseVector *&result, int32_t rowSize) const
{
    // Per-row sequence length; -1 marks a null row.
    std::vector<int64_t> counts(rowSize, 0);
    std::vector<int64_t> starts(rowSize, 0);
    std::vector<int64_t> steps(rowSize, 0);
    int64_t totalElements = 0;

    for (int32_t row = 0; row < rowSize; ++row) {
        if (IsSeqVecNull(startVec, row) || IsSeqVecNull(stopVec, row)
            || (stepVec != nullptr && IsSeqVecNull(stepVec, row))) {
            counts[row] = -1;
            continue;
        }
        int64_t startValue = ReadSeqValue<T>(startVec, row);
        int64_t stopValue = ReadSeqValue<T>(stopVec, row);
        int64_t stepValue = stepVec != nullptr ? ReadSeqValue<T>(stepVec, row)
            : (startValue <= stopValue ? defaultStepAbs : -defaultStepAbs);
        if (stepValue == 0) {
            OMNI_THROW("SequenceFunction Error:", "sequence step cannot be 0");
        }
        int64_t count = 0;
        if (!((startValue < stopValue && stepValue < 0) || (startValue > stopValue && stepValue > 0))) {
            count = 1 + (stopValue - startValue) / stepValue;
        }
        if (count > MAX_SEQUENCE_LENGTH) {
            OMNI_THROW("SequenceFunction Error:",
                "sequence length exceeds " + std::to_string(MAX_SEQUENCE_LENGTH));
        }
        counts[row] = count;
        starts[row] = startValue;
        steps[row] = stepValue;
        totalElements += count;
    }
    if (totalElements > std::numeric_limits<int32_t>::max()) {
        OMNI_THROW("SequenceFunction Error:", "Total element count exceeds vector capacity");
    }

    auto elementResult = std::shared_ptr<BaseVector>(
        VectorHelper::CreateFlatVector(static_cast<int32_t>(startVec->GetTypeId()),
            static_cast<int32_t>(totalElements)));
    auto *typedElementResult = dynamic_cast<Vector<T> *>(elementResult.get());
    if (!typedElementResult) {
        OMNI_THROW("SequenceFunction Error:", "Failed to create element vector");
    }

    auto *arrayResult = new ArrayVector(rowSize, elementResult);
    int64_t offset = 0;

    for (int32_t row = 0; row < rowSize; ++row) {
        if (counts[row] == -1) {
            arrayResult->SetNull(row);
            arrayResult->SetOffset(row, static_cast<int32_t>(offset));
            arrayResult->SetOffset(row + 1, static_cast<int32_t>(offset));
            continue;
        }
        arrayResult->SetOffset(row, static_cast<int32_t>(offset));
        for (int64_t i = 0; i < counts[row]; ++i) {
            typedElementResult->SetValue(static_cast<int32_t>(offset + i),
                static_cast<T>(starts[row] + i * steps[row]));
        }
        offset += counts[row];
        arrayResult->SetOffset(row + 1, static_cast<int32_t>(offset));
    }

    result = arrayResult;
}

void SequenceFunction::ProcessAllNull(int32_t numArgs, BaseVector *&result, int32_t rowSize) const
{
    (void) numArgs;
    auto elementResult = std::shared_ptr<BaseVector>(
        VectorHelper::CreateFlatVector(static_cast<int32_t>(OMNI_INT), 0));
    auto *arrayResult = new ArrayVector(rowSize, elementResult);
    for (int32_t row = 0; row < rowSize; ++row) {
        arrayResult->SetNull(row);
        arrayResult->SetOffset(row, 0);
        arrayResult->SetOffset(row + 1, 0);
    }
    result = arrayResult;
}

template void SequenceFunction::ProcessSequence<int8_t>(BaseVector *, BaseVector *, BaseVector *,
    int64_t, BaseVector *&, int32_t) const;
template void SequenceFunction::ProcessSequence<int16_t>(BaseVector *, BaseVector *, BaseVector *,
    int64_t, BaseVector *&, int32_t) const;
template void SequenceFunction::ProcessSequence<int32_t>(BaseVector *, BaseVector *, BaseVector *,
    int64_t, BaseVector *&, int32_t) const;
template void SequenceFunction::ProcessSequence<int64_t>(BaseVector *, BaseVector *, BaseVector *,
    int64_t, BaseVector *&, int32_t) const;

} // namespace omniruntime::vectorization
