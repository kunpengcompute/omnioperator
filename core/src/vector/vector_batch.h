/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2023-2024. All rights reserved.
 */

#ifndef OMNI_RUNTIME_VECTOR_BATCH_H
#define OMNI_RUNTIME_VECTOR_BATCH_H

#include "vector.h"
namespace omniruntime::vec {
class VectorBatch {
public:
    /* *
     * @param rowCnt
     */
    explicit VectorBatch(size_t rowCnt);

    ~VectorBatch();

    /* *
     * Set the vector at the indicated index, need ResizeVectorCount before SetVector
     * @param vector
     */
    void SetVector(int32_t index, BaseVector* vector);

    /* *
     * @param vector
     *     */
    void Append(BaseVector* vector);

    void AppendFlat(BaseVector* vector);

    /* *
     * @param index
     */
    BaseVector* Get(int32_t index)
    {
        return vectors[index];
    }

    BaseVector** GetVectors();

    int32_t GetRowCount() const;

    int32_t GetVectorCount();

    void Resize(size_t rowCount);

    /* *
     * @param vectorCnt
     */
    void ResizeVectorCount(size_t vectorCnt);

    void FreeAllVectors();

    void ClearVectors();

    size_t GetCapacity();

    // Legacy element-count metric: sums BaseVector::GetSize() across columns.
    // This is not a byte count (e.g. N rows x C columns returns N * C).
    uint64_t CalculateTotalSize() const;

    // Estimates the bytes needed by a flat representation of all vectors in
    // this batch. This is the Omni counterpart of Velox BaseVector::estimateFlatSize().
    uint64_t EstimateFlatSize() const;

    // Value part of the flat estimate for one fixed-width or string leaf.
    static uint64_t EstimateFlatValueBytes(BaseVector* vector);

protected:
    void Pop()
    {
        vectors.pop_back();
    }

    int32_t flatSize = 0;
    size_t capacity; // max row count that can be held
    size_t rowCnt;
    std::vector<BaseVector*> vectors;
};
} // namespace omniruntime::vec

#endif // OMNI_RUNTIME_VECTOR_BATCH_H
