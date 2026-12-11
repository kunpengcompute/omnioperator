/*
 * Copyright (c) 2025 Huawei Technologies Co., Ltd. All rights reserved.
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

#ifndef __TASK_H__
#define __TASK_H__

#include <vector>
#include <memory>
#include <string>
#include <functional>
#include <exception>

#include "compute/driver.h"
#include "compute/task_stats.h"
#include "vector/vector_batch.h"
#include "operator/operator.h"
#include "plannode/planFragment.h"

namespace omniruntime {
namespace compute {

class OmniDriver;

class OmniTask {
public:
    OmniTask(const PlanFragment &planFragment, config::QueryConfig &&queryConfig)
        : planFragment_(planFragment), queryConfig_(std::move(queryConfig))
    {
        taskStats_ = TaskStats();
    }

    ~OmniTask()
    {
        for (auto &driver : drivers_) {
            if (driver) {
                driver->shouldStop = true;
                driver->close();
            }
        }
        for (auto &factory : operatorFactories_) {
            delete factory;
        }
    }

    vec::VectorBatch *Next(ContinueFuture *future = nullptr);

    /// Returns Task Stats by copy as other threads might be updating the
    /// structure.
    TaskStats GetTaskStats() const;

private:
    std::vector<std::shared_ptr<OmniDriver>> drivers_;
    std::vector<OperatorFactory *> operatorFactories_;
    PlanFragment planFragment_;
    OperatorConfig operatorConfig_;
    TaskStats taskStats_;
    const config::QueryConfig queryConfig_;
};
} // namespace compute
} // namespace omniruntime
#endif
