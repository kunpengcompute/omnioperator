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
 * Description: Batch String Function Registry
 */

#ifndef OMNI_RUNTIME_BATCH_FUNC_REGISTRY_STRING_H
#define OMNI_RUNTIME_BATCH_FUNC_REGISTRY_STRING_H
#include "function.h"
#include "func_registry_base.h"
#include "util/type_util.h"

namespace omniruntime::codegen {
class BatchStringFunctionRegistry : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class BatchStringFunctionRegistryNotAllowReducePrecison : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class BatchStringFunctionRegistryAllowReducePrecison : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class BatchStringFunctionRegistryNotReplace : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class BatchStringFunctionRegistryReplace : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class BatchStringFunctionRegistrySupportNegativeAndZeroIndex : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class BatchStringFunctionRegistrySupportNotNegativeAndZeroIndex : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class BatchStringFunctionRegistrySupportNegativeAndNotZeroIndex : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class BatchStringFunctionRegistrySupportNotNegativeAndNotZeroIndex : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class BatchStringToDecimalFunctionRegistryAllowRoundUp : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class BatchStringToDecimalFunctionRegistry : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};
} // namespace omniruntime::codegen
#endif // OMNI_RUNTIME_BATCH_FUNC_REGISTRY_STRING_H
