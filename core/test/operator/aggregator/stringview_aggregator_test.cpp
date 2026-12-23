/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: StringView input for the min/max/first/last aggregators: flat, dictionary and constant
 *              encodings, with and without nulls, through the no-groupby, groupby, filter, extract,
 *              spill/unspill and adaptive-partial (AlignAggSchema) entry points.
 */
#include <gtest/gtest.h>
#include <algorithm>
#include <memory>
#include <string>
#include <vector>
#include "operator/aggregation/aggregator/aggregator.h"
#include "operator/aggregation/aggregator/aggregator_factory.h"
#include "operator/aggregation/aggregator/aggregator_util.h"
#include "operator/execution_context.h"
#include "type/data_type.h"
#include "type/data_types.h"
#include "util/type_util.h"
#include "vector/string_view.h"
#include "vector/vector.h"
#include "vector/vector_helper.h"

namespace omniruntime {
using namespace omniruntime::vec;
using namespace omniruntime::op;
using namespace omniruntime::type;

namespace {
enum class SvEncoding {
    FLAT,
    DICT,
    CONST
};

const std::vector<std::string>& Values()
{
    static const std::vector<std::string> values = {"zebra_long_value_0001",
                                                    "apple",
                                                    "mango_long_value_002",
                                                    "banana",
                                                    "a_short",
                                                    "kiwi_long_value_0003",
                                                    "pear",
                                                    "cherry"};
    return values;
}

int32_t RowCount()
{
    return static_cast<int32_t>(Values().size());
}

bool IsNullRow(int32_t row)
{
    return row % 3 == 1;
}

// Whether logical row `row` of MakeStringViews(enc, withNulls) is NULL.  The dictionary maps row r to
// dictionary entry n - 1 - r, and the nulls live on the dictionary entries.
bool RowIsNull(SvEncoding enc, bool withNulls, int32_t row)
{
    if (!withNulls || enc == SvEncoding::CONST) {
        return false;
    }
    return enc == SvEncoding::DICT ? IsNullRow(RowCount() - 1 - row) : IsNullRow(row);
}

// Row r of the logical input (the dictionary maps row r to value n - 1 - r).
std::string ValueAt(SvEncoding enc, int32_t row)
{
    const int32_t n = RowCount();
    switch (enc) {
        case SvEncoding::FLAT:
            return Values()[row];
        case SvEncoding::DICT:
            return Values()[n - 1 - row];
        default:
            return Values()[0];
    }
}

BaseVector* MakeStringViews(SvEncoding enc, bool withNulls)
{
    const int32_t n = RowCount();
    if (enc == SvEncoding::CONST) {
        return new ConstVector<StringView>(StringView(Values()[0]), OMNI_STRING_VIEW, n);
    }
    auto* flat = new Vector<StringView>(n);
    for (int32_t i = 0; i < n; ++i) {
        flat->SetValue(i, StringView(Values()[i]));
    }
    if (enc == SvEncoding::FLAT) {
        if (withNulls) {
            for (int32_t i = 0; i < n; ++i) {
                if (IsNullRow(i)) {
                    flat->SetNull(i);
                }
            }
        }
        return flat;
    }
    if (withNulls) {
        for (int32_t i = 0; i < n; ++i) {
            if (IsNullRow(n - 1 - i)) {
                flat->SetNull(n - 1 - i);
            }
        }
    }
    std::vector<int32_t> ids(n);
    for (int32_t i = 0; i < n; ++i) {
        ids[i] = n - 1 - i;
    }
    auto* dict = VectorHelper::CreateDictionary(ids.data(), n, flat);
    delete flat;
    return dict;
}

Vector<bool>* MakeFilter()
{
    const int32_t n = RowCount();
    auto* filter = new Vector<bool>(n);
    for (int32_t i = 0; i < n; ++i) {
        filter->SetValue(i, i % 2 == 0);
    }
    return filter;
}

Vector<bool>* MakeValueSet(bool value)
{
    const int32_t n = RowCount();
    auto* valueSet = new Vector<bool>(n);
    for (int32_t i = 0; i < n; ++i) {
        valueSet->SetValue(i, value);
    }
    return valueSet;
}

// Expected min (or max) over the non-null rows of the logical input.
std::string ExpectedMinMax(SvEncoding enc, bool withNulls, bool isMin)
{
    std::vector<std::string> seen;
    for (int32_t i = 0; i < RowCount(); ++i) {
        if (RowIsNull(enc, withNulls, i)) {
            continue;
        }
        seen.push_back(ValueAt(enc, i));
    }
    return isMin ? *std::min_element(seen.begin(), seen.end()) : *std::max_element(seen.begin(), seen.end());
}

struct AggCase {
    // Declared before agg: an aggregator may free state through the context's allocator when destroyed.
    std::unique_ptr<ExecutionContext> ctx;
    std::unique_ptr<Aggregator> agg;
    int32_t outCols;
};

std::unique_ptr<AggregateState[]> NewState(Aggregator* agg)
{
    auto state = std::make_unique<AggregateState[]>(agg->GetStateSize());
    agg->SetStateOffset(0);
    agg->InitState(state.get());
    return state;
}

std::vector<BaseVector*> NewOutputs(int32_t outCols, int32_t rows)
{
    std::vector<BaseVector*> out = {new Vector<StringView>(rows)};
    if (outCols == 2) {
        out.push_back(new Vector<bool>(rows));
    }
    return out;
}

void FreeOutputs(std::vector<BaseVector*>& out)
{
    for (auto* v : out) {
        delete v;
    }
    out.clear();
}

// The input batch: StringView column (plus the value-set column when the aggregator consumes partial
// results) and a trailing boolean filter column.
VectorBatch* MakeInput(SvEncoding enc, bool withNulls, bool partialInput)
{
    auto* batch = new VectorBatch(RowCount());
    batch->Append(MakeStringViews(enc, withNulls));
    if (partialInput) {
        batch->Append(MakeValueSet(true));
    }
    batch->Append(MakeFilter());
    return batch;
}

// Drives every StringView entry point of one aggregator; returns the no-groupby result of the first
// (unfiltered) pass when the aggregator produced a value.
std::string Drive(AggCase& c, SvEncoding enc, bool withNulls, bool partialInput, bool* isNull)
{
    const int32_t n = RowCount();
    const int32_t filterIndex = partialInput ? 2 : 1;
    std::string result;

    // no groupby, with and without filter
    {
        auto* batch = MakeInput(enc, withNulls, partialInput);
        auto state = NewState(c.agg.get());
        c.agg->ProcessGroup(state.get(), batch, 0, n);
        auto out = NewOutputs(c.outCols, 1);
        c.agg->ExtractValues(state.get(), out, 0);
        *isNull = out[0]->IsNull(0);
        if (!*isNull) {
            result = std::string(static_cast<Vector<StringView>*>(out[0])->GetValue(0));
        }
        auto filtered = NewState(c.agg.get());
        c.agg->ProcessGroupFilter(filtered.get(), batch, 0, filterIndex);
        c.agg->ExtractValues(filtered.get(), out, 0);
        FreeOutputs(out);
        VectorHelper::FreeVecBatch(batch);
    }

    // groupby: two groups, plain and filtered, then batch and spill extraction
    {
        auto* batch = MakeInput(enc, withNulls, partialInput);
        auto g0 = NewState(c.agg.get());
        auto g1 = NewState(c.agg.get());
        std::vector<AggregateState*> rowStates(n);
        for (int32_t i = 0; i < n; ++i) {
            rowStates[i] = (i % 2 == 0) ? g0.get() : g1.get();
        }
        c.agg->ProcessGroup(rowStates, batch, 0);
        c.agg->ProcessGroupFilter(rowStates, 0, batch, filterIndex, 0);
        std::vector<AggregateState*> groups = {g0.get(), g1.get()};
        auto out = NewOutputs(c.outCols, 2);
        c.agg->ExtractValuesBatch(groups, out, 0, 2);
        FreeOutputs(out);
        out = NewOutputs(c.outCols, 2);
        c.agg->ExtractValuesForSpill(groups, out);

        // unspill the spilled values into fresh states
        auto* spilled = new VectorBatch(2);
        for (auto* v : out) {
            spilled->Append(v);
        }
        out.clear();
        auto u0 = NewState(c.agg.get());
        auto u1 = NewState(c.agg.get());
        std::vector<UnspillRowInfo> rows = {{u0.get(), spilled, 0}, {u1.get(), spilled, 1}, {u0.get(), spilled, 1}};
        int32_t vectorIndex = 0;
        c.agg->ProcessGroupUnspill(rows, static_cast<int32_t>(rows.size()), vectorIndex);
        std::vector<AggregateState*> unspilled = {u0.get(), u1.get()};
        out = NewOutputs(c.outCols, 2);
        c.agg->ExtractValuesBatch(unspilled, out, 0, 2);
        FreeOutputs(out);
        VectorHelper::FreeVecBatch(spilled);
        VectorHelper::FreeVecBatch(batch);
    }
    return result;
}

void DriveAlign(AggCase& c, SvEncoding enc, bool withNulls)
{
    auto* batch = MakeInput(enc, withNulls, false);
    auto* plain = new VectorBatch(RowCount());
    c.agg->AlignAggSchema(plain, batch);
    VectorHelper::FreeVecBatch(plain);
    auto* filtered = new VectorBatch(RowCount());
    c.agg->AlignAggSchemaWithFilter(filtered, batch, 1);
    VectorHelper::FreeVecBatch(filtered);
    VectorHelper::FreeVecBatch(batch);
}

AggCase MakeMinMax(bool isMin, bool inputRaw, bool outputPartial)
{
    std::vector<int32_t> channels = {0};
    auto types = AggregatorUtil::WrapWithDataTypes(StringViewType());
    AggCase c;
    if (isMin) {
        MinAggregatorFactory factory;
        c.agg = factory.CreateAggregator(*types, *types, channels, inputRaw, outputPartial, false);
    } else {
        MaxAggregatorFactory factory;
        c.agg = factory.CreateAggregator(*types, *types, channels, inputRaw, outputPartial, false);
    }
    c.ctx = std::make_unique<ExecutionContext>(4096, nullptr);
    c.agg->SetExecutionContext(c.ctx.get());
    c.outCols = 1;
    return c;
}

AggCase MakeFirstLast(FunctionType type, bool inputRaw)
{
    std::vector<int32_t> channels = inputRaw ? std::vector<int32_t>{0} : std::vector<int32_t>{0, 1};
    auto inTypes = inputRaw ? AggregatorUtil::WrapWithDataTypes(StringViewType()) :
                              std::make_unique<DataTypes>(std::vector<DataTypePtr>{StringViewType(), BooleanType()});
    auto outTypes = std::make_unique<DataTypes>(std::vector<DataTypePtr>{StringViewType(), BooleanType()});
    AggCase c;
    if (type == OMNI_AGGREGATION_TYPE_FIRST_IGNORENULL || type == OMNI_AGGREGATION_TYPE_FIRST_INCLUDENULL) {
        FirstAggregatorFactory factory(type);
        c.agg = factory.CreateAggregator(*inTypes, *outTypes, channels, inputRaw, true, false);
    } else {
        LastAggregatorFactory factory(type);
        c.agg = factory.CreateAggregator(*inTypes, *outTypes, channels, inputRaw, true, false);
    }
    c.ctx = std::make_unique<ExecutionContext>(4096, nullptr);
    c.agg->SetExecutionContext(c.ctx.get());
    c.outCols = 2;
    return c;
}
} // namespace

TEST(StringViewAggregatorTest, MinMaxAllEncodingsAndEntryPoints)
{
    for (bool isMin : {true, false}) {
        for (SvEncoding enc : {SvEncoding::FLAT, SvEncoding::DICT, SvEncoding::CONST}) {
            for (bool withNulls : {false, true}) {
                SCOPED_TRACE(std::string(isMin ? "min" : "max") + " enc=" + std::to_string(static_cast<int>(enc)) +
                             " nulls=" + std::to_string(withNulls));
                auto c = MakeMinMax(isMin, true, true);
                ASSERT_NE(c.agg, nullptr);
                bool isNull = true;
                auto result = Drive(c, enc, withNulls, false, &isNull);
                ASSERT_FALSE(isNull);
                EXPECT_EQ(result, ExpectedMinMax(enc, withNulls, isMin));
                DriveAlign(c, enc, withNulls);
            }
        }
    }
}

TEST(StringViewAggregatorTest, FirstLastAllModesEncodingsAndEntryPoints)
{
    const FunctionType types[] = {OMNI_AGGREGATION_TYPE_FIRST_IGNORENULL, OMNI_AGGREGATION_TYPE_FIRST_INCLUDENULL,
                                  OMNI_AGGREGATION_TYPE_LAST_IGNORENULL, OMNI_AGGREGATION_TYPE_LAST_INCLUDENULL};
    for (auto type : types) {
        for (bool inputRaw : {true, false}) {
            for (SvEncoding enc : {SvEncoding::FLAT, SvEncoding::DICT, SvEncoding::CONST}) {
                if (!inputRaw && enc == SvEncoding::DICT) {
                    continue; // partial results arrive flat or constant, never dictionary-encoded
                }
                for (bool withNulls : {false, true}) {
                    SCOPED_TRACE("type=" + std::to_string(static_cast<int>(type)) + " raw=" + std::to_string(inputRaw) +
                                 " enc=" + std::to_string(static_cast<int>(enc)) +
                                 " nulls=" + std::to_string(withNulls));
                    auto c = MakeFirstLast(type, inputRaw);
                    ASSERT_NE(c.agg, nullptr);
                    bool isNull = true;
                    // First/last do not support AlignAggSchema (adaptive partial aggregation).
                    Drive(c, enc, withNulls, !inputRaw, &isNull);
                }
            }
        }
    }
}
TEST(StringViewAggregatorTest, CollectListAndSetStringViewEncodingsGroupAndAlign)
{
    for (bool isSet : {false, true}) {
        for (SvEncoding enc : {SvEncoding::FLAT, SvEncoding::DICT, SvEncoding::CONST}) {
            for (bool withNulls : {false, true}) {
                SCOPED_TRACE(std::string(isSet ? "set" : "list") + " enc=" + std::to_string(static_cast<int>(enc)) +
                             " nulls=" + std::to_string(withNulls));
                std::vector<int32_t> channels = {0};
                DataTypes inputTypes(std::vector<DataTypePtr>{StringViewType()});
                DataTypes outputTypes(std::vector<DataTypePtr>{std::make_shared<ArrayType>(VarcharType(100))});
                // Declared before agg: collect_set frees its hash maps through the context's allocator.
                auto ctx = std::make_unique<ExecutionContext>(4096, nullptr);
                std::unique_ptr<Aggregator> agg;
                if (isSet) {
                    CollectSetAggregatorFactory factory;
                    agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
                } else {
                    CollectListAggregatorFactory factory;
                    agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
                }
                ASSERT_NE(agg, nullptr);
                agg->SetExecutionContext(ctx.get());
                const int32_t n = RowCount();

                // no groupby
                auto* batch = MakeInput(enc, withNulls, false);
                auto state = NewState(agg.get());
                agg->ProcessGroup(state.get(), batch, 0, n);

                // groupby: two groups. The collect aggregators slice each row out of the input, and a
                // constant vector has no Slice (it returns nullptr for VARCHAR too), so constant input
                // only goes through the no-groupby path above.
                auto g0 = NewState(agg.get());
                auto g1 = NewState(agg.get());
                if (enc != SvEncoding::CONST) {
                    std::vector<AggregateState*> rowStates(n);
                    for (int32_t i = 0; i < n; ++i) {
                        rowStates[i] = (i % 2 == 0) ? g0.get() : g1.get();
                    }
                    agg->ProcessGroup(rowStates, batch, 0);
                }

                // adaptive partial aggregation: each raw row becomes a one-element array
                if (enc != SvEncoding::CONST) {
                    auto* aligned = new VectorBatch(n);
                    agg->AlignAggSchema(aligned, batch);
                    ASSERT_EQ(aligned->GetVectorCount(), 1);
                    for (int32_t i = 0; i < n; ++i) {
                        EXPECT_EQ(aligned->Get(0)->IsNull(i), RowIsNull(enc, withNulls, i)) << "row " << i;
                    }
                    VectorHelper::FreeVecBatch(aligned);
                }
                VectorHelper::FreeVecBatch(batch);
            }
        }
    }
}
} // namespace omniruntime
