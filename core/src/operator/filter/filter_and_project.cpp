/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2021. All rights reserved.
 * Description: FilterAndProject operator source file
 */
#include "filter_and_project.h"
#include <algorithm>
#include <iostream>
#include "expression/jsonparser/jsonparser.h"
#include "expression/expr_visitor.h"
#include "operator/config/operator_config.h"
#include "util/config/QueryConfig.h"
#include "util/config_util.h"
#include "vector/vector_helper.h"

namespace omniruntime {
namespace op {
using namespace omniruntime::vec;
using namespace omniruntime::expressions;
using namespace omniruntime::mem;
using namespace std;

namespace {
bool IsStringViewComparisonCandidate(const BinaryExpr *binaryExpr)
{
    if (binaryExpr->op != expressions::Operator::EQ &&
        binaryExpr->op != expressions::Operator::NEQ) {
        return false;
    }
    return binaryExpr->left->GetReturnTypeId() == OMNI_STRING_VIEW ||
        binaryExpr->right->GetReturnTypeId() == OMNI_STRING_VIEW;
}

void CollectStringViewComparisonFields(const Expr *expr, const DataTypes &sourceTypes,
    std::vector<int32_t> &fieldIndexes, bool &foundComparison)
{
    if (expr == nullptr) {
        return;
    }
    switch (expr->GetType()) {
        case ExprType::BINARY_E: {
            const auto *binaryExpr = static_cast<const BinaryExpr *>(expr);
            if (IsStringViewComparisonCandidate(binaryExpr)) {
                const Expr *fieldSide = nullptr;
                const Expr *literalSide = nullptr;
                if (binaryExpr->left->GetType() == ExprType::FIELD_E &&
                    binaryExpr->right->GetType() == ExprType::LITERAL_E) {
                    fieldSide = binaryExpr->left;
                    literalSide = binaryExpr->right;
                } else if (binaryExpr->right->GetType() == ExprType::FIELD_E &&
                    binaryExpr->left->GetType() == ExprType::LITERAL_E) {
                    fieldSide = binaryExpr->right;
                    literalSide = binaryExpr->left;
                } else {
                    OMNI_THROW("STRING_VIEW_RUNTIME_VALIDATION",
                        "StringView EQ/NEQ must compare a field with a literal");
                }

                const auto *fieldExpr = static_cast<const FieldExpr *>(fieldSide);
                if (fieldSide->GetReturnTypeId() != OMNI_STRING_VIEW) {
                    OMNI_THROW("STRING_VIEW_RUNTIME_VALIDATION",
                        "StringView field type mismatch: expected {}, actual {}",
                        static_cast<int32_t>(OMNI_STRING_VIEW),
                        static_cast<int32_t>(fieldSide->GetReturnTypeId()));
                }
                if (literalSide->GetReturnTypeId() != OMNI_STRING_VIEW) {
                    OMNI_THROW("STRING_VIEW_RUNTIME_VALIDATION",
                        "StringView literal type mismatch: expected {}, actual {}",
                        static_cast<int32_t>(OMNI_STRING_VIEW),
                        static_cast<int32_t>(literalSide->GetReturnTypeId()));
                }
                if (fieldExpr->colVal < 0 || fieldExpr->colVal >= sourceTypes.GetSize()) {
                    OMNI_THROW("STRING_VIEW_RUNTIME_VALIDATION",
                        "StringView field index {} is outside source type range {}",
                        fieldExpr->colVal, sourceTypes.GetSize());
                }
                if (sourceTypes.GetIds()[fieldExpr->colVal] != OMNI_STRING_VIEW) {
                    OMNI_THROW("STRING_VIEW_RUNTIME_VALIDATION",
                        "StringView source type mismatch at field {}: expected {}, actual {}",
                        fieldExpr->colVal, static_cast<int32_t>(OMNI_STRING_VIEW),
                        static_cast<int32_t>(sourceTypes.GetIds()[fieldExpr->colVal]));
                }
                fieldIndexes.push_back(fieldExpr->colVal);
                foundComparison = true;
            }
            CollectStringViewComparisonFields(binaryExpr->left, sourceTypes, fieldIndexes, foundComparison);
            CollectStringViewComparisonFields(binaryExpr->right, sourceTypes, fieldIndexes, foundComparison);
            return;
        }
        case ExprType::UNARY_E:
            CollectStringViewComparisonFields(
                static_cast<const UnaryExpr *>(expr)->exp, sourceTypes, fieldIndexes, foundComparison);
            return;
        case ExprType::IS_NULL_E:
            CollectStringViewComparisonFields(
                static_cast<const IsNullExpr *>(expr)->value, sourceTypes, fieldIndexes, foundComparison);
            return;
        default:
            return;
    }
}

// Plain "does this expression tree reference OMNI_STRING_VIEW anywhere" scanner, used to
// decide whether a SimpleFilter must route through a vectorized (ExprEval-based) evaluator
// instead of its own (not StringView-safe) compiled codegen function. Recursion mirrors
// ExprInfoExtractor (core/src/codegen/expr_info_extractor.cpp) exactly, so every child-pointer
// shape for every Expr subtype stays in sync with that reference implementation.
class StringViewExprScanner : public ExprVisitor {
public:
    bool Found() const { return found; }

