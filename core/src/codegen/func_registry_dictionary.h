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
 * Description: Dictionary Functions Registry
 */

#ifndef OMNI_RUNTIME_FUNC_REGISTRY_DICTIONARY_H
#define OMNI_RUNTIME_FUNC_REGISTRY_DICTIONARY_H
#include "function.h"
#include "func_registry_base.h"

// functions called directly from codegen
const std::string dictionaryGetByteStr = "DictionaryGetByte";
const std::string dictionaryGetShortStr = "DictionaryGetShort";
const std::string dictionaryGetIntStr = "DictionaryGetInt";
const std::string dictionaryGetLongStr = "DictionaryGetLong";
const std::string dictionaryGetDoubleStr = "DictionaryGetDouble";
const std::string dictionaryGetBooleanStr = "DictionaryGetBoolean";
const std::string dictionaryGetVarcharStr = "DictionaryGetVarchar";
const std::string dictionaryGetDecimalStr = "DictionaryGetDecimal";

namespace omniruntime::codegen {
class DictionaryFunctionRegistry : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;
};
} // namespace omniruntime::codegen

#endif // OMNI_RUNTIME_FUNC_REGISTRY_DICTIONARY_H
