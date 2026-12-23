/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: StringView physical dispatch in vectorized functions: string comparisons over every
 *              encoding pair (StringView, VARCHAR and mixed), coalesce over dictionary and constant
 *              string inputs, and cast(string_view as varchar) for every encoding.
 */
#include <gtest/gtest.h>
#include <stack>
#include <string>
#include <vector>

#include "codegen/func_signature.h"
#include "operator/execution_context.h"
#include "vector/string_view.h"
#include "vector/vector.h"
#include "vector/vector_helper.h"
#include "vectorization/VectorFunction.h"
#include "vectorization/functions/Cast.h"
#include "vectorization/registration/Register.h"

using namespace omniruntime;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::codegen;

namespace {
class StringViewPhysicalDispatchEnvironment : public ::testing::Environment {
public:
    void SetUp() override
    {
        RegisterFunctions::RegisterAllFunctions("");
    }
};

::testing::Environment* const stringViewPhysicalDispatchEnv =
    ::testing::AddGlobalTestEnvironment(new StringViewPhysicalDispatchEnvironment);

enum class Enc {
    FLAT,
    DICT,
    CONST
};

// rows[i] is the value of row i; a null row is listed in nulls. A constant vector takes rows[0] for every
// row and is null when nulls[0] is set.
BaseVector* MakeStrings(DataTypeId type, Enc enc, const std::vector<std::string>& rows, const std::vector<bool>& nulls)
{
    const auto size = static_cast<int32_t>(rows.size());
    if (enc == Enc::CONST) {
        BaseVector* vec;
        if (type == OMNI_STRING_VIEW) {
            vec = new ConstVector<StringView>(StringView(rows[0]), OMNI_STRING_VIEW, size);
        } else {
            vec = new ConstVector<std::string_view>(std::string_view(rows[0]), type, size);
        }
        if (nulls[0]) {
            vec->SetNull(0);
        }
        return vec;
    }
    std::vector<int32_t> ids(size);
    for (int32_t i = 0; i < size; ++i) {
        ids[i] = i;
    }
    if (type == OMNI_STRING_VIEW) {
        auto* sv = new Vector<StringView>(size);
        for (int32_t i = 0; i < size; ++i) {
            nulls[i] ? sv->SetNull(i) : sv->SetValue(i, StringView(rows[i]));
        }
        if (enc == Enc::FLAT) {
            return sv;
        }
        auto* dict = VectorHelper::CreateDictionary(ids.data(), size, sv);
        delete sv;
        return dict;
    }
    auto* vc = static_cast<Vector<LargeStringContainer<std::string_view>>*>(VectorHelper::CreateFlatVector(type, size));
    for (int32_t i = 0; i < size; ++i) {
        nulls[i] ? vc->SetNull(i) : vc->SetValue(i, std::string_view(rows[i]));
    }
    if (enc == Enc::FLAT) {
        return vc;
    }
    // CreateStringDictionary tags its result OMNI_CHAR; build it here so the dictionary keeps the requested
    // type id and resolves the same function signature as the flat input.
    NullsBuffer dictNulls(size);
    for (int32_t i = 0; i < size; ++i) {
        if (vc->IsNull(i)) {
            dictNulls.SetNull(i);
        }
    }
    auto container = std::make_shared<DictionaryContainer<std::string_view>>(
        ids.data(), size, unsafe::UnsafeStringVector::GetContainer(vc), vc->GetSize(), vc->GetOffset());
    auto* dict = new Vector<DictionaryContainer<std::string_view>>(size, container, &dictNulls, type);
    delete vc;
    return dict;
}

std::string ReadString(BaseVector* vec, int32_t row)
{
    if (vec->GetTypeId() == OMNI_STRING_VIEW) {
        return static_cast<Vector<StringView>*>(vec)->GetValueRef(row).str();
    }
    auto value = static_cast<Vector<LargeStringContainer<std::string_view>>*>(vec)->GetValue(row);
    return std::string(value.data(), value.size());
}

BaseVector* ApplyFunction(const std::string& name, BaseVector* left, BaseVector* right, DataTypeId out, int32_t rows)
{
    auto fn = VectorFunction::Find(
        std::make_shared<FunctionSignature>(name, std::vector<DataTypeId>{left->GetTypeId(), right->GetTypeId()}, out));
    EXPECT_NE(fn, nullptr) << name;
    if (fn == nullptr) {
        delete left;
        delete right;
        return nullptr;
    }
    ExecutionContext ctx(4096, nullptr);
    ctx.SetResultRowSize(rows);
    std::stack<BaseVector*> args;
    args.push(left);
    args.push(right);
    BaseVector* result = nullptr;
    fn->Apply(args, std::make_shared<DataType>(out), result, &ctx);
    return result;
}

const std::vector<std::string> kLeft = {"apple_long_value_over_12", "b", "same", "zeta_long_value_over_12"};
const std::vector<std::string> kRight = {"apple_long_value_over_12", "a", "same_but_longer_value", "z"};
} // namespace

