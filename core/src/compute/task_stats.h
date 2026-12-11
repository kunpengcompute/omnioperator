/*
 * Copyright (c) 2025 Huawei Technologies Co., Ltd. All rights reserved.
 * The OmniOperator contributions to this file are licensed under Mulan PSL v2.
 * You can use these contributions according to the terms and conditions of the
 * Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *         http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 * KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 *
 * This file has been modified for OmniOperator.
 * The following third-party notices and license terms apply to the
 * corresponding third-party portions.
 *
 * Copyright (c) Facebook, Inc. and its affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef TASK_STATS_H
#define TASK_STATS_H

#pragma once

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "driver.h"
#include "operator_stats.h"

namespace omniruntime::compute {
struct OperatorStats;

/// Stores execution stats per pipeline.
struct PipelineStats {
    /// Cumulative OperatorStats for finished Drivers. The subscript is the
    /// operator id, which is the initial ordinal position of the operator in the
    /// DriverFactory.
    std::vector<OperatorStats> operatorStats;

    /// True if contains the source node for the task.
    bool inputPipeline;

    /// True if contains the sync node for the task.
    bool outputPipeline;

    explicit PipelineStats() = default;

    PipelineStats(bool _inputPipeline, bool _outputPipeline)
        : inputPipeline{_inputPipeline}, outputPipeline{_outputPipeline}
    {
    }
};

/// Stores execution stats per task.
struct TaskStats {
    int32_t numTotalSplits{0};
    int32_t numFinishedSplits{0};
    int32_t numRunningSplits{0};
    int32_t numQueuedSplits{0};
    std::unordered_set<int32_t> completedSplitGroups;

    // The number of barriers that have been processed by the task.
    int32_t numBarriers{0};

    /// Table scan split stats.
    int32_t numRunningTableScanSplits{0};
    int32_t numQueuedTableScanSplits{0};
    int64_t runningTableScanSplitWeights{0};
    int64_t queuedTableScanSplitWeights{0};

    /// The subscript is given by each Operator's
    /// DriverCtx::pipelineId. This is a sum total reflecting fully
    /// processed Splits for Drivers of this pipeline.
    std::vector<PipelineStats> pipelineStats;

    /// Epoch time (ms) when task starts to run
    uint64_t executionStartTimeMs{0};

    /// Epoch time (ms) when last split is processed. For some tasks there might
    /// be some additional time to send buffered results before the task finishes.
    uint64_t executionEndTimeMs{0};

    /// Epoch time (ms) when first split is fetched from the task by an operator.
    uint64_t firstSplitStartTimeMs{0};

    /// Epoch time (ms) when last split is fetched from the task by an operator.
    uint64_t lastSplitStartTimeMs{0};

    /// Epoch time (ms) when the task completed, e.g. all splits were processed
    /// and results have been consumed.
    uint64_t endTimeMs{0};

    /// Epoch time (ms) when the task was terminated, i.e. its terminal state
    /// has been set, whether by finishing successfully or with an error, or
    /// being cancelled or aborted.
    uint64_t terminationTimeMs{0};

    /// Total number of drivers.
    uint64_t numTotalDrivers{0};
    /// Total number of drivers queued on an executor but not on thread.
    uint64_t numQueuedDrivers{0};
    /// The number of completed drivers (which slots are null in Task 'drivers_'
    /// list).
    uint64_t numCompletedDrivers{0};
    /// The number of drivers that are terminating or terminated (isTerminated()
    /// returns true).
    uint64_t numTerminatedDrivers{0};
    /// The number of drivers that are currently running on driver thread.
    uint64_t numRunningDrivers{0};

    /// Drivers blocked for various reasons. Based on enum BlockingReason.
    std::unordered_map<BlockingReason, uint64_t> numBlockedDrivers;

    /// The longest still running operator call in "op::call" format.
    std::string longestRunningOpCall;
    /// The longest still running operator call's duration in ms.
    size_t longestRunningOpCallMs{0};
};

} // namespace omniruntime::compute

#endif
