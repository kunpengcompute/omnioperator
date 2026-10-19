/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2021. All rights reserved.
 * Description: Expression Verifier
 */
#include "expr_verifier.h"
#include "codegen/func_registry.h"
#include "vectorization/registration/SimpleFunctionRegistry.h"
#include "util/debug.h"
#include "util/type_util.h"
#include "re2/re2.h"

using namespace omniruntime::expressions;
using namespace omniruntime::type;
using namespace omniruntime::vectorization;

namespace {
/** True if @p pattern compiles with RE2 (linear-time subset; excludes lookaround, backrefs, etc.). */
bool IsRe2SupportedRegexpPattern(const std::string &pattern)
{
    re2::RE2 re(pattern, re2::RE2::Quiet);
    return re.ok();
}

std::string OpName(omniruntime::expressions::Operator op)
{
    using omniruntime::expressions::Operator;
    switch (op) {
        case Operator::EQ:
            return "EQ";
        case Operator::NEQ:
            return "NEQ";
        case Operator::LT:
            return "LT";
        case Operator::LTE:
            return "LTE";
        case Operator::GT:
            return "GT";
        case Operator::GTE:
            return "GTE";
        case Operator::AND:
            return "AND";
        case Operator::OR:
            return "OR";
        case Operator::NOT:
            return "NOT";
        case Operator::ADD:
            return "ADD";
        case Operator::SUB:
            return "SUB";
        case Operator::MUL:
            return "MUL";
        case Operator::DIV:
            return "DIV";
        case Operator::MOD:
            return "MOD";
        case Operator::TRY_ADD:
            return "TRY_ADD";
        case Operator::TRY_SUB:
            return "TRY_SUB";
        case Operator::TRY_MUL:
            return "TRY_MUL";
        case Operator::TRY_DIV:
            return "TRY_DIV";
        default:
            return "OP" + std::to_string(static_cast<int>(op));
    }
}

std::string DescribeType(const DataTypePtr &type)
{
    std::string result = TypeUtil::TypeToString(type->GetId());
    if (TypeUtil::IsDecimalType(type->GetId())) {
        const auto &decimal = static_cast<const DecimalDataType &>(*type);
        result += "(" + std::to_string(decimal.GetPrecision()) + "," + std::to_string(decimal.GetScale()) + ")";
    }
    return result;
}

std::string DescribeArgument(const Expr &expr)
{
    if (expr.GetType() == ExprType::LAMBDA_E) {
        return "Lambda(return=" + DescribeType(expr.dataType) + ")";
    }
    return DescribeType(expr.dataType);
}
} // namespace

