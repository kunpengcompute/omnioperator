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
 * Description: batch mmh3 functions implementation
 */

#ifndef OMNI_RUNTIME_BATCH_MURMUR3_HASH_H
#define OMNI_RUNTIME_BATCH_MURMUR3_HASH_H

#include "type/decimal128.h"

namespace omniruntime::codegen::function {
#ifdef _WIN32
#define DLLEXPORT __declspec(dllexport)
#else
#define DLLEXPORT
#endif

extern "C" DLLEXPORT void BatchCombineHash(int64_t *prevHashVal, bool *isPrevHashValNull, int64_t *val, bool *isValNull,
                                           bool *resIsNull, int64_t *output, int32_t rowCnt);

extern "C" DLLEXPORT void BatchMm3Int32(int32_t *val, bool *isValNull, int32_t *seed, bool *isSeedNull, bool *resIsNull,
                                        int32_t *output, int32_t rowCnt);

extern "C" DLLEXPORT void BatchMm3Int64(int64_t *val, bool *isValNull, int32_t *seed, bool *isSeedNull, bool *resIsNull,
                                        int32_t *output, int32_t rowCnt);

extern "C" DLLEXPORT void BatchMm3String(uint8_t **val, int32_t *valLen, bool *isValNull, int32_t *seed,
                                         bool *isSeedNull, bool *resIsNull, int32_t *output, int32_t rowCnt);

extern "C" DLLEXPORT void BatchMm3Double(double *val, bool *isValNull, int32_t *seed, bool *isSeedNull, bool *resIsNull,
                                         int32_t *output, int32_t rowCnt);

extern "C" DLLEXPORT void BatchMm3Decimal64(int64_t *val, int32_t precision, int32_t scale, bool *isValNull,
                                            int32_t *seed, bool *isSeedNull, bool *resIsNull, int32_t *output,
                                            int32_t rowCnt);

extern "C" DLLEXPORT void BatchMm3Decimal128(omniruntime::type::Decimal128 *x, int32_t precision, int32_t scale,
                                             bool *isValNull, int32_t *seed, bool *isSeedNull, bool *resIsNull,
                                             int32_t *output, int32_t rowCnt);

extern "C" DLLEXPORT void BatchMm3Boolean(bool *val, bool *isValNull, int32_t *seed, bool *isSeedNull, bool *resIsNull,
                                          int32_t *output, int32_t rowCnt);
} // namespace omniruntime::codegen::function

#endif // OMNI_RUNTIME_BATCH_MURMUR3_HASH_H