TEST(StringViewPhysicalDispatchTest, ComparisonsMatchStdStringForEveryEncodingAndTypePair)
{
    const std::vector<std::pair<DataTypeId, DataTypeId>> typePairs = {{OMNI_STRING_VIEW, OMNI_STRING_VIEW},
                                                                      {OMNI_VARCHAR, OMNI_VARCHAR},
                                                                      {OMNI_STRING_VIEW, OMNI_VARCHAR},
                                                                      {OMNI_VARCHAR, OMNI_STRING_VIEW}};
    const std::vector<std::string> names = {"equal",         "notEqual",    "lessThan",
                                            "lessThanEqual", "greaterThan", "greaterThanEqual"};
    const int32_t rows = static_cast<int32_t>(kLeft.size());
    for (const auto& [leftType, rightType] : typePairs) {
        for (Enc leftEnc : {Enc::FLAT, Enc::DICT, Enc::CONST}) {
            for (Enc rightEnc : {Enc::FLAT, Enc::DICT, Enc::CONST}) {
                for (bool withNulls : {false, true}) {
                    std::vector<bool> leftNulls(rows, false);
                    std::vector<bool> rightNulls(rows, false);
                    if (withNulls) {
                        leftNulls[3] = true;
                        rightNulls[1] = true;
                    }
                    for (size_t n = 0; n < names.size(); ++n) {
                        auto* result = ApplyFunction(names[n], MakeStrings(leftType, leftEnc, kLeft, leftNulls),
                                                     MakeStrings(rightType, rightEnc, kRight, rightNulls), OMNI_BOOLEAN,
                                                     rows);
                        ASSERT_NE(result, nullptr);
                        for (int32_t i = 0; i < rows; ++i) {
                            const int32_t l = leftEnc == Enc::CONST ? 0 : i;
                            const int32_t r = rightEnc == Enc::CONST ? 0 : i;
                            if (leftNulls[l] || rightNulls[r]) {
                                EXPECT_TRUE(result->IsNull(i)) << names[n] << " row " << i;
                                continue;
                            }
                            const int c = kLeft[l].compare(kRight[r]);
                            const bool expected[] = {c == 0, c != 0, c < 0, c <= 0, c > 0, c >= 0};
                            ASSERT_FALSE(result->IsNull(i)) << names[n] << " row " << i;
                            EXPECT_EQ(static_cast<Vector<bool>*>(result)->GetValue(i), expected[n])
                                << names[n] << " row " << i << " types " << leftType << "/" << rightType;
                        }
                        delete result;
                    }
                }
            }
        }
    }
}

TEST(StringViewPhysicalDispatchTest, CoalesceReadsDictionaryAndConstantStringInputs)
{
    const std::vector<std::pair<DataTypeId, DataTypeId>> typePairs = {
        {OMNI_STRING_VIEW, OMNI_STRING_VIEW}, {OMNI_STRING_VIEW, OMNI_VARCHAR}, {OMNI_VARCHAR, OMNI_STRING_VIEW}};
    const std::vector<std::string> first = {"first_long_value_over_12", "", "f", ""};
    const std::vector<std::string> second = {"s0", "second_long_value_over_12", "s2", "s3"};
    const std::vector<bool> firstNulls = {false, true, false, true};
    const std::vector<bool> secondNulls = {false, false, true, true};
    const int32_t rows = static_cast<int32_t>(first.size());
    for (const auto& [firstType, secondType] : typePairs) {
        for (DataTypeId outType : {OMNI_STRING_VIEW, OMNI_VARCHAR}) {
            for (Enc firstEnc : {Enc::FLAT, Enc::DICT}) {
                for (Enc secondEnc : {Enc::FLAT, Enc::DICT, Enc::CONST}) {
                    auto* result = ApplyFunction("coalesce", MakeStrings(firstType, firstEnc, first, firstNulls),
                                                 MakeStrings(secondType, secondEnc, second, secondNulls), outType,
                                                 rows);
                    ASSERT_NE(result, nullptr);
                    for (int32_t i = 0; i < rows; ++i) {
                        const int32_t s = secondEnc == Enc::CONST ? 0 : i;
                        if (!firstNulls[i]) {
                            EXPECT_EQ(ReadString(result, i), first[i]) << "row " << i;
                        } else if (!secondNulls[s]) {
                            EXPECT_EQ(ReadString(result, i), second[s]) << "row " << i;
                        } else {
                            EXPECT_TRUE(result->IsNull(i)) << "row " << i;
                        }
                    }
                    delete result;
                }
            }
        }
    }
}

TEST(StringViewPhysicalDispatchTest, CastStringViewToVarcharForEveryEncoding)
{
    const std::vector<std::string> values = {"inline", "a_non_inline_value_over_12", "", "tail"};
    const std::vector<bool> nulls = {false, false, false, true};
    const int32_t rows = static_cast<int32_t>(values.size());
    CastFunction cast(std::make_shared<DataType>(OMNI_STRING_VIEW), std::make_shared<DataType>(OMNI_VARCHAR));
    for (Enc enc : {Enc::FLAT, Enc::DICT, Enc::CONST}) {
        for (bool constIsNull : {false, true}) {
            if (enc != Enc::CONST && constIsNull) {
                continue;
            }
            std::vector<bool> inputNulls = nulls;
            if (enc == Enc::CONST) {
                inputNulls[0] = constIsNull;
            }
            ExecutionContext ctx(4096, nullptr);
            ctx.SetResultRowSize(rows);
            std::stack<BaseVector*> args;
            args.push(MakeStrings(OMNI_STRING_VIEW, enc, values, inputNulls));
            BaseVector* result = nullptr;
            cast.Apply(args, VarcharType(), result, &ctx);
            ASSERT_NE(result, nullptr);
            ASSERT_EQ(result->GetTypeId(), OMNI_VARCHAR);
            for (int32_t i = 0; i < rows; ++i) {
                const int32_t r = enc == Enc::CONST ? 0 : i;
                if (inputNulls[r]) {
                    EXPECT_TRUE(result->IsNull(i)) << "row " << i;
                } else {
                    ASSERT_FALSE(result->IsNull(i)) << "row " << i;
                    EXPECT_EQ(ReadString(result, i), values[r]) << "row " << i;
                }
            }
            delete result;
        }
    }
}
