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
 * Description: registry external function
 */

#ifndef OMNI_RUNTIME_FUNC_REGISTRY_BASE_H
#define OMNI_RUNTIME_FUNC_REGISTRY_BASE_H

#include <vector>

namespace omniruntime::codegen {
class BaseFunctionRegistry {
public:
    virtual std::vector<Function> GetFunctions() = 0;
    virtual ~BaseFunctionRegistry() = default;
};
} // namespace omniruntime::codegen

#endif // OMNI_RUNTIME_FUNC_REGISTRY_BASE_H
