/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2020-2021. All rights reserved.
 */

#include "topn.h"
#include <vector>
#include "vector/vector_helper.h"
#include "operator/util/operator_util.h"
#include "operator/omni_id_type_vector_traits.h"
#include "util/type_util.h"

namespace omniruntime {
namespace op {
using namespace omniruntime::vec;
using namespace std;

TopNOperatorFactory::TopNOperatorFactory(const type::DataTypes &sourceTypes, int32_t limit, int32_t offset,
    int32_t *sortCols, int32_t *sortAscendings, int32_t *sortNullFirsts, int32_t sortColCount)
    : sourceTypes(sourceTypes), limit(limit), offset(offset), sortColCount(sortColCount)
{
    this->sortCols.insert(this->sortCols.end(), sortCols, sortCols + sortColCount);
    this->sortAscendings.insert(this->sortAscendings.end(), sortAscendings, sortAscendings + sortColCount);
    this->sortNullFirsts.insert(this->sortNullFirsts.end(), sortNullFirsts, sortNullFirsts + sortColCount);
}

TopNOperatorFactory::TopNOperatorFactory(const type::DataTypes &sourceTypes, int32_t limit, int32_t offset,
                                         std::vector<int32_t> sortCols, std::vector<int32_t> sortAscendings, std::vector<int32_t> sortNullFirsts, int32_t sortColCount)
    : sourceTypes(sourceTypes), limit(limit), offset(offset), sortCols(sortCols),
      sortAscendings(sortAscendings), sortNullFirsts(sortNullFirsts), sortColCount(sortColCount) {}

TopNOperatorFactory::~TopNOperatorFactory() = default;

Operator *TopNOperatorFactory::CreateOperator(omniruntime::mem::OmniTaskMemoryPool *pool)
{
    return new TopNOperator(pool, sourceTypes, limit, offset, sortCols, sortAscendings, sortNullFirsts, sortColCount);
}

TopNOperator::TopNOperator(omniruntime::mem::OmniTaskMemoryPool *pool, const type::DataTypes &sourceTypes,
    int32_t limit, int32_t offset, std::vector<int32_t> &sortCols, std::vector<int32_t> &sortAscendings,
    std::vector<int32_t> &sortNullFirsts, int32_t sortColCount)
    : Operator(pool),
      sourceTypes(sourceTypes),
      sourceTypesCount(this->sourceTypes.GetSize()),
      sortCols(sortCols),
      limit(limit),
      offset(offset),
      sortAscendings(sortAscendings),
      sortNullFirsts(sortNullFirsts),
      sortColCount(sortColCount)
{
    int32_t eachRowSize = OperatorUtil::GetRowSize(sourceTypes.Get());
    maxRowCount = OperatorUtil::GetMaxRowCount(eachRowSize);
}

TopNOperator::~TopNOperator()
{
    for (const auto &item : singleRowVectorBatchSet) {
        VectorHelper::FreeVecBatch(item);
    }
    resultVectorBatchList.clear();
}

void TopNOperator::ReconcilePhysicalInputTypes(const VectorBatch *vectorBatch)
{
    auto declaredIds = sourceTypes.GetIds();
    bool hasPhysicalTypeCorrection = false;
    auto physicalTypes = sourceTypes.Get();
    const auto isI64Storage = [](type::DataTypeId id) {
        return id == type::OMNI_LONG || id == type::OMNI_DECIMAL64;
    };
    for (int32_t col = 0; col < sourceTypesCount; ++col) {
        const auto declared = static_cast<type::DataTypeId>(declaredIds[col]);
        const auto actual = vectorBatch->Get(col)->GetTypeId();
        const auto isStringStorage = [](type::DataTypeId id) {
            return id == type::OMNI_VARCHAR || id == type::OMNI_CHAR || id == type::OMNI_STRING_VIEW;
        };
        if (actual != declared && isStringStorage(declared) && isStringStorage(actual)) {
            const bool hasStringView =
                declared == type::OMNI_STRING_VIEW || actual == type::OMNI_STRING_VIEW;
            if (!hasStringView) {
                // CHAR and VARCHAR share the LargeStringContainer layout. Keep
                // the plan's stable physical output type so rows retained from
                // different input batches are materialized consistently.
                continue;
            }
            if (!pq.empty()) {
                OMNI_THROW("TopN Error:", "StringView storage changed after TopN retained rows at column " +
                    std::to_string(col) + ": retained=" + std::to_string(declared) +
                    ", input=" + std::to_string(actual));
            }
            // The first batch establishes the only safe retained-row layout for
            // a type-26 column. A later non-SV batch must be explicitly
            // materialized before it reaches TopN rather than silently using a
            // VARCHAR comparator on StringView descriptors.
            physicalTypes[col] = actual == type::OMNI_STRING_VIEW ? type::StringViewType() :
                (actual == type::OMNI_CHAR ? type::CharType() : type::VarcharType());
            hasPhysicalTypeCorrection = true;
        } else if (isI64Storage(actual) && isI64Storage(declared) && !pq.empty()) {
            // Both vectors store unscaled int64_t values. Once rows are retained,
            // sourceTypes (also referenced by heap comparators) must stay stable.
            // Copy the new batch through the retained physical type instead.
            continue;
        } else if (actual == type::OMNI_LONG && declared == type::OMNI_DECIMAL64) {
            // Partial decimal aggregate state is physically an unscaled i64.
            // Preserve that physical state while TopN retains rows; treating it
            // as DECIMAL64 changes the vector interpretation at the next native
            // operator.
            physicalTypes[col] = type::LongType();
            hasPhysicalTypeCorrection = true;
        } else if (actual == type::OMNI_INT && declared == type::OMNI_DATE32) {
            // A native CASE/COALESCE over DateType can preserve Spark's logical
            // date schema while materializing the day count in an INT vector.
            // TopN owns retained rows, therefore it must copy and compare the
            // producer's physical i32 vector rather than cast it to Date32
            // storage at this boundary.  The surrounding plan still owns the
            // logical DateType interpretation.
            physicalTypes[col] = type::IntType();
            hasPhysicalTypeCorrection = true;
        } else if (actual == type::OMNI_DECIMAL64 && declared == type::OMNI_LONG) {
            // Some aggregate expressions retain their DECIMAL64 vector while
            // the enclosing logical schema has already exposed the unscaled
            // result as BIGINT.  DECIMAL64 is still an i64, but its native
            // vector identity controls allocation and copy dispatch, so retain
            // the producer's physical representation in TopN.
            physicalTypes[col] = type::Decimal64Type();
            hasPhysicalTypeCorrection = true;
        } else if (actual != declared) {
            OMNI_THROW("TopN Error:", "input physical type does not match its plan schema at column " +
                std::to_string(col) + ": declared=" + std::to_string(declared) +
                ", actual=" + std::to_string(actual));
        }
    }
    if (hasPhysicalTypeCorrection) {
        sourceTypes = type::DataTypes(physicalTypes);
        const int32_t eachRowSize = OperatorUtil::GetRowSize(sourceTypes.Get());
        maxRowCount = OperatorUtil::GetMaxRowCount(eachRowSize);
    }
}

int CompareVectorBatch(int32_t leftPosition, omniruntime::vec::VectorBatch *left, int32_t rightPosition,
    omniruntime::vec::VectorBatch *right, int32_t sortColCount, const int32_t *sortCols, const int32_t *sourceTypeIds,
    const int32_t *sortAscendings, const int32_t *sortNullFirsts)
{
    int compare = 0;

    for (int i = 0; i < sortColCount; ++i) {
        int32_t sortCol = sortCols[i];
        int32_t colTypeId = sourceTypeIds[sortCol];

        BaseVector *leftVector = left->Get(sortCol);
        BaseVector *rightVector = right->Get(sortCol);

        // TopN retains rows across input batches.  Do not reinterpret a later
        // batch through the retained batch's schema: report the exact physical
        // disagreement before the comparator can dereference incompatible
        // storage.
        const auto isVarcharStorage = [](int32_t typeId) {
            return typeId == type::OMNI_VARCHAR || typeId == type::OMNI_CHAR;
        };
        const auto isI64Storage = [](int32_t typeId) {
            return typeId == type::OMNI_LONG || typeId == type::OMNI_DECIMAL64;
        };
        if (isVarcharStorage(colTypeId) && isVarcharStorage(leftVector->GetTypeId()) &&
            isVarcharStorage(rightVector->GetTypeId())) {
            // CHAR and VARCHAR have identical vector storage. TopN's retained
            // row uses the plan's canonical type, while a later producer may
            // still tag a compatible batch as CHAR.
            compare = OperatorUtil::CompareNull(
                leftVector, leftPosition, rightVector, rightPosition, sortNullFirsts[i]);
            if (compare == OperatorUtil::COMPARE_STATUS_OTHER) {
                compare = OperatorUtil::CompareVarchar(leftVector, leftPosition, rightVector, rightPosition);
                if (sortAscendings[i] == 0) {
                    compare = -compare;
                }
            }
            if (compare != OperatorUtil::COMPARE_STATUS_EQUAL) {
                break;
            }
            continue;
        }
        const bool compatibleI64 = isI64Storage(colTypeId) &&
            isI64Storage(leftVector->GetTypeId()) && isI64Storage(rightVector->GetTypeId());
        if (!compatibleI64 &&
            (leftVector->GetTypeId() != colTypeId || rightVector->GetTypeId() != colTypeId)) {
            OMNI_THROW("TopN Error:", "sort column physical type mismatch at column " +
                std::to_string(sortCol) + ": expected=" + std::to_string(colTypeId) +
                ", left=" + std::to_string(leftVector->GetTypeId()) +
                ", right=" + std::to_string(rightVector->GetTypeId()));
        }

        compare = OperatorUtil::CompareNull(leftVector, leftPosition, rightVector, rightPosition, sortNullFirsts[i]);
        if (compare == OperatorUtil::COMPARE_STATUS_GREATER_THAN || compare == OperatorUtil::COMPARE_STATUS_LESS_THAN) {
            break;
        } else if (compare == OperatorUtil::COMPARE_STATUS_EQUAL) {
            continue;
        }

        compare =
            OperatorUtil::CompareVectorAtPosition(colTypeId, leftVector, leftPosition, rightVector, rightPosition, sortNullFirsts[i] == 1);
        if (sortAscendings[i] == 0) {
            compare = -compare;
        }

        if (compare != 0) {
            break;
        }
    }
    return compare;
}

int32_t TopNOperator::AddInput(VectorBatch *vectorBatch)
{
    if (vectorBatch->GetRowCount() <= 0) {
        VectorHelper::FreeVecBatch(vectorBatch);
        ResetInputVecBatch();
        return 0;
    }

    ReconcilePhysicalInputTypes(vectorBatch);
    auto typeIds = sourceTypes.GetIds();
    int32_t position = 0;
    for (; (static_cast<int32_t>(pq.size()) < limit) && (position < vectorBatch->GetRowCount()); ++position) {
        VectorBatch *singleRowVecBatch = CreateSingleRowVecBatch(vectorBatch, position);
        pq.emplace(typeIds, sortCols.data(), sortAscendings.data(), sortNullFirsts.data(), sortColCount,
            singleRowVecBatch);
        singleRowVectorBatchSet.insert(singleRowVecBatch);
    }
    for (; position < vectorBatch->GetRowCount(); ++position) {
        VectorBatch *top = pq.top().GetVecBatch();
        if (CompareVectorBatch(position, vectorBatch, 0, top, sortColCount, sortCols.data(), typeIds,
            sortAscendings.data(), sortNullFirsts.data()) < 0) {
            pq.pop();
            UpdateSingleRowVectorBatch(vectorBatch, top, position);
            pq.emplace(typeIds, sortCols.data(), sortAscendings.data(), sortNullFirsts.data(), sortColCount, top);
        }
    }
    VectorHelper::FreeVecBatch(vectorBatch);
    ResetInputVecBatch();
    SetStatus(OMNI_STATUS_NORMAL);
    return 0;
}

template <type::DataTypeId typeId>
static void ALWAYS_INLINE SetValueForSingleRowVecBatch(VectorBatch *singleRowVecBatch, int32_t colIndex,
    BaseVector *vector, int32_t position)
{
    using Type = typename NativeAndVectorType<typeId>::type;
    using Vector = typename NativeAndVectorType<typeId>::vector;
    using DictVector = typename NativeAndVectorType<typeId>::dictVector;

    auto resultVector = static_cast<Vector *>(singleRowVecBatch->Get(colIndex));
    if (vector->IsNull(position)) {
        resultVector->SetNull(0);
        return;
    }

    Type value;
    if (vector->GetEncoding() == OMNI_DICTIONARY) {
        value = (static_cast<DictVector *>(vector))->GetValue(position);
    } else if (vector->GetEncoding() == OMNI_ENCODING_CONST) {
        value = (static_cast<ConstVector<Type> *>(vector))->GetConstValue();
    } else {
        value = (static_cast<Vector *>(vector))->GetValue(position);
    }
    resultVector->SetNotNull(0);
    resultVector->SetValue(0, value);
}

static void ALWAYS_INLINE SetVarCharForSingleRowVecBatch(VectorBatch *singleRowVecBatch, int32_t colIndex,
    BaseVector *vector, int32_t position)
{
    using VarcharVector = Vector<LargeStringContainer<std::string_view>>;
    using VarcharDictVector = Vector<DictionaryContainer<std::string_view>>;

    auto resultVector = static_cast<VarcharVector *>(singleRowVecBatch->Get(colIndex));
    // we just need to set value null
    if (vector->IsNull(position)) {
        resultVector->SetNull(0);
        return;
    }

    std::string_view value;
    if (vector->GetEncoding() == OMNI_DICTIONARY) {
        value = static_cast<VarcharDictVector *>(vector)->GetValue(position);
    } else if (vector->GetEncoding() == OMNI_ENCODING_CONST) {
        value = static_cast<ConstVector<std::string_view> *>(vector)->GetConstValue();
    } else {
        value = static_cast<VarcharVector *>(vector)->GetValue(position);
    }
    resultVector->SetNotNull(0);
    resultVector->SetValue(0, value);
}

static void ALWAYS_INLINE SetArrayForSingleRowVecBatch(VectorBatch *singleRowVecBatch, int32_t colIndex,
    BaseVector *vector, int32_t position)
{
    auto resultVector = static_cast<ArrayVector *>(singleRowVecBatch->Get(colIndex));
    if (vector->IsNull(position)) {
        resultVector->SetNull(0);
        return;
    }
    auto value = static_cast<ArrayVector *>(vector)->GetValue(position);
    resultVector->SetNotNull(0);
    resultVector->SetValue(0, value);
}

static void ALWAYS_INLINE SetMapForSingleRowVecBatch(VectorBatch *singleRowVecBatch, int32_t colIndex,
    BaseVector *vector, int32_t position)
{
    auto resultVector = static_cast<MapVector *>(singleRowVecBatch->Get(colIndex));
    if (vector->IsNull(position)) {
        resultVector->SetNull(0);
        return;
    }
    auto value = static_cast<MapVector *>(vector)->Slice(position, 1, false);
    resultVector->SetNotNull(0);
    resultVector->SetValue(0, value);
}

static void ALWAYS_INLINE SetStructForSingleRowVecBatch(VectorBatch *singleRowVecBatch, int32_t colIndex,
    BaseVector *vector, int32_t position)
{
    auto resultVector = static_cast<RowVector *>(singleRowVecBatch->Get(colIndex));
    if (vector->IsNull(position)) {
        resultVector->SetNull(0);
        return;
    }
    auto value = static_cast<RowVector *>(vector)->Slice(position, 1, false);
    resultVector->SetNotNull(0);
    resultVector->SetValue(0, value);
}

static ALWAYS_INLINE BaseVector *CreateComplexVectorForSingleRow(DataType *dataType, BaseVector *vector,
    int32_t position);

void TopNOperator::UpdateSingleRowVectorBatch(VectorBatch *vectorBatch, VectorBatch *singleRowVecBatch,
    int32_t position) const
{
    auto typeIds = sourceTypes.GetIds();
    for (int i = 0; i < sourceTypesCount; ++i) {
        BaseVector *vector = vectorBatch->Get(i);
        switch (typeIds[i]) {
            case OMNI_BOOLEAN:
                SetValueForSingleRowVecBatch<OMNI_BOOLEAN>(singleRowVecBatch, i, vector, position);
                break;
            case OMNI_INT:
            case OMNI_DATE32:
                SetValueForSingleRowVecBatch<OMNI_INT>(singleRowVecBatch, i, vector, position);
                break;
            case OMNI_SHORT:
                SetValueForSingleRowVecBatch<OMNI_SHORT>(singleRowVecBatch, i, vector, position);
                break;
            case OMNI_LONG:
            case OMNI_TIMESTAMP:
            case OMNI_DECIMAL64:
                SetValueForSingleRowVecBatch<OMNI_LONG>(singleRowVecBatch, i, vector, position);
                break;
            case OMNI_DOUBLE:
                SetValueForSingleRowVecBatch<OMNI_DOUBLE>(singleRowVecBatch, i, vector, position);
                break;
            case OMNI_FLOAT:
                SetValueForSingleRowVecBatch<OMNI_FLOAT>(singleRowVecBatch, i, vector, position);
                break;
            case OMNI_VARCHAR:
            case OMNI_CHAR: {
                SetVarCharForSingleRowVecBatch(singleRowVecBatch, i, vector, position);
                break;
            }
            case OMNI_STRING_VIEW:
                // TopN keeps the current worst rows in one-row batches.  When a
                // later StringView key replaces a heap entry, copy its 16-byte
                // descriptor through the StringView vector API (not the
                // VARCHAR container path).  Omitting this case left the old
                // descriptor in place, so correct comparisons still produced
                // an arbitrary top-N result after the first replacement.
                SetValueForSingleRowVecBatch<OMNI_STRING_VIEW>(singleRowVecBatch, i, vector, position);
                break;
            case OMNI_DECIMAL128:
                SetValueForSingleRowVecBatch<OMNI_DECIMAL128>(singleRowVecBatch, i, vector, position);
                break;
            case OMNI_BYTE:
                SetValueForSingleRowVecBatch<OMNI_BYTE>(singleRowVecBatch, i, vector, position);
                break;
            case OMNI_VARBINARY:
                SetValueForSingleRowVecBatch<OMNI_VARBINARY>(singleRowVecBatch, i, vector, position);
                break;
            case OMNI_ARRAY:
            case OMNI_MAP:
            case OMNI_ROW: {
                auto dataType = sourceTypes.GetType(i);
                auto replacement = CreateComplexVectorForSingleRow(dataType.get(), vector, position);
                delete singleRowVecBatch->Get(i);
                singleRowVecBatch->SetVector(i, replacement);
                break;
            }
            default:
                break;
        }
    }
}

template <type::DataTypeId typeId>
static void ALWAYS_INLINE SetVectorForSingleRowVecBatch(omniruntime::vec::VectorBatch *singleRowVecBatch,
    BaseVector *vector, int32_t position)
{
    using Type = typename NativeAndVectorType<typeId>::type;
    using Vector = typename NativeAndVectorType<typeId>::vector;
    using DictVector = typename NativeAndVectorType<typeId>::dictVector;

    // Each retained row is its own batch: size string content to the value instead of the
    // 32KB default, which otherwise costs 32KB per row per string column.
    if (vector->IsNull(position)) {
        auto flatVector = VectorHelper::CreateFlatVector<typeId>(vector->GetPool(), 1, 1);
        (static_cast<Vector *>(flatVector))->SetNull(0);
        singleRowVecBatch->Append(flatVector);
        return;
    }
    Type value;
    if (vector->GetEncoding() == OMNI_DICTIONARY) {
        value = (static_cast<DictVector *>(vector))->GetValue(position);
    } else if (vector->GetEncoding() == OMNI_ENCODING_CONST) {
        value = (static_cast<ConstVector<Type> *>(vector))->GetConstValue();
    } else {
        value = (static_cast<Vector *>(vector))->GetValue(position);
    }
    int32_t capacityInBytes = 1;
    if constexpr (std::is_same_v<Type, std::string_view>) {
        capacityInBytes = std::max<int32_t>(1, static_cast<int32_t>(value.size()));
    }
    auto flatVector = VectorHelper::CreateFlatVector<typeId>(vector->GetPool(), 1, capacityInBytes);
    (static_cast<Vector *>(flatVector))->SetValue(0, value);
    singleRowVecBatch->Append(flatVector);
}

static ALWAYS_INLINE  BaseVector *CreateComplexVectorForSingleRow(DataType *dataType, BaseVector *vector,
    int32_t position)
{
    auto complexVector = VectorHelper::CreateComplexVector(vector->GetPool(), dataType, 1);
    DataTypeId dataTypeId = dataType->GetId();
    if (vector->IsNull(position)) {
        if (dataTypeId == OMNI_ARRAY) {
            (static_cast<ArrayVector *>(complexVector))->SetNull(0);
        } else if (dataTypeId == OMNI_MAP) {
            (static_cast<MapVector *>(complexVector))->SetNull(0);
        } else if (dataTypeId == OMNI_ROW) {
            (static_cast<RowVector *>(complexVector))->SetNull(0);
        } else {
            throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR",
                "Can not handle this type " + std::to_string(dataTypeId));
        }
    } else {
        if (dataTypeId == OMNI_ARRAY) {
            BaseVector* value = (static_cast<ArrayVector *>(vector))->GetValue(position);
            (static_cast<ArrayVector *>(complexVector))->SetValue(0, value);
            delete value;
        } else if (dataTypeId == OMNI_MAP) {
            auto mapVector = static_cast<MapVector *>(vector)->Slice(position, 1, false);
            static_cast<MapVector *>(complexVector)->SetValue(0, mapVector);
            delete mapVector;
        } else if (dataTypeId == OMNI_ROW) {
            auto rowVector = static_cast<RowVector *>(vector)->Slice(position, 1, false);
            static_cast<RowVector *>(complexVector)->SetValue(0, rowVector);
            delete rowVector;
        } else {
            throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR",
                "Can not handle this type " + std::to_string(dataTypeId));
        }
    }
    return complexVector;
}

