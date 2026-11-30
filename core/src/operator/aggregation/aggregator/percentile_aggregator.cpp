/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include "percentile_aggregator.h"

#include <cmath>
#include <cstring>
#include <limits>

#include "typed_aggregator.h"
#include "vectorization/functions/SparkPercentileState.h"

namespace omniruntime::op {
using namespace type;
using namespace vec;
using vectorization::SparkPercentileState;
namespace {
using BinaryVector = Vector<LargeStringContainer<std::string_view>>;

SparkPercentileState::Key ReadKey(DataTypeId id, BaseVector *input, int32_t row)
{
    switch (id) {
        case OMNI_BYTE: return VectorHelper::GetFlatValue<OMNI_BYTE>(input, row);
        case OMNI_SHORT: return VectorHelper::GetFlatValue<OMNI_SHORT>(input, row);
        case OMNI_INT: return VectorHelper::GetFlatValue<OMNI_INT>(input, row);
        case OMNI_LONG: return VectorHelper::GetFlatValue<OMNI_LONG>(input, row);
        case OMNI_FLOAT: return SparkPercentileState::FloatKey(VectorHelper::GetFlatValue<OMNI_FLOAT>(input, row));
        case OMNI_DOUBLE: return SparkPercentileState::DoubleKey(VectorHelper::GetFlatValue<OMNI_DOUBLE>(input, row));
        case OMNI_DECIMAL64: return VectorHelper::GetFlatValue<OMNI_DECIMAL64>(input, row);
        case OMNI_DECIMAL128: return VectorHelper::GetFlatValue<OMNI_DECIMAL128>(input, row).ToInt128();
        case OMNI_INTERVAL_MONTHS: return VectorHelper::GetFlatValue<OMNI_INTERVAL_MONTHS>(input, row);
        case OMNI_INTERVAL_DAY_TIME: return VectorHelper::GetFlatValue<OMNI_INTERVAL_DAY_TIME>(input, row);
        default: OMNI_FAIL("Unsupported Spark percentile input type: {}", id);
    }
}

template <typename T>
T JavaIntegral(double value)
{
    if (std::isnan(value)) {
        return 0;
    }
    if (value >= static_cast<double>(std::numeric_limits<T>::max())) {
        return std::numeric_limits<T>::max();
    }
    if (value <= static_cast<double>(std::numeric_limits<T>::min())) {
        return std::numeric_limits<T>::min();
    }
    return static_cast<T>(value);
}

void WriteResult(BaseVector *output, int32_t row, double value)
{
    switch (output->GetTypeId()) {
        case OMNI_DOUBLE: static_cast<Vector<double> *>(output)->SetValue(row, value); return;
        case OMNI_INTERVAL_MONTHS:
            static_cast<Vector<int32_t> *>(output)->SetValue(row, JavaIntegral<int32_t>(value)); return;
        case OMNI_INTERVAL_DAY_TIME:
            static_cast<Vector<int64_t> *>(output)->SetValue(row, JavaIntegral<int64_t>(value)); return;
        default: OMNI_FAIL("Unsupported Spark percentile result type");
    }
}

class PercentileAggregator final : public TypedAggregator {
public:
    PercentileAggregator(const DataTypes &inputTypes, const DataTypes &outputTypes,
        const std::vector<int32_t> &channels, bool raw, bool partial, bool overflowAsNull,
        const PercentileOptions &options)
        : TypedAggregator(OMNI_AGGREGATION_TYPE_PERCENTILE, inputTypes, outputTypes, channels, raw, partial,
              overflowAsNull), options_(options), kind_(options.valueType->GetId()),
          scale_(options.valueType->isDecimal()
              ? static_cast<const DecimalDataType &>(*options.valueType).GetScale() : 0),
          valueChannel_(channels.at(0)), weightChannel_(raw ? channels.at(1) : -1), elementKind_(
              kind_ == OMNI_INTERVAL_MONTHS || kind_ == OMNI_INTERVAL_DAY_TIME ? kind_ : OMNI_DOUBLE)
    {}

    size_t GetStateSize() override { return kStateSize; }

    void InitState(AggregateState *state) override { Store(state + aggStateOffset, nullptr); }

    void InitStates(std::vector<AggregateState *> &states) override
    {
        for (auto *state : states) {
            InitState(state);
        }
    }

    void DestroyState(AggregateState *state) override { Release(state + aggStateOffset); }

