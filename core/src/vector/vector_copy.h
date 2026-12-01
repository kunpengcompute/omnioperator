/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Independent vector copies without temporary row slices.
 */
#ifndef OMNI_RUNTIME_VECTOR_COPY_H
#define OMNI_RUNTIME_VECTOR_COPY_H

#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace omniruntime::vec {
class BaseVector;

namespace copy {
constexpr uint32_t NULL_SOURCE = std::numeric_limits<uint32_t>::max();

struct RowReference {
    uint32_t source;
    int32_t position;
};

struct VectorRow {
    BaseVector *vector;
    int32_t position;
};

// Sources remain alive until return. NULL_SOURCE denotes a NULL row; its position is ignored.
// Target must own independent, non-sliced buffers. Write a fresh target or append in increasing
// targetOffset order; arbitrary replacement of existing variable-width rows is not supported.
// On false (unsupported type/layout), target is untouched. Invalid row/range arguments throw.
// Copies preserve target schema and own all output bytes. Empty selections access neither vector.
bool TryAppendRows(const std::vector<BaseVector *> &sources, const std::vector<RowReference> &rows,
    BaseVector *target, int32_t targetOffset = 0);

// Adapter for operators holding vector pointers per selected row. Repeated vectors are resolved once.
// A nullptr vector denotes a NULL row. The same ownership and append-only rules apply.
bool TryAppendRows(const std::vector<VectorRow> &rows, BaseVector *target, int32_t targetOffset = 0);

// Continuous source ranges do not allocate a per-row address array.
bool TryAppendRange(BaseVector *source, int32_t sourceOffset, int32_t length,
    BaseVector *target, int32_t targetOffset = 0);

// Reuses preparation storage across range copies. Every call rebinds and validates
// its vectors; no input buffers are retained. Same copy/fallback contract as above.
class RangeCopier {
public:
    RangeCopier();
    ~RangeCopier();
    RangeCopier(const RangeCopier &) = delete;
    RangeCopier &operator=(const RangeCopier &) = delete;

    bool TryAppend(BaseVector *source, int32_t sourceOffset, int32_t length,
        BaseVector *target, int32_t targetOffset = 0);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace copy
} // namespace omniruntime::vec

#endif // OMNI_RUNTIME_VECTOR_COPY_H
