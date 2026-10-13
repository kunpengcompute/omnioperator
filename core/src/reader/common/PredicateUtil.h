/**
* Copyright (C) 2025-2025. Huawei Technologies Co., Ltd. All rights reserved.
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef PREDICATEUTIL_H
#define PREDICATEUTIL_H

#include "PredicateCondition.h"
#include <set>
#include "../common/TimeRebaseInfo.h"

namespace common {
    std::unique_ptr<PredicateCondition> BuildVecPredicateCondition(nlohmann::json &json, int32_t columnCount);

    std::unique_ptr<PredicateCondition> BuildVecPredicateConditionWithRebase(
            nlohmann::json &json,
            int32_t columnCount,
            std::unique_ptr<common::TimeRebaseInfo> rebaseInfo
    );

    // Remap the leaf index of a vecPredicateCondition from the Spark (expanded
    // leaf) column ordering into the native recordBatch (top-level) column
    // ordering. Leaves that reference struct sub-fields, which do NOT exist as
    // standalone columns in the native recordBatch, are rewritten as a
    // constant so they do not participate in filtering. notDepth is the number
    // of NOT nodes wrapping the current node: a leaf under an even notDepth
    // (positive polarity) is rewritten as TRUE, and under an odd notDepth
    // (negative polarity) as FALSE. This keeps the rewritten predicate a
    // superset of the original one under AND/OR/NOT, so no row is wrongly
    // filtered out and the exact filtering is left to the upper layer.
    // Returns true if any leaf was modified.
    bool RemapVecPredicateConditionIndex(nlohmann::json &node,
        const std::vector<std::string> &includedColumns,
        const std::vector<std::string> &batchColumnNames,
        int32_t notDepth);

    bool GetFlatBaseVectorsFromBitMark(std::vector<BaseVector *> &baseVectors, std::vector<BaseVector *> &result,
        uint8_t *bitMark, int32_t vectorSize, const std::set<int32_t>& isNullSet, const std::set<int32_t>& isNotNullSet);
}

#endif //PREDICATEUTIL_H
