/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef OMNI_READER_COMMON_DATE_FILTER_REBASE_H
#define OMNI_READER_COMMON_DATE_FILTER_REBASE_H

#include "Filter.h"

namespace common {

// A dynamic filter on a DATE32 column holds Spark days, because the build side read rows that the
// ORC reader had already rebased. ORC values, row-index statistics and pushed static literals hold
// the file's hybrid Julian days. Returns a filter over stored days that passes a stored day exactly
// when its rebased Spark day passes 'filter', and returns 'filter' itself when no key precedes
// 1582-10-15. The result must stay exact: once the filter is enforced, a join may emit probe rows
// without probing them.
FilterPtr rebaseDateFilterToStoredDays(const FilterPtr &filter);

} // namespace common

#endif // OMNI_READER_COMMON_DATE_FILTER_REBASE_H
