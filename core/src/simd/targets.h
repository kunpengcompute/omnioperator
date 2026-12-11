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

#ifndef OMNI_TARGETS_H_
#define OMNI_TARGETS_H_

// Allows opting out of C++ standard library usage, which is not available in
// some Compiler Explorer environments.

#include "base.h"

namespace simd {
#define OMNI_NEON (1LL << 28)
#define OMNI_SVE_256 (1LL << 19)

#ifdef COVERAGE
#define OMNI_TARGET OMNI_NEON
#else
#define OMNI_TARGET OMNI_SVE_256
#endif
} // namespace simd

#endif // OMNI_TARGETS_H_
