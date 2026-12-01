/*
* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
* Description: Unit tests for comparison expressions equal (= / ==) and notEqual (!=)
*              Support types: boolean, integer, float/double, string, DATE, timestamp, binary.
*/

#include <gtest/gtest.h>
#include <limits>
#include <vector>
#include <string>
#include "test/util/test_util.h"
#include "expression/expr_verifier.h"
#include "vectorization/registration/Register.h"
#include "vectorization/ExprEval.h"
#include "vectorization/VectorFunction.h"
#include "vectorization/functions/Comparisons.h"
#include "codegen/func_signature.h"
#include "type/data_type.h"
#include "vector/array_vector.h"
#include "vector/row_vector.h"
#include "vector/vector_helper.h"
#include "vector/large_string_container.h"

using namespace omniruntime;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::codegen;

template <typename T, DataTypeId typeId>
void TestComparisonOp(const std::string& functionName,
                     const std::vector<T>& leftData,
                     const std::vector<bool>& leftNulls,
                     const std::vector<T>& rightData,
                     const std::vector<bool>& rightNulls,
                     const std::vector<bool>& expectedResults,
                     const std::vector<bool>& expectedNulls) {
    int32_t rowSize = static_cast<int32_t>(leftData.size());
    ASSERT_EQ(rightData.size(), leftData.size());
    ASSERT_EQ(expectedResults.size(), leftData.size());
    ASSERT_EQ(expectedNulls.size(), leftData.size());

    BaseVector* leftVec = VectorHelper::CreateFlatVector(typeId, rowSize);
    auto* leftVector = static_cast<Vector<T>*>(leftVec);
    for (int32_t i = 0; i < rowSize; ++i) {
        leftVector->SetValue(i, leftData[i]);
        leftNulls[i] ? leftVector->SetNull(i) : leftVector->SetNotNull(i);
    }

    BaseVector* rightVec = VectorHelper::CreateFlatVector(typeId, rowSize);
    auto* rightVector = static_cast<Vector<T>*>(rightVec);
    for (int32_t i = 0; i < rowSize; ++i) {
        rightVector->SetValue(i, rightData[i]);
        rightNulls[i] ? rightVector->SetNull(i) : rightVector->SetNotNull(i);
    }

    std::vector<DataTypeId> argTypes = {typeId, typeId};
    auto signature = std::make_shared<FunctionSignature>(functionName, argTypes, OMNI_BOOLEAN);
    auto vectorFunction = VectorFunction::Find(signature);
    ASSERT_NE(vectorFunction, nullptr) << "Function " << functionName << " not found for type " << static_cast<int>(typeId);

    ExecutionContext context;
    context.SetResultRowSize(rowSize);

    std::stack<BaseVector*> args;
    args.push(leftVec);
    args.push(rightVec);

    BaseVector* result = nullptr;
    auto resultType = std::make_shared<DataType>(OMNI_BOOLEAN);
    vectorFunction->Apply(args, resultType, result, &context);

    auto* resultVector = static_cast<Vector<bool>*>(result);
    ASSERT_NE(resultVector, nullptr);
    for (int32_t i = 0; i < rowSize; ++i) {
        EXPECT_EQ(resultVector->IsNull(i), expectedNulls[i]);
        if (!expectedNulls[i]) {
            EXPECT_EQ(resultVector->GetValue(i), expectedResults[i])
                << "Mismatch at index " << i << " for " << functionName
                << " expected=" << expectedResults[i];
        }
    }
    delete result;
}

