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

#ifndef OMNI_RUNTIME_VECTOR_UTIL_H
#define OMNI_RUNTIME_VECTOR_UTIL_H

#include "vector/vector_batch.h"
#include "vector/vector_helper.h"
#include "util/type_util.h"
#include "common.h"

namespace om_benchmark {
omniruntime::vec::VectorBatch *CreateSequenceVectorBatch(const std::vector<omniruntime::type::DataTypePtr> &types,
                                                         int length);

omniruntime::vec::VectorBatch *
CreateSequenceVectorBatchWithDictionaryVector(const std::vector<omniruntime::type::DataTypePtr> &types, int length);

omniruntime::vec::VectorBatch *CreateVectorBatch(uint32_t encoding,
                                                 const std::vector<omniruntime::type::DataTypePtr> &types,
                                                 std::string &prefix, const std::vector<std::vector<int32_t>> &values,
                                                 int rowCount);

std::vector<VectorBatchSupplier>
VectorBatchToVectorBatchSupplier(std::vector<omniruntime::vec::VectorBatch *> vectorBatches);

void SetVectorBatchRow(omniruntime::vec::VectorBatch *vb, std::vector<omniruntime::type::DataTypeId> dataTypes,
                       int index, std::vector<std::string> value);
} // namespace om_benchmark
#endif // OMNI_RUNTIME_VECTOR_UTIL_H
