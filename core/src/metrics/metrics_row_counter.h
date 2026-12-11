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
 * Description: Metrics row info header
 */

#ifndef OMNI_RUNTIME_METRICS_ROW_COUNTER_H
#define OMNI_RUNTIME_METRICS_ROW_COUNTER_H
#include "type/data_types.h"
namespace omniruntime {
namespace op {
class MetricsRowCounter {
public:
    MetricsRowCounter() {}

    ~MetricsRowCounter() = default;

    void UpdateAddInputInfo(int32_t rowCount)
    {
        addInputTimes++;
        addInputRowCount += rowCount;
    }

    void UpdateGetOutputInfo(int32_t rowCount)
    {
        getOutputTimes++;
        getOutputRowCount += rowCount;
    }

    std::string &GetRowCounterInfo()
    {
        rowInfoStr.clear();
        rowInfoStr = "AddInput:Times=" + std::to_string(addInputTimes) +
                     ",RowCount=" + std::to_string(addInputRowCount) +
                     ",GetOutput:Times=" + std::to_string(getOutputTimes) +
                     ",RowCount=" + std::to_string(getOutputRowCount) + ".";
        return rowInfoStr;
    }

private:
    std::string rowInfoStr = "";
    int64_t addInputTimes = 0;
    int64_t addInputRowCount = 0;
    int64_t getOutputTimes = 0;
    int64_t getOutputRowCount = 0;
};
} // namespace op
} // namespace omniruntime

#endif // OMNI_RUNTIME_METRICS_ROW_COUNTER_H