static void ALWAYS_INLINE SetComplexVectorForSingleRowVecBatch(DataType* dataType,
    omniruntime::vec::VectorBatch *singleRowVecBatch, BaseVector *vector, int32_t position)
{
    auto complexVector = CreateComplexVectorForSingleRow(dataType, vector, position);
    singleRowVecBatch->Append(complexVector);
}

VectorBatch *TopNOperator::CreateSingleRowVecBatch(VectorBatch *vectorBatch, int32_t position) const
{
    auto typeIds = sourceTypes.GetIds();
    auto singleRowVecBatch = std::make_unique<VectorBatch>(1);
    auto singleRowVecBatchPtr = singleRowVecBatch.get();
    for (int i = 0; i < sourceTypesCount; ++i) {
        BaseVector *vector = vectorBatch->Get(i);
        switch (typeIds[i]) {
            case OMNI_ARRAY:
            case OMNI_MAP:
            case OMNI_ROW: {
                auto dataType = sourceTypes.GetType(i);
                SetComplexVectorForSingleRowVecBatch(dataType.get(), singleRowVecBatchPtr, vector, position);
                break;
            }
            default:
                DYNAMIC_TYPE_DISPATCH(SetVectorForSingleRowVecBatch, typeIds[i], singleRowVecBatchPtr, vector, position);
                break;
        }
    }

    return singleRowVecBatch.release();
}

