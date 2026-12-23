/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 * Description: visitor class for expressions
 */

#include "ExprEval.h"
#include "VectorFunction.h"
#include "vectorization/LambdaCapture.h"
#include "vectorization/functions/ArrayFilter.h"
#include "vectorization/functions/GetStructField.h"
#include "vectorization/functions/If.h"
#include "vectorization/functions/Md5ConcatWsFusion.h"
#include "vectorization/functions/SizeFunction.h"
#include "vectorization/functions/SubscriptUtil.h"
#include "vector/unsafe_vector.h"
#include "vector/vector_copy.h"
#include <array>
#include <type_traits>
#include <memory>
#include <string>
#include <vector>
#include "codegen/func_signature.h"
#include "type/data_type.h"

namespace omniruntime::vectorization {
using namespace omniruntime::expressions;
using namespace omniruntime::mem;
using namespace omniruntime::vec;
using namespace omniruntime::op;

namespace {
// Branch evaluation shares the input vectors but temporarily narrows their row selection.
class BranchSelection {
public:
    BranchSelection(ExecutionContext *context, bool *selection, int32_t size)
        : context_(context), filtered_(context->hasFilter), selection_(context->GetIsSelectRow()),
          size_(context->GetResultRowSize()), lambda_(context->GetCurrentLambda())
    {
        context_->hasFilter = true;
        context_->SetIsSelectRow(selection);
        context_->SetResultRowSize(size);
        context_->SetInputVectors(context_->GetInputVectors());
    }

    ~BranchSelection()
    {
        context_->hasFilter = filtered_;
        context_->SetIsSelectRow(selection_);
        context_->SetResultRowSize(size_);
        context_->SetCurrentLambda(lambda_);
        // Cached lambda positions must not outlive this branch's selection buffer.
        context_->SetInputVectors(context_->GetInputVectors());
    }

private:
    ExecutionContext *context_;
    bool filtered_;
    bool *selection_;
    int32_t size_;
    const LambdaExpr *lambda_;
};

class ArrayStructFieldProjection final : public ReadOnlyVectorFunction {
public:
    ArrayStructFieldProjection(bool oneBased, int32_t ordinal)
        : ReadOnlyVectorFunction(2), oneBased_(oneBased), ordinal_(ordinal) {}

