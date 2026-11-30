/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Spark sequence vector function tests.
 */
#include <gtest/gtest.h>
#include <exception>
#include <initializer_list>
#include <limits>
#include <memory>
#include <stack>
#include <string>
#include <string_view>
#include <vector>

#include "codegen/func_signature.h"
#include "expression/expressions.h"
#include "test/util/test_util.h"
#include "vector/array_vector.h"
#include "vector/row_vector.h"
#include "vector/vector_helper.h"
#include "vectorization/ExprEval.h"
#include "vectorization/VectorFunction.h"
#include "vectorization/registration/Register.h"

namespace {
using namespace omniruntime;
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;

class SequenceTest : public ::testing::Test {
protected:
    static void SetUpTestSuite()
    {
        RegisterFunctions::RegisterAllFunctions("");
    }

    static std::unique_ptr<BaseVector> Run(const std::string &name, std::initializer_list<BaseVector *> inputs)
    {
        std::vector<DataTypeId> types;
        std::stack<BaseVector *> args;
        for (auto *input : inputs) {
            types.push_back(input->GetTypeId());
            args.push(input);
        }
        auto signature = std::make_shared<codegen::FunctionSignature>(name, types, OMNI_ARRAY);
        auto function = VectorFunction::Find(signature);
        if (!function) {
            ADD_FAILURE() << "Missing signature " << signature->ToString();
            for (auto *input : inputs) {
                delete input;
            }
            return nullptr;
        }
        op::ExecutionContext context;
        context.SetResultRowSize((*inputs.begin())->GetSize());
        auto output = std::make_shared<ArrayType>(std::make_shared<DataType>(types.front()));
        BaseVector *result = nullptr;
        function->Apply(args, output, result, &context);
        auto *array = dynamic_cast<ArrayVector *>(result);
        if (array && array->GetElementVector()) {
            EXPECT_EQ(array->GetElementVector()->GetTypeId(), types.front());
        }
        return std::unique_ptr<BaseVector>(result);
    }

    template <typename T>
    static BaseVector *Flat(DataTypeId type, std::initializer_list<T> values)
    {
        auto *vec = static_cast<Vector<T> *>(VectorHelper::CreateFlatVector(type, values.size()));
        int row = 0;
        for (T value : values) {
            vec->SetValue(row++, value);
        }
        return vec;
    }

    template <typename T>
    static void ExpectRow(BaseVector *result, int row, std::initializer_list<T> values)
    {
        auto *array = dynamic_cast<ArrayVector *>(result);
        ASSERT_NE(array, nullptr);
        ASSERT_FALSE(array->IsNull(row));
        ASSERT_EQ(array->GetSize(row), values.size());
        auto elements = array->GetElementVector();
        auto offset = array->GetOffset(row);
        for (T value : values) {
            ASSERT_FALSE(elements->IsNull(offset));
            EXPECT_EQ(VectorHelper::GetValueFromVector<T>(elements.get(), offset), value);
            ++offset;
        }
    }

    template <typename T>
    static void CheckInteger(DataTypeId type)
    {
        auto result = Run("sequence", {Flat<T>(type, {2, 5}), Flat<T>(type, {4, 3})});
        ExpectRow<T>(result.get(), 0, {2, 3, 4});
        ExpectRow<T>(result.get(), 1, {5, 4, 3});
        result = Run("sequence", {Flat<T>(type, {5, 2}), Flat<T>(type, {0, 2}), Flat<T>(type, {-2, 0})});
        ExpectRow<T>(result.get(), 0, {5, 3, 1});
        ExpectRow<T>(result.get(), 1, {2});
    }

    static BaseVector *CalendarStep(int32_t months, int32_t days, int64_t micros)
    {
        return new RowVector(1, std::vector<std::shared_ptr<BaseVector>>{
            std::shared_ptr<BaseVector>(Flat<int32_t>(OMNI_INT, {months})),
            std::shared_ptr<BaseVector>(Flat<int32_t>(OMNI_INT, {days})),
            std::shared_ptr<BaseVector>(Flat<int64_t>(OMNI_LONG, {micros}))});
    }

