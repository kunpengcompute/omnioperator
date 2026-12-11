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
 * Description: Fuzz test file
 */

#ifndef OMNI_RUNTIME_FUZZ_WRAPPER_H
#define OMNI_RUNTIME_FUZZ_WRAPPER_H
#include <iostream>

struct FuzzData {
    int16_t shortValue;
    int32_t intValue;
    int64_t longValue;
    bool boolValue;
    double doubleValue;
    int64_t highBits;
    uint64_t lowBits;
    std::string strValue;
};

int GlobalFuzz(struct FuzzData fzd, uint16_t loopCount, std::string filterExpr, int32_t opCnt, uint16_t chooseFunc);

#endif // OMNI_RUNTIME_FUZZ_WRAPPER_H
