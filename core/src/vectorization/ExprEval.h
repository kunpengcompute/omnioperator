/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: visitor class for expressions
 */

#pragma once
#include <memory>
#include <optional>
#include "expression/expr_visitor.h"
#include "memory/allocator.h"

namespace omniruntime::vec {
class RowVector;
}

namespace omniruntime::vectorization {
class VectorFunction;
class ReadOnlyVectorFunction;
// Returns an owned projection of a nested field. Parent Struct nulls are applied
// without changing the input's shared child vectors.
vec::BaseVector *ProjectStructField(const expressions::FieldExpr &field,
    const std::vector<vec::BaseVector *> &inputs, const int32_t *selectedRows, int32_t rowCount);

class ExprEval : public ExprVisitor {
public:
    ExprEval(vec::VectorBatch *vectorBatch, op::ExecutionContext *context);
    ExprEval(op::ExecutionContext *context);
    ExprEval(op::ExecutionContext *context, bool borrowLambdaInputs);

    ~ExprEval() override {}

    void Visit(const expressions::LiteralExpr &e) override;

    void Visit(const expressions::FieldExpr &e) override;

    void Visit(const expressions::UnaryExpr &e) override;

    void Visit(const expressions::BinaryExpr &e) override;

    void Visit(const expressions::InExpr &e) override;

    void Visit(const expressions::InSubqueryExpr &e) override;

    void Visit(const expressions::BetweenExpr &e) override;

    void Visit(const expressions::IfExpr &e) override;

    void Visit(const expressions::CoalesceExpr &e) override;

    void Visit(const expressions::IsNullExpr &e) override;

    void Visit(const expressions::SimilarExpr &e) override;

    void Visit(const expressions::FuncExpr &e) override;

    void Visit(const expressions::SwitchExpr &e) override;

    void Visit(const expressions::ParamRefExpr &e) override;

    void Visit(const expressions::LambdaExpr &e) override;

    void VisitExpr(const expressions::Expr &e);

    vec::BaseVector *GetResult();

    int32_t GetRowCount() const;

    std::vector<vec::BaseVector *> lambdaParams_;
    std::vector<vec::BaseVector *> capturedParams_;
    // Per captured root: distinct pruned subfield paths and the parallel captured vectors.
    // An empty path list means the root was captured as a full column (bare references or
    // multi-path fallback), so evaluation walks it through ProjectStructField.
    std::vector<std::vector<std::vector<int32_t>>> capturedRootPaths_;
    std::vector<std::vector<vec::BaseVector *>> capturedRootVectors_;
    std::unordered_map<std::string, int32_t> paramNameToIdxMap;

private:
    class FunctionInputs {
    public:
        FunctionInputs(ExprEval &evaluator, const VectorFunction *function);
        void Add(const expressions::Expr &expression);
        void Apply(const VectorFunction &function, const type::DataTypePtr &type, vec::BaseVector *&result);

    private:
        ExprEval &evaluator_;
        const ReadOnlyVectorFunction *function_;
        std::vector<std::unique_ptr<vec::BaseVector>> temporaries_;
        // Evaluated arguments handed to a legacy Apply. They stay owned by this
        // scope unless the function reports that it releases its inputs.
        std::vector<vec::BaseVector *> evaluated_;
    };

    struct BorrowedField {
        const vec::BaseVector *source;
        std::vector<vec::RowVector *> nullableParents;
        type::DataTypePtr type;
        std::unique_ptr<vec::BaseVector> value;
    };
    vec::BaseVector *BorrowField(const expressions::FieldExpr &field);
    vec::BaseVector *BorrowProjection(vec::BaseVector *source,
        const std::vector<vec::RowVector *> &nullableParents, const type::DataTypePtr &type);
    vec::BaseVector *FindLambdaCapture(const expressions::FieldExpr &field) const;
    vec::BaseVector *LambdaParameter(const expressions::ParamRefExpr &param) const;
    // Selection-specific copies live only for this evaluator. Function outputs
    // never borrow these objects; the source input batch must remain unchanged.
    std::vector<BorrowedField> borrowedFields_;
    std::optional<std::vector<int32_t>> selectedInputRows_;

    std::unique_ptr<vec::BaseVector> EvaluateSelected(const expressions::Expr &expr,
        const std::vector<int32_t> &rows);
    const std::vector<int32_t> &SelectedInputRows();
    void VisitLogicalBinary(const expressions::BinaryExpr &e);
    void VisitArrayAggregate(const expressions::FuncExpr &e);
    bool TryProjectArrayStructField(const expressions::FuncExpr &e);
    bool TryCountArrayFilter(const expressions::FuncExpr &e);
    bool TrySelectFirstArrayFilter(const expressions::FuncExpr &e, int32_t fieldOrdinal = -1);
    std::vector<type::DataTypeId> typeIds;
    op::ExecutionContext *context;
    std::vector<vec::BaseVector *> vecBatch_;
    std::stack<vec::BaseVector *> inputValues_;
    int32_t rowSize;
    // Row count of the input batch. Differs from rowSize when a filter is active, because
    // then the expression tree runs over the compacted (selected) rows only.
    int32_t inputRowSize = 0;
    bool borrowLambdaInputs_ = false;
    mem::Allocator *allocator = mem::Allocator::GetAllocator();
};
}