// String (VARCHAR) and binary (VARBINARY) use LargeStringContainer<std::string_view>
void TestComparisonOpStringLike(DataTypeId typeId,
                                const std::string& functionName,
                                const std::vector<std::string>& leftData,
                                const std::vector<bool>& leftNulls,
                                const std::vector<std::string>& rightData,
                                const std::vector<bool>& rightNulls,
                                const std::vector<bool>& expectedResults,
                                const std::vector<bool>& expectedNulls) {
    int32_t rowSize = static_cast<int32_t>(leftData.size());
    ASSERT_EQ(rightData.size(), leftData.size());
    ASSERT_EQ(expectedResults.size(), leftData.size());
    ASSERT_EQ(expectedNulls.size(), leftData.size());

    using VarcharVector = Vector<LargeStringContainer<std::string_view>>;
    BaseVector* leftVec = VectorHelper::CreateFlatVector(typeId, rowSize);
    auto* leftVector = dynamic_cast<VarcharVector*>(leftVec);
    for (int32_t i = 0; i < rowSize; ++i) {
        std::string_view lsv(leftData[i]);
        leftVector->SetValue(i, lsv);
        leftNulls[i] ? leftVector->SetNull(i) : leftVector->SetNotNull(i);
    }

    BaseVector* rightVec = VectorHelper::CreateFlatVector(typeId, rowSize);
    auto* rightVector = dynamic_cast<VarcharVector*>(rightVec);
    for (int32_t i = 0; i < rowSize; ++i) {
        std::string_view rsv(rightData[i]);
        rightVector->SetValue(i, rsv);
        rightNulls[i] ? rightVector->SetNull(i) : rightVector->SetNotNull(i);
    }

    std::vector<DataTypeId> argTypes = {typeId, typeId};
    auto signature = std::make_shared<FunctionSignature>(functionName, argTypes, OMNI_BOOLEAN);
    auto vectorFunction = VectorFunction::Find(signature);
    ASSERT_NE(vectorFunction, nullptr) << "Function " << functionName << " not found for type " << static_cast<int>(typeId);

    ExecutionContext context;
    context.SetResultRowSize(rowSize);

    std::stack<BaseVector*> args;
    args.push(leftVec);
    args.push(rightVec);

    BaseVector* result = nullptr;
    auto resultType = std::make_shared<DataType>(OMNI_BOOLEAN);
    vectorFunction->Apply(args, resultType, result, &context);

    auto* resultVector = static_cast<Vector<bool>*>(result);
    ASSERT_NE(resultVector, nullptr);
    for (int32_t i = 0; i < rowSize; ++i) {
        EXPECT_EQ(resultVector->IsNull(i), expectedNulls[i]);
        if (!expectedNulls[i]) {
            EXPECT_EQ(resultVector->GetValue(i), expectedResults[i])
                << "Mismatch at index " << i << " for " << functionName
                << " left=" << leftData[i] << " right=" << rightData[i]
                << " expected=" << expectedResults[i];
        }
    }
    delete result;
}

class ComparisonTest : public ::testing::Test {
protected:
    void SetUp() override {
        RegisterFunctions::Register();
    }
};

