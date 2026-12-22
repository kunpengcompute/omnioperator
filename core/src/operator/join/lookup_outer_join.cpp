/*
 * @Copyright: Copyright (c) Huawei Technologies Co., Ltd. 2022-2024. All rights reserved.
 * @Description: lookup outer join implementations
 */
#include <memory>
#include <sstream>
#include <stdexcept>
#include <vector>
#include "hash_builder.h"
#include "lookup_outer_join.h"

using namespace omniruntime::vec;
namespace omniruntime {
namespace op {
LookupOuterJoinOperatorFactory::LookupOuterJoinOperatorFactory(const type::DataTypes &probeTypes,
    int32_t *probeOutputCols, int32_t probeOutputColsCount, int32_t *buildOutputCols,
    const type::DataTypes &buildOutputTypes, HashTableVariants *hashTables)
    : buildOutputTypes(buildOutputTypes), probeTypes(probeTypes), hashTables(hashTables)
{
    this->probeOutputCols.insert(this->probeOutputCols.end(), probeOutputCols, probeOutputCols + probeOutputColsCount);
    this->buildOutputCols.insert(this->buildOutputCols.end(), buildOutputCols,
        buildOutputCols + buildOutputTypes.GetSize());
}

LookupOuterJoinOperatorFactory::LookupOuterJoinOperatorFactory(const type::DataTypes &probeTypes,
    int32_t *probeOutputCols, int32_t probeOutputColsCount, int32_t *buildOutputCols,
    const type::DataTypes &buildOutputTypes, HashTableVariants *hashTables, BuildSide buildSide)
    : buildOutputTypes(buildOutputTypes), probeTypes(probeTypes), hashTables(hashTables), buildSide(buildSide)
{
    this->probeOutputCols.insert(this->probeOutputCols.end(), probeOutputCols, probeOutputCols + probeOutputColsCount);
    this->buildOutputCols.insert(this->buildOutputCols.end(), buildOutputCols,
                                 buildOutputCols + buildOutputTypes.GetSize());
}

LookupOuterJoinOperatorFactory::~LookupOuterJoinOperatorFactory() = default;

LookupOuterJoinOperatorFactory *LookupOuterJoinOperatorFactory::CreateLookupOuterJoinOperatorFactory(
    const type::DataTypes &probeTypes, int32_t *probeOutputCols, int32_t probeOutputColsCount, int32_t *buildOutputCols,
    const type::DataTypes &buildOutputTypes, int64_t hashBuilderFactoryAddr)
{
    auto hashBuilderFactory = reinterpret_cast<HashBuilderOperatorFactory *>(hashBuilderFactoryAddr);
    auto pOperatorFactory = new LookupOuterJoinOperatorFactory(probeTypes, probeOutputCols, probeOutputColsCount,
        buildOutputCols, buildOutputTypes, hashBuilderFactory->GetHashTablesVariants());
    return pOperatorFactory;
}

LookupOuterJoinOperatorFactory *LookupOuterJoinOperatorFactory::CreateLookupOuterJoinOperatorFactory(
    const type::DataTypes &probeTypes, int32_t *probeOutputCols, int32_t probeOutputColsCount, int32_t *buildOutputCols,
    const type::DataTypes &buildOutputTypes, int64_t hashBuilderFactoryAddr, BuildSide buildSide)
{
    auto hashBuilderFactory = reinterpret_cast<HashBuilderOperatorFactory *>(hashBuilderFactoryAddr);
    auto pOperatorFactory = new LookupOuterJoinOperatorFactory(probeTypes, probeOutputCols, probeOutputColsCount,
        buildOutputCols, buildOutputTypes, hashBuilderFactory->GetHashTablesVariants(), buildSide);
    return pOperatorFactory;
}

LookupOuterJoinOperatorFactory *LookupOuterJoinOperatorFactory::CreateLookupOuterJoinOperatorFactory(
    std::shared_ptr<const HashJoinNode> planNode, HashBuilderOperatorFactory* hashBuilderOperatorFactory,
    const config::QueryConfig& queryConfig)
{
    auto buildOutputTypes = planNode->RightOutputType();
    auto buildOutputColsCount = buildOutputTypes->GetSize();
    std::vector<int32_t> buildOutputCols;
    for (int32_t index = 0; index < buildOutputColsCount; index++) {
        buildOutputCols.emplace_back(index);
    }

    auto probeOutputTypes = planNode->LeftOutputType();
    auto probeOutputColsCount = probeOutputTypes->GetSize();
    std::vector<int32_t> probeOutputCols;
    for (int32_t index = 0; index < probeOutputColsCount; index++) {
        probeOutputCols.emplace_back(index);
    }

    return new LookupOuterJoinOperatorFactory(*probeOutputTypes, probeOutputCols.data(), probeOutputColsCount,
        buildOutputCols.data(), *buildOutputTypes, hashBuilderOperatorFactory->GetHashTablesVariants());
}

// Pool-bound override
Operator *LookupOuterJoinOperatorFactory::CreateOperator(omniruntime::mem::OmniTaskMemoryPool *pool)
{
    auto probeOutputType = std::vector<type::DataTypePtr>();
    for (const auto& col : probeOutputCols) {
        probeOutputType.push_back(probeTypes.Get()[col]);
    }
    auto probeOutputTypes = DataTypes(probeOutputType);
    auto lookupOuterJoinOperator =
        new LookupOuterJoinOperator(pool, probeOutputTypes, probeOutputCols, buildOutputCols, buildOutputTypes,
            hashTables, buildSide);
    return lookupOuterJoinOperator;
}

void LookupOuterJoinOperator::PrepareTotalVisitedCounts()
{
    std::visit(
        [&](auto &&arg) {
            size_t partitionIndex = 0;
            while (partitionIndex < arg.GetHashTableSize()) {
                if (arg.GetHashTableTypes(partitionIndex) == HashTableImplementationType::ARRAY_HASH_TABLE) {
                    auto &hashTable = arg.GetArrayTable(partitionIndex);
                    hashTable->ForEachValue(
                        [&](const auto &value, const auto &index) { arg.SetTotalVisitedCounts(value->GetRowCount()); });
                } else {
                    auto &hashTable = arg.GetHashTable(partitionIndex);
                    hashTable->hashmap.ForEachValue(
                        [&](const auto &value, const auto &index) { arg.SetTotalVisitedCounts(value->GetRowCount()); });
                }
                partitionIndex++;
            }
        },
        *hashTables);
}

// Pool-bound (no buildSide) — same body, chains Operator(pool).
LookupOuterJoinOperator::LookupOuterJoinOperator(omniruntime::mem::OmniTaskMemoryPool *pool,
    DataTypes &probeOutputTypes, std::vector<int32_t> &probeOutputCols,
    std::vector<int32_t> &buildOutputCols, const type::DataTypes &buildOutputTypes, HashTableVariants *hashTables)
    : Operator(pool),
      probeOutputTypes(probeOutputTypes),
      probeOutputCols(probeOutputCols),
      buildOutputCols(buildOutputCols),
      buildOutputTypes(buildOutputTypes),
      hashTables(hashTables),
      iterator(new LookupOuterPositionIterator(hashTables)),
      outputColsCount(static_cast<int32_t>(probeOutputCols.size() + buildOutputCols.size()))
{
    int32_t outputRowSize =
        OperatorUtil::GetRowSize(this->buildOutputTypes.Get()) + OperatorUtil::GetRowSize(this->probeOutputTypes.Get());
    maxRowCount = OperatorUtil::GetMaxRowCount((outputColsCount == 0) ? DEFAULT_ROW_SIZE : outputRowSize);
    SetOperatorName(opNameForLookUpJoin);
}

// Pool-bound (with buildSide) — same body, chains Operator(pool).
LookupOuterJoinOperator::LookupOuterJoinOperator(omniruntime::mem::OmniTaskMemoryPool *pool,
    DataTypes &probeOutputTypes, std::vector<int32_t> &probeOutputCols,
    std::vector<int32_t> &buildOutputCols, const type::DataTypes &buildOutputTypes, HashTableVariants *hashTables,
    BuildSide buildSide)
    : Operator(pool),
      probeOutputTypes(probeOutputTypes),
      probeOutputCols(probeOutputCols),
      buildOutputCols(buildOutputCols),
      buildOutputTypes(buildOutputTypes),
      hashTables(hashTables),
      iterator(new LookupOuterPositionIterator(hashTables)),
      outputColsCount(static_cast<int32_t>(probeOutputCols.size() + buildOutputCols.size())),
      buildSide(buildSide)
{
    int32_t outputRowSize =
        OperatorUtil::GetRowSize(this->buildOutputTypes.Get()) + OperatorUtil::GetRowSize(this->probeOutputTypes.Get());
    maxRowCount = OperatorUtil::GetMaxRowCount((outputColsCount == 0) ? DEFAULT_ROW_SIZE : outputRowSize);
    SetOperatorName(opNameForLookUpJoin);
}

LookupOuterJoinOperator::~LookupOuterJoinOperator()
{
    delete iterator;
    iterator = nullptr;
}

int32_t LookupOuterJoinOperator::AddInput(VectorBatch *vecBatch)
{
    // do nothing, lookup outer join just process matched rows in GetOutput
    return 0;
}

int32_t LookupOuterJoinOperator::GetOutput(VectorBatch **outputVecBatch)
{
    if (!isPrepareTotalVisitedCounts) {
        PrepareTotalVisitedCounts();
        isPrepareTotalVisitedCounts = true;
    }

    totalRowCount =
        std::visit([&](auto &&arg) { return arg.GetTotalVisitedCounts() - arg.GetVisitedCounts(); }, *hashTables);
    if (totalRowCount <= 0) {
        SetStatus(OMNI_STATUS_FINISHED);
        iterator->Reset();
        return 0;
    }
    int32_t rowCount = std::min(maxRowCount, static_cast<int32_t>(totalRowCount) - outputtedRowCount);
    auto result = std::make_unique<VectorBatch>(rowCount);
    auto resultPtr = result.get();
    BuildVecBatch(resultPtr);
    if (buildSide == OMNI_BUILD_LEFT) {
        BaseVector **pVector = resultPtr->GetVectors();
        std::rotate(pVector, pVector + probeOutputCols.size(), pVector + resultPtr->GetVectorCount());
    }
    *outputVecBatch = result.release();
    outputtedRowCount += rowCount;
    if (!HasNext()) {
        SetStatus(OMNI_STATUS_FINISHED);
        iterator->Reset();
        totalRowCount = 0;
        outputtedRowCount = 0;
    }
    return 0;
}

void LookupOuterJoinOperator::BuildVecBatch(VectorBatch *vectorBatch)
{
    auto rowCount = vectorBatch->GetRowCount();
    for (int32_t col = 0; col < probeOutputTypes.GetSize(); col++) {
        auto typeId = probeOutputTypes.GetType(col)->GetId();
        auto vector = VectorHelper::CreateVector(this->pool(), OMNI_FLAT, typeId, rowCount);
        for (int32_t row = 0; row < rowCount; row++) {
            if (typeId == type::OMNI_VARCHAR || typeId == type::OMNI_CHAR || typeId == type::OMNI_VARBINARY) {
                static_cast<Vector<LargeStringContainer<std::string_view>> *>(vector)->SetNull(row);
            } else {
                vector->SetNull(row);
            }
        }
        vectorBatch->Append(vector);
    }
    for (int32_t buildCol = 0; buildCol < buildOutputTypes.GetSize(); buildCol++) {
        auto vector = VectorHelper::CreateVector(this->pool(), OMNI_FLAT, buildOutputTypes.GetType(buildCol)->GetId(), rowCount);
        vectorBatch->Append(vector);
    }

    if (!visited) {
        PrepareAllUnvisitedRows();
        visited = true;
    }

    AppendAllUnvisitedRows(vectorBatch, buildOutputTypes.GetIds(), buildOutputTypes.GetSize(),
        probeOutputTypes.GetSize(), rowCount);
}

namespace {
bool IsVarcharLike(int32_t typeId)
{
    return typeId == type::OMNI_VARCHAR || typeId == type::OMNI_CHAR || typeId == type::OMNI_VARBINARY;
}

std::string_view GetVarcharLikeValue(BaseVector *src, uint32_t srcRowIndex)
{
    using VarcharVector = Vector<LargeStringContainer<std::string_view>>;
    using VarcharDictVector = Vector<DictionaryContainer<std::string_view>>;
    if (src->GetEncoding() == OMNI_ENCODING_CONST) {
        return static_cast<vec::ConstVector<std::string_view> *>(src)->GetConstValue();
    }
    if (src->GetEncoding() == OMNI_DICTIONARY) {
        return static_cast<VarcharDictVector *>(src)->GetValue(srcRowIndex);
    }
    return static_cast<VarcharVector *>(src)->GetValue(srcRowIndex);
}

StringView GetStringViewValue(BaseVector *src, uint32_t srcRowIndex)
{
    if (src->GetEncoding() == OMNI_ENCODING_CONST) {
        return static_cast<vec::ConstVector<StringView> *>(src)->GetConstValue();
    }
    if (src->GetEncoding() == OMNI_DICTIONARY) {
        return static_cast<Vector<DictionaryContainer<StringView>> *>(src)->GetValue(srcRowIndex);
    }
    return static_cast<Vector<StringView> *>(src)->GetValue(srcRowIndex);
}

void ThrowUnsupportedStringSource(DataTypeId targetTypeId, int32_t sourceTypeId)
{
    std::ostringstream oss;
    oss << "LookupOuterJoin cannot append string source type " << sourceTypeId << " to target type "
        << static_cast<int32_t>(targetTypeId);
    throw std::runtime_error(oss.str());
}
}

template <DataTypeId typeId>
void AppendTo(VectorBatch *vectorBatch, int32_t destCol, int32_t destRowIndex, uint32_t srcRowIndex, BaseVector *src)
{
    using Type = typename omniruntime::op::NativeAndVectorType<typeId>::type;
    using Vector = typename omniruntime::op::NativeAndVectorType<typeId>::vector;
    using DictVector = typename omniruntime::op::NativeAndVectorType<typeId>::dictVector;

    auto destVector = static_cast<Vector *>(vectorBatch->Get(destCol));
    if (src->IsNull(srcRowIndex)) {
        destVector->SetNull(destRowIndex);
        return;
    }

    if constexpr (typeId == type::OMNI_STRING_VIEW) {
        if (src->GetTypeId() == type::OMNI_STRING_VIEW) {
            destVector->SetValue(destRowIndex, GetStringViewValue(src, srcRowIndex));
        } else if (IsVarcharLike(src->GetTypeId())) {
            auto value = GetVarcharLikeValue(src, srcRowIndex);
            destVector->SetValue(destRowIndex, StringView(value));
        } else {
            ThrowUnsupportedStringSource(typeId, src->GetTypeId());
        }
    } else if constexpr (
        typeId == type::OMNI_VARCHAR || typeId == type::OMNI_CHAR || typeId == type::OMNI_VARBINARY) {
        if (IsVarcharLike(src->GetTypeId())) {
            destVector->SetValue(destRowIndex, GetVarcharLikeValue(src, srcRowIndex));
        } else if (src->GetTypeId() == type::OMNI_STRING_VIEW) {
            destVector->SetValue(destRowIndex, GetStringViewValue(src, srcRowIndex).str());
        } else {
            ThrowUnsupportedStringSource(typeId, src->GetTypeId());
        }
    } else {
        Type value;
        if (src->GetEncoding() == OMNI_ENCODING_CONST) {
            value = static_cast<vec::ConstVector<Type> *>(src)->GetConstValue();
        } else if (src->GetEncoding() == OMNI_DICTIONARY) {
            value = static_cast<DictVector *>(src)->GetValue(srcRowIndex);
        } else {
            value = static_cast<Vector *>(src)->GetValue(srcRowIndex);
        }
        destVector->SetValue(destRowIndex, value);
    }
}

void LookupOuterJoinOperator::AppendAllUnvisitedRows(VectorBatch *vectorBatch, const int32_t *buildOutputIds,
    int32_t buildOutputColsCount, int32_t probeOutputColsCount, int rowCount)
{
    std::visit(
        [&](auto &&arg) {
            if (arg.GetHashTableSize() == 1) {
                for (auto i = 0, addrIdx = outputtedRowCount; i < rowCount; i++, addrIdx++) {
                    auto vecBatchIndex = addresses[addrIdx].first;
                    auto srcRowIndex = addresses[addrIdx].second;

                    for (int32_t col = 0; col < buildOutputColsCount; col++) {
                        auto buildOutputCol = buildOutputCols[col];
                        auto destCol = col + probeOutputColsCount;
                        auto src = arg.GetColumns(0)[buildOutputCol][vecBatchIndex];
                        DYNAMIC_TYPE_DISPATCH(AppendTo, buildOutputIds[col], vectorBatch, destCol, i, srcRowIndex, src);
                    }
                }
            } else {
                for (auto i = 0, addrIdx = outputtedRowCount; i < rowCount; i++, addrIdx++) {
                    auto vecBatchIndex = addresses[addrIdx].first;
                    auto srcRowIndex = addresses[addrIdx].second;

                    for (int32_t col = 0; col < buildOutputColsCount; col++) {
                        auto buildOutputCol = buildOutputCols[col];
                        auto destCol = col + probeOutputColsCount;
                        auto src = arg.GetColumns(hashTableIndexes[addrIdx])[buildOutputCol][vecBatchIndex];
                        DYNAMIC_TYPE_DISPATCH(AppendTo, buildOutputIds[col], vectorBatch, destCol, i, srcRowIndex, src);
                    }
                }
            }
        },
        *hashTables);
}

void LookupOuterJoinOperator::PrepareAllUnvisitedRows()
{
    std::visit(
        [&](auto &&arg) {
            if (arg.GetHashTableSize() == 1) {
                iterator->GetAllUnVisitedAddressFromSingleTable(hashTableIndexes, addresses);
            } else {
                iterator->GetAllUnVisitedAddressFromMultipleTables(hashTableIndexes, addresses);
            }
        },
        *hashTables);
}

LookupOuterPositionIterator::LookupOuterPositionIterator(HashTableVariants *hashTables)
    : currentHashTable(0), currentPosition(0), hashTables(hashTables)
{}

void LookupOuterPositionIterator::GetAllUnVisitedAddressFromSingleTable(std::vector<uint32_t> &hashTableIndexes,
    std::vector<std::pair<uint32_t, uint32_t>> &addresses)
{
    std::visit(
        [&](auto &&arg) {
            using VariantType = std::decay_t<decltype(arg)>;
            using Mapped = typename VariantType::Mapped;
            if constexpr (std::is_same_v<Mapped, RowRefListWithFlags>) {
                if (arg.GetHashTableTypes(currentHashTable) == HashTableImplementationType::ARRAY_HASH_TABLE) {
                    auto &hashTable = arg.GetArrayTable(currentHashTable);
                    hashTable->ForEachValue([&](const auto &value, const auto &index) {
                        auto it = value->Begin();
                        while (it.IsOk()) {
                            if (!it->visited) {
                                addresses.emplace_back(std::make_pair(it->vecBatchIdx, it->rowIdx));
                            }
                            ++it;
                        }
                    });
                } else {
                    auto &hashTable = arg.GetHashTable(currentHashTable);
                    hashTable->hashmap.ForEachValue([&](const auto &value, const auto &index) {
                        auto it = value->Begin();
                        while (it.IsOk()) {
                            if (!it->visited) {
                                addresses.emplace_back(std::make_pair(it->vecBatchIdx, it->rowIdx));
                            }
                            ++it;
                        }
                    });
                }
                currentHashTable++;
            }
        },
        *hashTables);
}

void LookupOuterPositionIterator::GetAllUnVisitedAddressFromMultipleTables(std::vector<uint32_t> &hashTableIndexes,
    std::vector<std::pair<uint32_t, uint32_t>> &addresses)
{
    std::visit(
        [&](auto &&arg) {
            using VariantType = std::decay_t<decltype(arg)>;
            using Mapped = typename VariantType::Mapped;
            if constexpr (std::is_same_v<Mapped, RowRefListWithFlags>) {
                while (currentHashTable < arg.GetHashTableSize()) {
                    if (arg.GetHashTableTypes(currentHashTable) == HashTableImplementationType::ARRAY_HASH_TABLE) {
                        auto &hashTable = arg.GetArrayTable(currentHashTable);
                        hashTable->ForEachValue([&](const auto &value, const auto &index) {
                            auto it = value->Begin();
                            while (it.IsOk()) {
                                if (!it->visited) {
                                    addresses.emplace_back(std::make_pair(it->vecBatchIdx, it->rowIdx));
                                    hashTableIndexes.emplace_back(currentHashTable);
                                }
                                ++it;
                            }
                        });
                    } else {
                        auto &hashTable = arg.GetHashTable(currentHashTable);
                        hashTable->hashmap.ForEachValue([&](const auto &value, const auto &index) {
                            auto it = value->Begin();
                            while (it.IsOk()) {
                                if (!it->visited) {
                                    addresses.emplace_back(std::make_pair(it->vecBatchIdx, it->rowIdx));
                                    hashTableIndexes.emplace_back(currentHashTable);
                                }
                                ++it;
                            }
                        });
                    }
                    currentHashTable++;
                }
            }
        },
        *hashTables);
}

void LookupOuterPositionIterator::Reset()
{
    currentPosition = 0;
    currentHashTable = 0;
}
} // end of op
} // end of omniruntime
