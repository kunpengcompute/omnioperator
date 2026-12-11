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

#ifndef OMNI_RUNTIME_DEFINITIONS_H
#define OMNI_RUNTIME_DEFINITIONS_H

#include <cstdint>

namespace omniruntime {
namespace op {
constexpr int32_t DEFAULT_HASHTABLE_SIZE = 512;
constexpr int32_t DEFAULT_TEMP_MEM_SIZE = 8192;
constexpr int32_t AVG_VECTOR_COUNT = 2;
constexpr uint64_t ARRAY_ALIGNMENT = 64;
} // namespace op
} // namespace omniruntime
#endif // OMNI_RUNTIME_DEFINITIONS_H