// equal: = or == (both map to "equal")
TEST_F(ComparisonTest, EqualBoolean) {
    std::vector<bool> left  = {true,  true,  false, false};
    std::vector<bool> leftNulls  = {false,  false,  false, false};
    std::vector<bool> right = {true,  false, true,  false};
    std::vector<bool> rightNulls = {false,  false, false,  false};
    std::vector<bool> expected = {true, false, false, true};
    std::vector<bool> expectedNulls = {false, false, false, false};
    TestComparisonOp<bool, OMNI_BOOLEAN>("equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

// Spark / SQL: NULL = NULL and NULL = value are unknown (NULL), not false.
TEST_F(ComparisonTest, EqualBoolean_NullSemanticsLikeSpark) {
    std::vector<bool> left = {true, false, true, false, true};
    std::vector<bool> leftNulls = {false, false, true, true, false};
    std::vector<bool> right = {true, false, true, false, false};
    std::vector<bool> rightNulls = {false, false, true, false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, true, true, true};
    TestComparisonOp<bool, OMNI_BOOLEAN>("equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualInt_NullSemanticsLikeSpark) {
    std::vector<int32_t> left = {1, 2, 3, 4, 5};
    std::vector<bool> leftNulls = {false, true, false, true, false};
    std::vector<int32_t> right = {1, 2, 3, 4, 99};
    std::vector<bool> rightNulls = {false, false, true, false, true};
    std::vector<bool> expected = {true, false, false, false, false};
    std::vector<bool> expectedNulls = {false, true, true, true, true};
    TestComparisonOp<int32_t, OMNI_INT>("equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, LessThanInt_NullSemanticsLikeSpark) {
    std::vector<int32_t> left = {1, 2, 3};
    std::vector<bool> leftNulls = {false, true, false};
    std::vector<int32_t> right = {2, 2, 3};
    std::vector<bool> rightNulls = {false, false, true};
    std::vector<bool> expected = {true, false, false};
    std::vector<bool> expectedNulls = {false, true, true};
    TestComparisonOp<int32_t, OMNI_INT>("lessThan", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualShort) {
    std::vector<int16_t> left  = {1, 2, 3, -1, 0};
    std::vector<bool> leftNulls  = {false,  false,  false, false, false};
    std::vector<int16_t> right = {1, 3, 3, -2, 0};
    std::vector<bool> rightNulls = {false,  false, false,  false, false};
    std::vector<bool> expected = {true, false, true, false, true};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int16_t, OMNI_SHORT>("equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualInt) {
    std::vector<int32_t> left  = {0, 1, -1, 100, 100};
    std::vector<bool> leftNulls  = {false,  false,  false, false, false};
    std::vector<int32_t> right = {0, 2, -1, 100, 99};
    std::vector<bool> rightNulls = {false,  false, false,  false, false};
    std::vector<bool> expected = {true, false, true, true, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int32_t, OMNI_INT>("equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualDouble) {
    std::vector<double> left  = {0.0, 1.5, -1.0, 3.14, 3.14};
    std::vector<bool> leftNulls  = {false,  false,  false, false, false};
    std::vector<double> right = {0.0, 1.6, -1.0, 3.14, 2.71};
    std::vector<bool> rightNulls = {false,  false, false,  false, false};
    std::vector<bool> expected = {true, false, true, true, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<double, OMNI_DOUBLE>("equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualVarchar) {
    std::vector<std::string> left  = {"a", "bb", "ccc", "same", "same"};
    std::vector<bool> leftNulls  = {false,  false,  false, false, false};
    std::vector<std::string> right = {"a", "bc", "ccc", "same", "diff"};
    std::vector<bool> rightNulls = {false,  false, false,  false, false};
    std::vector<bool> expected = {true, false, true, true, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOpStringLike(OMNI_VARCHAR, "equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualDate32) {
    // DATE32: days since epoch (int32_t)
    std::vector<int32_t> left  = {0, 100, 19723, 19723, 1};
    std::vector<bool> leftNulls  = {false,  false,  false, false, false};
    std::vector<int32_t> right = {0, 101, 19723, 19724, 1};
    std::vector<bool> rightNulls = {false,  false, false,  false, false};
    std::vector<bool> expected = {true, false, true, false, true};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int32_t, OMNI_DATE32>("equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualTimestamp) {
    // TIMESTAMP: int64_t (e.g. micros)
    std::vector<int64_t> left  = {0, 1000, 1000000, 1000000, 1};
    std::vector<bool> leftNulls  = {false,  false,  false, false, false};
    std::vector<int64_t> right = {0, 1001, 1000000, 2000000, 1};
    std::vector<bool> rightNulls = {false,  false, false,  false, false};
    std::vector<bool> expected = {true, false, true, false, true};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int64_t, OMNI_TIMESTAMP>("equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualVarbinary) {
    std::vector<std::string> left  = {"\x00\x01", "ab", "bin", "x", "x"};
    std::vector<bool> leftNulls  = {false,  false,  false, false, false};
    std::vector<std::string> right = {"\x00\x01", "ac", "bin", "x", "y"};
    std::vector<bool> rightNulls = {false,  false, false,  false, false};
    std::vector<bool> expected = {true, false, true, true, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOpStringLike(OMNI_VARBINARY, "equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualDecimal64) {
    // DECIMAL64 stored as int64_t (unscaled)
    std::vector<int64_t> left  = {0, 100, -100, 12345, 12345};
    std::vector<bool> leftNulls  = {false,  false,  false, false, false};
    std::vector<int64_t> right = {0, 101, -100, 12345, 12346};
    std::vector<bool> rightNulls = {false,  false, false,  false, false};
    std::vector<bool> expected = {true, false, true, true, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int64_t, OMNI_DECIMAL64>("equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualDecimal128) {
    std::vector<Decimal128> left  = {Decimal128(0), Decimal128(100), Decimal128(-1, 0), Decimal128("123"), Decimal128("123")};
    std::vector<bool> leftNulls  = {false,  false,  false, false, false};
    std::vector<Decimal128> right = {Decimal128(0), Decimal128(101), Decimal128(-1, 0), Decimal128("123"), Decimal128("456")};
    std::vector<bool> rightNulls = {false,  false, false,  false, false};
    std::vector<bool> expected = {true, false, true, true, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<Decimal128, OMNI_DECIMAL128>("equal", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeBoolean) {
    std::vector<bool> left  = {true,  true,  false, true,  true};
    std::vector<bool> leftNulls  = {false,  true,  false, true, false};
    std::vector<bool> right = {true,  true, true,  true,  true};
    std::vector<bool> rightNulls = {false,  true, false,  false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<bool, OMNI_BOOLEAN>("equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeByte) {
    std::vector<int8_t> left  = {1, 0, 2, 0, 0};
    std::vector<bool> leftNulls  = {false,  true,  false, true, false};
    std::vector<int8_t> right = {1, 0, 3, 0, 0};
    std::vector<bool> rightNulls = {false,  true, false,  false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int8_t, OMNI_BYTE>("equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeShort) {
    std::vector<int16_t> left  = {1, 0, 2, 0, 0};
    std::vector<bool> leftNulls  = {false,  true,  false, true, false};
    std::vector<int16_t> right = {1, 0, 3, 0, 0};
    std::vector<bool> rightNulls = {false,  true, false,  false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int16_t, OMNI_SHORT>("equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeInt) {
    std::vector<int32_t> left  = {1, 0, 2, 0, 0};
    std::vector<bool> leftNulls  = {false,  true,  false, true, false};
    std::vector<int32_t> right = {1, 0, 3, 0, 0};
    std::vector<bool> rightNulls = {false,  true, false,  false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int32_t, OMNI_INT>("equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeLong) {
    std::vector<int64_t> left  = {1, 0, 2, 0, 0};
    std::vector<bool> leftNulls  = {false,  true,  false, true, false};
    std::vector<int64_t> right = {1, 0, 3, 0, 0};
    std::vector<bool> rightNulls = {false,  true, false,  false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int64_t, OMNI_LONG>("equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeFloat) {
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    std::vector<float> left = {1.5f, 0, 2.3f, 0, 0, nan, nan, -0.0f};
    std::vector<float> right = {1.5f, 0, 3.4f, 0, 0, -nan, 1.0f, 0.0f};
    std::vector<bool> leftNulls = {false, true, false, true, false, false, false, false};
    std::vector<bool> rightNulls = {false, true, false, false, true, false, false, false};
    std::vector<bool> expected = {true, true, false, false, false, true, false, true};
    std::vector<bool> expectedNulls(expected.size(), false);
    TestComparisonOp<float, OMNI_FLOAT>("equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeDouble) {
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    std::vector<double> left = {1.5, 0, 2.3, 0, 0, nan, 1.0, 0.0};
    std::vector<double> right = {1.5, 0, 3.4, 0, 0, -nan, nan, -0.0};
    std::vector<bool> leftNulls = {false, true, false, true, false, false, false, false};
    std::vector<bool> rightNulls = {false, true, false, false, true, false, false, false};
    std::vector<bool> expected = {true, true, false, false, false, true, false, true};
    std::vector<bool> expectedNulls(expected.size(), false);
    TestComparisonOp<double, OMNI_DOUBLE>("equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeNestedColumns)
{
    using namespace omniruntime::expressions;
    constexpr int32_t rowSize = 6;
    const DataTypePtr arrayType = std::make_shared<ArrayType>(DoubleType());
    std::vector<DataTypePtr> rowFields{arrayType};
    const DataTypePtr rowType = std::make_shared<RowType>(rowFields);
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    double left[] = {nan, 0, -0.0, 1.0};
    double right[] = {-nan, 0, 0.0, 1.0};
    std::vector<int32_t> offsets{0, 2, 3, 4, 4, 4, 4};
    const DataTypes types(std::vector<DataTypePtr>{arrayType, arrayType});
    std::unique_ptr<VectorBatch> arrays(omniruntime::TestUtil::CreateArrayVectorBatch(types, offsets, rowSize, 4,
        left, right));
    VectorBatch rows(rowSize);
    for (int32_t col = 0; col < 2; ++col) {
        auto *array = static_cast<ArrayVector *>(arrays->Get(col));
        array->SetNull(3);
        array->GetElementVector()->SetNull(1);
        if (col == 1) {
            array->GetElementVector()->SetNull(3);
        }
        std::vector<std::shared_ptr<BaseVector>> fields{std::shared_ptr<BaseVector>(array->Slice(0, rowSize))};
        rows.Append(new RowVector(rowSize, fields));
        rows.Get(col)->SetNull(5);
    }
    arrays->Get(0)->SetNull(4);
    rows.Get(0)->SetNull(4);
    for (auto *input : {arrays.get(), &rows}) {
        const auto &type = input == &rows ? rowType : arrayType;
        FuncExpr expr("equal_null_safe", {new FieldExpr(0, type), new FieldExpr(1, type)}, BooleanType());
        ExprVerifier verifier;
        ASSERT_TRUE(verifier.VisitExpr(expr)) << verifier.GetUnSupportedReason();
        ASSERT_TRUE(verifier.IsSupportVectorization());
        ExecutionContext context;
        context.SetResultRowSize(rowSize);
        ExprEval eval(input, &context);
        eval.VisitExpr(expr);
        std::unique_ptr<BaseVector> result(eval.GetResult());
        const bool expected[] = {true, true, false, true, false, true};
        for (int32_t i = 0; i < rowSize; ++i) {
            EXPECT_FALSE(result->IsNull(i));
            EXPECT_EQ(static_cast<Vector<bool> *>(result.get())->GetValue(i), expected[i]);
        }
    }
}

TEST_F(ComparisonTest, EqualNULLSafeVarchar) {
    std::vector<std::string> left  = {"aaa", "", "cccd", "sss", "ddd"};
    std::vector<bool> leftNulls  = {false,  true,  false, true, false};
    std::vector<std::string> right = {"aaa", "", "ccc", "sss", "ddd"};
    std::vector<bool> rightNulls = {false,  true, false,  false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOpStringLike(OMNI_VARCHAR, "equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeDate) {
    std::vector<int32_t> left  = {1, 0, 2, 0, 0};
    std::vector<bool> leftNulls  = {false,  true,  false, true, false};
    std::vector<int32_t> right = {1, 0, 3, 0, 0};
    std::vector<bool> rightNulls = {false,  true, false,  false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int32_t, OMNI_DATE32>("equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeTimestamp) {
    std::vector<int64_t> left  = {1, 0, 2, 0, 0};
    std::vector<bool> leftNulls  = {false,  true,  false, true, false};
    std::vector<int64_t> right = {1, 0, 3, 0, 0};
    std::vector<bool> rightNulls = {false,  true, false,  false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int64_t, OMNI_TIMESTAMP>("equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeDecimal64) {
    std::vector<int64_t> left  = {1, 0, 2, 0, 0};
    std::vector<bool> leftNulls  = {false,  true,  false, true, false};
    std::vector<int64_t> right = {1, 0, 3, 0, 0};
    std::vector<bool> rightNulls = {false,  true, false,  false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<int64_t, OMNI_DECIMAL64>("equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeDecimal128) {
    std::vector<Decimal128> left  = {Decimal128(0), Decimal128(100), Decimal128(-200), Decimal128("123"), Decimal128("123")};
    std::vector<bool> leftNulls  = {false,  true,  false, true, false};
    std::vector<Decimal128> right = {Decimal128(0), Decimal128(101), Decimal128(-300), Decimal128("123"), Decimal128("123")};
    std::vector<bool> rightNulls = {false,  true, false,  false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOp<Decimal128, OMNI_DECIMAL128>("equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}

TEST_F(ComparisonTest, EqualNULLSafeVarbinary) {
    std::vector<std::string> left  = {"\x00\x01", "", "bin", "x", "x"};
    std::vector<bool> leftNulls  = {false,  true,  false, true, false};
    std::vector<std::string> right = {"\x00\x01", "", "ban", "x", "x"};
    std::vector<bool> rightNulls = {false,  true, false,  false, true};
    std::vector<bool> expected = {true, true, false, false, false};
    std::vector<bool> expectedNulls = {false, false, false, false, false};
    TestComparisonOpStringLike(OMNI_VARBINARY, "equal_null_safe", left, leftNulls, right, rightNulls, expected, expectedNulls);
}