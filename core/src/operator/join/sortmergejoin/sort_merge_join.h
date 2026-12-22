/*
 * @Copyright: Copyright (c) Huawei Technologies Co., Ltd. 2021-2021. All rights reserved.
 * @Description: sort merge join core implementations
 */

#ifndef __SORT_MERGE_JOIN_H__
#define __SORT_MERGE_JOIN_H__

#include "operator/operator.h"
#include "operator/operator_factory.h"
#include "operator/status.h"
#include "sort_merge_join_resultBuilder.h"
#include "sort_merge_join_scanner.h"
#include "dynamic_pages_index.h"
#include "vector/vector.h"
#include "type/data_types.h"
#include "operator/join/common_join.h"

namespace omniruntime {
namespace op {
constexpr uint32_t SHIFT_SIZE_16 = 16;
class SortMergeJoinOperator : public Operator {
public:
    std::array<uint64_t, 3> StringViewFilterStats() const override
    {
        return joinResultBuilder ? joinResultBuilder->StringViewFilterStats()
                                 : std::array<uint64_t, 3>{0, 0, 0};
    }

    // Pool-bound ctors chain Operator(pool)
    SortMergeJoinOperator(omniruntime::mem::OmniTaskMemoryPool *pool, JoinType joinType, std::string &filter);
    SortMergeJoinOperator(omniruntime::mem::OmniTaskMemoryPool *pool, JoinType joinType, Expr* filter);

    ~SortMergeJoinOperator() override;

    // Late per-task pool binding, called from the factory's CreateOperator(pool). The SMJ
    // operator is built in the factory ctor with a nullptr-pool sentinel (no pool known yet);
    // this rebinds the base Operator pool/ExecutionContext and propagates the pool to the
    // JoinResultBuilder so its NewEmptyVectorBatch output allocations route through the
    // per-task pool. The streamed operator can be created before the buffered factory has
    // initialized the result builder, so the propagation is conditional.
    void SetPool(omniruntime::mem::OmniTaskMemoryPool *pool)
    {
        Operator::SetPool(pool);
        if (joinResultBuilder != nullptr) {
            joinResultBuilder->SetPool(pool);
        }
    }

    void ConfigStreamedTblInfo(const DataTypes &streamedTypes, const std::vector<int32_t> &streamedKeysCols,
        const std::vector<int32_t> &streamedOutputCols, int32_t originalInputStreamColsCount);

    void ConfigBufferedTblInfo(const DataTypes &bufferedTypes, std::vector<int32_t> &bufferedKeysCols,
        std::vector<int32_t> &bufferedOutputCols, int32_t originalInputBufferedColsCount);

    // see SortMergeJoinAddInputCode
    int32_t AddStreamedTableInput(omniruntime::vec::VectorBatch *vecBatch);

    // see SortMergeJoinAddInputCode
    int32_t AddBufferedTableInput(omniruntime::vec::VectorBatch *vecBatch);

    int32_t AddInput(omniruntime::vec::VectorBatch *vecBatch) override;

    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override;

    OmniStatus Close() override;

    void InitScannerAndResultBuilder(OverflowConfig *overflowConfig);
    void InitScannerAndResultBuilderWithFilterExpr(OverflowConfig *overflowConfig);

    void decodeOpStatus(int32_t resultCode)
    {
        flowControlCode = static_cast<int32_t>(resultCode >> 16);
        resCode = static_cast<int32_t>(resultCode & 0xFFFF);
    }

    bool isNeedAddBuffer() const
    {
        return static_cast<SortMergeJoinAddInputCode>(flowControlCode) ==
               SortMergeJoinAddInputCode::SMJ_NEED_ADD_BUFFER_TBL_DATA;
    }

    bool isNeedAddStream() const
    {
        return static_cast<SortMergeJoinAddInputCode>(flowControlCode) ==
               SortMergeJoinAddInputCode::SMJ_NEED_ADD_STREAM_TBL_DATA;
    }

    bool isScanFinish() const
    {
        return static_cast<SortMergeJoinAddInputCode>(flowControlCode) ==
               SortMergeJoinAddInputCode::SMJ_SCAN_FINISH;
    }

    bool isJoinHasData() const
    {
        return static_cast<SortMergeJoinAddInputCode>(resCode) ==
               SortMergeJoinAddInputCode::SMJ_FETCH_JOIN_DATA;
    }

private:
    int32_t GetJoinResult();

    int32_t flowControlCode = static_cast<int32_t>(SortMergeJoinAddInputCode::SMJ_NEED_ADD_BUFFER_TBL_DATA);
    int32_t resCode = 0;

    const type::DataTypes *streamedTypes = nullptr;
    std::vector<int32_t> streamedKeysCols;
    std::vector<int32_t> streamedOutputCols;
    int32_t originalStreamedColsCount = 0;
    DynamicPagesIndex *streamedTblPagesIndex = nullptr;

    const type::DataTypes *bufferedTypes = nullptr;
    std::vector<int32_t> bufferedKeysCols;
    std::vector<int32_t> bufferedOutputCols;
    int32_t originalBufferedColsCount = 0;
    DynamicPagesIndex *bufferedTblPagesIndex = nullptr;

    JoinType joinType;
    // When using the adapter, the incoming filter is of type String. When using the Gluten engine, the incoming filter
    // is of type Expr*.
    std::string filter;
    Expr* filterExpr = nullptr;

    SortMergeJoinScanner *smjScanner = nullptr;
    JoinResultBuilder *joinResultBuilder = nullptr;

    VectorBatch *returnVectorBatch = nullptr;
    uint64_t streamedInputBatches = 0;
    uint64_t bufferedInputBatches = 0;
};

inline int32_t SetAddFlag(int16_t addFlag, int32_t resultCode)
{
    return (addFlag << SHIFT_SIZE_16) | (resultCode & USHRT_MAX);
}

inline int32_t SetFetchFlag(int16_t fetchFlag, int32_t resultCode)
{
    return ((resultCode >> SHIFT_SIZE_16) << SHIFT_SIZE_16) | fetchFlag;
}
}
}


#endif // __SORT_MERGE_JOIN_H__
