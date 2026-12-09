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
 * Description: parser function
 */

#ifndef __PARSER_H__
#define __PARSER_H__

#include "expression/parserhelper.h"
#include "type/data_types.h"
#include "codegen/func_registry.h"

enum ParserFormat { STRING = 0, JSON = 1 };

class Parser {
public:
    Parser();
    ~Parser();

    omniruntime::expressions::Expr *ParseRowExpression(const std::string &input,
                                                       omniruntime::type::DataTypes &inputTypes, int32_t vecCount);

    std::vector<omniruntime::expressions::Expr *> ParseExpressions(const std::string expressions[],
                                                                   int32_t numberOfExpressions,
                                                                   omniruntime::type::DataTypes &inputTypes);

    omniruntime::expressions::Expr *ParseRowExpressionHelper(std::string opStr,
                                                             std::vector<omniruntime::expressions::Expr *> args);

    static omniruntime::expressions::FieldExpr *GenerateFieldExpr(std::string fieldStr,
                                                                  const omniruntime::type::DataTypes &vecTypePtr);
    static omniruntime::expressions::LiteralExpr *GenerateLiteralExpr(std::string literalStr);
    static omniruntime::expressions::LiteralExpr *
    GenerateLiteralExprHelper(const std::string &literalStr, omniruntime::expressions::DataTypePtr inputType);

private:
    ParserHelper ph;
    // Helper function to strip a string but keep spaces intact inside string literals
    static std::string StripString(const std::string &input);
};

#endif
