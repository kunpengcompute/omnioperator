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
 * Description: String Function Registry
 */

#ifndef OMNI_RUNTIME_FUNC_REGISTRY_STRING_H
#define OMNI_RUNTIME_FUNC_REGISTRY_STRING_H
#include "function.h"
#include "func_registry_base.h"
#include "util/type_util.h"

// functions called directly from codegen
const std::string strCompareStr = "compare";
const std::string strEqualStr = "strequal";

namespace omniruntime::codegen {
class StringFunctionRegistry : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class StringFunctionRegistryNotAllowReducePrecison : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class StringToDecimalFunctionRegistryAllowRoundUp : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class StringToDecimalFunctionRegistry : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class StringFunctionRegistryAllowReducePrecison : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class StringFunctionRegistryNotReplace : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class StringFunctionRegistryReplace : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class StringFunctionRegistrySupportNegativeAndZeroIndex : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class StringFunctionRegistrySupportNotNegativeAndZeroIndex : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class StringFunctionRegistrySupportNegativeAndNotZeroIndex : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};

class StringFunctionRegistrySupportNotNegativeAndNotZeroIndex : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};
} // namespace omniruntime::codegen

#endif // OMNI_RUNTIME_FUNC_REGISTRY_STRING_H