template <type::DataTypeId typeId>
static void ALWAYS_INLINE SetValueForVector(BaseVector *pqVector, BaseVector *tmpVector, int64_t index)
{
    using Vector = typename NativeAndVectorType<typeId>::vector;

    auto value = (static_cast<Vector *>(pqVector))->GetValue(0);
    (static_cast<Vector *>(tmpVector))->SetValue(index, value);
}

void TopNOperator::FillResultVectorBatchList()
{
    totalRowCount = static_cast<int64_t>(pq.size()) - offset;
    if (totalRowCount < 0) {
        return;
    }
    resultVectorBatchList.resize(totalRowCount);
    for (int64_t i = totalRowCount; i > 0; i--) {
        resultVectorBatchList[i - 1] = pq.top().GetVecBatch();
        pq.pop();
    }
}

int32_t TopNOperator::GetOutput(VectorBatch **outputVecBatch)
{
    if (!noMoreInput_) {
        SetStatus(OMNI_STATUS_NORMAL);
        return 0;
    }
    if (isFinished()) {
        return 0;
    }
    if (!hasFilledResult) {
        if (pq.empty()) {
            SetStatus(OMNI_STATUS_FINISHED);
            return 0;
        }
        FillResultVectorBatchList();
        if (resultVectorBatchList.empty()) {
            SetStatus(OMNI_STATUS_FINISHED);
            return 0;
        }
        hasFilledResult = true;
    }
    int64_t rowCount = std::min(maxRowCount, totalRowCount - outputtedRowCount);
    auto resultVecBatch = std::make_unique<VectorBatch>(rowCount);
    auto resultVecBatchPtr = resultVecBatch.get();
    omniruntime::vec::VectorHelper::AppendVectors(resultVecBatchPtr, sourceTypes, rowCount, this->pool());
    auto typeIds = sourceTypes.GetIds();
    for (int64_t i = 0; i < rowCount; i++) {
        VectorBatch *singleVecBatch = resultVectorBatchList[i + outputtedRowCount];
        for (int j = 0; j < sourceTypesCount; ++j) {
            BaseVector *singleVector = singleVecBatch->Get(j);
            BaseVector *resultVector = resultVecBatchPtr->Get(j);
            switch (typeIds[j]) {
                case OMNI_CHAR:
                case OMNI_VARCHAR:
                    SetVarcharValueForVectorBatch(i, singleVector, resultVector);
                    break;
                case OMNI_ARRAY:
                    SetArrayValueForVectorBatch(i, singleVector, resultVector);
                    break;
                case OMNI_MAP:
                    SetMapValueForVectorBatch(i, singleVector, resultVector);
                    break;
                case OMNI_ROW:
                    SetRowValueForVectorBatch(i, singleVector, resultVector);
                    break;
                default:
                    SetValueForVectorBatch(typeIds[j], i, singleVector, resultVector);
                    break;
            }
        }
        VectorHelper::FreeVecBatch(singleVecBatch);
        singleRowVectorBatchSet.erase(singleVecBatch);
    }
    outputtedRowCount += rowCount;
    *outputVecBatch = resultVecBatch.release();
    if (!HasNext()) {
        SetStatus(OMNI_STATUS_FINISHED);
    }
    return 0;
}

