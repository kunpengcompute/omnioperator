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

#ifndef __OMNI_OPERATOR_FACTORY_H__
#define __OMNI_OPERATOR_FACTORY_H__

#include "operator.h"

namespace omniruntime {
namespace op {
class OperatorFactory {
public:
    OperatorFactory() = default;

    virtual ~OperatorFactory() = default;

    virtual omniruntime::op::Operator *CreateOperator() { return nullptr; }

    virtual DataTypes *GetOutputDataTypes() { return nullptr; }
};

using OperatorType = enum OperatorType {
    OMNI_FILTER_AND_PROJECT = 0,
    OMNI_PROJECT,
    OMNI_LIMIT,
    OMNI_DISTINCT_LIMIT,
    OMNI_SORT,
    OMNI_TOPN,
    OMNI_AGGREGATION,
    OMNI_HASH_AGGREGATION,
    OMNI_WINDOW,
    OMNI_HASH_BUILDER,
    OMNI_LOOKUP_JOIN,
    OMNI_LOOKUP_OUTER_JOIN,
    OMNI_SMJ_BUFFER,
    OMNI_SMJ_STREAM,
    OMNI_PARTITIONED_OUTPUT,
    OMNI_UNION,
    OMNI_FUSION
};
} // namespace op
} // namespace omniruntime

#endif // __OMNI_OPERATOR_FACTORY_H__
