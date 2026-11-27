/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark array_sort with an optional two-element comparator.
 */

#include "ArraySortFunction.h"

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <vector>

#include "util/type_util.h"
#include "vector/array_vector.h"
#include "vector/vector_helper.h"
#include "vectorization/ExprEval.h"
#include "vectorization/functions/Comparisons.h"

namespace omniruntime::vectorization {
using namespace omniruntime::expressions;
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::vec;

namespace {

bool HasCompatibleElementStorage(DataTypeId declared, DataTypeId actual)
{
    if (declared == actual) {
        return true;
    }
    // Parquet leaf vectors use Vector<T>'s default tag for epoch days, unscaled
    // decimals, and epoch microseconds. Only these identical representations
    // can be read as the declared type without converting the values.
    switch (declared) {
        case OMNI_DATE32: return actual == TYPE_ID<NativeType<OMNI_DATE32>::type>;
        case OMNI_DECIMAL64: return actual == TYPE_ID<NativeType<OMNI_DECIMAL64>::type>;
        case OMNI_TIMESTAMP: return actual == TYPE_ID<NativeType<OMNI_TIMESTAMP>::type>;
        // array() can store BINARY elements in a VARCHAR vector.
        case OMNI_VARBINARY: return actual == OMNI_VARCHAR;
        default: return false;
    }
}

void CopyElement(BaseVector &src, int32_t index, BaseVector &dst, int32_t position)
{
    if (src.IsNull(index)) {
        VectorHelper::SetNull(&dst, position);
    } else {
        VectorHelper::CopyValue(&src, index, &dst, position);
    }
}

template <DataTypeId Id>
bool DefaultLess(BaseVector &elements, int32_t left, int32_t right)
{
    if (elements.IsNull(left)) {
        return false;
    }
    if (elements.IsNull(right)) {
        return true;
    }
    using T = typename NativeType<Id>::type;
    return Less<T>{}(VectorHelper::GetFlatValue<Id>(&elements, left),
        VectorHelper::GetFlatValue<Id>(&elements, right));
}

using ElementLess = bool (*)(BaseVector &, int32_t, int32_t);

ElementLess GetDefaultComparator(DataTypeId type)
{
    switch (type) {
        case OMNI_BOOLEAN: return DefaultLess<OMNI_BOOLEAN>;
        case OMNI_BYTE: return DefaultLess<OMNI_BYTE>;
        case OMNI_SHORT: return DefaultLess<OMNI_SHORT>;
        case OMNI_INT: return DefaultLess<OMNI_INT>;
        case OMNI_LONG: return DefaultLess<OMNI_LONG>;
        case OMNI_FLOAT: return DefaultLess<OMNI_FLOAT>;
        case OMNI_DOUBLE: return DefaultLess<OMNI_DOUBLE>;
        case OMNI_DECIMAL64: return DefaultLess<OMNI_DECIMAL64>;
        case OMNI_DECIMAL128: return DefaultLess<OMNI_DECIMAL128>;
        case OMNI_VARCHAR: return DefaultLess<OMNI_VARCHAR>;
        case OMNI_VARBINARY: return DefaultLess<OMNI_VARBINARY>;
        case OMNI_DATE32: return DefaultLess<OMNI_DATE32>;
        case OMNI_TIMESTAMP: return DefaultLess<OMNI_TIMESTAMP>;
        default: OMNI_THROW("ARRAY_SORT_ERROR", "Unsupported array_sort element type: {}", static_cast<int>(type));
    }
}

// Each call binds the two lambda variables to separate element positions. Use flat
// one-row arguments so comparison kernels see the same inputs for all encodings.
class ComparatorEval final : public ExprEval {
public:
    ComparatorEval(ExecutionContext &context, const LambdaExpr &lambda, BaseVector &elements)
        : ExprEval(&context, 1), lambda_(lambda), elements_(elements)
    {}

    bool LessThan(int32_t left, int32_t right)
    {
        indices_ = {left, right};
        lambda_.GetBody()->Accept(*this);
        std::unique_ptr<BaseVector> value(GetResult());
        OMNI_CHECK(value && value->GetTypeId() == OMNI_INT, "ARRAY_SORT_ERROR",
            "array_sort comparator must return INT");
        if (value->IsNull(0)) {
            OMNI_THROW("COMPARATOR_RETURNS_NULL", "array_sort comparator returned NULL");
        }
        return VectorHelper::GetValueFromVector<int32_t>(value.get(), 0) < 0;
    }

    void Visit(const ParamRefExpr &expr) override
    {
        auto index = indices_.at(lambda_.paramNameToIdxMap_.at(expr.paramName_));
        std::unique_ptr<BaseVector> arg(VectorHelper::CreateComplexVector(expr.GetReturnType().get(), 1));
        CopyElement(elements_, index, *arg, 0);
        PushResult(arg.release());
    }

