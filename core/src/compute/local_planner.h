/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef __LOCAL_PLANNER_H__
#define __LOCAL_PLANNER_H__

#include <vector>
#include <memory>
#include <unordered_map>
#include "compute/driver.h"
#include "plannode/planFragment.h"
#include "plannode/planNode.h"
#include "connectors/Split.h"


namespace omniruntime {
namespace compute {

std::shared_ptr<omniruntime::op::Operator> createOperator(OperatorFactory* factory);
class LocalPlanner {
public:
    using ScanSplitStores = std::unordered_map<PlanNodeId, std::shared_ptr<connector::SplitsStore>>;

    static void buildOperatorStats(std::vector<std::shared_ptr<OmniDriver>>* drivers);
    static void plan(
        const omniruntime::PlanFragment& fragment,
        std::vector<std::shared_ptr<omniruntime::compute::OmniDriver>>* drivers,
        const config::QueryConfig& queryConfig,
        const ScanSplitStores &scanSplitStores);
};
}  // namespace compute
}  // namespace omniruntime
#endif  // __LOCAL_PLANNER_H__
