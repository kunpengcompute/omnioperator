/*
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * OmniOperator is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan
 * PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *         http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 * KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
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
    void SetVector(int32_t index, BaseVector *vector);

    /* *
     * @param vector
     *     */
    void Append(BaseVector *vector);

    void AppendFlat(BaseVector *vector);

    /* *
     * @param index
     */
    BaseVector *Get(int32_t index) { return vectors[index]; }

    BaseVector **GetVectors();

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

    uint64_t CalculateTotalSize() const;

protected:
    int32_t flatSize = 0;
    size_t capacity; // max row count that can be held
    size_t rowCnt;
    std::vector<BaseVector *> vectors;
};
} // namespace omniruntime::vec

#endif // OMNI_RUNTIME_VECTOR_BATCH_H