    void Visit(const LiteralExpr &expr) override
    {
        if (!expr.isNull) {
            ExprEval::Visit(expr);
            return;
        }
        std::unique_ptr<BaseVector> value(VectorHelper::CreateComplexVector(expr.GetReturnType().get(), 1));
        VectorHelper::SetNull(value.get(), 0);
        PushResult(value.release());
    }

    void Visit(const IfExpr &expr) override
    {
        expr.condition->Accept(*this);
        std::unique_ptr<BaseVector> condition(GetResult());
        const bool selected = !condition->IsNull(0) &&
            VectorHelper::GetValueFromVector<bool>(condition.get(), 0);
        (selected ? expr.trueExpr : expr.falseExpr)->Accept(*this);
    }

private:
    const LambdaExpr &lambda_;
    BaseVector &elements_;
    std::array<int32_t, 2> indices_{};
};

// User comparators are not guaranteed to obey a strict weak ordering. Merge
// with explicit bounds to stay safe even then; take the left side on ties.
void SortWithComparator(std::vector<int32_t> &indices, std::vector<int32_t> &scratch,
    size_t begin, size_t end, ComparatorEval &eval)
{
    if (end - begin < 2) {
        return;
    }
    const auto mid = begin + (end - begin) / 2;
    SortWithComparator(indices, scratch, begin, mid, eval);
    SortWithComparator(indices, scratch, mid, end, eval);
    auto left = begin;
    auto right = mid;
    for (auto out = begin; out < end; ++out) {
        if (right < end && (left == mid || eval.LessThan(indices[right], indices[left]))) {
            scratch[out] = indices[right++];
        } else {
            scratch[out] = indices[left++];
        }
    }
    std::copy(scratch.begin() + begin, scratch.begin() + end, indices.begin() + begin);
}

} // namespace

void ArraySortFunction::Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType,
    BaseVector *&result, ExecutionContext *context) const
{
    std::unique_ptr<BaseVector> input(args.top());
    args.pop();
    auto *array = dynamic_cast<ArrayVector *>(input.get());
    OMNI_CHECK(array != nullptr, "ARRAY_SORT_ERROR", "array_sort requires an array input");

    const auto *lambda = hasComparator_ ? context->GetCurrentLambda() : nullptr;
    OMNI_CHECK(!hasComparator_ || (lambda && lambda->GetParamNum() == 2 && lambda->GetBody()),
        "ARRAY_SORT_ERROR", "array_sort requires a two-parameter comparator");
    const auto elementDataType = std::static_pointer_cast<ArrayType>(outputType)->ElementType();
    const auto elementType = elementDataType->GetId();
    const auto defaultLess = GetDefaultComparator(elementType);
    auto elements = array->GetElementVector();
    const auto rows = array->GetSize();

    int64_t totalElements = 0;
    for (int32_t row = 0; row < rows; ++row) {
        if (!array->IsNull(row)) {
            totalElements += array->GetSize(row);
        }
    }
    OMNI_CHECK(totalElements <= std::numeric_limits<int32_t>::max(), "ARRAY_SORT_ERROR",
        "Too many array_sort elements in one batch");
    if (totalElements != 0) {
        OMNI_CHECK(elements != nullptr, "array_sort input has no element vector");
        const auto physicalType = elements->GetTypeId();
        OMNI_CHECK(HasCompatibleElementStorage(elementType, physicalType),
            "array_sort expected element type {}, got vector type {}",
            TypeUtil::TypeToString(elementType), TypeUtil::TypeToString(physicalType));
    }
    auto output = std::make_unique<ArrayVector>(rows,
        VectorHelper::CreateComplexVectorShared(elementDataType.get(), static_cast<int32_t>(totalElements)));
    auto dst = output->GetElementVector();
    std::optional<ExecutionContext> comparatorContext;
    std::optional<ComparatorEval> comparator;
    std::vector<int32_t> indices;
    std::vector<int32_t> scratch;
    int32_t offset = 0;
    for (int32_t row = 0; row < rows; ++row) {
        output->SetOffset(row, offset);
        if (array->IsNull(row)) {
            output->SetNull(row);
            continue;
        }
        const auto size = array->GetSize(row);
        indices.resize(size);
        std::iota(indices.begin(), indices.end(), static_cast<int32_t>(array->GetOffset(row)));
        if (size > 1 && lambda) {
            if (!comparator) {
                comparatorContext.emplace();
                comparatorContext->SetResultRowSize(1);
                comparator.emplace(*comparatorContext, *lambda, *elements);
            }
            scratch.resize(size);
            SortWithComparator(indices, scratch, 0, indices.size(), *comparator);
        } else if (size > 1) {
            std::stable_sort(indices.begin(), indices.end(), [&](int32_t left, int32_t right) {
                return defaultLess(*elements, left, right);
            });
        }
        for (auto index : indices) {
            CopyElement(*elements, index, *dst, offset++);
        }
    }
    output->SetOffset(rows, offset);
    result = output.release();
}

} // namespace omniruntime::vectorization