    void Visit(const LiteralExpr &e) override { CheckType(e); }
    void Visit(const FieldExpr &e) override { CheckType(e); }
    void Visit(const UnaryExpr &e) override
    {
        CheckType(e);
        e.exp->Accept(*this);
    }
    void Visit(const BinaryExpr &e) override
    {
        CheckType(e);
        e.left->Accept(*this);
        e.right->Accept(*this);
    }
    void Visit(const InExpr &e) override
    {
        CheckType(e);
        for (auto arg : e.arguments) {
            arg->Accept(*this);
        }
    }
    void Visit(const BetweenExpr &e) override
    {
        CheckType(e);
        e.value->Accept(*this);
        e.lowerBound->Accept(*this);
        e.upperBound->Accept(*this);
    }
    void Visit(const IfExpr &e) override
    {
        CheckType(e);
        e.condition->Accept(*this);
        e.trueExpr->Accept(*this);
        e.falseExpr->Accept(*this);
    }
    void Visit(const CoalesceExpr &e) override
    {
        CheckType(e);
        e.value1->Accept(*this);
        e.value2->Accept(*this);
    }
    void Visit(const IsNullExpr &e) override
    {
        CheckType(e);
        e.value->Accept(*this);
    }
    void Visit(const FuncExpr &e) override
    {
        CheckType(e);
        for (auto arg : e.arguments) {
            arg->Accept(*this);
        }
    }
    void Visit(const SwitchExpr &e) override
    {
        CheckType(e);
        e.falseExpr->Accept(*this);
        for (auto &when : e.whenClause) {
            when.first->Accept(*this);
            when.second->Accept(*this);
        }
    }
    void Visit(const ParamRefExpr &e) override { CheckType(e); }
    void Visit(const LambdaExpr &e) override { CheckType(e); }

private:
    void CheckType(const Expr &e)
    {
        if (e.GetReturnTypeId() == OMNI_STRING_VIEW) {
            found = true;
        }
    }
    bool found = false;
};

// Keep residual-filter column discovery separate from SimpleFilterCodeGen.  The latter must
// never even visit a type-26 expression: constructing it walks the scalar LLVM visitor and
// emits a StringView/non-StringView warning before the caller can select ExprEval.
class FilterFieldIndexCollector : public ExprVisitor {
public:
    const std::set<int32_t> &Indexes() const { return indexes; }

