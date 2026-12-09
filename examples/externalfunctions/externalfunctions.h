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
 * Description: registry function name
 */

#ifndef __EXTERNALFUNCTIONS_H__
#define __EXTERNALFUNCTIONS_H__

#include <iostream>
#include <string>

#ifdef _WIN32
#define DLLEXPORT __declspec(dllexport)
#else
#define DLLEXPORT
#endif

// Put all declarations for external functions here
// If function types need to be separated, create new .h and .cpp files with the declarations and C++ implementations
// Make sure that they are included in external_func_registry.h

// Example functions
extern "C" DLLEXPORT int32_t IdInt32(int32_t x);
extern "C" DLLEXPORT int32_t Add1Int32(int32_t x);
extern "C" DLLEXPORT double DistanceDouble(double x1, double y1, double x2, double y2);

#endif