    void ApplyBorrowed(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *) const override
    {
        auto *index = args.top();
        args.pop();
        auto *array = args.top();
        args.pop();
        result = ApplyArraySubscript(array, index, outputType, oneBased_, ordinal_);
    }

private:
    bool oneBased_;
    int32_t ordinal_;
};
} // namespace

template <typename T>
BaseVector *ColumnProjectionHelper(BaseVector *colVec, int32_t numSelectedRows)
{
    if (colVec->GetEncoding() == OMNI_ENCODING_CONST) {
        auto *constVec = reinterpret_cast<ConstVector<T> *>(colVec);
        T val = constVec->GetConstValue();
        auto *newConst = new ConstVector<T>(val, colVec->GetTypeId(), numSelectedRows);
        if (constVec->HasNull() && constVec->IsNull(0)) {
            newConst->SetNulls(0, true, numSelectedRows);
        }
        return newConst;
    }
    if (colVec->GetEncoding() == OMNI_DICTIONARY) {
        return reinterpret_cast<Vector<DictionaryContainer<T>> *>(colVec)->Slice(0, numSelectedRows);
    }
    return reinterpret_cast<Vector<T> *>(colVec)->Slice(0, numSelectedRows);
}

template <typename T>
BaseVector *ColumnProjectionCopyPositionsHelper(BaseVector *colVec, const int32_t *selectedRows,
    int32_t numSelectedRows)
{
    if (colVec->GetEncoding() == OMNI_ENCODING_CONST) {
        auto *constVec = reinterpret_cast<ConstVector<T> *>(colVec);
        T val = constVec->GetConstValue();
        auto *newConst = new ConstVector<T>(val, colVec->GetTypeId(), numSelectedRows);
        if (constVec->HasNull() && constVec->IsNull(0)) {
            newConst->SetNulls(0, true, numSelectedRows);
        }
        return newConst;
    }
    if (colVec->GetEncoding() == OMNI_DICTIONARY) {
        return reinterpret_cast<Vector<DictionaryContainer<T>> *>(colVec)->CopyPositions(selectedRows, 0,
            numSelectedRows);
    }
    return reinterpret_cast<Vector<T> *>(colVec)->CopyPositions(selectedRows, 0, numSelectedRows);
}

template <typename T>
BaseVector *ColumnProjectionVarCharVectorHelper(BaseVector *colVec, int32_t numSelectedRows)
{
    if (colVec->GetEncoding() == OMNI_ENCODING_CONST) {
        auto *constVec = reinterpret_cast<ConstVector<T> *>(colVec);
        auto sv = constVec->GetConstValue();
        auto *newConst = new ConstVector<T>(sv, colVec->GetTypeId(), numSelectedRows);
        if (constVec->HasNull() && constVec->IsNull(0)) {
            newConst->SetNulls(0, true, numSelectedRows);
        }
        return newConst;
    }
    auto rowCnt = colVec->GetSize();
    if (numSelectedRows != 0 && numSelectedRows == rowCnt) {
        if (colVec->GetEncoding() == OMNI_DICTIONARY) {
            return reinterpret_cast<Vector<DictionaryContainer<T>> *>(colVec)->Slice(0, numSelectedRows);
        } else {
            return reinterpret_cast<Vector<LargeStringContainer<std::string_view>> *>(colVec)->
                Slice(0, numSelectedRows);
        }
    }
    return nullptr;
}

template <typename T>
BaseVector *ColumnProjectionVarCharCopyPositionsHelper(BaseVector *colVec, const int32_t *selectedRows,
    int32_t numSelectedRows)
{
    if (colVec->GetEncoding() == OMNI_ENCODING_CONST) {
        auto *constVec = reinterpret_cast<ConstVector<T> *>(colVec);
        auto sv = constVec->GetConstValue();
        auto *newConst = new ConstVector<T>(sv, colVec->GetTypeId(), numSelectedRows);
        if (constVec->HasNull() && constVec->IsNull(0)) {
            newConst->SetNulls(0, true, numSelectedRows);
        }
        return newConst;
    }
    if (colVec->GetEncoding() == OMNI_FLAT) {
        auto flatVec = reinterpret_cast<Vector<LargeStringContainer<T>> *>(colVec);
        return flatVec->CopyPositions(selectedRows, 0, numSelectedRows);
    } else if (colVec->GetEncoding() == OMNI_DICTIONARY) {
        auto dictVec = reinterpret_cast<Vector<DictionaryContainer<T>> *>(colVec);
        return dictVec->CopyPositions(selectedRows, 0, numSelectedRows);
    } else {
        OMNI_THROW("String Projection Error", "Unsupported encoding for varchar vector");
    }
}

template <typename T>
void SetConstantValues(T value, BaseVector *outVec)
{
    auto rowCount = outVec->GetSize();
    if constexpr (std::is_same_v<T, std::string_view>) {
        auto outputVector = static_cast<Vector<LargeStringContainer<std::string_view>> *>(outVec);
        for (int32_t i = 0; i < rowCount; i++) {
            outputVector->SetValue(i, value);
        }
    } else {
        auto outputVector = static_cast<Vector<T> *>(outVec);
        for (int32_t i = 0; i < rowCount; i++) {
            outputVector->SetValue(i, value);
        }
    }
}

void NullColumnProjection(ExecutionContext *context, BaseVector *outVec)
{
    auto outNulls = unsafe::UnsafeBaseVector::GetNulls(outVec);
    auto outNullsSize = BitUtil::Nbytes(outVec->GetSize());
    memset(outNulls, -1, outNullsSize);
}

void ConstantColumnProjection(ExecutionContext *context, BaseVector *outVec, const LiteralExpr &literalVal)
{
    if (literalVal.isNull) {
        return NullColumnProjection(context, outVec);
    }
    switch (literalVal.GetReturnTypeId()) {
        case OMNI_INT:
        case OMNI_DATE32:
            SetConstantValues<int32_t>(literalVal.intVal, outVec);
            break;
        case OMNI_SHORT:
            SetConstantValues<int16_t>(literalVal.shortVal, outVec);
            break;
        case OMNI_BYTE:
            SetConstantValues<int8_t>(literalVal.byteVal, outVec);
            break;
        case OMNI_LONG:
        case OMNI_DECIMAL64:
        case OMNI_TIMESTAMP:
            SetConstantValues<int64_t>(literalVal.longVal, outVec);
            break;
        case OMNI_DOUBLE:
            SetConstantValues<double>(literalVal.doubleVal, outVec);
            break;
        case OMNI_FLOAT:
            SetConstantValues<float>(literalVal.floatVal, outVec);
            break;
        case OMNI_BOOLEAN:
            SetConstantValues<bool>(literalVal.boolVal, outVec);
            break;
        case OMNI_DECIMAL128: {
            std::string dec128String = *literalVal.stringVal;
            Decimal128 decimal128(dec128String);
            SetConstantValues<Decimal128>(decimal128, outVec);
            break;
        }
        case OMNI_VARCHAR:
        case OMNI_CHAR:
        case OMNI_VARBINARY:
            SetConstantValues<std::string_view>(*literalVal.stringVal, outVec);
            break;
        default:
            std::string errorMessage = "Do not support such vector type " +
                std::to_string(literalVal.GetReturnTypeId());
            OMNI_THROW("Runtime error", "NullColumnProjection:" + errorMessage);
    }
}

ExprEval::ExprEval(VectorBatch *vectorBatch, ExecutionContext *context): context(context)
{
    for (int i = 0; i < vectorBatch->GetVectorCount(); i++) {
        vecBatch_.push_back(vectorBatch->Get(i));
        typeIds.push_back(vectorBatch->Get(i)->GetTypeId());
    }
    inputRowSize = vectorBatch->GetRowCount();
    rowSize = context->hasFilter ? context->GetResultRowSize() : inputRowSize;
    context->SetInputVectors(&vecBatch_);
}

ExprEval::ExprEval(ExecutionContext *context) : ExprEval(context, false)
{
}

ExprEval::ExprEval(ExecutionContext *context, bool borrowLambdaInputs)
    : context(context), borrowLambdaInputs_(borrowLambdaInputs)
{
    // Lambda evaluation path: inherit the flattened row count set by the enclosing
    // higher-order function (transform/filter/...) before it calls Accept(). Reading
    // an uninitialized value here propagates garbage into ConstVector allocations.
    rowSize = context->GetResultRowSize();
    inputRowSize = rowSize;
}

namespace {
// Scalar literals and constant IF branches share the same storage mapping.
template <typename Callback>
bool WithScalarLiteralReader(DataTypeId type, Callback callback)
{
    switch (type) {
        case OMNI_INT:
        case OMNI_DATE32:
            callback([](const LiteralExpr &e) { return e.intVal; });
            return true;
        case OMNI_SHORT:
            callback([](const LiteralExpr &e) { return e.shortVal; });
            return true;
        case OMNI_BYTE:
            callback([](const LiteralExpr &e) { return e.byteVal; });
            return true;
        case OMNI_LONG:
        case OMNI_TIMESTAMP:
        case OMNI_DECIMAL64:
            callback([](const LiteralExpr &e) { return e.longVal; });
            return true;
        case OMNI_DOUBLE:
            callback([](const LiteralExpr &e) { return e.doubleVal; });
            return true;
        case OMNI_FLOAT:
            callback([](const LiteralExpr &e) { return e.floatVal; });
            return true;
        case OMNI_BOOLEAN:
            callback([](const LiteralExpr &e) { return e.boolVal; });
            return true;
        case OMNI_DECIMAL128:
            callback([](const LiteralExpr &e) { return Decimal128(*e.stringVal); });
            return true;
        case OMNI_VARCHAR:
        case OMNI_CHAR:
        case OMNI_VARBINARY:
            callback([](const LiteralExpr &e) { return std::string_view(*e.stringVal); });
            return true;
        default:
            return false;
    }
}
} // namespace

void ExprEval::Visit(const LiteralExpr &e)
{
    if (!e.isRoot) {
        auto typeId = e.dataType->GetId();
        BaseVector *constVec = nullptr;
        switch (typeId) {
            case OMNI_MAP: {
                // Non-root null map literals (e.g. stack padding: array(col, null)) must match
                // batch row count; size 1 would overrun in variadic functions like array()/named_struct().
                if (e.isNull) {
                    VectorHelper::CreateNullMapVector(rowSize, e.dataType, constVec);
                } else {
                    constVec = VectorHelper::CreateComplexVector(e.dataType.get(), rowSize);
                }
                break;
            }
            case OMNI_ARRAY: {
                if (e.isNull) {
                    VectorHelper::CreateNullArrayVector(rowSize, e.dataType, constVec);
                } else {
                    constVec = VectorHelper::CreateComplexVector(e.dataType.get(), rowSize);
                }
                break;
            }
            case OMNI_ROW: {
                if (e.isNull) {
                    VectorHelper::CreateNullRowVector(rowSize, e.dataType, constVec);
                } else {
                    constVec = VectorHelper::CreateComplexVector(e.dataType.get(), rowSize);
                }
                break;
            }
            case OMNI_NONE: {
                auto *nullArrayVec = new ArrayVector(rowSize);
                auto emptyElements = std::shared_ptr<BaseVector>(
                    VectorHelper::CreateFlatVector(static_cast<int32_t>(OMNI_INT), 0));
                nullArrayVec->SetElementVector(emptyElements);
                for (int32_t i = 0; i < rowSize; ++i) {
                    nullArrayVec->SetNull(i);
                }
                constVec = nullArrayVec;
                break;
            }
            default:
                if (!WithScalarLiteralReader(typeId, [&](auto read) {
                    using Value = decltype(read(e));
                    constVec = new ConstVector(e.isNull ? Value{} : read(e), typeId, rowSize);
                })) {
                    LogError("Do not support such vector type %d", typeIds[typeId]);
                }
        }
        if (constVec != nullptr && e.isNull) {
            constVec->SetNulls(0, true, constVec->GetSize());
        }
        inputValues_.push(constVec);
        return;
    }
    auto typeId = e.dataType->GetId();
    if (typeId == OMNI_NONE) {
        auto *arrayVec = new ArrayVector(rowSize);
        auto emptyElements = std::shared_ptr<BaseVector>(
            VectorHelper::CreateFlatVector(static_cast<int32_t>(OMNI_INT), 0));
        arrayVec->SetElementVector(emptyElements);
        for (int32_t i = 0; i < rowSize; ++i) {
            arrayVec->SetNull(i);
        }
        inputValues_.push(arrayVec);
        return;
    }
    if (typeId == OMNI_ARRAY) {
        BaseVector *arrayVec = e.isNull ? nullptr : VectorHelper::CreateComplexVector(e.dataType.get(), rowSize);
        if (e.isNull) {
            VectorHelper::CreateNullArrayVector(rowSize, e.dataType, arrayVec);
        }
        inputValues_.push(arrayVec);
        return;
    }
    if (typeId == OMNI_MAP) {
        BaseVector *mapVec = e.isNull ? nullptr : VectorHelper::CreateComplexVector(e.dataType.get(), rowSize);
        if (e.isNull) {
            VectorHelper::CreateNullMapVector(rowSize, e.dataType, mapVec);
        }
        inputValues_.push(mapVec);
        return;
    }
    if (typeId == OMNI_ROW) {
        BaseVector *rowVector = e.isNull ? nullptr : VectorHelper::CreateComplexVector(e.dataType.get(), rowSize);
        if (e.isNull) {
            VectorHelper::CreateNullRowVector(rowSize, e.dataType, rowVector);
        }
        inputValues_.push(rowVector);
        return;
    }
    BaseVector *outVec = VectorHelper::CreateFlatVector(typeId, rowSize);
    ConstantColumnProjection(context, outVec, e);
    inputValues_.push(outVec);
}

namespace {
std::vector<int32_t> StructFieldPath(const FieldExpr &field)
{
    std::vector<int32_t> path;
    for (const Expr *expression = &field; expression != nullptr;) {
        const auto *step = dynamic_cast<const FieldExpr *>(expression);
        if (step == nullptr) {
            return {};
        }
        path.push_back(step->colVal);
        expression = step->input;
    }
    std::reverse(path.begin(), path.end());
    return path;
}

BaseVector *ResolveStructField(const std::vector<BaseVector *> &inputs, const std::vector<int32_t> &path,
    std::vector<RowVector *> &nullableParents)
{
    if (path.empty() || path.front() < 0 || path.front() >= static_cast<int32_t>(inputs.size()) ||
        inputs[path.front()] == nullptr) {
        return nullptr;
    }
    auto *column = inputs[path.front()];
    const auto inputRowCount = column->GetSize();
    for (size_t i = 1; i < path.size(); ++i) {
        auto *parent = dynamic_cast<RowVector *>(column);
        if (parent == nullptr || path[i] < 0 || path[i] >= parent->ChildSize()) {
            return nullptr;
        }
        if (parent->HasNull()) {
            nullableParents.push_back(parent);
        }
        column = parent->ChildAt(path[i]).get();
        if (column == nullptr || column->GetSize() < inputRowCount) {
            return nullptr;
        }
    }
    return column;
}

BaseVector *ProjectField(BaseVector *column, const std::vector<RowVector *> &nullableParents,
    const DataTypePtr &type, const int32_t *selectedRows, int32_t rowCount)
{
    const auto inputRowCount = column->GetSize();
    if (rowCount < 0 || rowCount > inputRowCount) {
        OMNI_THROW("Express Error:", "Invalid Struct projection row count");
    }
    if (rowCount == 0) {
        return VectorHelper::CreateComplexVector(type.get(), 0);
    }
    if (selectedRows == nullptr && nullableParents.empty()) {
        // Normal aggregation path: share the scalar child's value buffer rather
        // than slicing/copying every child in its enclosing Struct.
        auto *result = VectorHelper::SliceVector(column, 0, rowCount);
            result->SetDataType(type);
        // The slice is a newly allocated vector object owned by this
        // projection.  Do not inherit the caller-owned field marker from the
        // source child, otherwise legacy consumers will skip releasing it.
        result->SetIsField(false);
        return result;
    }
    const auto typeId = type->GetId();
    const bool complex = typeId == OMNI_ROW || typeId == OMNI_ARRAY || typeId == OMNI_MAP;

    std::vector<int32_t> positions(rowCount);
    for (int32_t row = 0; row < rowCount; ++row) {
        auto sourceRow = selectedRows == nullptr ? row : selectedRows[row];
        if (sourceRow < 0 || sourceRow >= inputRowCount) {
            OMNI_THROW("Express Error:", "Struct projection row is outside the input batch");
        }
        positions[row] = sourceRow;
        for (auto *parent : nullableParents) {
            if (parent->IsNull(sourceRow)) {
                positions[row] = -1;
                break;
            }
        }
    }
    if (!complex) {
        // Materialize only the selected scalar field, with its declared type.
        // This also handles Const/Dictionary vectors without passing -1 to
        // CopyPositions implementations that do not support it.
        std::unique_ptr<BaseVector> result(
            VectorHelper::CreateComplexVector(type.get(), rowCount));
        for (int32_t row = 0; row < rowCount; ++row) {
            if (positions[row] == -1 || column->IsNull(positions[row])) {
                VectorHelper::SetNull(result.get(), row);
            } else {
                VectorHelper::CopyValue(column, positions[row], result.get(), row);
            }
        }
        return result.release();
    }
    if (nullableParents.empty()) {
        auto *result = column->CopyPositions(positions.data(), 0, rowCount);
        OMNI_CHECK(result != nullptr, "Unsupported Struct child vector encoding");
        result->SetDataType(type);
        return result;
    }
    // Skip the payload of NULL parents when gathering collection fields.
    std::vector<copy::RowReference> selected;
    selected.reserve(rowCount);
    for (auto position : positions) {
        selected.push_back(position < 0 ? copy::RowReference{copy::NULL_SOURCE, 0}
                                        : copy::RowReference{0, position});
    }
    std::unique_ptr<BaseVector> result(VectorHelper::CreateComplexVector(type.get(), rowCount));
    if (copy::TryAppendRows({column}, selected, result.get())) {
        result->SetDataType(type);
        return result.release();
    }

    // Legacy layouts require valid source positions and apply parent NULLs after copying.
    std::vector<int32_t> sourcePositions(rowCount);
    for (int32_t row = 0; row < rowCount; ++row) {
        sourcePositions[row] = selectedRows == nullptr ? row : selectedRows[row];
    }
    result.reset(column->CopyPositions(sourcePositions.data(), 0, rowCount));
    if (result == nullptr) {
        OMNI_THROW("Express Error:", "Unsupported Struct child vector encoding");
    }
    result->SetDataType(type);
    for (int32_t row = 0; row < rowCount; ++row) {
        if (positions[row] == -1) {
            result->SetNull(row);
        }
    }
    return result.release();
}

} // namespace

BaseVector *ProjectStructField(const FieldExpr &field, const std::vector<BaseVector *> &inputs,
    const int32_t *selectedRows, int32_t rowCount)
{
    const auto path = StructFieldPath(field);
    std::vector<RowVector *> nullableParents;
    auto *column = ResolveStructField(inputs, path, nullableParents);
    if (column == nullptr) {
        OMNI_THROW("Express Error:", "Invalid Struct field reference");
    }
    inputs[path.front()]->SetIsField(true);
    return ProjectField(column, nullableParents, field.GetReturnType(), selectedRows, rowCount);
}

BaseVector *ExprEval::FindLambdaCapture(const FieldExpr &field) const
{
    if (capturedRootPaths_.empty() || field.input == nullptr) {
        return nullptr;
    }
    int32_t root = -1;
    std::vector<int32_t> path;
    if (!GetLambdaFieldPath(&field, root, path)) {
        return nullptr;
    }
    return LookupLambdaCaptureTable(&capturedRootPaths_, &capturedRootVectors_, root, path);
}

void ExprEval::Visit(const FieldExpr &e)
{
    const auto &availableVectors = vecBatch_.empty() ? capturedParams_ : vecBatch_;
    if (e.input != nullptr) {
        if (auto *captured = FindLambdaCapture(e)) {
            if (context->hasFilter || captured->GetEncoding() == OMNI_ENCODING_CONST) {
                inputValues_.push(ExpandCapture(captured, SelectedInputRows()));
            } else {
                auto *projection = captured->Slice(0, rowSize);
                if (projection == nullptr) {
                    projection = ExpandCapture(captured, SelectedInputRows());
                }
                inputValues_.push(projection);
            }
            return;
        }
        const auto *selectedRows = context->hasFilter ? SelectedInputRows().data() : nullptr;
        inputValues_.push(ProjectStructField(e, availableVectors, selectedRows, rowSize));
        return;
    }
    if (e.colVal < 0 || e.colVal >= static_cast<int32_t>(availableVectors.size()) ||
        availableVectors[e.colVal] == nullptr) {
        OMNI_THROW("VECTORIZATION_ERROR:",
            "FieldExpr column " + std::to_string(e.colVal) +
            " is unavailable in the current evaluation batch (size=" +
            std::to_string(availableVectors.size()) + ")");
    }
    auto colVec = availableVectors[e.colVal];
    auto typeId = colVec->GetTypeId();
    int32_t topLevelColVal = e.colVal;
    if (topLevelColVal >= 0 && topLevelColVal < static_cast<int32_t>(availableVectors.size()) && availableVectors[topLevelColVal] != nullptr) {
        availableVectors[topLevelColVal]->SetIsField(true);
    }
    if (context->hasFilter) {
        const auto &selectedRows = SelectedInputRows();
        const auto selectSize = static_cast<int32_t>(selectedRows.size());
        const int32_t emptySelection = 0;
        const auto *selectRow = selectedRows.empty() ? &emptySelection : selectedRows.data();
        switch (typeId) {
            case OMNI_INT:
            case OMNI_DATE32:
                inputValues_.push(ColumnProjectionCopyPositionsHelper<int32_t>(colVec, selectRow, selectSize));
                break;
            case OMNI_SHORT:
                inputValues_.push(ColumnProjectionCopyPositionsHelper<int16_t>(colVec, selectRow, selectSize));
                break;
            case OMNI_BYTE:
                inputValues_.push(ColumnProjectionCopyPositionsHelper<int8_t>(colVec, selectRow, selectSize));
                break;
            case OMNI_LONG:
            case OMNI_TIMESTAMP:
            case OMNI_DECIMAL64:
                inputValues_.push(ColumnProjectionCopyPositionsHelper<int64_t>(colVec, selectRow, selectSize));
                break;
            case OMNI_DOUBLE:
                inputValues_.push(ColumnProjectionCopyPositionsHelper<double>(colVec, selectRow, selectSize));
                break;
            case OMNI_FLOAT:
                inputValues_.push(ColumnProjectionCopyPositionsHelper<float>(colVec, selectRow, selectSize));
                break;
            case OMNI_BOOLEAN:
                inputValues_.push(ColumnProjectionCopyPositionsHelper<bool>(colVec, selectRow, selectSize));
                break;
            case OMNI_DECIMAL128:
                inputValues_.push(ColumnProjectionCopyPositionsHelper<Decimal128>(colVec, selectRow, selectSize));
                break;
            case OMNI_VARCHAR:
            case OMNI_CHAR:
            case OMNI_VARBINARY:
                inputValues_.push(
                    ColumnProjectionVarCharCopyPositionsHelper<std::string_view>(colVec, selectRow, selectSize));
                break;
            case OMNI_ARRAY:
                inputValues_.push(reinterpret_cast<ArrayVector *>(colVec)->CopyPositions(selectRow, 0, selectSize));
                break;
            case OMNI_MAP:
                inputValues_.push(reinterpret_cast<MapVector *>(colVec)->CopyPositions(selectRow, 0, selectSize));
                break;
            case OMNI_ROW:
                inputValues_.push(reinterpret_cast<RowVector *>(colVec)->CopyPositions(selectRow, 0, selectSize));
                break;
            default: LogError("Do not support such vector type %d", typeId);
        }
        return;
    }
    switch (typeId) {
        case OMNI_INT:
        case OMNI_DATE32:
            inputValues_.push(ColumnProjectionHelper<int32_t>(colVec, rowSize));
            break;
        case OMNI_SHORT:
            inputValues_.push(ColumnProjectionHelper<int16_t>(colVec, rowSize));
            break;
        case OMNI_BYTE:
            inputValues_.push(ColumnProjectionHelper<int8_t>(colVec, rowSize));
            break;
        case OMNI_LONG:
        case OMNI_TIMESTAMP:
        case OMNI_DECIMAL64:
            inputValues_.push(ColumnProjectionHelper<int64_t>(colVec, rowSize));
            break;
        case OMNI_DOUBLE:
            inputValues_.push(ColumnProjectionHelper<double>(colVec, rowSize));
            break;
        case OMNI_FLOAT:
            inputValues_.push(ColumnProjectionHelper<float>(colVec, rowSize));
            break;
        case OMNI_BOOLEAN:
            inputValues_.push(ColumnProjectionHelper<bool>(colVec, rowSize));
            break;
        case OMNI_DECIMAL128:
            inputValues_.push(ColumnProjectionHelper<Decimal128>(colVec, rowSize));
            break;
        case OMNI_VARCHAR:
        case OMNI_CHAR:
        case OMNI_VARBINARY:
            inputValues_.push(ColumnProjectionVarCharVectorHelper<std::string_view>(colVec, rowSize));
            break;
        case OMNI_ARRAY:
            inputValues_.push(reinterpret_cast<ArrayVector *>(colVec)->Slice(0, rowSize));
            break;
        case OMNI_MAP:
            inputValues_.push(reinterpret_cast<MapVector *>(colVec)->Slice(0, rowSize));
            break;
        case OMNI_ROW:
            inputValues_.push(reinterpret_cast<RowVector *>(colVec)->Slice(0, rowSize));
            break;
        default: LogError("Do not support such vector type %d", typeId);
    }
}

ExprEval::FunctionInputs::FunctionInputs(ExprEval &evaluator, const VectorFunction *function)
    : evaluator_(evaluator), function_(function != nullptr && (evaluator.borrowLambdaInputs_ ||
        (!evaluator.vecBatch_.empty() && evaluator.lambdaParams_.empty() && evaluator.capturedParams_.empty() &&
            evaluator.capturedRootPaths_.empty())) ? function->AsReadOnly() : nullptr)
{
}

void ExprEval::FunctionInputs::Add(const Expr &expression)
{
    if (function_ != nullptr) {
        BaseVector *input = nullptr;
        if (expression.GetType() == ExprType::FIELD_E) {
            input = evaluator_.BorrowField(static_cast<const FieldExpr &>(expression));
        } else if (evaluator_.borrowLambdaInputs_ && expression.GetType() == ExprType::PARAM_REF_E) {
            auto *parameter = evaluator_.LambdaParameter(static_cast<const ParamRefExpr &>(expression));
            input = evaluator_.BorrowProjection(parameter, {}, expression.GetReturnType());
        }
        if (input != nullptr) {
            evaluator_.inputValues_.push(input);
            return;
        }
    }
    expression.Accept(evaluator_);
    auto *temporary = evaluator_.inputValues_.top();
    if (function_ != nullptr) {
        temporaries_.emplace_back(temporary);
    } else if (temporary != nullptr) {
        evaluated_.push_back(temporary);
    }
}

void ExprEval::FunctionInputs::Apply(const VectorFunction &function, const DataTypePtr &type, BaseVector *&result)
{
    if (function_ != nullptr) {
        function_->ApplyBorrowed(evaluator_.inputValues_, type, result, evaluator_.context);
        return;
    }
    // Legacy functions normally consume and release their arguments. Functions
    // that leave them to the caller get an owner here; caller-owned fields stay
    // untouched.
    std::vector<std::unique_ptr<BaseVector>> owned;
    if (!function.ReleasesInputs()) {
        owned.reserve(evaluated_.size());
        for (auto *input : evaluated_) {
            if (input != nullptr && !input->GetIsField()) {
                owned.emplace_back(input);
            }
        }
    }
    function.Apply(evaluator_.inputValues_, type, result, evaluator_.context);
}

BaseVector *ExprEval::BorrowField(const FieldExpr &field)
{
    const auto type = field.GetReturnType();
    if (borrowLambdaInputs_) {
        if (auto *captured = FindLambdaCapture(field)) {
            return BorrowProjection(captured, {}, type);
        }
    } else if (field.input == nullptr && type->GetId() != OMNI_ARRAY &&
        type->GetId() != OMNI_MAP && type->GetId() != OMNI_ROW) {
        return nullptr;
    }

    const auto &available = vecBatch_.empty() ? capturedParams_ : vecBatch_;
    if (field.input == nullptr && field.colVal >= 0 && field.colVal < static_cast<int32_t>(available.size())) {
        return BorrowProjection(available[field.colVal], {}, type);
    }
    std::vector<RowVector *> nullableParents;
    auto *column = ResolveStructField(available, StructFieldPath(field), nullableParents);
    return BorrowProjection(column, nullableParents, type);
}

BaseVector *ExprEval::BorrowProjection(BaseVector *source, const std::vector<RowVector *> &nullableParents,
    const DataTypePtr &type)
{
    if (source == nullptr || source->GetSize() < rowSize || source->GetTypeId() != type->GetId()) {
        return nullptr;
    }
    if ((!context->hasFilter || rowSize == inputRowSize) &&
        nullableParents.empty() && source->GetSize() == rowSize) {
        return source;
    }

    for (const auto &cached : borrowedFields_) {
        if (cached.source == source && cached.nullableParents == nullableParents &&
            (cached.type == type || *cached.type == *type)) {
            return cached.value.get();
        }
    }

    const auto *selected = context->hasFilter ? SelectedInputRows().data() : nullptr;
    std::unique_ptr<BaseVector> value(ProjectField(source, nullableParents, type, selected, rowSize));
    auto *result = value.get();
    borrowedFields_.push_back({source, nullableParents, type, std::move(value)});
    return result;
}

void ExprEval::Visit(const UnaryExpr &e)
{
    FunctionInputs inputs(*this, e.vectorFunction.get());
    inputs.Add(*e.exp);
    if (e.vectorFunction == nullptr) {
        OMNI_THROW("Vectorization Error:", "Vector function not found for unary expression");
    }
    BaseVector *result = nullptr;
    inputs.Apply(*e.vectorFunction, e.dataType, result);
    inputValues_.push(result);
}

void ExprEval::Visit(const BinaryExpr &e)
{
    if (e.vectorFunction != nullptr && (e.op == expressions::Operator::AND || e.op == expressions::Operator::OR)) {
        VisitLogicalBinary(e);
        return;
    }
    FunctionInputs inputs(*this, e.vectorFunction.get());
    inputs.Add(*e.left);
    inputs.Add(*e.right);
    if (e.vectorFunction == nullptr) {
        OMNI_THROW("Vectorization Error:", "Vector function not found for binary expression");
    }

    BaseVector *result = nullptr;
    inputs.Apply(*e.vectorFunction, e.dataType, result);
    inputValues_.push(result);
}

void ExprEval::VisitLogicalBinary(const BinaryExpr &e)
{
    e.left->Accept(*this);
    std::unique_ptr<BaseVector> left(GetResult());
    const bool decisive = e.op == expressions::Operator::OR;
    const bool leftConstant = left->GetEncoding() == OMNI_ENCODING_CONST;
    // SQL NULL still needs the right operand: NULL AND FALSE and NULL OR TRUE are decisive.
    auto needsRight = [&](int32_t row) {
        return left->IsNull(leftConstant ? 0 : row) ||
            VectorHelper::GetValueFromVector<bool>(left.get(), row) != decisive;
    };

    int32_t firstDecided = 0;
    if (leftConstant) {
        if (rowSize != 0 && needsRight(0)) {
            firstDecided = rowSize;
        }
    } else {
        while (firstDecided < rowSize && needsRight(firstDecided)) {
            ++firstDecided;
        }
    }
    const bool allNeedRight = firstDecided == rowSize;
    std::vector<int32_t> rightRows;
    std::unique_ptr<BaseVector> right;
    if (allNeedRight && rowSize != 0) {
        e.right->Accept(*this);
        right.reset(GetResult());
        if (!left->HasNull() && right->GetEncoding() == OMNI_FLAT) {
            inputValues_.push(right.release());
            return;
        }
    } else if (!allNeedRight && !leftConstant) {
        for (int32_t row = 0; row < firstDecided; ++row) {
            rightRows.push_back(row);
        }
        for (int32_t row = firstDecided + 1; row < rowSize; ++row) {
            if (needsRight(row)) {
                rightRows.push_back(row);
            }
        }
        right = EvaluateSelected(*e.right, rightRows);
    }

    auto result = std::make_unique<Vector<bool>>(rowSize);
    const bool rightConstant = right && right->GetEncoding() == OMNI_ENCODING_CONST;
    size_t nextRight = 0;
    for (int32_t row = 0; row < rowSize; ++row) {
        if (!allNeedRight && (nextRight == rightRows.size() || rightRows[nextRight] != row)) {
            result->SetValue(row, decisive);
            continue;
        }
        const auto rightRow = static_cast<int32_t>(nextRight++);
        const bool rightNull = right->IsNull(rightConstant ? 0 : rightRow);
        if (!rightNull && VectorHelper::GetValueFromVector<bool>(right.get(), rightRow) == decisive) {
            result->SetValue(row, decisive);
        } else if (rightNull || left->IsNull(leftConstant ? 0 : row)) {
            result->SetNull(row);
        } else {
            result->SetValue(row, !decisive);
        }
    }
    inputValues_.push(result.release());
}

void ExprEval::Visit(const InExpr &e)
{
    e.arguments[0]->Accept(*this);
    if (e.vectorFunction == nullptr) {
        OMNI_THROW("Vectorization Error:", "Vector function not found for in expression");
    }
    BaseVector *result = nullptr;
    const auto inputDataType = e.arguments[0]->dataType;
    ArrayType arrayType(inputDataType);
    auto searchArray = VectorHelper::CreateComplexVectorShared(&arrayType, 1);
    auto vector = VectorHelper::CreateFlatVectorShared(inputDataType->GetId(), e.arguments.size() - 1);
    dynamic_cast<ArrayVector *>(searchArray.get())->SetValue(0, vector.get());
    inputValues_.push(searchArray.get());
    auto temp = inputValues_;
    e.vectorFunction->Apply(inputValues_, e.dataType, result, context);
    inputValues_.push(result);
}

void ExprEval::Visit(const InSubqueryExpr &)
{
}

void ExprEval::Visit(const BetweenExpr &e) {}

void ExprEval::Visit(const SimilarExpr &)
{
}

namespace {
template <typename Write>
void ForEachIfChoice(BaseVector *condition, int32_t rowCount, Write write)
{
    const auto encoding = condition->GetEncoding();
    if (encoding == OMNI_ENCODING_CONST) {
        const bool takeTrue = !condition->IsNull(0) && static_cast<ConstVector<bool> *>(condition)->GetConstValue();
        for (int32_t row = 0; row < rowCount; ++row) {
            write(row, takeTrue);
        }
    } else if (encoding == OMNI_FLAT) {
        const auto *values = unsafe::UnsafeVector::GetRawValues(static_cast<Vector<bool> *>(condition));
        if (condition->HasNull()) {
            for (int32_t row = 0; row < rowCount; ++row) {
                write(row, !condition->IsNull(row) && values[row]);
            }
        } else {
            for (int32_t row = 0; row < rowCount; ++row) {
                write(row, values[row]);
            }
        }
    } else {
        for (int32_t row = 0; row < rowCount; ++row) {
            write(row, !condition->IsNull(row) && VectorHelper::GetValueFromVector<bool>(condition, row));
        }
    }
}

template <typename Read>
std::unique_ptr<BaseVector> SelectScalarLiterals(BaseVector *condition, int32_t rowCount, DataType *resultType,
    const LiteralExpr &onTrue, const LiteralExpr &onFalse, Read read)
{
    using Value = decltype(read(onTrue));
    using Output = std::conditional_t<std::is_same_v<Value, std::string_view>,
        Vector<LargeStringContainer<std::string_view>>, Vector<Value>>;
    std::unique_ptr<Output> result(static_cast<Output *>(VectorHelper::CreateComplexVector(resultType, rowCount)));
    const std::array<const LiteralExpr *, 2> branches{&onFalse, &onTrue};
    std::array<Value, 2> values{};
    std::array<bool, 2> decoded{};
    if constexpr (std::is_arithmetic_v<Value>) {
        values = {read(onFalse), read(onTrue)};
    }
    auto writeValue = [&](int32_t row, bool takeTrue) {
        if constexpr (!std::is_arithmetic_v<Value>) {
            // Only decode a string or decimal payload if its branch is selected.
            if (!decoded[takeTrue]) {
                values[takeTrue] = read(*branches[takeTrue]);
                decoded[takeTrue] = true;
            }
        }
        result->SetValue(row, values[takeTrue]);
    };
    if (onTrue.isNull || onFalse.isNull) {
        ForEachIfChoice(condition, rowCount, [&](int32_t row, bool takeTrue) {
            if (branches[takeTrue]->isNull) {
                result->SetNull(row);
            } else {
                writeValue(row, takeTrue);
            }
        });
    } else {
        ForEachIfChoice(condition, rowCount, writeValue);
    }
    return result;
}

std::unique_ptr<BaseVector> TrySelectScalarLiterals(const IfExpr &expr, BaseVector *condition, int32_t rowCount)
{
    if (expr.arguments[1]->GetType() != ExprType::LITERAL_E || expr.arguments[2]->GetType() != ExprType::LITERAL_E) {
        return nullptr;
    }
    const auto type = expr.GetReturnTypeId();
    const auto &onTrue = static_cast<const LiteralExpr &>(*expr.arguments[1]);
    const auto &onFalse = static_cast<const LiteralExpr &>(*expr.arguments[2]);
    if (onTrue.GetReturnTypeId() != type || onFalse.GetReturnTypeId() != type) {
        return nullptr;
    }

    std::unique_ptr<BaseVector> result;
    WithScalarLiteralReader(type, [&](auto read) {
        result = SelectScalarLiterals(condition, rowCount, expr.dataType.get(), onTrue, onFalse, read);
    });
    return result;
}
} // namespace

void ExprEval::Visit(const IfExpr &e)
{
    if (rowSize == 0) {
        inputValues_.push(VectorHelper::CreateComplexVector(e.dataType.get(), 0));
        return;
    }
    e.arguments[0]->Accept(*this);
    std::unique_ptr<BaseVector> condition(GetResult());
    if (auto result = TrySelectScalarLiterals(e, condition.get(), rowSize)) {
        inputValues_.push(result.get());
        result.release();
        return;
    }
    std::vector<int32_t> trueRows;
    std::vector<int32_t> falseRows;
    for (int32_t row = 0; row < rowSize; ++row) {
        const int32_t conditionRow = condition->GetEncoding() == OMNI_ENCODING_CONST ? 0 : row;
        const bool takeTrue = !condition->IsNull(conditionRow) &&
            VectorHelper::GetValueFromVector<bool>(condition.get(), row);
        (takeTrue ? trueRows : falseRows).push_back(row);
    }
    auto trueValues = EvaluateSelected(*e.arguments[1], trueRows);
    auto falseValues = EvaluateSelected(*e.arguments[2], falseRows);
    if (trueRows.empty() || falseRows.empty()) {
        auto &values = trueRows.empty() ? falseValues : trueValues;
        if (values->GetEncoding() == OMNI_FLAT) {
            inputValues_.push(values.release());
            return;
        }
        auto result = std::unique_ptr<BaseVector>(VectorHelper::CreateComplexVector(e.dataType.get(), rowSize));
        if (copy::TryAppendRange(values.get(), 0, rowSize, result.get())) {
            inputValues_.push(result.release());
            return;
        }
    } else {
        std::vector<copy::RowReference> rows(rowSize);
        for (int32_t i = 0; i < static_cast<int32_t>(trueRows.size()); ++i) rows[trueRows[i]] = {0, i};
        for (int32_t i = 0; i < static_cast<int32_t>(falseRows.size()); ++i) rows[falseRows[i]] = {1, i};
        auto result = std::unique_ptr<BaseVector>(VectorHelper::CreateComplexVector(e.dataType.get(), rowSize));
        if (copy::TryAppendRows({trueValues.get(), falseValues.get()}, rows, result.get())) {
            inputValues_.push(result.release());
            return;
        }
    }
    // Keep the existing merge for layouts not handled by the shared bulk copier.
    std::vector<std::pair<BaseVector *, int32_t>> selected(rowSize);
    for (int32_t i = 0; i < static_cast<int32_t>(trueRows.size()); ++i) {
        selected[trueRows[i]] = {trueValues.get(), i};
    }
    for (int32_t i = 0; i < static_cast<int32_t>(falseRows.size()); ++i) {
        selected[falseRows[i]] = {falseValues.get(), i};
    }
    inputValues_.push(IfFunction::CopySelectedValues(selected, e.dataType));
}

const std::vector<int32_t> &ExprEval::SelectedInputRows()
{
    // A narrower IF branch has its own evaluator and selection.
    if (!selectedInputRows_) {
        auto &rows = selectedInputRows_.emplace();
        rows.reserve(rowSize);
        for (int32_t row = 0; row < inputRowSize; ++row) {
            if (!context->hasFilter || context->GetIsSelectRow()[row]) {
                rows.push_back(row);
            }
        }
    }
    return *selectedInputRows_;
}

std::unique_ptr<BaseVector> ExprEval::EvaluateSelected(const Expr &expr, const std::vector<int32_t> &rows)
{
    if (rows.empty()) {
        return nullptr;
    }
    // Literals do not read input rows; avoid a selected evaluator for common IF(..., 1, 0).
    if (rows.size() == static_cast<size_t>(rowSize) || expr.GetType() == ExprType::LITERAL_E) {
        expr.Accept(*this);
        return std::unique_ptr<BaseVector>(GetResult());
    }
    const auto &inputRows = SelectedInputRows();
    auto selection = std::make_unique<bool[]>(inputRowSize);
    for (auto row : rows) {
        selection[inputRows[row]] = true;
    }
    BranchSelection scope(context, selection.get(), static_cast<int32_t>(rows.size()));
    ExprEval branch(context, borrowLambdaInputs_);
    branch.inputRowSize = inputRowSize;
    branch.vecBatch_ = vecBatch_;
    branch.lambdaParams_ = lambdaParams_;
    branch.capturedParams_ = capturedParams_;
    branch.capturedRootPaths_ = capturedRootPaths_;
    branch.capturedRootVectors_ = capturedRootVectors_;
    branch.paramNameToIdxMap = paramNameToIdxMap;
    expr.Accept(branch);
    return std::unique_ptr<BaseVector>(branch.GetResult());
}

void ExprEval::Visit(const CoalesceExpr &e)
{
    for (auto arg : e.arguments) {
        arg->Accept(*this);
    }
    if (e.vectorFunction == nullptr) {
        OMNI_THROW("Vectorization Error:", "Vector function not found for coalesce expression");
    }

    BaseVector *result = nullptr;
    e.vectorFunction->Apply(inputValues_, e.dataType, result, context);
    inputValues_.push(result);
}

void ExprEval::Visit(const IsNullExpr &e)
{
    FunctionInputs inputs(*this, e.vectorFunction.get());
    inputs.Add(*e.value);
    if (e.vectorFunction == nullptr) {
        OMNI_THROW("Vectorization Error:", "Vector function not found for isnull expression");
    }
    auto result = VectorHelper::CreateFlatVector(e.dataType->GetId(), rowSize);
    inputs.Apply(*e.vectorFunction, e.dataType, result);
    inputValues_.push(result);
}

bool ExprEval::TryProjectArrayStructField(const FuncExpr &e)
{
    if (e.arguments.size() != 2 ||
        dynamic_cast<const GetStructFieldFunction *>(e.vectorFunction.get()) == nullptr) {
        return false;
    }
    const auto *item = dynamic_cast<const FuncExpr *>(e.arguments[0]);
    const auto *ordinal = dynamic_cast<const LiteralExpr *>(e.arguments[1]);
    if (item == nullptr || item->arguments.size() != 2 || item->arguments[0]->GetReturnTypeId() != OMNI_ARRAY ||
        ordinal == nullptr || ordinal->GetReturnTypeId() != OMNI_INT ||
        ordinal->isRoot || ordinal->isNull || ordinal->intVal < 0) {
        return false;
    }
    const auto *row = dynamic_cast<const RowType *>(item->dataType.get());
    if (row == nullptr || static_cast<size_t>(ordinal->intVal) >= row->Size()) {
        return false;
    }
    const bool oneBased = dynamic_cast<const SubscriptImpl *>(item->vectorFunction.get()) != nullptr;
    if (!oneBased && dynamic_cast<const GetArrayItemFunction *>(item->vectorFunction.get()) == nullptr) {
        return false;
    }
    if (oneBased && TrySelectFirstArrayFilter(*item, ordinal->intVal)) {
        return true;
    }

    // The subscript still evaluates its two inputs in order and keeps the same
    // NULL and index rules. Only the requested field needs to be materialized.
    ArrayStructFieldProjection projection(oneBased, ordinal->intVal);
    FunctionInputs inputs(*this, &projection);
    inputs.Add(*item->arguments[0]);
    inputs.Add(*item->arguments[1]);
    BaseVector *result = nullptr;
    inputs.Apply(projection, item->dataType, result);
    inputValues_.push(result);
    return true;
}

namespace {
const ArrayFilterVectorFunction *FindArrayFilter(const FuncExpr *filter)
{
    if (filter == nullptr || filter->arguments.size() != 2 ||
        filter->arguments[1]->GetType() != ExprType::LAMBDA_E) {
        return nullptr;
    }
    return dynamic_cast<const ArrayFilterVectorFunction *>(filter->vectorFunction.get());
}
} // namespace

bool ExprEval::TrySelectFirstArrayFilter(const FuncExpr &e, int32_t fieldOrdinal)
{
    if (e.arguments.size() != 2 || dynamic_cast<const SubscriptImpl *>(e.vectorFunction.get()) == nullptr) {
        return false;
    }
    const auto *index = dynamic_cast<const LiteralExpr *>(e.arguments[1]);
    if (index == nullptr || index->isRoot || index->isNull || index->GetReturnTypeId() != OMNI_INT || index->intVal != 1) {
        return false;
    }
    const auto *filter = dynamic_cast<const FuncExpr *>(e.arguments[0]);
    const auto *arrayFilter = FindArrayFilter(filter);
    if (arrayFilter == nullptr) {
        return false;
    }
    filter->arguments[0]->Accept(*this);
    filter->arguments[1]->Accept(*this);
    inputValues_.push(arrayFilter->FirstMatch(inputValues_, e.dataType, fieldOrdinal, context));
    return true;
}

bool ExprEval::TryCountArrayFilter(const FuncExpr &e)
{
    if (e.arguments.empty() || e.arguments.size() > 2 ||
        dynamic_cast<const SizeFunction *>(e.vectorFunction.get()) == nullptr) {
        return false;
    }
    const auto *filter = dynamic_cast<const FuncExpr *>(e.arguments[0]);
    const auto *arrayFilter = FindArrayFilter(filter);
    if (arrayFilter == nullptr) {
        return false;
    }

    bool legacySizeOfNull = false;
    if (e.arguments.size() == 2) {
        const auto *mode = dynamic_cast<const LiteralExpr *>(e.arguments[1]);
        if (mode == nullptr || mode->isNull || mode->GetReturnTypeId() != OMNI_BOOLEAN) {
            return false;
        }
        legacySizeOfNull = mode->boolVal;
    }
    filter->arguments[0]->Accept(*this);
    filter->arguments[1]->Accept(*this);
    inputValues_.push(arrayFilter->CountMatches(inputValues_, legacySizeOfNull, context));
    return true;
}

void ExprEval::Visit(const FuncExpr &e)
{
    if (e.funcName == "aggregate") {
        VisitArrayAggregate(e);
        return;
    }

    // Keep the concat_ws input vectors out of the materialization path when the
    // expression is exactly Md5(CAST(concat_ws(...))).  The fused function
    // consumes the original concat_ws arguments and computes the digest while
    // streaming them, so evaluating the nested functions here would both lose
    // the optimization and allocate an unnecessary intermediate string vector.
    if (auto fusion = Md5ConcatWsFusion::Match(e); fusion.has_value()) {
        std::vector<DataTypeId> argTypes;
        argTypes.reserve(fusion->concatWs->arguments.size());
        for (const auto *arg : fusion->concatWs->arguments) {
            argTypes.push_back(arg->GetReturnTypeId());
        }
        auto signature = std::make_shared<codegen::FunctionSignature>(
            fusion->fusedFunctionName, argTypes, e.dataType->GetId());
        auto fused = VectorFunction::Find(signature, context->queryConfigRef());
        if (fused != nullptr) {
            FunctionInputs inputs(*this, nullptr);
            for (const auto *arg : fusion->concatWs->arguments) {
                inputs.Add(*arg);
            }
            BaseVector *result = nullptr;
            inputs.Apply(*fused, e.dataType, result);
            inputValues_.push(result);
            return;
        }
    }

    if (e.funcName == "get_struct_field" && TryProjectArrayStructField(e)) {
        return;
    }
    if (e.funcName == "size" && TryCountArrayFilter(e)) {
        return;
    }
    if (e.funcName == "element_at" && TrySelectFirstArrayFilter(e)) {
        return;
    }
    const bool needQueryConfig = (e.funcName == "spark_partition_id" || e.funcName == "uuid" || e.funcName == "rand");
    FunctionInputs inputs(*this, needQueryConfig ? nullptr : e.vectorFunction.get());
    for (auto arg : e.arguments) {
        inputs.Add(*arg);
    }
    if (e.funcName == "array") {
        context->setInputParamsNUms(e.arguments.size());
    }
    BaseVector *result = nullptr;
    auto resolved = e.vectorFunction;
    if (resolved == nullptr || needQueryConfig) {
        std::vector<DataTypeId> argTypes(e.arguments.size());
        std::transform(e.arguments.begin(), e.arguments.end(), argTypes.begin(),
            [](Expr *expr) -> DataTypeId { return expr->GetReturnTypeId(); });
        auto signature = std::make_shared<codegen::FunctionSignature>(e.funcName, argTypes, e.dataType->GetId());
        resolved = VectorFunction::Find(signature, e.constantInputs, context->queryConfigRef());
        if (resolved == nullptr) {
            resolved = VectorFunction::Find(signature, context->queryConfigRef());
        }
        if (resolved != nullptr) {
            const_cast<FuncExpr &>(e).vectorFunction = resolved;
        } else if (e.vectorFunction != nullptr && !needQueryConfig) {
            resolved = e.vectorFunction;
        } else {
            OMNI_THROW("Vectorization Error:", "Vector function not found for function: " + e.funcName);
        }
    }
    
    // to_json needs the input argument's DataType (carrying struct field names) so it can
    // emit real field names instead of field0/field1. The Apply interface only passes the
    // output type, so stash the input type on the context for ToJson to read.
    if (e.funcName == "to_json" && !e.arguments.empty()) {
        context->SetToJsonInputType(e.arguments[0]->dataType.get());
    }

    inputs.Apply(*resolved, e.dataType, result);
    inputValues_.push(result);
}

void ExprEval::Visit(const SwitchExpr &e) {}

BaseVector *ExprEval::LambdaParameter(const ParamRefExpr &e) const
{
    auto it = paramNameToIdxMap.find(e.paramName_);
    if (it == paramNameToIdxMap.end() || it->second < 0 ||
        it->second >= static_cast<int32_t>(lambdaParams_.size())) {
        OMNI_THROW("VECTORIZATION_ERROR:", "Lambda parameter is unavailable: " + e.paramName_);
    }
    return lambdaParams_[it->second];
}

void ExprEval::Visit(const ParamRefExpr &e)
{
    auto *paramVec = LambdaParameter(e);
    if (context->hasFilter) {
        inputValues_.push(ExpandCapture(paramVec, SelectedInputRows()));
        return;
    }
    auto *result = paramVec->Slice(0, paramVec->GetSize());
    if (result == nullptr && borrowLambdaInputs_) {
        result = VectorHelper::SliceVector(paramVec, 0, paramVec->GetSize());
        if (paramVec->GetEncoding() == OMNI_ENCODING_CONST) {
            result->SetNulls(0, paramVec->GetNullsBuffer(), paramVec->GetSize());
        }
    }
    inputValues_.push(result != nullptr ? result : paramVec);
}

void ExprEval::Visit(const LambdaExpr &e) {
    context->SetCurrentLambda(&e);
}

void ExprEval::VisitExpr(const Expr &e)
{
    borrowedFields_.clear();
    selectedInputRows_.reset();
    e.Accept(*this);
}

BaseVector *ExprEval::GetResult()
{
    auto result = inputValues_.top();
    inputValues_.pop();
    return result;
}

int32_t ExprEval::GetRowCount() const
{
    return rowSize;
}
}