    void ExtractValues(const AggregateState *state, std::vector<BaseVector *> &vectors, int32_t row) override
    {
        const auto *acc = Load(state + aggStateOffset);
        auto *out = vectors[0];
        if (IsOutputPartial()) {
            WriteBuffer(acc, out, row);
            return;
        }
        auto values = acc ? acc->Evaluate(options_.percentages, options_.reverse) : std::vector<double>{};
        if (values.empty()) {
            out->SetNull(row);
            return;
        }
        out->SetNotNull(row);
        if (!options_.returnArray) {
            WriteResult(out, row, values.front());
        } else {
            std::unique_ptr<BaseVector> elements(VectorHelper::CreateFlatVector(elementKind_, values.size()));
            for (size_t i = 0; i < values.size(); ++i) {
                WriteResult(elements.get(), i, values[i]);
            }
            static_cast<ArrayVector *>(out)->SetValue(row, elements.get());
        }
    }

    void ExtractValuesBatch(std::vector<AggregateState *> &states, std::vector<BaseVector *> &vectors,
        int32_t rowOffset, int32_t rowCount) override
    {
        for (int32_t i = 0; i < rowCount; ++i) {
            ExtractValues(states[i], vectors, rowOffset + i);
        }
    }

    std::vector<DataTypePtr> GetSpillType() override { return {VarBinaryType()}; }

    void ExtractValuesForSpill(std::vector<AggregateState *> &states, std::vector<BaseVector *> &vectors) override
    {
        for (size_t i = 0; i < states.size(); ++i) {
            auto *state = states[i] + aggStateOffset;
            WriteBuffer(Load(state), vectors[0], i);
            Release(state);
        }
    }

    void ProcessGroupUnspill(std::vector<UnspillRowInfo> &rows, int32_t rowCount, int32_t &vectorIndex) override
    {
        const int32_t channel = vectorIndex++;
        for (int32_t i = 0; i < rowCount; ++i) {
            auto &row = rows[i];
            auto *input = row.batch->Get(channel);
            if (!input->IsNull(row.rowIdx)) {
                Merge(row.state + aggStateOffset, input, row.rowIdx);
            }
        }
    }

    void AlignAggSchema(VectorBatch *output, VectorBatch *input) override
    {
        curVectorBatch = input;
        TypedAggregator::AlignAggSchema(output, input);
    }

    void AlignAggSchemaWithFilter(VectorBatch *output, VectorBatch *input, const int32_t filterIndex) override
    {
        curVectorBatch = input;
        TypedAggregator::AlignAggSchemaWithFilter(output, input, filterIndex);
    }

protected:
    BaseVector *GetVector(VectorBatch *batch, int32_t, int32_t,
        std::shared_ptr<NullsHelper> *nullMap) override
    {
        // Read NULL from each logical row (including dictionary/constant encodings).
        // The bitmap supplied by the base class then represents only the aggregate filter.
        *nullMap = nullptr;
        return batch->Get(valueChannel_);
    }

    void ProcessSingleInternal(AggregateState *state, BaseVector *input, const int32_t offset,
        const int32_t count, const std::shared_ptr<NullsHelper> nullMap) override
    {
        for (int32_t i = 0; i < count; ++i) {
            const int32_t row = offset + i;
            if (!input->IsNull(row) && (!nullMap || !(*nullMap)[i])) {
                Update(state, input, row);
            }
        }
    }

    void ProcessGroupInternal(std::vector<AggregateState *> &states, BaseVector *input,
        const int32_t offset, const std::shared_ptr<NullsHelper> nullMap) override
    {
        for (size_t i = 0; i < states.size(); ++i) {
            const int32_t row = offset + i;
            if (!input->IsNull(row) && (!nullMap || !(*nullMap)[i])) {
                Update(states[i] + aggStateOffset, input, row);
            }
        }
    }

    void ProcessAlignAggSchema(VectorBatch *output, BaseVector *input,
        const std::shared_ptr<NullsHelper> nullMap, const bool) override
    {
        OMNI_CHECK(IsOutputPartial(), "Spark percentile passthrough requires partial output");
        const int32_t size = input ? input->GetSize() : 0;
        std::unique_ptr<BaseVector> buffer(VectorHelper::CreateFlatVector(OMNI_VARBINARY, size));
        for (int32_t i = 0; i < size; ++i) {
            if (!IsInputRaw() && !input->IsNull(i)) {
                static_cast<BinaryVector *>(buffer.get())->SetValue(i, VectorHelper::GetFlatValue<OMNI_VARBINARY>(input, i));
                continue;
            }
            SparkPercentileState acc(kind_, scale_);
            if (IsInputRaw() && !input->IsNull(i) && (!nullMap || !(*nullMap)[i])) {
                const auto frequency = Frequency(i);
                if (frequency != 0) {
                    acc.Add(ReadKey(kind_, input, i), frequency);
                }
            }
            WriteBuffer(&acc, buffer.get(), i);
        }
        output->Append(buffer.release());
    }

private:
    static constexpr size_t kStateSize = sizeof(SparkPercentileState *);