    static BaseVector *Zone(std::string_view id = "UTC")
    {
        return new ConstVector<std::string_view>(id, OMNI_VARCHAR, 1);
    }
};

TEST_F(SequenceTest, IntegerSignaturesAndBoundaries)
{
    CheckInteger<int8_t>(OMNI_BYTE);
    CheckInteger<int16_t>(OMNI_SHORT);
    CheckInteger<int32_t>(OMNI_INT);
    CheckInteger<int64_t>(OMNI_LONG);
    constexpr auto low = std::numeric_limits<int64_t>::min();
    constexpr auto high = std::numeric_limits<int64_t>::max();
    auto result = Run("sequence", {Flat<int64_t>(OMNI_LONG, {high - 6}), Flat<int64_t>(OMNI_LONG, {high}),
        Flat<int64_t>(OMNI_LONG, {3})});
    ExpectRow<int64_t>(result.get(), 0, {high - 6, high - 3, high});
    EXPECT_THROW(Run("sequence", {Flat<int64_t>(OMNI_LONG, {low}), Flat<int64_t>(OMNI_LONG, {high})}), std::exception);
    // Each row fits Spark. The combined length fits int32_t but overflows bitmap rounding.
    constexpr int32_t last = std::numeric_limits<int32_t>::max() / 2 - 1;
    EXPECT_THROW(Run("sequence", {Flat<int32_t>(OMNI_INT, {0, 0}),
        Flat<int32_t>(OMNI_INT, {last, last})}), std::exception);
    EXPECT_THROW(Run("sequence", {Flat<int32_t>(OMNI_INT, {1}), Flat<int32_t>(OMNI_INT, {2}),
        Flat<int32_t>(OMNI_INT, {-1})}), std::exception);
    EXPECT_THROW(Run("sequence", {Flat<int32_t>(OMNI_INT, {1}), Flat<int32_t>(OMNI_INT, {2}),
        Flat<int32_t>(OMNI_INT, {0})}), std::exception);
}

TEST_F(SequenceTest, IndependentDictionariesAndConstantNull)
{
    DataType type(OMNI_INT);
    int32_t starts[] = {5, 2};
    int32_t stops[] = {4, 5};
    int32_t startIds[] = {1, 0, 1};
    int32_t stopIds[] = {0, 1, 0};
    auto *start = TestUtil::CreateDictionaryVector(type, 2, startIds, 3, starts);
    auto *stop = TestUtil::CreateDictionaryVector(type, 2, stopIds, 3, stops);
    stop->SetNull(2);
    auto result = Run("sequence", {start, stop, new ConstVector<int32_t>(2, OMNI_INT, 3)});
    ExpectRow<int32_t>(result.get(), 0, {2, 4});
    ExpectRow<int32_t>(result.get(), 1, {5});
    ASSERT_NE(result, nullptr);
    EXPECT_TRUE(result->IsNull(2));

    auto *nullStep = new ConstVector<int32_t>(0, OMNI_INT);
    nullStep->SetNull(0);
    result = Run("sequence", {Flat<int32_t>(OMNI_INT, {0, 2, 4}), new ConstVector<int32_t>(5, OMNI_INT, 3),
        nullStep});
    ASSERT_NE(result, nullptr);
    for (int row = 0; row < 3; ++row) {
        EXPECT_TRUE(result->IsNull(row));
    }
}

TEST_F(SequenceTest, DateStepsAndMonthEnds)
{
    auto result = Run("sequence", {Flat<int32_t>(OMNI_DATE32, {1}), Flat<int32_t>(OMNI_DATE32, {-1}), Zone()});
    ExpectRow<int32_t>(result.get(), 0, {1, 0, -1});
    // January 31, February 29 and March 31 of 2020.
    const int32_t startId[] = {1};
    auto dateValues = std::make_shared<AlignedBuffer<int32_t>>(2);
    dateValues->GetBuffer()[0] = 0;
    dateValues->GetBuffer()[1] = 18292;
    auto dates = std::make_shared<DictionaryContainer<int32_t>>(startId, 1, dateValues, 2);
    std::unique_ptr<BaseVector> months(Flat<int32_t>(OMNI_INT, {1}));
    int32_t monthId[] = {0};
    result = Run("sequence", {new Vector<DictionaryContainer<int32_t>>(1, dates, nullptr, OMNI_DATE32),
        Flat<int32_t>(OMNI_DATE32, {18352}),
        VectorHelper::CreateDictionaryVector(monthId, 1, months.get(), OMNI_INT), Zone()});
    ExpectRow<int32_t>(result.get(), 0, {18292, 18321, 18352});
    result = Run("sequence", {Flat<int32_t>(OMNI_DATE32, {18292}), Flat<int32_t>(OMNI_DATE32, {18352}),
        Flat<int32_t>(OMNI_INTERVAL_MONTHS, {1}), Zone()});
    ExpectRow<int32_t>(result.get(), 0, {18292, 18321, 18352});
    // Add n months and then n days to January 31: March 1, April 2.
    result = Run("sequence", {Flat<int32_t>(OMNI_DATE32, {18292}), Flat<int32_t>(OMNI_DATE32, {18354}),
        CalendarStep(1, 1, 0), Zone()});
    ExpectRow<int32_t>(result.get(), 0, {18292, 18322, 18354});
    EXPECT_THROW(Run("sequence", {Flat<int32_t>(OMNI_DATE32, {0}), Flat<int32_t>(OMNI_DATE32, {1}),
        CalendarStep(0, 0, 1), Zone()}),
        std::exception);
}

TEST_F(SequenceTest, CalendarColumnProjectionWithEncodedChildren)
{
    std::unique_ptr<BaseVector> days(Flat<int32_t>(OMNI_INT, {1, 0}));
    days->SetNull(1);
    std::unique_ptr<BaseVector> micros(Flat<int64_t>(OMNI_LONG, {0, 1}));
    int32_t dayIds[] = {1, 0, 0, 0}, microIds[] = {0, 1, 0, 0};
    auto *interval = new RowVector(4, std::vector<std::shared_ptr<BaseVector>>{
        std::make_shared<ConstVector<int32_t>>(1, OMNI_INT, 4),
        std::shared_ptr<BaseVector>(VectorHelper::CreateDictionaryVector(dayIds, 4, days.get(), OMNI_INT)),
        std::shared_ptr<BaseVector>(VectorHelper::CreateDictionaryVector(microIds, 4, micros.get(), OMNI_LONG))});
    static_cast<BaseVector *>(interval)->SetNull(2); // parent-only NULL
    auto *stop = new ConstVector<int32_t>(18355, OMNI_DATE32, 4);
    stop->SetNull(3);
    VectorBatch batch(4);
    batch.Append(Flat<int32_t>(OMNI_DATE32, {18292, 18292, 18292, 18292}));
    batch.Append(stop);
    batch.Append(interval);
    batch.Append(Zone());
    using expressions::FieldExpr;
    auto date = std::make_shared<DataType>(OMNI_DATE32);
    expressions::FuncExpr expr("sequence", {new FieldExpr(0, date), new FieldExpr(1, date),
        new FieldExpr(2, std::make_shared<DataType>(OMNI_ROW)),
        new FieldExpr(3, std::make_shared<DataType>(OMNI_VARCHAR))}, std::make_shared<ArrayType>(date));
    bool selected[] = {false, true, true, true};
    for (bool filtered : {false, true}) {
        op::ExecutionContext context;
        context.hasFilter = filtered;
        context.SetIsSelectRow(selected);
        context.SetResultRowSize(filtered ? 3 : 4);
        ExprEval eval(&batch, &context);
        eval.VisitExpr(expr);
        std::unique_ptr<BaseVector> result(eval.GetResult());
        ASSERT_NE(result, nullptr);
        if (!filtered) {
            EXPECT_TRUE(result->IsNull(0));
        }
        const int valid = filtered ? 0 : 1;
        ExpectRow<int32_t>(result.get(), valid, {18292, 18322, 18354});
        EXPECT_TRUE(result->IsNull(valid + 1));
        EXPECT_TRUE(result->IsNull(valid + 2));
    }
}

TEST_F(SequenceTest, TimestampDayAcrossDstAndMicroseconds)
{
    // New York noon March 9 to noon March 10, 2024 spans 23 UTC hours.
    constexpr int64_t start = 1710003600000000;
    constexpr int64_t stop = 1710086400000000;
    auto result = Run("sequence", {Flat<int64_t>(OMNI_TIMESTAMP, {start}),
        Flat<int64_t>(OMNI_TIMESTAMP, {stop}), Zone("America/New_York")});
    ExpectRow<int64_t>(result.get(), 0, {start, stop});
    // The same local timestamps use a 24-hour day on the NTZ timeline.
    constexpr int64_t localStart = 1709985600000000;
    constexpr int64_t localStop = 1710072000000000;
    result = Run("sequence", {Flat<int64_t>(OMNI_TIMESTAMP, {localStart}),
        Flat<int64_t>(OMNI_TIMESTAMP, {localStop}), Zone("Z")});
    ExpectRow<int64_t>(result.get(), 0, {localStart, localStop});
    result = Run("sequence", {Flat<int64_t>(OMNI_TIMESTAMP, {-1}), Flat<int64_t>(OMNI_TIMESTAMP, {2}),
        Flat<int64_t>(OMNI_INTERVAL_DAY_TIME, {2}), Zone()});
    ExpectRow<int64_t>(result.get(), 0, {-1, 1});

    // A 30-second offset puts both instants on the last day of their local months.
    constexpr int64_t january = 1580428785000000;
    constexpr int64_t february = 1582934385000000;
    result = Run("sequence", {Flat<int64_t>(OMNI_TIMESTAMP, {january}),
        Flat<int64_t>(OMNI_TIMESTAMP, {february}), Flat<int32_t>(OMNI_INT, {1}), Zone("offset:30")});
    ExpectRow<int64_t>(result.get(), 0, {january, february});
}
} // namespace
