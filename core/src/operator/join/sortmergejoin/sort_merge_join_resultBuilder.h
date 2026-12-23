/*
 * @Copyright: Copyright (c) Huawei Technologies Co., Ltd. 2021-2021. All rights reserved.
 * @Description: join result builder implementations
 */

#ifndef __SORT_MERGE_JOIN_RESULT_BUILDER_H__
#define __SORT_MERGE_JOIN_RESULT_BUILDER_H__

#include <memory>
#include <array>
#include <string>
#include "dynamic_pages_index.h"
#include "vector/vector.h"
#include "type/data_types.h"
#include "expression/expressions.h"
#include "operator/filter/filter_and_project.h"
#include "operator/join/common_join.h"
#include "operator/join/join_filter_vectorized.h"

namespace omniruntime {
namespace op {
class JoinResultBuilder {
public:
    std::array<uint64_t, 3> StringViewFilterStats() const
    {
        if (!vectorizedFilter_) return {0, 0, 0};
        return {vectorizedFilter_->EvaluationCalls(), vectorizedFilter_->EvaluationRows(),
            static_cast<uint64_t>(vectorizedFilter_->MaxEvaluationRows())};
    }

    JoinResultBuilder(const std::vector<DataTypePtr>& leftTableOutputTypes, int32_t* leftTableOutputCols,
        int32_t leftTableOutputColsCount, int32_t originalLeftTableColsCount, DynamicPagesIndex* leftTablePagesIndex,
        const std::vector<DataTypePtr>& rightTableOutputTypes, int32_t* rightTableOutputCols,
        int32_t rightTableOutputColsCount, int32_t originalRightTableColsCount, DynamicPagesIndex* rightTablePagesIndex,
        std::string& filter, JoinType joinType, OverflowConfig* overflowConfig);
    JoinResultBuilder(const std::vector<DataTypePtr>& leftTableOutputTypes, int32_t* leftTableOutputCols,
        int32_t leftTableOutputColsCount, int32_t originalLeftTableColsCount, DynamicPagesIndex* leftTablePagesIndex,
        const std::vector<DataTypePtr>& rightTableOutputTypes, int32_t* rightTableOutputCols,
        int32_t rightTableOutputColsCount, int32_t originalRightTableColsCount, DynamicPagesIndex* rightTablePagesIndex,
        Expr* filter, JoinType joinType, OverflowConfig* overflowConfig);

    // Late per-task pool binding. The JoinResultBuilder is constructed inside the buffered
    // factory ctor (InitScannerAndResultBuilder) before the per-task pool is known; the owning
    // SortMergeJoinOperator::SetPool calls this from CreateOperator(pool) so NewEmptyVectorBatch
    // routes output allocations through the pool. nullptr (test/no-pool path) routes through the
    // pool ctor's nullptr-guard (skips accounting) — functionally the deprecated no-pool bridge.
    void SetPool(omniruntime::mem::OmniTaskMemoryPool *pool) { pool_ = pool; }

    void ParsingAndOrganizationResultsForLeftTable(int32_t leftBatchId, int32_t leftRowId);

    void ParsingAndOrganizationResultsForRightTable(int32_t rightBatchId, int32_t rightRowId);

    void PaddingLeftTableNull(int32_t rightBatchId, int32_t rightRowId);

    void PaddingRightTableNull(int32_t leftBatchId, int32_t leftRowId);

    int32_t AddJoinValueAddresses();

    int32_t ConstructInnerJoinOutput();

    int32_t ConstructLeftJoinOutput();

    int32_t ConstructFullJoinOutput();

    int32_t ConstructLeftSemiJoinOutput();

    int32_t ConstructLeftAntiJoinOutput();

    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch);

    void Finish();

    ALWAYS_INLINE std::vector<int8_t> &GetPreKeyMatched()
    {
        return isPreKeyMatched;
    }

    ALWAYS_INLINE std::vector<int32_t> &GetStartBufferedBatchIds()
    {
        return startBufferedBatchIds;
    }

    ALWAYS_INLINE std::vector<int64_t> &GetBufferedTableValueAddresses()
    {
        return bufferedTableValueAddresses;
    }

    ALWAYS_INLINE std::vector<int64_t> &GetStreamedTableValueAddresses()
    {
        return streamedTableValueAddresses;
    }

