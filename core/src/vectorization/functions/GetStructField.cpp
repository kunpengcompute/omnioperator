//
// Created by root on 11/6/25.
//

#include "GetStructField.h"

#include "vector/row_vector.h"
#include "vector/vector_copy.h"
#include "vector/vector_helper.h"

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;

void GetStructFieldFunction::ApplyBorrowed(std::stack<BaseVector *> &args, const DataTypePtr &, BaseVector *&result,
    op::ExecutionContext *) const
{
    OMNI_CHECK(args.size() >= 2, "get_struct_field expects a struct and an ordinal");
    BaseVector *ordinalArg = args.top();
    args.pop();
    BaseVector *structArg = args.top();
    args.pop();

    OMNI_CHECK(structArg->GetEncoding() == OMNI_ENCODING_STRUCT,
        "get_struct_field expects a row vector");
    OMNI_CHECK(ordinalArg->GetEncoding() == OMNI_ENCODING_CONST,
        "get_struct_field ordinal must be constant");
    auto *ordinalVector = dynamic_cast<ConstVector<int32_t> *>(ordinalArg);
    OMNI_CHECK(ordinalVector != nullptr, "get_struct_field ordinal must be int");

    auto *rowVector = dynamic_cast<RowVector *>(structArg);
    const int32_t ordinal = ordinalVector->GetConstValue();
    OMNI_CHECK(ordinal >= 0 && ordinal < rowVector->ChildSize(),
        "get_struct_field ordinal out of range");

    auto *child = rowVector->ChildAt(ordinal).get();
    auto outputType = VectorHelper::GetDataType(child);
    const auto rowCount = rowVector->GetSize();
    // The result can outlive the input array, including when evaluated inside a lambda.
    auto projected = std::unique_ptr<BaseVector>(VectorHelper::CreateComplexVector(outputType.get(), rowCount));
    if (!rowVector->HasNull() && child->GetEncoding() != OMNI_ENCODING_CONST &&
        copy::TryAppendRange(child, 0, rowCount, projected.get())) {
        result = projected.release();
        return;
    }
    for (int32_t row = 0; row < rowCount; ++row) {
        if (rowVector->IsNull(row) || child->IsNull(row)) {
            VectorHelper::SetNull(projected.get(), row);
        } else {
            VectorHelper::CopyValue(child, row, projected.get(), row);
        }
    }
    result = projected.release();
}
}