void TopNOperator::SetValueForVectorBatch(int32_t typeId, int64_t index, BaseVector *pqVector,
    BaseVector *tmpVector) const
{
    if (pqVector->IsNull(0)) {
        tmpVector->SetNull(static_cast<int32_t>(index));
        return;
    }

    DYNAMIC_TYPE_DISPATCH(SetValueForVector, typeId, pqVector, tmpVector, index);
}

void TopNOperator::SetVarcharValueForVectorBatch(int64_t rowNum, BaseVector *pqVector, BaseVector *tmpVector) const
{
    using VarcharVector = Vector<LargeStringContainer<std::string_view>>;
    if (pqVector->IsNull(0)) {
        static_cast<VarcharVector *>(tmpVector)->SetNull(static_cast<int32_t>(rowNum));
        return;
    }
    auto value = static_cast<VarcharVector *>(pqVector)->GetValue(0);
    static_cast<VarcharVector *>(tmpVector)->SetValue(static_cast<int32_t>(rowNum), value);
}

void TopNOperator::SetArrayValueForVectorBatch(int64_t rowNum, vec::BaseVector *pqVector, vec::BaseVector *tmpVector) const
{
    if (pqVector->IsNull(0)) {
        static_cast<ArrayVector *>(tmpVector)->SetNull(static_cast<int32_t>(rowNum));
        return;
    }
    auto value = static_cast<ArrayVector *>(pqVector)->GetValue(0);
    static_cast<ArrayVector *>(tmpVector)->SetValue(static_cast<int32_t>(rowNum), value);
    delete value;
}