    ALWAYS_INLINE std::vector<int8_t> &GetSameBufferedKeyMatched()
    {
        return isSameBufferedKeyMatched;
    }

    ALWAYS_INLINE bool HasNext()
    {
        return buildVectorBatchRowCount != 0;
    }

    ALWAYS_INLINE void Clear()
    {
        if (buildVectorBatch != nullptr) {
            VectorHelper::FreeVecBatch(buildVectorBatch);
            buildVectorBatch = nullptr;
        }
        buildVectorBatchRowCount = 0;
        addressOffset = 0;
        vectorizedMask_.clear();
        isPreRowMatched = false;
        isPreKeyMatched.clear();
        bufferedTableValueAddresses.clear();
        streamedTableValueAddresses.clear();
        isSameBufferedKeyMatched.clear();
        leftOutputBatchIds.clear();
        leftOutputRowIds.clear();
        rightOutputBatchIds.clear();
        rightOutputRowIds.clear();
    }

    ~JoinResultBuilder();

    bool IsJoinPositionEligible(int32_t leftBatchId, int32_t leftRowId, int32_t rightBatchId,
        int32_t rightRowId, int32_t candidatePosition) const;
    void PrepareVectorizedFilter();
    int32_t CollectRowsInfo(std::vector<std::pair<int32_t, int32_t>> &leftMeta,
        std::vector<std::pair<int32_t, int32_t>> &rightMeta,
        std::vector<bool> &canFreeRightBatches, int32_t inputSize, int32_t &counter);

    ALWAYS_INLINE bool NeedDoFilter() const
    {
        return simpleFilter != nullptr;
    }

    void GroupByMeta(std::vector<std::pair<int32_t, std::vector<int32_t>>> &output,
        const std::vector<std::pair<int32_t, int32_t>> &meta)
    {
        auto metaSize = meta.size();
        if (metaSize == 0) {
            return;
        }
        auto prevBatchId = meta[0].first;
        std::vector<int32_t> rows{meta[0].second};

        for (size_t i = 1; i < metaSize; i++) {
            auto &tmpPair = meta[i];
            auto batchId = tmpPair.first;
            auto rowId = tmpPair.second;
            if (prevBatchId != batchId) {
                output.emplace_back(std::make_pair(prevBatchId, rows));
                rows.clear();
                prevBatchId = batchId;
            }
            rows.emplace_back(rowId);
        }

        output.emplace_back(std::make_pair(prevBatchId, rows));
    }

private:
    struct LeftAntiJoinHandler {
        bool hasSameBufferedRow = false;
        bool printThisStreamRowOutFlag = true; // default this row should be out
    };

    void JoinFilterCodeGen(OverflowConfig *overflowConfig);
    void JoinFilterExprCodeGen(OverflowConfig *overflowConfig);

    void FreeVectorBatches(bool isPreMatched, int32_t leftBatchId, int32_t rightBatchId);

    bool CanFreeRightBatches(bool isPreMatched, int32_t leftBatchId, int32_t rightBatchId);

    VectorBatch *NewEmptyVectorBatch() const;

    void UpdateLeftAntiJoinHandler(int32_t addressPosition, std::vector<int8_t> &isSameBufferedKeyMatched,
        int32_t inputSize);

    ALWAYS_INLINE void PaddingLeftTableNull()
    {
        for (int columnIdx = 0; columnIdx < leftTableOutputColsCount; columnIdx++) {
            auto vector = buildVectorBatch->Get(columnIdx);
            auto typeId = leftTableOutputTypes[columnIdx]->GetId();
            if (typeId == OMNI_VARCHAR || typeId == OMNI_CHAR) {
                static_cast<Vector<LargeStringContainer<std::string_view>> *>(vector)->SetNull(buildRowCount);
            } else {
                vector->SetNull(buildRowCount);
            }
        }
    }

