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

#ifndef OMNI_RUNTIME_ONLY_AGGREGATOR_FACTORY_H
#define OMNI_RUNTIME_ONLY_AGGREGATOR_FACTORY_H
#include <vector>
#include <type/data_types.h>
#include "aggregator.h"
#include "util/config_util.h"
namespace omniruntime {
namespace op {
class AggregatorFactory {
public:
    AggregatorFactory() = default;

    virtual ~AggregatorFactory() = default;

    /* *
     * This interface is for creating aggregators. You have to specify the data type for both input and output data.
     * Also the phase of the aggregator to be created is determined by 'inputRaw' and 'outputPartial'.
     * @param inputTypes
     * @param outputTypes
     * @param inputRaw
     * @param outputPartial
     * @param overflowAsNull  default overflow will throw exception
     * @return
     */
    virtual std::unique_ptr<Aggregator> CreateAggregator(const type::DataTypes &inputTypes,
                                                         const type::DataTypes &outputTypes,
                                                         std::vector<int32_t> &channels, bool inputRaw,
                                                         bool outputPartial, bool isOverflowAsNull) = 0;
};
} // namespace op
} // namespace omniruntime
#endif // OMNI_RUNTIME_ONLY_AGGREGATOR_FACTORY_H
