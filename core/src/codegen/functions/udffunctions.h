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
 * Description: udf functions.
 */

#ifndef OMNI_RUNTIME_UDFFUNCTIONS_H
#define OMNI_RUNTIME_UDFFUNCTIONS_H

#include <cstdint>
#include "util/error_code.h"

#ifdef _WIN32
#define DLLEXPORT __declspec(dllexport)
#else
#define DLLEXPORT
#endif

namespace omniruntime::codegen::function {
extern DLLEXPORT void EvaluateHiveUdfSingle(int64_t contextPtr, const char *udfClass, int32_t *inputTypes,
                                            int32_t retType, int32_t vecCount, int64_t inputValue, int64_t inputNull,
                                            int64_t inputLength, int64_t outputValue, int64_t outputNull,
                                            int64_t outputLength);

extern DLLEXPORT void EvaluateHiveUdfBatch(int64_t contextPtr, const char *udfClass, int32_t *inputTypes,
                                           int32_t retType, int32_t vecCount, int32_t rowCount, int64_t *inputValues,
                                           int64_t *inputNulls, int64_t *inputLengths, int64_t outputValue,
                                           int64_t outputNull, int64_t outputLength);
} // namespace omniruntime::codegen::function
#endif // OMNI_RUNTIME_UDFFUNCTIONS_H
