/* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved. */
#pragma once

#include <memory>
#include <vector>

#include "operator/row_address.h"
#include "vector/vector_batch.h"
#include "vector/vector_copy.h"

namespace omniruntime::op {

// Channels correspond to the aggregation's direct-field projections.
struct IndexedSortPlan {
    std::vector<int32_t> outputChannels;
    std::vector<bool> indexed;
};

struct IndexedSortColumn {
    vec::BaseVector *const *pages = nullptr;
    const uint64_t *addresses = nullptr;

    vec::copy::VectorRow Get(int32_t row) const
    {
        const auto address = addresses[row];
        return {pages[DecodeSliceIndex(address)], static_cast<int32_t>(DecodePosition(address))};
    }
};

// The driver consumes this batch before asking Sort for another output.
struct IndexedSortBatch {
    std::unique_ptr<vec::VectorBatch> materialized;
    std::vector<IndexedSortColumn> indexed;
    int32_t outputColumnCount = 0;
};

} // namespace omniruntime::op
