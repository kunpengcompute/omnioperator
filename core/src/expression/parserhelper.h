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

#ifndef __PARSERHELPER_H__
#define __PARSERHELPER_H__

#include <string>
#include <iostream>
#include <algorithm>
#include <memory>
#include "expressions.h"
#include "util/type_util.h"

class ParserHelper {
public:
    static omniruntime::expressions::LiteralExpr *GetDefaultValueForType(omniruntime::type::DataTypeId destTypeId,
                                                                         int32_t precision = 0, int32_t scale = 0);
    static omniruntime::type::DataTypePtr GetReturnDataType(nlohmann::json jsonExpr);
};

#endif