    ALWAYS_INLINE void PaddingRightTableNull()
    {
        for (int columnIdx = 0; columnIdx < rightTableOutputColsCount; columnIdx++) {
            int32_t buildColumnIdx = leftTableOutputColsCount + columnIdx;
            auto vector = buildVectorBatch->Get(buildColumnIdx);
            auto typeId = rightTableOutputTypes[columnIdx]->GetId();
            if (typeId == OMNI_VARCHAR || typeId == OMNI_CHAR) {
                static_cast<Vector<LargeStringContainer<std::string_view>> *>(vector)->SetNull(buildRowCount);
            } else {
                vector->SetNull(buildRowCount);
            }
        }
    }
    std::vector<DataTypePtr> leftTableOutputTypes;
    int32_t *leftTableOutputCols;
    int32_t leftTableOutputColsCount;
    int32_t originalLeftTableColsCount;
    DynamicPagesIndex *leftTablePagesIndex;
    std::vector<DataTypePtr> rightTableOutputTypes;
    int32_t *rightTableOutputCols;
    int32_t rightTableOutputColsCount;
    int32_t originalRightTableColsCount;
    DynamicPagesIndex *rightTablePagesIndex;
    std::string filterExpStr;
    Expr* filterExpr = nullptr;
    // Owns the Expr tree parsed from filterExpStr in JoinFilterCodeGen when
    // simpleFilter->UsesVectorizedStringViewFilter(): VectorizedRowFilter re-visits it on every
    // candidate row pair, so it must outlive this operator instead of being freed right after
    // SimpleFilter::Initialize() as in the non-vectorized case. Unused by the Expr*-constructor
    // path (JoinFilterExprCodeGen), whose filterExpr is caller-owned.
    Expr* ownedFilterExpr_ = nullptr;

    int32_t lastUnMatchedStreamedBatchId = -1;
    int32_t lastUnMatchedBufferedBatchId = -1;

    bool isFinished = false;
    int32_t maxRowCount;

    int64_t preStreamedRowAddress = INT64_MAX;
    int32_t preStreamedBatchId = INT32_MAX;
    int32_t preStreamedRowId = INT32_MAX;
    bool preLeftTableRowMatchedOut = false; // current left row matched out or pad null

    int32_t buildVectorBatchRowCount = 0;
    VectorBatch *buildVectorBatch = nullptr;

    ExecutionContext *executionContext = nullptr;
    // Per-task pool for output VectorBatch allocations (NewEmptyVectorBatch). Set via
    // SetPool from the owning SortMergeJoinOperator after CreateOperator(pool).
    omniruntime::mem::OmniTaskMemoryPool *pool_ = nullptr;
    SimpleFilter *simpleFilter = nullptr;
    int32_t *streamedColsInFilter = nullptr;
    int32_t *bufferedColsInFilter = nullptr;
    int32_t streamedColsCountInFilter = 0;
    int32_t bufferedColsCountInFilter = 0;
    int64_t *values = nullptr;
    bool *nulls = nullptr;
    int32_t *lengths = nullptr;
    // Non-null iff simpleFilter->UsesVectorizedStringViewFilter(): routes IsJoinPositionEligible
    // through ExprEval instead of SimpleFilter::Evaluate's StringView-unsafe compiled function.
    std::unique_ptr<VectorizedRowFilter> vectorizedFilter_;
    std::vector<uint8_t> vectorizedMask_;
    int64_t lastFilteredLeft_{INT64_MAX};
    bool lastFilteredLeftMatched_{false};
    JoinType joinType;

    bool isPreRowMatched = false;
    int32_t addressOffset = 0;
    int32_t buildRowCount = 0;
    std::vector<int8_t> isPreKeyMatched;
    std::vector<int32_t> startBufferedBatchIds;
    // store the matched valueAddress
    std::vector<int64_t> streamedTableValueAddresses;
    std::vector<int64_t> bufferedTableValueAddresses;
    std::vector<int8_t> isSameBufferedKeyMatched;
    LeftAntiJoinHandler leftAntiJoinHandler;
    std::vector<DataTypePtr> allTypes;

    // Two-phase left/full join: phase-1 output indices (batchId, rowId) per output row
    std::vector<int32_t> leftOutputBatchIds;
    std::vector<int32_t> leftOutputRowIds;
    std::vector<int32_t> rightOutputBatchIds;
    std::vector<int32_t> rightOutputRowIds;

    void SetRightNullRangeForColumn(BaseVector *vector, const DataTypePtr &dataType, int32_t startRow, int32_t endRow);
};
}
}
#endif // __SORT_MERGE_JOIN_RESULT_BUILDER_H__