    static SparkPercentileState *Load(const AggregateState *state)
    {
        SparkPercentileState *acc;
        std::memcpy(&acc, state, kStateSize);
        return acc;
    }

    static void Store(AggregateState *state, SparkPercentileState *acc)
    {
        std::memcpy(state, &acc, kStateSize);
    }

    SparkPercentileState &GetOrCreate(AggregateState *state)
    {
        auto *acc = Load(state);
        if (!acc) {
            auto owned = std::make_unique<SparkPercentileState>(kind_, scale_);
            acc = owned.get();
            states_.emplace(acc, std::move(owned));
            Store(state, acc);
        }
        return *acc;
    }

    void Release(AggregateState *state)
    {
        states_.erase(Load(state));
        Store(state, nullptr);
    }

    int64_t Frequency(int32_t row) const
    {
        auto *weight = curVectorBatch->Get(weightChannel_);
        return weight->IsNull(row) ? 0 : VectorHelper::GetFlatValue<OMNI_LONG>(weight, row);
    }

    void Update(AggregateState *state, BaseVector *input, int32_t row)
    {
        if (!IsInputRaw()) {
            Merge(state, input, row);
            return;
        }
        const auto frequency = Frequency(row);
        if (frequency != 0) {
            GetOrCreate(state).Add(ReadKey(kind_, input, row), frequency);
        }
    }

    void Merge(AggregateState *state, BaseVector *input, int32_t row)
    {
        const auto buffer = VectorHelper::GetFlatValue<OMNI_VARBINARY>(input, row);
        if (buffer != std::string_view("\xff\xff\xff\xff", 4)) {
            GetOrCreate(state).Merge(buffer);
        }
    }

    static void WriteBuffer(const SparkPercentileState *state, BaseVector *out, int32_t row)
    {
        const auto buffer = state ? state->Serialize() : std::string(4, static_cast<char>(0xff));
        static_cast<BinaryVector *>(out)->SetValue(row, std::string_view(buffer));
        out->SetNotNull(row);
    }

    const PercentileOptions options_;
    const DataTypeId kind_;
    const int scale_;
    const int32_t valueChannel_;
    const int32_t weightChannel_;
    const DataTypeId elementKind_;
    std::unordered_map<SparkPercentileState *, std::unique_ptr<SparkPercentileState>> states_;
};
} // namespace

std::unique_ptr<Aggregator> PercentileAggregatorFactory::CreateAggregator(const DataTypes &inputTypes,
    const DataTypes &outputTypes, std::vector<int32_t> &channels, bool inputRaw, bool outputPartial,
    bool isOverflowAsNull)
{
    OMNI_CHECK(options_.valueType && inputTypes.GetSize() == (inputRaw ? 2 : 1) &&
        channels.size() == static_cast<size_t>(inputTypes.GetSize()) && outputTypes.GetSize() == 1,
        "Invalid Spark percentile aggregation signature");
    const auto input = inputTypes.GetType(0);
    OMNI_CHECK(inputRaw ? *input == *options_.valueType && inputTypes.GetType(1)->GetId() == OMNI_LONG
                         : input->GetId() == OMNI_VARBINARY, "Invalid Spark percentile inputs");
    const auto kind = options_.valueType->GetId();
    const auto element = (kind == OMNI_INTERVAL_MONTHS || kind == OMNI_INTERVAL_DAY_TIME) ? kind : OMNI_DOUBLE;
    const auto output = outputTypes.GetType(0);
    OMNI_CHECK(output->GetId() == (outputPartial ? OMNI_VARBINARY : (options_.returnArray ? OMNI_ARRAY : element)),
        "Invalid Spark percentile output");
    if (!outputPartial && options_.returnArray) {
        OMNI_CHECK(static_cast<const ArrayType &>(*output).ElementType()->GetId() == element,
            "Invalid Spark percentile array element type");
    }
    return std::make_unique<PercentileAggregator>(inputTypes, outputTypes, channels, inputRaw, outputPartial,
        isOverflowAsNull, options_);
}
} // namespace omniruntime::op
