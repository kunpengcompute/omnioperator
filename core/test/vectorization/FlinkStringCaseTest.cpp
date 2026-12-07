/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: Flink upper/lower function unit tests.
 *   flink_upper(string) / flink_lower(string) mirror Flink's JDK-backed case mapping.
 */

#include <gtest/gtest.h>
#include <string>
#include <vector>
#include <stack>

#include "test/util/test_util.h"
#include "vectorization/registration/Register.h"
#include "vectorization/VectorFunction.h"
#include "codegen/func_signature.h"
#include "vector/vector_helper.h"
#include "vector/vector.h"

using namespace omniruntime;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;
using namespace omniruntime::mem;
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::codegen;
using namespace omniruntime::TestUtil;

class FlinkStringCaseTestEnvironment : public ::testing::Environment {
public:
    void SetUp() override {
        RegisterFunctions::RegisterAllFunctions("");
    }
};

::testing::Environment* const flink_string_case_test_env =
    ::testing::AddGlobalTestEnvironment(new FlinkStringCaseTestEnvironment);

class FlinkStringCaseTestHelper {
public:
    static BaseVector* CreateStringVector(const std::vector<std::string>& values)
    {
        BaseVector* vec = VectorHelper::CreateStringVector(values.size());
        vec->SetIsField(true);
        auto* typed = dynamic_cast<Vector<LargeStringContainer<std::string_view>>*>(vec);
        EXPECT_NE(typed, nullptr);
        for (size_t i = 0; i < values.size(); ++i) {
            std::string_view sv(values[i]);
            typed->SetValue(i, sv);
        }
        return vec;
    }

    static void Execute(const std::string& functionName, BaseVector* stringVec, DataTypeId inputTypeId,
        BaseVector*& result)
    {
        std::vector<DataTypeId> inputTypeIds = {inputTypeId};
        auto sig = std::make_shared<FunctionSignature>(functionName, inputTypeIds, OMNI_VARCHAR);
        auto fn = VectorFunction::Find(sig);
        ASSERT_NE(fn, nullptr) << functionName << " not found";

        auto outputType = std::make_shared<DataType>(OMNI_VARCHAR);
        ExecutionContext ctx;
        ctx.SetResultRowSize(stringVec->GetSize());
        std::stack<BaseVector*> args;
        args.push(stringVec);
        fn->Apply(args, outputType, result, &ctx);
    }

    static void ValidateStringResult(BaseVector* result, const std::vector<std::string>& expected, int rowSize)
    {
        auto* resultVec = dynamic_cast<Vector<LargeStringContainer<std::string_view>>*>(result);
        ASSERT_NE(resultVec, nullptr) << "Result vector type mismatch";
        for (int i = 0; i < rowSize; ++i) {
            if (result->IsNull(i)) {
                continue;
            }
            std::string actual(resultVec->GetValue(i));
            EXPECT_EQ(actual, expected[i]) << "Row " << i << " expected=\"" << expected[i]
                                           << "\" actual=\"" << actual << "\"";
        }
    }
};

TEST(FlinkStringCaseTest, UpperAscii)
{
    std::vector<std::string> strings = {"abcdefg", "Hello World", "a B c D"};
    std::vector<std::string> expected = {"ABCDEFG", "HELLO WORLD", "A B C D"};
    BaseVector* strVec = FlinkStringCaseTestHelper::CreateStringVector(strings);
    BaseVector* result = nullptr;
    FlinkStringCaseTestHelper::Execute("flink_upper", strVec, OMNI_VARCHAR, result);
    FlinkStringCaseTestHelper::ValidateStringResult(result, expected, 3);
    delete strVec;
    delete result;
}

TEST(FlinkStringCaseTest, LowerAscii)
{
    std::vector<std::string> strings = {"ABCDEFG", "Hello World", "A B c D"};
    std::vector<std::string> expected = {"abcdefg", "hello world", "a b c d"};
    BaseVector* strVec = FlinkStringCaseTestHelper::CreateStringVector(strings);
    BaseVector* result = nullptr;
    FlinkStringCaseTestHelper::Execute("flink_lower", strVec, OMNI_VARCHAR, result);
    FlinkStringCaseTestHelper::ValidateStringResult(result, expected, 3);
    delete strVec;
    delete result;
}

TEST(FlinkStringCaseTest, NullAndEmpty)
{
    std::vector<std::string> strings = {"", "abc"};
    BaseVector* strVec = FlinkStringCaseTestHelper::CreateStringVector(strings);
    strVec->SetNull(1);
    BaseVector* result = nullptr;
    FlinkStringCaseTestHelper::Execute("flink_upper", strVec, OMNI_VARCHAR, result);
    auto* resultVec = dynamic_cast<Vector<LargeStringContainer<std::string_view>>*>(result);
    ASSERT_NE(resultVec, nullptr);
    EXPECT_EQ(resultVec->GetValue(0), "");
    EXPECT_TRUE(resultVec->IsNull(1));
    delete strVec;
    delete result;
}

TEST(FlinkStringCaseTest, UpperCharInputSignature)
{
    std::vector<std::string> strings = {"abc", "xyz"};
    std::vector<std::string> expected = {"ABC", "XYZ"};
    BaseVector* strVec = FlinkStringCaseTestHelper::CreateStringVector(strings);
    BaseVector* result = nullptr;
    FlinkStringCaseTestHelper::Execute("flink_upper", strVec, OMNI_CHAR, result);
    FlinkStringCaseTestHelper::ValidateStringResult(result, expected, 2);
    delete strVec;
    delete result;
}
