/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: vectorized decimal helpers used by preferVectorizationExpression plans:
 *   divide(DECIMAL64, DECIMAL64) -> DECIMAL64 (NULL on divide-by-zero / overflow),
 *   UnscaledValue(DECIMAL64 | LONG) -> LONG, MakeDecimal(LONG | INT | DECIMAL64) -> DECIMAL.
 */

#include <gtest/gtest.h>
#include <stack>
#include <vector>

#include "codegen/func_signature.h"
#include "operator/execution_context.h"
#include "util/type_util.h"
#include "vector/vector.h"
#include "vector/vector_helper.h"
#include "vectorization/VectorFunction.h"
#include "vectorization/registration/Register.h"

using namespace omniruntime;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::codegen;

namespace {
class DecimalVectorFunctionsEnvironment : public ::testing::Environment {
public:
    void SetUp() override
    {
        RegisterFunctions::RegisterAllFunctions("");
    }
};

::testing::Environment* const decimalVectorFunctionsEnv =
    ::testing::AddGlobalTestEnvironment(new DecimalVectorFunctionsEnvironment);

// values[i] == nullopt-like sentinel INT64_MIN marks a NULL row.
constexpr int64_t kNull = INT64_MIN;

BaseVector* MakeInt64(DataTypeId id, const DataTypePtr& type, const std::vector<int64_t>& values)
{
    auto* vec = VectorHelper::CreateFlatVector(id, static_cast<int32_t>(values.size()));
    VectorHelper::SetVectorDataType(vec, type.get());
    auto* typed = static_cast<Vector<int64_t>*>(vec);
    for (size_t i = 0; i < values.size(); ++i) {
        if (values[i] == kNull) {
            vec->SetNull(static_cast<int32_t>(i));
        } else {
            typed->SetValue(static_cast<int32_t>(i), values[i]);
        }
    }
    return vec;
}

BaseVector* Apply(const std::string& name, const std::vector<BaseVector*>& inputs, const DataTypePtr& outputType,
                  BaseVector* result = nullptr)
{
    std::vector<DataTypeId> ids;
    for (auto* in : inputs) {
        ids.push_back(in->GetTypeId());
    }
    auto fn = VectorFunction::Find(std::make_shared<FunctionSignature>(name, ids, outputType->GetId()));
    EXPECT_NE(fn, nullptr) << name << " not registered";
    if (fn == nullptr) {
        return nullptr;
    }
    ExecutionContext ctx(4096, nullptr);
    ctx.SetResultRowSize(inputs[0]->GetSize());
    std::stack<BaseVector*> args;
    for (auto* in : inputs) {
        args.push(in);
    }
    fn->Apply(args, outputType, result, &ctx);
    return result;
}
} // namespace

TEST(DecimalVectorFunctionsTest, DivideDecimal64HandlesNullZeroAndOverflow)
{
    auto leftType = Decimal64Type(7, 2);
    auto rightType = Decimal64Type(7, 2);
    // 12.34 / 2.00, 5.00 / 0.00, NULL / 3.00, 1.00 / NULL, 99999.99 / 0.01 (overflows decimal(7,2))
    auto* left = MakeInt64(OMNI_DECIMAL64, leftType, {1234, 500, kNull, 100, 9999999});
    auto* right = MakeInt64(OMNI_DECIMAL64, rightType, {200, 0, 300, kNull, 1});
    auto* result = Apply("divide", {left, right}, Decimal64Type(7, 2));
    ASSERT_NE(result, nullptr);
    auto* out = static_cast<Vector<int64_t>*>(result);
    EXPECT_FALSE(result->IsNull(0));
    EXPECT_EQ(out->GetValue(0), 617);
    EXPECT_TRUE(result->IsNull(1));
    EXPECT_TRUE(result->IsNull(2));
    EXPECT_TRUE(result->IsNull(3));
    EXPECT_TRUE(result->IsNull(4));
    delete result;
}

TEST(DecimalVectorFunctionsTest, UnscaledValueCopiesDecimalAndLongPayload)
{
    auto* decimals = MakeInt64(OMNI_DECIMAL64, Decimal64Type(17, 2), {12345, kNull, -7});
    auto* fromDecimal = Apply("UnscaledValue", {decimals}, LongType());
    ASSERT_NE(fromDecimal, nullptr);
    EXPECT_EQ(static_cast<Vector<int64_t>*>(fromDecimal)->GetValue(0), 12345);
    EXPECT_TRUE(fromDecimal->IsNull(1));
    EXPECT_EQ(static_cast<Vector<int64_t>*>(fromDecimal)->GetValue(2), -7);
    delete fromDecimal;

    auto* longs = MakeInt64(OMNI_LONG, LongType(), {42, kNull});
    auto* preallocated = VectorHelper::CreateFlatVector(OMNI_LONG, 2);
    auto* fromLong = Apply("UnscaledValue", {longs}, LongType(), preallocated);
    ASSERT_EQ(fromLong, preallocated);
    EXPECT_EQ(static_cast<Vector<int64_t>*>(fromLong)->GetValue(0), 42);
    EXPECT_TRUE(fromLong->IsNull(1));
    delete fromLong;
}

TEST(DecimalVectorFunctionsTest, MakeDecimalKeepsUnscaledLongAndCastsOtherInputs)
{
    auto* longs = MakeInt64(OMNI_LONG, LongType(), {1999, kNull});
    auto* fromLong = Apply("MakeDecimal", {longs}, Decimal64Type(17, 2));
    ASSERT_NE(fromLong, nullptr);
    EXPECT_EQ(static_cast<Vector<int64_t>*>(fromLong)->GetValue(0), 1999);
    EXPECT_TRUE(fromLong->IsNull(1));
    delete fromLong;

    auto* ints = VectorHelper::CreateFlatVector(OMNI_INT, 2);
    static_cast<Vector<int32_t>*>(ints)->SetValue(0, 7);
    ints->SetNull(1);
    auto* fromInt = Apply("MakeDecimal", {ints}, Decimal64Type(10, 0));
    ASSERT_NE(fromInt, nullptr);
    EXPECT_FALSE(fromInt->IsNull(0));
    EXPECT_TRUE(fromInt->IsNull(1));
    delete fromInt;

    auto* decimals = MakeInt64(OMNI_DECIMAL64, Decimal64Type(10, 2), {12345, kNull});
    auto* widened = Apply("MakeDecimal", {decimals}, Decimal128Type(20, 2));
    ASSERT_NE(widened, nullptr);
    EXPECT_FALSE(widened->IsNull(0));
    EXPECT_TRUE(widened->IsNull(1));
    delete widened;
}
