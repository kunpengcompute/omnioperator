/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Corr aggregate (Partial: 6 values, Final: 1 double)
 *   Partial state order: count, xAvg, yAvg, ck, xMk, yMk
 */
#ifndef OMNI_RUNTIME_CORR_AGGREGATOR_H
#define OMNI_RUNTIME_CORR_AGGREGATOR_H

#include <cstdint>
#include <cmath>
#include <limits>
#include <type_traits>
#include "typed_aggregator.h"
#include "operator/aggregation/container_vector.h"

namespace omniruntime {
namespace op {

// Number of partial output columns for corr (n, xAvg, yAvg, ck, xMk, yMk). Compatible with Spark/Gluten.
constexpr int kCorrPartialColumnCount = 6;

// Stable (Welford) incremental update of Spark's corr partial statistics (n, xAvg, yAvg, ck, xMk, yMk).
// Raw sums (sum_xx etc.) overflow for extreme doubles such as 1e308, so keep the stable form Spark uses.
inline void CorrStableUpdate(int64_t &count, double &xAvg, double &yAvg, double &ck, double &xMk, double &yMk,
    double x, double y) {
    count += 1;
    double dn = static_cast<double>(count);
    double dx = x - xAvg;
    double dy = y - yAvg;
    xAvg += dx / dn;
    yAvg += dy / dn;
    ck += dx * (y - yAvg);
    xMk += dx * (x - xAvg);
    yMk += dy * (y - yAvg);
}

// Accumulate (x,y) into partial state (count, xAvg, yAvg, ck, xMk, yMk).
template <typename IN, bool addIf>
VECTORIZE_LOOP FAST_MATH NO_INLINE void CorrAccumulateRaw(int64_t &count, double &xAvg, double &yAvg,
    double &ck, double &xMk, double &yMk, AggValueState &valueState,
    const IN *__restrict col1ptr, const IN *__restrict col2ptr,
    const size_t rowCount, const NullsHelper &condition) {
    if (rowCount == 0) return;
    col1ptr = (const IN *)__builtin_assume_aligned(col1ptr, ARRAY_ALIGNMENT);
    col2ptr = (const IN *)__builtin_assume_aligned(col2ptr, ARRAY_ALIGNMENT);
    for (size_t i = 0; i < rowCount; ++i) {
        if (condition[i] != addIf) continue;
        double x;
        double y;
        if constexpr (std::is_same_v<IN, type::Decimal128>) {
            x = static_cast<double>(type::Decimal128Wrapper(col1ptr[i]));
            y = static_cast<double>(type::Decimal128Wrapper(col2ptr[i]));
        } else {
            x = static_cast<double>(col1ptr[i]);
            y = static_cast<double>(col2ptr[i]);
        }
        CorrStableUpdate(count, xAvg, yAvg, ck, xMk, yMk, x, y);
    }
}

// Compute Pearson correlation from Spark's partial statistics (n, ck, xMk, yMk): ck / sqrt(xMk * yMk).
inline bool CorrFromStats(int64_t n, double ck, double xMk, double yMk, double &out) {
    if (n < 2) return false;
    const double denominator = std::sqrt(xMk * yMk);
    if (denominator == 0.0) return false;
    out = ck / denominator;
    return true;
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
class CorrAggregator : public TypedAggregator {
    using InVector = typename AggNativeAndVectorType<IN_ID>::vector;
    using InType = typename AggNativeAndVectorType<IN_ID>::type;
    using OutVector = typename AggNativeAndVectorType<OUT_ID>::vector;
    using OutType = typename AggNativeAndVectorType<OUT_ID>::type;
    using ResultType = typename AggNativeAndVectorType<OUT_ID>::type;

    void WriteInsufficientPairs(OutVector *out, int32_t row, int64_t count) const {
        if (count == 1 && this->IsStatisticalAggregate()) {
            out->SetValue(row, std::numeric_limits<double>::quiet_NaN());
        } else {
            out->SetNull(row);
        }
    }

#pragma pack(push, 1)
    struct CorrPartialState {
        int64_t count{0};
        double xAvg{0};
        double yAvg{0};
        double ck{0};
        double xMk{0};
        double yMk{0};
        AggValueState valueState{AggValueState::EMPTY_VALUE};

        static const CorrPartialState *ConstCastState(const AggregateState *state) {
            return reinterpret_cast<const CorrPartialState *>(state);
        }
        static CorrPartialState *CastState(AggregateState *state) {
            return reinterpret_cast<CorrPartialState *>(state);
        }
        bool IsEmpty() const { return valueState == AggValueState::EMPTY_VALUE; }
        bool IsOverFlowed() const { return valueState == AggValueState::OVERFLOWED; }
        void Merge(const CorrPartialState &other) {
            if (other.IsEmpty()) return;
            if (other.IsOverFlowed()) {
                valueState = AggValueState::OVERFLOWED;
                return;
            }
            if (IsEmpty()) {
                count = other.count;
                xAvg = other.xAvg;
                yAvg = other.yAvg;
                ck = other.ck;
                xMk = other.xMk;
                yMk = other.yMk;
                valueState = other.valueState;
                return;
            }
            // Spark Covariance.merge: weighted mean shift + parallel M2 combination.
            double n1 = static_cast<double>(count);
            double n2 = static_cast<double>(other.count);
            double newN = n1 + n2;
            double deltaX = other.xAvg - xAvg;
            double deltaY = other.yAvg - yAvg;
            double shift = n1 * n2 / newN;
            xAvg += deltaX * n2 / newN;
            yAvg += deltaY * n2 / newN;
            ck += other.ck + deltaX * deltaY * shift;
            xMk += other.xMk + deltaX * deltaX * shift;
            yMk += other.yMk + deltaY * deltaY * shift;
            count += other.count;
        }
    };
#pragma pack(pop)

public:
    ~CorrAggregator() override = default;

    size_t GetStateSize() override { return sizeof(CorrPartialState); }

    void ExtractValues(const AggregateState *state, std::vector<BaseVector *> &vectors, int32_t rowIndex) override;
    void ExtractValuesBatch(std::vector<AggregateState *> &groupStates, std::vector<BaseVector *> &vectors,
        int32_t rowOffset, int32_t rowCount) override;
    void ExtractValuesForSpill(std::vector<AggregateState *> &groupStates, std::vector<BaseVector *> &vectors) override;
    void InitState(AggregateState *state) override;
    void InitStates(std::vector<AggregateState *> &groupStates) override;
    std::vector<DataTypePtr> GetSpillType() override;

    static std::unique_ptr<Aggregator> Create(const DataTypes &inputTypes, const DataTypes &outputTypes,
        std::vector<int32_t> &channels, bool rawIn, bool partialOut, bool isOverflowAsNull);

    void ProcessGroupUnspill(std::vector<UnspillRowInfo> &unspillRows, int32_t rowCount, int32_t &vectorIndex) override;
    void AlignAggSchema(VectorBatch *result, VectorBatch *inputVecBatch) override;
    void AlignAggSchemaWithFilter(VectorBatch *result, VectorBatch *inputVecBatch,
        const int32_t filterIndex) override;
    void ProcessAlignAggSchema(VectorBatch *result, BaseVector *originVector,
        const std::shared_ptr<NullsHelper> nullMap, const bool aggFilter) override;

protected:
    CorrAggregator(const DataTypes &inputTypes, const DataTypes &outputTypes, std::vector<int32_t> &channels,
        const bool inputRaw, const bool outputPartial, const bool isOverflowAsNull);

    void ProcessSingleInternal(AggregateState *state, BaseVector *vector, const int32_t rowOffset,
        const int32_t rowCount, const std::shared_ptr<NullsHelper> nullMap) override;

    void ProcessGroupInternal(std::vector<AggregateState *> &rowStates, BaseVector *vector, const int32_t rowOffset,
        const std::shared_ptr<NullsHelper> nullMap) override;
};
} // namespace op
} // namespace omniruntime

#endif // OMNI_RUNTIME_CORR_AGGREGATOR_H
