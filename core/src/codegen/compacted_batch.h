/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#pragma once

#include <memory>
#include <vector>
#include "vector/vector_batch.h"

namespace omniruntime::codegen {
// VectorBatch normally owns every entry. This view owns only compacted columns;
// unreferenced columns are borrowed for expression binding. Detach all entries
// before member destruction, including when compaction/evaluation throws.
class CompactedBatch {
public:
    explicit CompactedBatch(int32_t rows, int32_t columns) : batch_(rows)
    {
        owned_.reserve(columns);
    }
    ~CompactedBatch()
    {
        batch_.ClearVectors();
    }
    CompactedBatch(const CompactedBatch&) = delete;
    CompactedBatch& operator=(const CompactedBatch&) = delete;

    void AppendBorrowed(vec::BaseVector* column)
    {
        batch_.Append(column);
    }
    void AppendOwned(std::unique_ptr<vec::BaseVector> column)
    {
        auto* raw = column.get();
        owned_.push_back(std::move(column));
        batch_.Append(raw);
    }
    vec::VectorBatch* Get()
    {
        return &batch_;
    }

private:
    vec::VectorBatch batch_;
    std::vector<std::unique_ptr<vec::BaseVector>> owned_;
};
} // namespace omniruntime::codegen