void TopNOperator::SetMapValueForVectorBatch(int64_t rowNum, vec::BaseVector *pqVector, vec::BaseVector *tmpVector) const
{
    if (pqVector->IsNull(0)) {
        static_cast<MapVector *>(tmpVector)->SetNull(static_cast<int32_t>(rowNum));
        return;
    }
    auto mapVector = static_cast<MapVector *>(pqVector)->Slice(0, 1, false);
    static_cast<MapVector *>(tmpVector)->SetValue(static_cast<int32_t>(rowNum), mapVector);
    delete mapVector;
}

void TopNOperator::SetRowValueForVectorBatch(int64_t rowNum, vec::BaseVector *pqVector, vec::BaseVector *tmpVector) const
{
    if (pqVector->IsNull(0)) {
        static_cast<RowVector *>(tmpVector)->SetNull(static_cast<int32_t>(rowNum));
        return;
    }
    auto rowVector = static_cast<RowVector *>(pqVector)->Slice(0, 1, false);
    static_cast<RowVector *>(tmpVector)->Append(rowVector, static_cast<int32_t>(rowNum), 1);
    delete rowVector;
}

OmniStatus TopNOperator::Close()
{
    if (inputVecBatch != nullptr) {
        VectorHelper::FreeVecBatch(inputVecBatch);
        inputVecBatch = nullptr;
    }

    return OMNI_STATUS_NORMAL;
}


RowComparator::~RowComparator() = default;

const int32_t *RowComparator::GetSourceTypes() const
{
    return sourceTypes;
}

int32_t *RowComparator::GetSortAscendings() const
{
    return sortAscendings;
}

int32_t *RowComparator::GetSortNullFirsts() const
{
    return sortNullFirsts;
}

int32_t RowComparator::GetSortColCount() const
{
    return sortColCount;
}

VectorBatch *RowComparator::GetVecBatch() const
{
    return vectorBatch;
}

int32_t *RowComparator::GetSortCols() const
{
    return sortCols;
}

bool operator < (const RowComparator &left, const RowComparator &right)
{
    int compare = CompareVectorBatch(0, left.GetVecBatch(), 0, right.GetVecBatch(), left.GetSortColCount(),
        left.GetSortCols(), left.GetSourceTypes(), left.GetSortAscendings(), left.GetSortNullFirsts());
    // priority_queue is desc, return 1 means left smaller than right,so
    // priority_queue will swap. suppose output is asc,compare>0 means left bigger
    // than right so pq shouldn't swap,so return 0
    if (compare >= 0) {
        return false;
    } else {
        return true;
    }
}
} // namespace op
} // namespace omniruntime