    void Visit(const LiteralExpr &) override {}
    void Visit(const FieldExpr &e) override { indexes.insert(e.colVal); }
    void Visit(const UnaryExpr &e) override { e.exp->Accept(*this); }
    void Visit(const BinaryExpr &e) override
    {
        e.left->Accept(*this);
        e.right->Accept(*this);
    }
    void Visit(const InExpr &e) override
    {
        for (auto *arg : e.arguments) {
            arg->Accept(*this);
        }
    }
    void Visit(const BetweenExpr &e) override
    {
        e.value->Accept(*this);
        e.lowerBound->Accept(*this);
        e.upperBound->Accept(*this);
    }
    void Visit(const IfExpr &e) override
    {
        e.condition->Accept(*this);
        e.trueExpr->Accept(*this);
        e.falseExpr->Accept(*this);
    }
    void Visit(const CoalesceExpr &e) override
    {
        e.value1->Accept(*this);
        e.value2->Accept(*this);
    }
    void Visit(const IsNullExpr &e) override { e.value->Accept(*this); }
    void Visit(const FuncExpr &e) override
    {
        for (auto *arg : e.arguments) {
            arg->Accept(*this);
        }
    }
    void Visit(const SwitchExpr &e) override
    {
        e.falseExpr->Accept(*this);
        for (const auto &when : e.whenClause) {
            when.first->Accept(*this);
            when.second->Accept(*this);
        }
    }
    void Visit(const ParamRefExpr &) override {}
    void Visit(const LambdaExpr &) override {}

private:
    std::set<int32_t> indexes;
};

std::set<int32_t> CollectFilterFieldIndexes(const Expr &expr)
{
    FilterFieldIndexCollector collector;
    expr.Accept(collector);
    return collector.Indexes();
}

bool ExprReferencesStringView(const Expr *expr)
{
    if (expr == nullptr) {
        return false;
    }
    StringViewExprScanner scanner;
    expr->Accept(scanner);
    return scanner.Found();
}
} // namespace

bool ExpressionReferencesStringView(const Expr *expr)
{
    return ExprReferencesStringView(expr);
}

StringViewFilterValidationInfo ValidateStringViewFilterForRuntime(
    const Expr *filterExpr, const DataTypes &sourceTypes)
{
    if (filterExpr == nullptr) {
        OMNI_THROW("STRING_VIEW_RUNTIME_VALIDATION", "Filter expression is null");
    }
    if (!filterExpr->supportVectorized()) {
        OMNI_THROW("STRING_VIEW_RUNTIME_VALIDATION",
            "StringView filter expression does not support ExprEval vectorization");
    }
    StringViewFilterValidationInfo info;
    bool foundComparison = false;
    CollectStringViewComparisonFields(filterExpr, sourceTypes, info.fieldIndexes, foundComparison);
    if (!foundComparison) {
        OMNI_THROW("STRING_VIEW_RUNTIME_VALIDATION",
            "No OMNI_STRING_VIEW EQ/NEQ field-literal predicate found");
    }
    std::sort(info.fieldIndexes.begin(), info.fieldIndexes.end());
    info.fieldIndexes.erase(
        std::unique(info.fieldIndexes.begin(), info.fieldIndexes.end()), info.fieldIndexes.end());
    return info;
}

void ValidateStringViewInputBatch(VectorBatch *vecBatch, const std::vector<int32_t> &fieldIndexes)
{
    if (vecBatch == nullptr) {
        OMNI_THROW("STRING_VIEW_RUNTIME_VALIDATION", "Filter input batch is null");
    }
    for (const auto fieldIndex : fieldIndexes) {
        if (fieldIndex < 0 || fieldIndex >= vecBatch->GetVectorCount()) {
            OMNI_THROW("STRING_VIEW_RUNTIME_VALIDATION",
                "StringView input field index {} is outside vector range {}",
                fieldIndex, vecBatch->GetVectorCount());
        }
        const auto *vector = vecBatch->Get(fieldIndex);
        if (vector == nullptr || vector->GetTypeId() != OMNI_STRING_VIEW) {
            OMNI_THROW("STRING_VIEW_RUNTIME_VALIDATION",
                "StringView filter input mismatch at field {}: expected {}, actual {}",
                fieldIndex, static_cast<int32_t>(OMNI_STRING_VIEW),
                vector == nullptr ? -1 : static_cast<int32_t>(vector->GetTypeId()));
        }
    }
}

SimpleFilter::SimpleFilter(const Expr &expression)
    : codegen(nullptr), expression(&expression), func(nullptr), initialized(false)
{
    resultLength = new int(0);
    isResultNull = new bool(false);
}

SimpleFilter::~SimpleFilter()
{
    delete this->isResultNull;
    delete this->resultLength;
    this->codegen.reset();
}

SimpleFilter::SimpleFilter(const SimpleFilter &simpleFilter)
{
    this->codegen = simpleFilter.codegen;
    this->expression = simpleFilter.expression;
    this->func = simpleFilter.func;
    this->initialized = simpleFilter.initialized;
    this->resultLength = new int(0);
    this->isResultNull = new bool(false);
    this->isColumnFilter = simpleFilter.isColumnFilter;
    this->usesVectorizedStringViewFilter = simpleFilter.usesVectorizedStringViewFilter;
    this->vectorIndexes = simpleFilter.vectorIndexes;
}

bool SimpleFilter::Initialize(OverflowConfig *overflowConfig)
{
    if (this->expression == nullptr) {
        LogWarn("Unable to parse expression for simple filter");
        return false;
    }

    if (this->expression->GetReturnTypeId() != OMNI_BOOLEAN) {
        LogWarn("Filter expression can only return boolean, current type: %d", this->expression->GetReturnTypeId());
        return false;
    }

    // SimpleFilterCodeGen's compiled function has no OMNI_STRING_VIEW handling (row-codegen never
    // supports StringView, by established project convention). Compute this once, independent of
    // codegen success/failure below, so callers can route StringView-touching filters through a
    // vectorized evaluator instead of Evaluate() without re-deriving this from the expression tree.
    //
    // ExprEval does not implement every node type SimpleFilterCodeGen does (e.g. BetweenExpr,
    // SwitchExpr have empty ExprEval::Visit overrides that push nothing, leaving GetResult() to
    // pop an empty stack). Expr::supportVectorized() is the codebase's existing predicate for
    // "ExprEval can evaluate this" (already used by AggFilterRequiredVectors' projection path) and
    // is false exactly for those unimplemented nodes. A StringView filter that isn't vectorizable
    // has no safe evaluator at all -- codegen is StringView-unsafe and ExprEval can't run it either
    // -- so fail Initialize() here instead of silently falling through to one of the two broken
    // paths.
    bool referencesStringView = ExprReferencesStringView(this->expression);
    if (referencesStringView && !this->expression->supportVectorized()) {
        LogWarn("StringView filter expression uses an operator ExprEval cannot evaluate "
                "(e.g. BETWEEN/CASE WHEN); no safe evaluator is available for it");
        return false;
    }
    this->usesVectorizedStringViewFilter = referencesStringView;

    // Consumers need the referenced slots to build their row/batch views.  Collecting them
    // here avoids constructing SimpleFilterCodeGen for a StringView expression solely for its
    // vectorIndexes side effect.
    this->vectorIndexes = CollectFilterFieldIndexes(*this->expression);
    if (this->usesVectorizedStringViewFilter) {
        this->initialized = true;
        return true;
    }

    this->codegen = std::make_unique<SimpleFilterCodeGen>("simple_row_expr_eval", *this->expression, overflowConfig);
    if (this->codegen == nullptr) {
        LogWarn("Unable to generate function for simple filter");
        return false;
    }

    int64_t fAddr = this->codegen->GetFunction();
    if (fAddr == 0) {
        LogWarn("Unable to generate function for simple filter");
        return false;
    }

    void *refFunc = &fAddr;
    this->func = *static_cast<SimpleRowExprEvalFunc *>(refFunc);
    isColumnFilter = this->expression->GetType() == ExprType::FIELD_E && GetVectorIndexes().size() == 1;
    this->initialized = true;
    return true;
}

set<int32_t> &SimpleFilter::GetVectorIndexes() { return this->vectorIndexes; }

bool SimpleFilter::Evaluate(int64_t *values, bool *isNulls, int32_t *lengths, int64_t executionContext)
{
    if (this->usesVectorizedStringViewFilter && this->func == nullptr) {
        OMNI_THROW("EXPRESSION_NOT_SUPPORT",
            "SimpleFilter::Evaluate called on a StringView filter routed to vectorized evaluation");
    }
    auto result = this->func(values, isNulls, lengths, this->isResultNull, this->resultLength, executionContext);
    return !*this->isResultNull && result;
}

Operator *FilterAndProjectOperatorFactory::CreateOperator(omniruntime::mem::OmniTaskMemoryPool *pool)
{
    return new FilterAndProjectOperator(pool, this->exprEvaluator, this->stringViewValidationFields);
}

OperatorFactory *CreateFilterOperatorFactory(
    const std::shared_ptr<const FilterNode> filterNode, const config::QueryConfig &queryConfig)
{
    auto filterExpr = filterNode->GetFilterExpr();
    std::vector<Expr *> projections;
    const auto &sourceTypes = *(filterNode->Sources()[0]->OutputType());
    int32_t idx = 0;
    if (filterNode->ProjectList().empty()) {
        for (const auto &item : sourceTypes.Get()) {
            projections.push_back(new FieldExpr(idx++, item));
        }
    } else {
        projections = filterNode->ProjectList();
    }
    auto exprEvaluator = std::make_shared<ExpressionEvaluator>(filterExpr, projections, sourceTypes, queryConfig);
    std::vector<int32_t> stringViewValidationFields;
    if (queryConfig.StringViewRuntimeValidationEnabled()) {
        stringViewValidationFields = ValidateStringViewFilterForRuntime(filterExpr, sourceTypes).fieldIndexes;
    }
    return new FilterAndProjectOperatorFactory(move(exprEvaluator), move(stringViewValidationFields));
}

int32_t FilterAndProjectOperator::AddInput(VectorBatch *vecBatch)
{
    if (!stringViewValidationFields.empty()) {
        ValidateStringViewInputBatch(vecBatch, stringViewValidationFields);
        if (!stringViewValidationLogged) {
            std::cout << "SV_E2E_FILTER fieldType=OMNI_STRING_VIEW "
                      << "literalType=OMNI_STRING_VIEW inputType=OMNI_STRING_VIEW "
                      << "vectorized=true useCodegen=false" << std::endl;
            stringViewValidationLogged = true;
        }
    }
    if (vecBatch->GetRowCount() > 0) {
        projectedVecs = this->exprEvaluator->Evaluate(vecBatch, executionContext.get(), &selectedRowsBuffer);
    }
    UpdateAddInputInfo(vecBatch->GetRowCount());
    VectorHelper::FreeVecBatch(vecBatch);
    ResetInputVecBatch();
    return 0;
}

int32_t FilterAndProjectOperator::GetOutput(VectorBatch **outputVecBatch)
{
    if (this->projectedVecs == nullptr) {
        if (noMoreInput_) {
            SetStatus(OMNI_STATUS_FINISHED);
        }
        return 0;
    }
    int rowCount = this->projectedVecs->GetRowCount();
    *outputVecBatch = this->projectedVecs;
    this->projectedVecs = nullptr;
    UpdateGetOutputInfo(rowCount);
    return rowCount;
}

OmniStatus FilterAndProjectOperator::Close()
{
    if (projectedVecs != nullptr) {
        VectorHelper::FreeVecBatch(projectedVecs);
        projectedVecs = nullptr;
    }
    UpdateCloseInfo();
    return OMNI_STATUS_NORMAL;
}

/**
 * Process one row for fusion operator
 * @param valueAddrs contains value address of each column.
 * @param inputLens contains null or length of each column. inputLens[i] == -1 means i-th value is null; inputLens[i] >=
 * 0 represents the i-th values's length.
 * @param outValueAddrs contains output value address of each projection.
 * @param outLens contains null or length of each projection.
 * @return true(filter pass) or false(filter fail).
 */
bool FilterAndProjectOperator::ProcessRow(
    int64_t valueAddrs[], const int32_t inputLens[], int64_t outValueAddrs[], int32_t outLens[])
{
    auto vecCount = exprEvaluator->GetInputDataTypes().GetSize();
    auto dictsAddrs = new int64_t[vecCount];
    auto offsetsAddrs = new int64_t[vecCount];
    auto nullsAddrs = new int64_t[vecCount];
    for (int i = 0; i < vecCount; ++i) {
        dictsAddrs[i] = 0; // Spark's TableScan will not produce dictionary.
        auto null = new uint8_t[NullsBuffer::CalculateNbytes(1)];
        nullsAddrs[i] = reinterpret_cast<int64_t>(null);
        auto offset = new int32_t[2]; // offset[1] - offset[0] = length
        offsetsAddrs[i] = reinterpret_cast<int64_t>(offset);
    }

    // Construct nullsAddrs and offsetsAddrs from inputLens
    for (int i = 0; i < vecCount; ++i) {
        if (inputLens[i] == -1) {
            BitUtil::SetBit(reinterpret_cast<uint8_t *>(nullsAddrs[i]), 0, true);
            reinterpret_cast<int32_t *>(offsetsAddrs[i])[0] = 0;
            reinterpret_cast<int32_t *>(offsetsAddrs[i])[1] = 0;
        } else {
            BitUtil::SetBit(reinterpret_cast<uint8_t *>(nullsAddrs[i]), 0, false);
            reinterpret_cast<int32_t *>(offsetsAddrs[i])[0] = 0;
            reinterpret_cast<int32_t *>(offsetsAddrs[i])[1] = inputLens[i];
        }
    }

    const int rowCount = 1;
    int32_t selectedRows[rowCount];
    int32_t numSelectedRows = exprEvaluator->GetFilterFunc()(valueAddrs, rowCount, selectedRows, nullsAddrs,
        offsetsAddrs, reinterpret_cast<int64_t>(executionContext.get()), dictsAddrs);

    if (executionContext->HasError()) {
        executionContext->GetArena()->Reset();
        for (int i = 0; i < vecCount; ++i) {
            delete[] reinterpret_cast<uint8_t *>(nullsAddrs[i]);
            delete[] reinterpret_cast<int32_t *>(offsetsAddrs[i]);
        }
        delete[] dictsAddrs;
        delete[] nullsAddrs;
        delete[] offsetsAddrs;
        string errorMessage = executionContext->GetError();
        throw OmniException("OPERATOR_RUNTIME_ERROR", errorMessage);
    }

    if (numSelectedRows <= 0) {
        executionContext->GetArena()->Reset();
        for (int i = 0; i < vecCount; ++i) {
            delete[] reinterpret_cast<uint8_t *>(nullsAddrs[i]);
            delete[] reinterpret_cast<int32_t *>(offsetsAddrs[i]);
        }
        delete[] dictsAddrs;
        delete[] nullsAddrs;
        delete[] offsetsAddrs;
        return false;
    }

    for (int32_t i = 0; i < exprEvaluator->GetProjectVecCount(); i++) {
        auto &projections = exprEvaluator->GetProjections();
        if (projections[i]->IsColumnProjection()) {
            outValueAddrs[i] = valueAddrs[projections[i]->GetColumnProjectionIndex()];
            outLens[i] = inputLens[projections[i]->GetColumnProjectionIndex()];
        } else {
            executionContext->GetArena()->Reset();
            for (int j = 0; j < vecCount; ++j) {
                delete[] reinterpret_cast<uint8_t *>(nullsAddrs[j]);
                delete[] reinterpret_cast<int32_t *>(offsetsAddrs[j]);
            }
            delete[] dictsAddrs;
            delete[] nullsAddrs;
            delete[] offsetsAddrs;
            string errorMessage = "Fusion filter only supports raw column projection!";
            throw OmniException("OPERATOR_RUNTIME_ERROR", errorMessage);
        }
    }

    executionContext->GetArena()->Reset();
    for (int i = 0; i < vecCount; ++i) {
        delete[] reinterpret_cast<uint8_t *>(nullsAddrs[i]);
        delete[] reinterpret_cast<int32_t *>(offsetsAddrs[i]);
    }
    delete[] dictsAddrs;
    delete[] nullsAddrs;
    delete[] offsetsAddrs;
    return true;
}
} // namespace op
} // namespace omniruntime