namespace omniruntime {
namespace expressions {
bool ExprVerifier::VisitExpr(Expr &e)
{
    ++depth_;
    e.Accept(*this);
    e.isAllSupportVectorization_ = isSupportVectorization_;
    bool supported = this->isSupportCodegen_ || this->isSupportVectorization_;
    if (--depth_ == 0 && !supported) {
        ComposeUnSupportedReason();
    }
    return supported;
}

bool ExprVerifier::VisitExpr(std::shared_ptr<Expr> &e)
{
    ++depth_;
    e->Accept(*this);
    e->isAllSupportVectorization_ = isSupportVectorization_;
    bool supported = this->isSupportCodegen_ || this->isSupportVectorization_;
    if (--depth_ == 0 && !supported) {
        ComposeUnSupportedReason();
    }
    return supported;
}

void ExprVerifier::ComposeUnSupportedReason()
{
    if (!unSupportedReason.empty()) {
        return;
    }
    unSupportedReason = "codegen blocked by [" + codegenBlockReason + "]; vectorization blocked by ["
        + vectorBlockReason + "]";
}

std::string ExprVerifier::DescribeNode(const Expr &e)
{
    switch (e.GetType()) {
        case ExprType::LITERAL_E:
            return "Literal(" + TypeUtil::TypeToString(e.GetReturnTypeId()) + ")";
        case ExprType::FIELD_E: {
            auto &field = static_cast<const FieldExpr &>(e);
            return "Field(col=" + std::to_string(field.colVal) + ","
                + TypeUtil::TypeToString(e.GetReturnTypeId()) + (field.input != nullptr ? ",nested)" : ")");
        }
        case ExprType::BINARY_E: {
            const auto &binary = static_cast<const BinaryExpr &>(e);
            return "Binary(" + OpName(binary.op) + ",left=" + DescribeArgument(*binary.left) +
                ",right=" + DescribeArgument(*binary.right) + ",result=" + DescribeType(e.dataType) + ")";
        }
        case ExprType::UNARY_E:
            return "Unary(" + OpName(static_cast<const UnaryExpr &>(e).op) + ")";
        case ExprType::IN_E:
            return "In";
        case ExprType::BETWEEN_E:
            return "Between";
        case ExprType::IF_E:
            return "If";
        case ExprType::SWITCH_E:
            return "Case";
        case ExprType::COALESCE_E:
            return "Coalesce";
        case ExprType::IS_NULL_E:
            return "IsNull";
        case ExprType::FUNC_E: {
            const auto &function = static_cast<const FuncExpr &>(e);
            std::string args;
            const size_t maxArgs = 8;
            for (size_t i = 0; i < function.arguments.size() && i < maxArgs; ++i) {
                args += (i == 0 ? "" : ",") + DescribeArgument(*function.arguments[i]);
            }
            if (function.arguments.size() > maxArgs) {
                args += ",...(" + std::to_string(function.arguments.size()) + " args)";
            }
            return "Function(" + function.funcName + ",args=[" + args + "],result=" + DescribeType(e.dataType) + ")";
        }
        case ExprType::LAMBDA_E:
            return "Lambda";
        case ExprType::PARAM_REF_E:
            return "ParamRef";
        default:
            return "Expr";
    }
}

bool ExprVerifier::AreInvalidDataTypes(DataTypeId type1, DataTypeId type2)
{
    return type1 != type2 && !(TypeUtil::IsStringType(type1) && TypeUtil::IsStringType(type2)) && !(
        TypeUtil::IsDecimalType(type1) && TypeUtil::IsDecimalType(type2));
}

void ExprVerifier::Visit(const LiteralExpr &literalExpr)
{
    switch (literalExpr.GetReturnTypeId()) {
        case OMNI_BYTE:
        case OMNI_SHORT:
        case OMNI_INT:
        case OMNI_DATE32:
        case OMNI_LONG:
        case OMNI_TIMESTAMP:
        case OMNI_DOUBLE:
        case OMNI_CHAR:
        case OMNI_VARCHAR:
        case OMNI_BOOLEAN:
        case OMNI_DECIMAL64:
        case OMNI_DECIMAL128:
        case OMNI_FLOAT:
        case OMNI_ROW:
        case OMNI_ARRAY:
        case OMNI_MAP:
            break;
        default:
            this->BlockCodegen(literalExpr, "unsupported literal type");
            break;
    }
}

void ExprVerifier::Visit(const FieldExpr &fieldExpr)
{
    if (fieldExpr.input != nullptr){
        this->BlockCodegen(fieldExpr, "nested field access");
    }
    switch (fieldExpr.GetReturnTypeId()) {
        case OMNI_BYTE:
        case OMNI_SHORT:
        case OMNI_INT:
        case OMNI_DATE32:
        case OMNI_LONG:
        case OMNI_TIMESTAMP:
        case OMNI_DOUBLE:
        case OMNI_CHAR:
        case OMNI_VARCHAR:
        case OMNI_BOOLEAN:
        case OMNI_DECIMAL64:
        case OMNI_VARBINARY:
        case OMNI_FLOAT:
        case OMNI_DECIMAL128:
            break;
        case OMNI_ROW:
        case OMNI_ARRAY:
        case OMNI_MAP:
            this->BlockCodegen(fieldExpr, "complex type field");
            break;
        default:
            this->unSupportedReason = "unSupported FieldExpr DataTypeId: "
                                      + std::to_string(static_cast<int>(fieldExpr.GetReturnTypeId()));
            break;
    }
}

void ExprVerifier::Visit(const UnaryExpr &unaryExpr)
{
    if (unaryExpr.vectorFunction == nullptr) {
        this->BlockVectorization(unaryExpr, "no vectorFunction");
    }
    if (!VisitExpr(*(unaryExpr.exp))) {
        this->isSupportCodegen_ = false;
        return;
    }
    switch (unaryExpr.op) {
        case omniruntime::expressions::Operator::NOT:
            break;
        default:
            this->BlockCodegen(unaryExpr, "unsupported unary operator");
            break;
    }
}

void ExprVerifier::Visit(const BinaryExpr &binaryExpr)
{
    if (binaryExpr.vectorFunction == nullptr) {
        this->BlockVectorization(binaryExpr, "no vectorFunction");
    }
    const type::DataType &leftType = *(binaryExpr.left->GetReturnType());
    const type::DataType &rightType = *(binaryExpr.right->GetReturnType());

    if (AreInvalidDataTypes(leftType.GetId(), rightType.GetId())) {
        this->BlockCodegen(binaryExpr, "mismatched operand types");
        return;
    }

    if (!VisitExpr(*(binaryExpr.left))) {
        this->isSupportCodegen_ = false;
        return;
    }
    if (!VisitExpr(*(binaryExpr.right))) {
        this->isSupportCodegen_ = false;
        return;
    }

    if (binaryExpr.op == omniruntime::expressions::Operator::AND || binaryExpr.op ==
        omniruntime::expressions::Operator::OR) {
        if (!(binaryExpr.left->GetReturnTypeId() == binaryExpr.right->GetReturnTypeId() && binaryExpr.left->
            GetReturnTypeId() == DataTypeId::OMNI_BOOLEAN)) {
            this->BlockCodegen(binaryExpr, "AND/OR requires boolean operands");
        }
        return;
    }

    if (binaryExpr.left->GetReturnTypeId() == OMNI_BYTE || binaryExpr.left->GetReturnTypeId() == OMNI_SHORT ||
        binaryExpr.left->GetReturnTypeId() == OMNI_INT || binaryExpr.left->GetReturnTypeId() == OMNI_LONG || binaryExpr.
        left->GetReturnTypeId() == OMNI_DATE32 || binaryExpr.left->GetReturnTypeId() == OMNI_DOUBLE || binaryExpr.left->
        GetReturnTypeId() == OMNI_FLOAT) {
        return;
    } else if (TypeUtil::IsStringType(binaryExpr.left->GetReturnTypeId()) || binaryExpr.left->GetReturnTypeId() ==
        OMNI_TIMESTAMP) {
        switch (binaryExpr.op) {
            case omniruntime::expressions::Operator::LT:
            case omniruntime::expressions::Operator::GT:
            case omniruntime::expressions::Operator::LTE:
            case omniruntime::expressions::Operator::GTE:
            case omniruntime::expressions::Operator::EQ:
            case omniruntime::expressions::Operator::NEQ:
                break;
            default:
                this->BlockCodegen(binaryExpr, "unsupported operator for string/timestamp");
                break;
        }
        return;
    } else if (TypeUtil::IsDecimalType(binaryExpr.left->GetReturnTypeId())) {
        return;
    }
    this->BlockCodegen(binaryExpr, "unsupported operand type");
}

void ExprVerifier::Visit(const InExpr &inExpr)
{
    if (inExpr.vectorFunction == nullptr) {
        this->BlockVectorization(inExpr, "no vectorFunction");
    }
    Expr *toCompare = inExpr.arguments[0];
    switch (toCompare->GetReturnTypeId()) {
        case OMNI_BYTE:
        case OMNI_SHORT:
        case OMNI_INT:
        case OMNI_DATE32:
        case OMNI_LONG:
        case OMNI_TIMESTAMP:
        case OMNI_DOUBLE:
        case OMNI_CHAR:
        case OMNI_VARCHAR:
        case OMNI_DECIMAL64:
        case OMNI_DECIMAL128:
        case OMNI_ROW:
            break;
        default:
            this->BlockCodegen(inExpr, "unsupported compare type");
            return;
    }

    if (!VisitExpr(*toCompare)) {
        this->isSupportCodegen_ = false;
        return;
    }
    for (size_t i = 1; i < inExpr.arguments.size(); i++) {
        if (AreInvalidDataTypes(toCompare->GetReturnTypeId(), inExpr.arguments[i]->GetReturnTypeId())) {
            this->BlockCodegen(inExpr, "mismatched element types");
            return;
        }
        if (!VisitExpr(*(inExpr.arguments[i]))) {
            this->isSupportCodegen_ = false;
            return;
        }
    }
}

void ExprVerifier::Visit(const InSubqueryExpr &inSubExpr)
{
    // InSubqueryExpr requires vectorization support
    if (inSubExpr.vectorFunction == nullptr) {
        this->BlockVectorization(inSubExpr, "no vectorFunction");
    }

    // Check the probe value type
    DataTypeId valueTypeId = inSubExpr.value->GetReturnTypeId();
    switch (valueTypeId) {
        case OMNI_BYTE:
        case OMNI_SHORT:
        case OMNI_INT:
        case OMNI_DATE32:
        case OMNI_LONG:
        case OMNI_TIMESTAMP:
        case OMNI_DOUBLE:
        case OMNI_FLOAT:
        case OMNI_CHAR:
        case OMNI_VARCHAR:
        case OMNI_DECIMAL64:
        case OMNI_DECIMAL128:
            break;
        default:
            this->BlockCodegen(inSubExpr, "unsupported InSubqueryExpr value type");
            return;
    }

    if (!VisitExpr(*(inSubExpr.value))) {
        this->isSupportCodegen_ = false;
        return;
    }
    if (!VisitExpr(*(inSubExpr.subqueryResult))) {
        this->isSupportCodegen_ = false;
        return;
    }
}

void ExprVerifier::Visit(const BetweenExpr &betweenExpr)
{
    if (betweenExpr.vectorFunction == nullptr) {
        this->BlockVectorization(betweenExpr, "no vectorFunction");
    }
    DataTypeId valueTypeId = betweenExpr.value->GetReturnTypeId();
    if (AreInvalidDataTypes(valueTypeId, betweenExpr.lowerBound->GetReturnTypeId()) && AreInvalidDataTypes(valueTypeId,
        betweenExpr.upperBound->GetReturnTypeId())) {
        this->BlockCodegen(betweenExpr, "mismatched bound types");
        return;
    }

    if (!VisitExpr(*betweenExpr.value)) {
        this->isSupportCodegen_ = false;
        return;
    }
    if (!VisitExpr(*betweenExpr.lowerBound)) {
        this->isSupportCodegen_ = false;
        return;
    }
    if (!VisitExpr(*betweenExpr.upperBound)) {
        this->isSupportCodegen_ = false;
        return;
    }
}

void ExprVerifier::Visit(const IfExpr &ifExpr)
{
    if (ifExpr.vectorFunction == nullptr) {
        this->BlockVectorization(ifExpr, "no vectorFunction");
    }
    Expr *cond = ifExpr.condition;
    Expr *ifTrue = ifExpr.trueExpr;
    Expr *ifFalse = ifExpr.falseExpr;

    if (!VisitExpr(*cond)) {
        this->isSupportCodegen_ = false;
        return;
    }
    if (!VisitExpr(*ifTrue)) {
        this->isSupportCodegen_ = false;
        return;
    }
    if (!VisitExpr(*ifFalse)) {
        this->isSupportCodegen_ = false;
        return;
    }
}

void ExprVerifier::Visit(const CoalesceExpr &coalesceExpr)
{
    if (coalesceExpr.vectorFunction == nullptr) {
        this->BlockVectorization(coalesceExpr, "no vectorFunction");
    }
    Expr *value1Expr = coalesceExpr.value1;
    Expr *value2Expr = coalesceExpr.value2;
    if (!VisitExpr(*value1Expr)) {
        this->isSupportCodegen_ = false;
        return;
    }
    if (!VisitExpr(*value2Expr)) {
        this->isSupportCodegen_ = false;
        return;
    }

}

void ExprVerifier::Visit(const IsNullExpr &isNullExpr)
{
    if (isNullExpr.vectorFunction == nullptr) {
        this->BlockVectorization(isNullExpr, "no vectorFunction");
    }
    Expr *valueExpr = isNullExpr.value;
    if (!VisitExpr(*valueExpr)) {
        this->isSupportCodegen_ = false;
        return;
    }
}

void ExprVerifier::Visit(const SimilarExpr &similarExpr)
{
    if (similarExpr.vectorFunction == nullptr) {
        this->BlockVectorization(similarExpr, "no vectorFunction");
    }
    if (!VisitExpr(*similarExpr.value)) {
        this->isSupportCodegen_ = false;
        return;
    }
    if (!VisitExpr(*similarExpr.pattern)) {
        this->isSupportCodegen_ = false;
        return;
    }
}

void ExprVerifier::Visit(const FuncExpr &funcExpr)
{
    if (funcExpr.funcName == "aggregate") {
        this->isSupportVectorization_ = true;
        this->BlockCodegen(funcExpr, "aggregate lambda is vectorization-only");
        const auto &args = funcExpr.arguments;
        auto *merge = args.size() >= 3 ? dynamic_cast<LambdaExpr *>(args[2]) : nullptr;
        auto *finish = args.size() == 4 ? dynamic_cast<LambdaExpr *>(args[3]) : nullptr;
        auto *arrayType = !args.empty() ? dynamic_cast<ArrayType *>(args[0]->dataType.get()) : nullptr;
        bool valid = (args.size() == 3 || args.size() == 4) && arrayType &&
            merge && merge->GetParamNum() == 2 &&
            *merge->paramTypes_[0] == *args[1]->dataType &&
            *merge->paramTypes_[1] == *arrayType->ElementType() && *merge->body_->dataType == *args[1]->dataType;
        if (args.size() == 4) {
            valid = valid && finish && finish->GetParamNum() == 1 &&
                *finish->paramTypes_[0] == *args[1]->dataType && *finish->body_->dataType == *funcExpr.dataType;
        } else if (valid) {
            valid = *args[1]->dataType == *funcExpr.dataType;
        }
        if (!valid) {
            this->BlockVectorization(funcExpr, "invalid aggregate signature");
            unSupportedReason = "aggregate requires array, zero, merge(state, element), optional finish(state)";
            return;
        }
        for (auto *arg : args) {
            if (!VisitExpr(*arg)) {
                this->BlockVectorization(funcExpr, "unsupported aggregate argument");
                if (unSupportedReason.empty()) {
                    unSupportedReason = "Unsupported aggregate argument or lambda body";
                }
                return;
            }
        }
        return;
    }
    if (funcExpr.vectorFunction == nullptr) {
        this->BlockVectorization(funcExpr, "no vectorFunction");
    }

    if (funcExpr.functionType == HIVE_UDF) {
        for (auto arg : funcExpr.arguments) {
            switch (arg->dataType->GetId()) {
                case OMNI_INT:
                case OMNI_LONG:
                case OMNI_SHORT:
                case OMNI_BOOLEAN:
                case OMNI_DOUBLE:
                case OMNI_VARCHAR:
                case OMNI_CHAR:
                    break;
                default:
                    this->BlockCodegen(funcExpr, "HIVE_UDF unsupported argument type");
                    break;
            }
        }
        return;
    }

    if (funcExpr.funcName == "DateFormat") {
        if (funcExpr.arguments.size() >= 2) {
            auto literalArg = dynamic_cast<LiteralExpr *>(funcExpr.arguments[1]);
            if (literalArg != nullptr) {
                std::string fmtStr = *(literalArg->stringVal);
                if (fmtStr != "yyyy-MM-dd") {
                    this->BlockCodegen(funcExpr, "unsupported date_format format string");
                    LogWarn("date_format fallback, due to unsupported formatStr, only support yyyy-MM-dd.");
                    return;
                }
            }
        }
    }

    if (funcExpr.funcName == "regexp_replace") {
        auto *literalArg = dynamic_cast<LiteralExpr *>(funcExpr.arguments[1]);
        if (literalArg != nullptr && literalArg->stringVal != nullptr) {
            if (!IsRe2SupportedRegexpPattern(*literalArg->stringVal)) {
                this->BlockCodegen(funcExpr, "regexp pattern not RE2 compatible");
                this->BlockVectorization(funcExpr, "regexp pattern not RE2 compatible");
                return;
            }
        } else {
            this->BlockCodegen(funcExpr, "regexp pattern is not a literal");
            this->BlockVectorization(funcExpr, "regexp pattern is not a literal");
            return;
        }
    }

    int numArgs = funcExpr.arguments.size();
    std::vector<DataTypeId> params;
    for (int i = 0; i < numArgs; i++) {
        params.push_back(funcExpr.arguments[i]->GetReturnTypeId());
        if (!VisitExpr(*funcExpr.arguments[i])) {
            this->isSupportCodegen_ = false;
            return;
        }
    }
    if (funcExpr.vectorFunction != nullptr && (funcExpr.funcName == "transform" || funcExpr.funcName == "filter" ||
            funcExpr.funcName == "zip_with" || funcExpr.funcName == "forall" || funcExpr.funcName == "exists" ||
            funcExpr.funcName == "transform_keys" || funcExpr.funcName == "transform_values")) {
        this->BlockCodegen(funcExpr, "higher-order function is vectorization-only");
        return;
    }
    auto signature = std::make_shared<FunctionSignature>(funcExpr.funcName, params, funcExpr.GetReturnTypeId());
    auto function = codegen::FunctionRegistry::LookupFunction(signature.get());
    if (function == nullptr) {
        this->BlockCodegen(funcExpr, "no codegen implementation");
        if (funcExpr.vectorFunction == nullptr && unSupportedReason.empty()) {
            unSupportedReason = "No native implementation for function: " + funcExpr.funcName;
        }
        return;
    }
}

void ExprVerifier::Visit(const SwitchExpr &switchExpr)
{
    if (switchExpr.vectorFunction == nullptr) {
        this->BlockVectorization(switchExpr, "no vectorFunction");
    }
    std::vector<std::pair<Expr *, Expr *>> whenClause = switchExpr.whenClause;
    auto size = whenClause.size();

    for (size_t i = 0; i < size; i++) {
        Expr *cond = whenClause[i].first;
        Expr *resExpr = whenClause[i].second;
        if (!VisitExpr(*cond)) {
            this->isSupportCodegen_ = false;
            return;
        }
        if (!VisitExpr(*resExpr)) {
            this->isSupportCodegen_ = false;
            return;
        }
    }

    Expr *elseExpr = switchExpr.falseExpr;
    if (!VisitExpr(*elseExpr)) {
        this->isSupportCodegen_ = false;
        return;
    }
}

void ExprVerifier::Visit(const ParamRefExpr &paramRefExpr) {
    this->BlockCodegen(paramRefExpr, "param reference");
}

void ExprVerifier::Visit(const LambdaExpr &lambdaExpr) {
    this->BlockCodegen(lambdaExpr, "lambda body");
    VisitExpr(*lambdaExpr.body_);
}
}
}
