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
 * Description: batch decimal functions implementation
 */

#ifndef OMNI_RUNTIME_DECIMAL_CAST_FUNCTIONS_H
#define OMNI_RUNTIME_DECIMAL_CAST_FUNCTIONS_H

#include <iostream>
#include <vector>
#include <cmath>
#include <iomanip>
#include "type/decimal128.h"
#include "codegen/context_helper.h"
#include "type/decimal_operations.h"
#include "util/config_util.h"
#include "type/data_type.h"

#ifdef _WIN32
#define DLLEXPORT __declspec(dllexport)
#else
#define DLLEXPORT
#endif

namespace omniruntime::codegen::function {
using namespace omniruntime::type;

// Cast
extern "C" DLLEXPORT int64_t CastDecimal64To64(int64_t contextPtr, int64_t x, int32_t precision, int32_t scale,
                                               bool isNull, int32_t newPrecision, int32_t newScale);

extern "C" DLLEXPORT void CastDecimal128To128(int64_t contextPtr, int64_t xHigh, uint64_t xLow, int32_t precision,
                                              int32_t scale, bool isNull, int32_t newPrecision, int32_t newScale,
                                              int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT void CastDecimal64To128(int64_t contextPtr, int64_t x, int32_t precision, int32_t scale,
                                             bool isNull, int32_t newPrecision, int32_t newScale, int64_t *outHighPtr,
                                             uint64_t *outLowPtr);

extern "C" DLLEXPORT int64_t CastDecimal128To64(int64_t contextPtr, int64_t xHigh, uint64_t xLow, int32_t precision,
                                                int32_t scale, bool isNull, int32_t newPrecision, int32_t newScale);

extern "C" DLLEXPORT int64_t CastIntToDecimal64(int64_t contextPtr, int32_t x, bool isNull, int32_t precision,
                                                int32_t scale);

extern "C" DLLEXPORT int64_t CastInt16ToDecimal64(int64_t contextPtr, int16_t x, bool isNull, int32_t precision,
                                                  int32_t scale);

extern "C" DLLEXPORT int64_t CastInt8ToDecimal64(int64_t contextPtr, int8_t x, bool isNull, int32_t precision,
                                                 int32_t scale);

extern "C" DLLEXPORT int64_t CastLongToDecimal64(int64_t contextPtr, int64_t x, bool isNull, int32_t outPrecision,
                                                 int32_t outScale);

extern "C" DLLEXPORT int64_t CastDoubleToDecimal64(int64_t contextPtr, double x, bool isNull, int32_t precision,
                                                   int32_t scale);

extern "C" DLLEXPORT void CastIntToDecimal128(int64_t contextPtr, int32_t x, bool isNull, int32_t outPrecision,
                                              int32_t outScale, int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT void CastInt16ToDecimal128(int64_t contextPtr, int16_t x, bool isNull, int32_t outPrecision,
                                                int32_t outScale, int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT void CastInt8ToDecimal128(int64_t contextPtr, int8_t x, bool isNull, int32_t outPrecision,
                                               int32_t outScale, int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT void CastLongToDecimal128(int64_t contextPtr, int64_t x, bool isNull, int32_t outPrecision,
                                               int32_t outScale, int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT void CastDoubleToDecimal128(int64_t contextPtr, double x, bool isNull, int32_t outPrecision,
                                                 int32_t outScale, int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT int32_t CastDecimal64ToIntHalfUp(int64_t contextPtr, int64_t x, int32_t precision, int32_t scale,
                                                      bool isNull);

extern "C" DLLEXPORT int16_t CastDecimal64ToInt16HalfUp(int64_t contextPtr, int64_t x, int32_t precision, int32_t scale,
                                                        bool isNull);

extern "C" DLLEXPORT int8_t CastDecimal64ToInt8HalfUp(int64_t contextPtr, int64_t x, int32_t precision, int32_t scale,
                                                      bool isNull);

extern "C" DLLEXPORT int64_t CastDecimal64ToLongHalfUp(int64_t x, int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT double CastDecimal64ToDoubleHalfUp(int64_t x, int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT int32_t CastDecimal128ToIntHalfUp(int64_t contextPtr, int64_t xHigh, uint64_t xLow,
                                                       int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT int16_t CastDecimal128ToInt16HalfUp(int64_t contextPtr, int64_t xHigh, uint64_t xLow,
                                                         int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT int8_t CastDecimal128ToInt8HalfUp(int64_t contextPtr, int64_t xHigh, uint64_t xLow,
                                                       int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT int64_t CastDecimal128ToLongHalfUp(int64_t contextPtr, int64_t xHigh, uint64_t xLow,
                                                        int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT double CastDecimal128ToDoubleHalfUp(int64_t xHigh, uint64_t xLow, int32_t precision, int32_t scale,
                                                         bool isNull);

extern "C" DLLEXPORT int32_t CastDecimal64ToIntDown(int64_t contextPtr, int64_t x, int32_t precision, int32_t scale,
                                                    bool isNull);

extern "C" DLLEXPORT int16_t CastDecimal64ToInt16Down(int64_t contextPtr, int64_t x, int32_t precision, int32_t scale,
                                                      bool isNull);

extern "C" DLLEXPORT int8_t CastDecimal64ToInt8Down(int64_t contextPtr, int64_t x, int32_t precision, int32_t scale,
                                                    bool isNull);

extern "C" DLLEXPORT int64_t CastDecimal64ToLongDown(int64_t x, int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT double CastDecimal64ToDoubleDown(int64_t x, int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT int32_t CastDecimal128ToIntDown(int64_t contextPtr, int64_t xHigh, uint64_t xLow,
                                                     int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT int16_t CastDecimal128ToInt16Down(int64_t contextPtr, int64_t xHigh, uint64_t xLow,
                                                       int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT int8_t CastDecimal128ToInt8Down(int64_t contextPtr, int64_t xHigh, uint64_t xLow,
                                                     int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT int64_t CastDecimal128ToLongDown(int64_t contextPtr, int64_t xHigh, uint64_t xLow,
                                                      int32_t precision, int32_t scale, bool isNull);

extern "C" DLLEXPORT double CastDecimal128ToDoubleDown(int64_t xHigh, uint64_t xLow, int32_t precision, int32_t scale,
                                                       bool isNull);

// Cast
extern "C" DLLEXPORT int64_t CastDecimal64To64RetNull(bool *isNull, int64_t x, int32_t precision, int32_t scale,
                                                      int32_t newPrecision, int32_t newScale);

extern "C" DLLEXPORT void CastDecimal128To128RetNull(bool *isNull, int64_t xHigh, uint64_t xLow, int32_t precision,
                                                     int32_t scale, int32_t newPrecision, int32_t newScale,
                                                     int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT void CastDecimal64To128RetNull(bool *isNull, int64_t x, int32_t precision, int32_t scale,
                                                    int32_t newPrecision, int32_t newScale, int64_t *outHighPtr,
                                                    uint64_t *outLowPtr);

extern "C" DLLEXPORT int64_t CastDecimal128To64RetNull(bool *isNull, int64_t xHigh, uint64_t xLow, int32_t precision,
                                                       int32_t scale, int32_t newPrecision, int32_t newScale);

extern "C" DLLEXPORT int64_t CastIntToDecimal64RetNull(bool *isNull, int32_t x, int32_t precision, int32_t scale);

extern "C" DLLEXPORT int64_t CastInt16ToDecimal64RetNull(bool *isNull, int16_t x, int32_t outPrecision,
                                                         int32_t outScale);

extern "C" DLLEXPORT int64_t CastInt8ToDecimal64RetNull(bool *isNull, int8_t x, int32_t outPrecision, int32_t outScale);

extern "C" DLLEXPORT int64_t CastLongToDecimal64RetNull(bool *isNull, int64_t x, int32_t outPrecision,
                                                        int32_t outScale);

extern "C" DLLEXPORT int64_t CastDoubleToDecimal64RetNull(bool *isNull, double x, int32_t outPrecision,
                                                          int32_t outScale);

extern "C" DLLEXPORT void CastIntToDecimal128RetNull(bool *isNull, int32_t x, int32_t outPrecision, int32_t outScale,
                                                     int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT void CastInt16ToDecimal128RetNull(bool *isNull, int16_t x, int32_t outPrecision, int32_t outScale,
                                                       int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT void CastInt8ToDecimal128RetNull(bool *isNull, int8_t x, int32_t outPrecision, int32_t outScale,
                                                      int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT void CastLongToDecimal128RetNull(bool *isNull, int64_t x, int32_t outPrecision, int32_t outScale,
                                                      int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT void CastDoubleToDecimal128RetNull(bool *isNull, double x, int32_t outPrecision, int32_t outScale,
                                                        int64_t *outHighPtr, uint64_t *outLowPtr);

extern "C" DLLEXPORT int32_t CastDecimal64ToIntRetNull(bool *isNull, int64_t x, int32_t precision, int32_t scale);

extern "C" DLLEXPORT int16_t CastDecimal64ToInt16RetNull(bool *isNull, int64_t x, int32_t precision, int32_t scale);

extern "C" DLLEXPORT int8_t CastDecimal64ToInt8RetNull(bool *isNull, int64_t x, int32_t precision, int32_t scale);

extern "C" DLLEXPORT int64_t CastDecimal64ToLongRetNull(bool *isNull, int64_t x, int32_t precision, int32_t scale);

extern "C" DLLEXPORT double CastDecimal64ToDoubleRetNull(bool *isNull, int64_t x, int32_t precision, int32_t scale);

extern "C" DLLEXPORT int32_t CastDecimal128ToIntRetNull(bool *isNull, int64_t xHigh, uint64_t xLow, int32_t precision,
                                                        int32_t scale);

extern "C" DLLEXPORT int16_t CastDecimal128ToInt16RetNull(bool *isNull, int64_t xHigh, uint64_t xLow, int32_t precision,
                                                          int32_t scale);

extern "C" DLLEXPORT int8_t CastDecimal128ToInt8RetNull(bool *isNull, int64_t xHigh, uint64_t xLow, int32_t precision,
                                                        int32_t scale);

extern "C" DLLEXPORT int64_t CastDecimal128ToLongRetNull(bool *isNull, int64_t xHigh, uint64_t xLow, int32_t precision,
                                                         int32_t scale);

extern "C" DLLEXPORT double CastDecimal128ToDoubleRetNull(bool *isNull, int64_t xHigh, uint64_t xLow, int32_t precision,
                                                          int32_t scale);
} // namespace omniruntime::codegen::function

#endif // OMNI_RUNTIME_DECIMAL_CAST_FUNCTIONS_H
