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

/*
 * Description: aggregator tool class
 */

#ifndef AGGREGATOR_UTIL_H
#define AGGREGATOR_UTIL_H

#include <memory>

#include "operator/aggregation/definitions.h"
#include "type/data_types.h"
#include "vector/vector.h"
#include "vector/vector_common.h"
#include "operator/execution_context.h"
#include "operator/util/function_type.h"

namespace omniruntime {
namespace op {
using namespace omniruntime::vec;

class AggregatorUtil {
public:
    static std::vector<type::DataTypes> WrapWithVector(const type::DataTypes &value);

    static std::vector<std::vector<uint32_t>> WrapWithVector(const std::vector<uint32_t> &value);

    static std::vector<std::vector<int32_t>> WrapWithVector(std::vector<int32_t> &value);

    static std::unique_ptr<type::DataTypes> WrapWithDataTypes(const type::DataTypePtr &value);
};
} // namespace op
} // namespace omniruntime
#endif // AGGREGATOR_UTIL_H
