/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 * Description: visitor class for expressions
 */

#include "ExprEval.h"
#include "VectorFunction.h"
#include "vectorization/LambdaCapture.h"
#include "vectorization/functions/GetStructField.h"
#include "vectorization/functions/If.h"
#include "vectorization/functions/Md5ConcatWsFusion.h"
#include "vectorization/functions/SubscriptUtil.h"
#include "vector/vector_copy.h"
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
BaseVector *ColumnProjectionCopyPositionsHelper(BaseVector *colVec, int32_t *selectedRows, int32_t numSelectedRows)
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

ExprEval::ExprEval(ExecutionContext *context): context(context)
{
    // Lambda evaluation path: inherit the flattened row count set by the enclosing
    // higher-order function (transform/filter/...) before it calls Accept(). Reading
    // an uninitialized value here propagates garbage into ConstVector allocations.
    rowSize = context->GetResultRowSize();
    inputRowSize = rowSize;
}

void ExprEval::Visit(const LiteralExpr &e)
{
    if (!e.isRoot) {
        auto typeId = e.dataType->GetId();
        BaseVector *constVec = nullptr;
        switch (e.dataType->GetId()) {
            case OMNI_INT:
            case OMNI_DATE32:
                constVec = new ConstVector(e.intVal, typeId, rowSize);
                break;
            case OMNI_SHORT:
                constVec = new ConstVector(e.shortVal, typeId, rowSize);
                break;
            case OMNI_BYTE:
                constVec = new ConstVector(e.byteVal, typeId, rowSize);
                break;
            case OMNI_LONG:
            case OMNI_TIMESTAMP:
            case OMNI_DECIMAL64:
                constVec = new ConstVector(e.longVal, typeId, rowSize);
                break;
            case OMNI_DOUBLE:
                constVec = new ConstVector(e.doubleVal, typeId, rowSize);
                break;
            case OMNI_FLOAT:
                constVec = new ConstVector(e.floatVal, typeId, rowSize);
                break;
            case OMNI_BOOLEAN:
                constVec = new ConstVector(e.boolVal, typeId, rowSize);
                break;
            case OMNI_DECIMAL128: {
                Decimal128 decimal128(*e.stringVal);
                constVec = new ConstVector<Decimal128>(decimal128, typeId, rowSize);
                break;
            }
            case OMNI_VARCHAR:
            case OMNI_CHAR:
            case OMNI_VARBINARY:
                constVec = new ConstVector(std::string_view(*e.stringVal), typeId, rowSize);
                break;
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
            default: LogError("Do not support such vector type %d", typeIds[e.dataType->GetId()]);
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

BaseVector *ProjectStructField(const FieldExpr &field, const std::vector<BaseVector *> &inputs,
    const int32_t *selectedRows, int32_t rowCount)
{
    std::vector<const FieldExpr *> path;
    const Expr *expression = &field;
    while (expression != nullptr) {
        const auto *step = dynamic_cast<const FieldExpr *>(expression);
        if (step == nullptr) {
            OMNI_THROW("Express Error:", "Struct field parent must be a field reference");
        }
        path.push_back(step);
        expression = step->input;
    }

    auto rootIndex = path.back()->colVal;
    if (rootIndex < 0 || rootIndex >= static_cast<int32_t>(inputs.size()) || inputs[rootIndex] == nullptr) {
        OMNI_THROW("Express Error:", "Struct field root is outside the input batch");
    }
    auto *column = inputs[rootIndex];
    const auto inputRowCount = column->GetSize();
    column->SetIsField(true);
    std::vector<RowVector *> nullableParents;
    for (auto step = path.rbegin() + 1; step != path.rend(); ++step) {
        auto *parent = dynamic_cast<RowVector *>(column);
        auto childIndex = (*step)->colVal;
        if (parent == nullptr || childIndex < 0 || childIndex >= parent->ChildSize()) {
            OMNI_THROW("Express Error:", "Invalid Struct child field reference");
        }
        if (parent->HasNull()) {
            nullableParents.push_back(parent);
        }
        column = parent->ChildAt(childIndex).get();
        if (column == nullptr || column->GetSize() < inputRowCount) {
            OMNI_THROW("Express Error:", "Struct child vector does not match its parent row count");
        }
    }

    if (rowCount < 0 || rowCount > inputRowCount) {
        OMNI_THROW("Express Error:", "Invalid Struct projection row count");
    }
    if (rowCount == 0) {
        return VectorHelper::CreateComplexVector(field.GetReturnType().get(), 0);
    }
    if (selectedRows == nullptr && nullableParents.empty()) {
        // Normal aggregation path: share the scalar child's value buffer rather
        // than slicing/copying every child in its enclosing Struct.
        auto *result = VectorHelper::SliceVector(column, 0, rowCount);
        result->SetDataType(field.GetReturnType());
        // The slice is a newly allocated vector object owned by this
        // projection.  Do not inherit the caller-owned field marker from the
        // source child, otherwise legacy consumers will skip releasing it.
        result->SetIsField(false);
        return result;
    }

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
    auto typeId = field.GetReturnTypeId();
    if (typeId != OMNI_ROW && typeId != OMNI_ARRAY && typeId != OMNI_MAP) {
        // Materialize only the selected scalar field, with its declared type.
        // This also handles Const/Dictionary vectors without passing -1 to
        // CopyPositions implementations that do not support it.
        std::unique_ptr<BaseVector> result(
            VectorHelper::CreateComplexVector(field.GetReturnType().get(), rowCount));
        for (int32_t row = 0; row < rowCount; ++row) {
            if (positions[row] == -1 || column->IsNull(positions[row])) {
                VectorHelper::SetNull(result.get(), row);
            } else {
                VectorHelper::CopyValue(column, positions[row], result.get(), row);
            }
        }
        return result.release();
    }
    // CopyPositions gives complex results independent null masks. Keep every
    // source index valid (RowVector does not accept -1), then mask parent NULLs.
    std::vector<int32_t> sourcePositions(rowCount);
    for (int32_t row = 0; row < rowCount; ++row) {
        sourcePositions[row] = selectedRows == nullptr ? row : selectedRows[row];
    }
    std::unique_ptr<BaseVector> result(column->CopyPositions(sourcePositions.data(), 0, rowCount));
    if (result == nullptr) {
        OMNI_THROW("Express Error:", "Unsupported Struct child vector encoding");
    }
    result->SetDataType(field.GetReturnType());
    for (int32_t row = 0; row < rowCount; ++row) {
        if (positions[row] == -1) {
            result->SetNull(row);
        }
    }
    return result.release();
}

void ExprEval::Visit(const FieldExpr &e)
{
    const auto &availableVectors = vecBatch_.empty() ? capturedParams_ : vecBatch_;
    if (e.input != nullptr) {
        std::vector<int32_t> fieldPath;
        int32_t rootIndex = -1;
        if (GetLambdaFieldPath(&e, rootIndex, fieldPath) &&
            rootIndex >= 0 && rootIndex < static_cast<int32_t>(capturedRootPaths_.size()) &&
            !fieldPath.empty()) {
            const auto &rootPaths = capturedRootPaths_[rootIndex];
            for (size_t slot = 0; slot < rootPaths.size(); ++slot) {
                if (rootPaths[slot] != fieldPath ||
                    slot >= capturedRootVectors_[rootIndex].size() ||
                    capturedRootVectors_[rootIndex][slot] == nullptr) {
                    continue;
                }
                auto *captured = capturedRootVectors_[rootIndex][slot];
                if (context->hasFilter) {
                    inputValues_.push(ExpandCapture(captured, SelectedInputRows()));
                    return;
                }
                auto *projected = captured->GetEncoding() == OMNI_ENCODING_CONST
                    ? ExpandCapture(captured, std::vector<int32_t>(rowSize, 0))
                    : captured->Slice(0, rowSize);
                if (projected == nullptr) {
                    std::vector<int32_t> positions(rowSize);
                    for (int32_t row = 0; row < rowSize; ++row) positions[row] = row;
                    projected = ExpandCapture(captured, positions);
                }
                inputValues_.push(projected);
                return;
            }
        }
        if (context->hasFilter) {
            std::vector<int32_t> selectedRows;
            selectedRows.reserve(rowSize);
            auto *isSelected = context->GetIsSelectRow();
            for (int32_t row = 0; row < inputRowSize; ++row) {
                if (isSelected[row]) {
                    selectedRows.push_back(row);
                }
            }
            inputValues_.push(ProjectStructField(e, availableVectors, selectedRows.data(),
                static_cast<int32_t>(selectedRows.size())));
        } else {
            inputValues_.push(ProjectStructField(e, availableVectors, nullptr, rowSize));
        }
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
        auto isSelect = context->GetIsSelectRow();
        int selectRow[inputRowSize] = {-1};
        int selectSize = 0;
        for (int i = 0; i < inputRowSize; i++) {
            if (isSelect[i]) {
                selectRow[selectSize] = i;
                ++selectSize;
            }
        }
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
    : evaluator_(evaluator), function_(function == nullptr || evaluator.vecBatch_.empty() ||
        !evaluator.lambdaParams_.empty() || !evaluator.capturedParams_.empty() ||
        !evaluator.capturedRootPaths_.empty() ? nullptr : function->AsReadOnly())
{
    // Lambda parameters/captures retain their existing ownership and row mapping.
}

void ExprEval::FunctionInputs::Add(const Expr &expression)
{
    if (function_ != nullptr && expression.GetType() == ExprType::FIELD_E) {
        if (auto *input = evaluator_.BorrowField(static_cast<const FieldExpr &>(expression))) {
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
    const auto type = field.GetReturnTypeId();
    if ((type != OMNI_ARRAY && type != OMNI_MAP && type != OMNI_ROW) ||
        vecBatch_.empty() || !capturedRootPaths_.empty()) {
        return nullptr;
    }
    if (field.input == nullptr && !context->hasFilter && field.colVal >= 0 &&
        field.colVal < static_cast<int32_t>(vecBatch_.size())) {
        auto *input = vecBatch_[field.colVal];
        if (input != nullptr && input->GetSize() == rowSize) return input;
    }
    // Match the normal field projection's colVal path. Lambda capture remapping
    // and non-field parents keep their existing evaluation path.
    std::vector<int32_t> path;
    const auto *step = &field;
    while (step != nullptr) {
        path.push_back(step->colVal);
        if (step->input == nullptr) break;
        step = dynamic_cast<const FieldExpr *>(step->input);
        if (step == nullptr) return nullptr;
    }
    std::reverse(path.begin(), path.end());
    if (path[0] < 0 || path[0] >= static_cast<int32_t>(vecBatch_.size())) return nullptr;
    auto *column = vecBatch_[path[0]];
    if (column == nullptr || column->GetSize() < rowSize) return nullptr;
    const auto inputRows = column->GetSize();
    bool parentNulls = false;
    for (size_t depth = 1; depth < path.size(); ++depth) {
        auto *parent = dynamic_cast<RowVector *>(column);
        if (parent == nullptr || path[depth] < 0 || path[depth] >= parent->ChildSize()) return nullptr;
        parentNulls |= parent->HasNull();
        column = parent->ChildAt(path[depth]).get();
        if (column == nullptr || column->GetSize() < inputRows) return nullptr;
    }
    if (column == nullptr) return nullptr;
    if (!context->hasFilter && !parentNulls && column->GetSize() == rowSize) return column;

    // Compare actual source positions, not selection-buffer addresses: IF branch
    // scopes may reuse a buffer for a different set of selected rows.
    auto rows = context->hasFilter ? SelectedInputRows() : std::vector<int32_t>{};
    for (const auto &cached : borrowedFields_) {
        if (cached.path == path && cached.rows == rows && *cached.type == *field.GetReturnType()) {
            return cached.value.get();
        }
    }
    std::unique_ptr<BaseVector> value;
    if (field.input != nullptr) {
        value.reset(ProjectStructField(field, vecBatch_, context->hasFilter ? rows.data() : nullptr, rowSize));
    } else if (context->hasFilter) {
        value.reset(VectorHelper::CopyPositionsVector(column, rows.data(), 0, static_cast<int32_t>(rows.size())));
    } else {
        value.reset(VectorHelper::SliceVector(column, 0, rowSize));
    }
    auto *result = value.get();
    borrowedFields_.push_back({std::move(path), std::move(rows), field.GetReturnType(), std::move(value)});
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

void ExprEval::Visit(const IfExpr &e)
{
    if (rowSize == 0) {
        inputValues_.push(VectorHelper::CreateComplexVector(e.dataType.get(), 0));
        return;
    }
    e.arguments[0]->Accept(*this);
    std::unique_ptr<BaseVector> condition(GetResult());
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

std::vector<int32_t> ExprEval::SelectedInputRows() const
{
    std::vector<int32_t> rows;
    rows.reserve(rowSize);
    for (int32_t row = 0; row < inputRowSize; ++row) {
        if (!context->hasFilter || context->GetIsSelectRow()[row]) {
            rows.push_back(row);
        }
    }
    return rows;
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
    const auto inputRows = SelectedInputRows();
    auto selection = std::make_unique<bool[]>(inputRowSize);
    for (auto row : rows) {
        selection[inputRows[row]] = true;
    }
    BranchSelection scope(context, selection.get(), static_cast<int32_t>(rows.size()));
    ExprEval branch(context);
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

void ExprEval::Visit(const ParamRefExpr &e) {
    auto it = paramNameToIdxMap.find(e.paramName_);
    if (it == paramNameToIdxMap.end() || it->second < 0 ||
        it->second >= static_cast<int32_t>(lambdaParams_.size())) {
        OMNI_THROW("VECTORIZATION_ERROR:", "Lambda parameter is unavailable: " + e.paramName_);
    }
    vec::BaseVector *paramVec = lambdaParams_.at(it->second);
    if (context->hasFilter) {
        inputValues_.push(ExpandCapture(paramVec, SelectedInputRows()));
        return;
    }
    vec::BaseVector *toPush = paramVec->Slice(0, paramVec->GetSize());
    inputValues_.push(toPush != nullptr ? toPush : paramVec);
}

void ExprEval::Visit(const LambdaExpr &e) {
    context->SetCurrentLambda(&e);
}

void ExprEval::VisitExpr(const Expr &e)
{
    borrowedFields_.clear();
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
