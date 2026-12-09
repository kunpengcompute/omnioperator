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
 * @Description: common
 */

#ifndef __COMMON_JOIN_H__
#define __COMMON_JOIN_H__

#include <cstdint>
#include "plannode/planFragment.h"

namespace omniruntime {
namespace op {
constexpr int32_t DEFAULT_ROW_SIZE = sizeof(int32_t);

enum class SortMergeJoinAddInputCode {
    SMJ_NEED_STREAM_TBL_INFO = 0,
    SMJ_NEED_BUFFER_TBL_INFO = 1,
    SMJ_NEED_ADD_STREAM_TBL_DATA = 2,
    SMJ_NEED_ADD_BUFFER_TBL_DATA = 3,
    SMJ_SCAN_FINISH = 4,
    SMJ_FETCH_JOIN_DATA = 5
};
} // namespace op
} // namespace omniruntime

#endif // __COMMON_JOIN_H__
