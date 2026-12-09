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

#ifndef OMNI_RUNTIME_QUICK_SORT_SIMD_CPP_H
#define OMNI_RUNTIME_QUICK_SORT_SIMD_CPP_H
#include <cstdint>
#include "simd/simd.h"
using namespace simd;
using namespace simd::detail;
// The address is 64 bits.
using AddrType = uint64_t;

template <class ValType> void QuickSortAscSIMD(ValType *values, AddrType *addresses, int32_t from, int32_t to);
template <class ValType> void QuickSortDescSIMD(ValType *values, AddrType *addresses, int32_t from, int32_t to);
// only for ut
template <class D, class Traits, class RawType>
void QuickSortInternalSIMD(D d, Traits st, RawType *values, AddrType *addresses, int32_t from, int32_t to,
                           RawType *valueBuf, AddrType *addrBuf, bool chooseAvg = false, RawType avg = 0);
#endif // OMNI_RUNTIME_QUICK_SORT_SIMD_1_CPP_H
