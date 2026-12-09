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
 * @Description: FunctionType enum
 */

#ifndef OMNI_RUNTIME_FUNCTION_TYPE_H
#define OMNI_RUNTIME_FUNCTION_TYPE_H

namespace omniruntime {
namespace op {
using FunctionType = enum FunctionType {
    OMNI_AGGREGATION_TYPE_SUM = 0,
    OMNI_AGGREGATION_TYPE_COUNT_COLUMN,
    OMNI_AGGREGATION_TYPE_COUNT_ALL,
    OMNI_AGGREGATION_TYPE_AVG,
    OMNI_AGGREGATION_TYPE_SAMP,
    OMNI_AGGREGATION_TYPE_MAX,
    OMNI_AGGREGATION_TYPE_MIN,
    OMNI_AGGREGATION_TYPE_DNV,
    OMNI_AGGREGATION_TYPE_FIRST_IGNORENULL,
    OMNI_AGGREGATION_TYPE_FIRST_INCLUDENULL,
    OMNI_AGGREGATION_TYPE_INVALID,
    OMNI_WINDOW_TYPE_ROW_NUMBER,
    OMNI_WINDOW_TYPE_RANK,
    OMNI_AGGREGATION_TYPE_TRY_SUM,
    OMNI_AGGREGATION_TYPE_TRY_AVG
};

template <typename Enumeration>
auto as_integer(Enumeration const value) -> typename std::underlying_type<Enumeration>::type
{
    return static_cast<typename std::underlying_type<Enumeration>::type>(value);
}
} // namespace op
} // namespace omniruntime
#endif // OMNI_RUNTIME_FUNCTION_TYPE_H
