/* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. */
#pragma once

#include "operator/execution_context.h"
#include "vector/array_vector.h"
#include <memory>
#include <vector>

namespace omniruntime::vectorization {

inline void BuildLambdaCapturedVectors(op::ExecutionContext *context, const vec::ArrayVector *array,
    int32_t elementCount, std::vector<std::unique_ptr<vec::BaseVector>> &owned,
    std::vector<vec::BaseVector *> &raw)
{
    const auto *inputs = context->GetLambdaCaptureInputs();
    if (inputs == nullptr) {
        inputs = context->GetInputVectors();
    }
    if (inputs == nullptr || inputs->empty()) {
        return;
    }
    std::vector<int32_t> selectedRows;
    if (context->hasFilter) {
        auto *selected = context->GetIsSelectRow();
        const int32_t inputSize = (*inputs)[0] == nullptr ? 0 : (*inputs)[0]->GetSize();
        for (int32_t row = 0; row < inputSize; ++row) {
            if (selected[row]) {
                selectedRows.push_back(row);
            }
        }
    }
    std::vector<int32_t> positions;
    positions.reserve(elementCount);
    for (int32_t row = 0; row < array->GetSize(); ++row) {
        int32_t sourceRow = context->hasFilter ? selectedRows[row] : row;
        auto begin = array->GetOffset(row);
        auto end = array->GetOffset(row + 1);
        for (int32_t i = begin; i < end; ++i) {
            positions.push_back(sourceRow);
        }
    }
    owned.reserve(inputs->size());
    raw.reserve(inputs->size());
    for (auto *input : *inputs) {
        if (input == nullptr || positions.empty()) {
            owned.emplace_back();
            raw.push_back(nullptr);
            continue;
        }
        owned.emplace_back(input->CopyPositions(positions.data(), 0,
            static_cast<int32_t>(positions.size())));
        raw.push_back(owned.back().get());
    }
}

} // namespace omniruntime::vectorization
