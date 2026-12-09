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
 * Description: Metrics spill info header
 */

#ifndef OMNI_RUNTIME_METRICS_SPILL_INFO_H
#define OMNI_RUNTIME_METRICS_SPILL_INFO_H

#include "type/data_types.h"

namespace omniruntime {
namespace op {
class MetricsSpillInfo {
public:
    MetricsSpillInfo() {};
    ~MetricsSpillInfo() = default;
    void UpdateSpillFileInfo(uint32_t fileCount) { spillFileCount += fileCount; }

    void UpdateSpillTimesInfo() { spillTimes++; }
    std::string &GetSpillInfo()
    {
        rowInfoStr.clear();
        rowInfoStr = "Spill:Times=" + std::to_string(spillTimes) + ",FileNum=" + std::to_string(spillFileCount) + ".";
        return rowInfoStr;
    }

private:
    std::string rowInfoStr = "";
    int64_t spillFileCount = 0;
    int64_t spillTimes = 0;
};
} // namespace op
} // namespace omniruntime

#endif // OMNI_RUNTIME_METRICS_SPILL_INFO_H
