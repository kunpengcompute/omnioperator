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

#ifndef __JSONPARSER_H__
#define __JSONPARSER_H__

#include <string>
#include <iostream>

#include <nlohmann/json.hpp>
#include "expression/parserhelper.h"
#include "codegen/func_registry.h"
#include "util/type_util.h"
#include "expression/expressions.h"

class JSONParser {
public:
    static omniruntime::expressions::Expr *ParseJSON(const nlohmann::json &jsonExpr);
    static std::vector<omniruntime::expressions::Expr *> ParseJSON(nlohmann::json expressions[],
                                                                   int32_t numberOfExpressions);
    static omniruntime::expressions::Expr *ParseJSON(const std::string &expression);

private:
    static omniruntime::expressions::Expr *ParseJSONFieldRef(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJSONLiteral(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJSONBinary(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJSONUnary(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJSONIn(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJSONBetween(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJSONIf(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJSONCoalesce(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJsonIsNull(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJsonIsNotNull(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJSONFunc(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJSONSwitch(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJSONSwitchGeneral(const nlohmann::json &jsonExpr);
    static omniruntime::expressions::Expr *ParseJsonMultiAndOr(const nlohmann::json &jsonExpr);
};

#endif
