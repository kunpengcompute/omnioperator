//
// Created by root on 11/6/25.
//

#include "GetStructField.h"

#include "vector/row_vector.h"
#include "vector/vector_helper.h"

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;

void GetStructFieldFunction::Apply(std::stack<BaseVector *> &args, const DataTypePtr &, BaseVector *&result,
    op::ExecutionContext *context) const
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

    const int32_t rowCount = structArg->GetSize();
    // Transform releases its input array after evaluating the lambda. Build an
    // independent result instead of returning a slice that borrows its buffer.
    auto childType = VectorHelper::GetDataType(rowVector->ChildAt(ordinal).get());
    result = VectorHelper::CreateComplexVector(childType.get(), rowCount);
    for (int32_t row = 0; row < rowCount; ++row) {
        if (rowVector->IsNull(row) || rowVector->ChildAt(ordinal)->IsNull(row)) {
            VectorHelper::SetNull(result, row);
        } else {
            VectorHelper::CopyValue(rowVector->ChildAt(ordinal).get(), row, result, row);
        }
    }

    delete ordinalArg;
    delete structArg;
}
}
