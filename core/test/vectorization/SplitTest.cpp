/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 * Description: SQL split vector tests
 */

#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "vector/array_vector.h"
#include "vectorization/VectorFunction.h"
#include "vectorization/registration/Register.h"

namespace omniruntime::vectorization {
namespace {

using namespace omniruntime::type;
using namespace omniruntime::vec;

using Parts = std::vector<std::string_view>;

BaseVector *Strings(const std::vector<std::optional<std::string_view>> &rows)
{
    auto *result = new Vector<LargeStringContainer<std::string_view>>(rows.size());
    for (size_t row = 0; row < rows.size(); ++row) {
        if (rows[row]) {
            result->SetValue(row, *rows[row]);
        } else {
            result->SetNull(row);
        }
    }
    return result;
}

std::unique_ptr<BaseVector> ApplySplit(BaseVector *input, BaseVector *pattern, BaseVector *limit = nullptr)
{
    link_register_functions();
    std::vector<DataTypeId> inputTypes{OMNI_VARCHAR, OMNI_VARCHAR};
    std::stack<BaseVector *> args;
    args.push(input);
    args.push(pattern);
    if (limit != nullptr) {
        inputTypes.push_back(OMNI_INT);
        args.push(limit);
    }
    const auto signature = std::make_shared<codegen::FunctionSignature>("split", inputTypes, OMNI_ARRAY);
    const auto function = VectorFunction::Find(signature);
    EXPECT_NE(function, nullptr);
    if (!function) {
        delete input;
        delete pattern;
        delete limit;
        return nullptr;
    }
    op::ExecutionContext context;
    context.SetResultRowSize(input->GetSize());
    BaseVector *result = nullptr;
    function->Apply(args, std::make_shared<DataType>(OMNI_ARRAY), result, &context);
    return std::unique_ptr<BaseVector>(result);
}

void CheckResult(const std::unique_ptr<BaseVector> &result, const std::vector<std::optional<Parts>> &expected)
{
    auto *arrays = dynamic_cast<ArrayVector *>(result.get());
    ASSERT_NE(arrays, nullptr);
    ASSERT_EQ(arrays->GetSize(), expected.size());
    ASSERT_EQ(arrays->GetOffset(0), 0);
    const auto values = arrays->GetElementVector();
    auto *elements = dynamic_cast<Vector<LargeStringContainer<std::string_view>> *>(values.get());
    ASSERT_NE(elements, nullptr);
    for (size_t row = 0; row < expected.size(); ++row) {
        SCOPED_TRACE(row);
        ASSERT_EQ(arrays->IsNull(row), !expected[row].has_value());
        if (!expected[row]) {
            EXPECT_EQ(arrays->GetSize(row), 0);
        } else {
            ASSERT_EQ(arrays->GetSize(row), expected[row]->size());
            for (size_t part = 0; part < expected[row]->size(); ++part) {
                const int64_t index = arrays->GetOffset(row) + part;
                ASSERT_LT(index, elements->GetSize());
                EXPECT_FALSE(elements->IsNull(index));
                EXPECT_EQ(elements->GetValue(index), (*expected[row])[part]);
            }
        }
    }
    EXPECT_EQ(arrays->GetOffset(expected.size()), elements->GetSize());
}

TEST(SplitTest, RegexDelimitersAndDefaultLimit)
{
    CheckResult(ApplySplit(Strings({"1|2|3", "192.168.1.1", "abc1def2ghi", "hello  world\tfoo",
        "one,two;three:four", "no_match", "1|2|", "Washington 6th", "x-y-z"}),
        Strings({R"(\|)", R"(\.)", "[0-9]", R"(\s+)", "[,;:]", "X", R"(\|)", " ", "-"})),
        {Parts{"1", "2", "3"}, Parts{"192", "168", "1", "1"}, Parts{"abc", "def", "ghi"},
         Parts{"hello", "world", "foo"}, Parts{"one", "two", "three", "four"}, Parts{"no_match"}, Parts{"1", "2", ""},
         Parts{"Washington", "6th"}, Parts{"x", "y", "z"}});
}

TEST(SplitTest, RegexLimitKeepsRemainderAndNonPositiveLimitKeepsTrailingEmptyFields)
{
    auto *limits = new Vector<int32_t>(5);
    limits->SetValue(0, 2);
    limits->SetValue(1, 1);
    limits->SetValue(2, 0);
    limits->SetValue(3, -4);
    limits->SetValue(4, 3);
    CheckResult(ApplySplit(Strings({"1,2,3,4", "a,b,c", ",one,,", "x,,,", ""}),
        new ConstVector<std::string_view>(",", OMNI_VARCHAR, 5), limits),
        {Parts{"1", "2,3,4"}, Parts{"a,b,c"}, Parts{"", "one", "", ""}, Parts{"x", "", "", ""}, Parts{""}});
}

TEST(SplitTest, EmptyPatternKeepsUtf8BoundariesAndRemainder)
{
    auto *limits = new Vector<int32_t>(6);
    limits->SetValue(0, -1);
    limits->SetValue(1, 2);
    limits->SetValue(2, 1);
    limits->SetValue(3, 0);
    limits->SetValue(4, 2);
    limits->SetValue(5, -1);
    CheckResult(ApplySplit(Strings({u8"中😀文", u8"中😀文", u8"中😀文", u8"中😀文", "", "a\xed\xa0@"}),
        new ConstVector<std::string_view>("", OMNI_VARCHAR, 6), limits),
        {Parts{u8"中", u8"😀", u8"文", ""}, Parts{u8"中", u8"😀文"}, Parts{u8"中😀文"},
         Parts{u8"中", u8"😀", u8"文", ""}, Parts{""}, Parts{"a", "\xed\xa0", "@", ""}});
}

TEST(SplitTest, EmptyPatternLimitBoundariesAndDefault)
{
    CheckResult(ApplySplit(Strings({"", "a", "ab", std::nullopt, u8"中文"}),
        new ConstVector<std::string_view>("", OMNI_VARCHAR, 5)),
        {Parts{""}, Parts{"a", ""}, Parts{"a", "b", ""}, std::nullopt, Parts{u8"中", u8"文", ""}});

    auto *limits = new Vector<int32_t>(6);
    const int32_t values[] = {1, 2, 3, 4, 0, -7};
    for (int32_t i = 0; i < 6; ++i) {
        limits->SetValue(i, values[i]);
    }
    CheckResult(ApplySplit(Strings({"abc", "abc", "abc", "abc", "abc", "abc"}),
        new ConstVector<std::string_view>("", OMNI_VARCHAR, 6), limits),
        {Parts{"abc"}, Parts{"a", "bc"}, Parts{"a", "b", "c"}, Parts{"a", "b", "c", ""},
         Parts{"a", "b", "c", ""}, Parts{"a", "b", "c", ""}});
}

TEST(SplitTest, PositiveLimitKeepsRemainderWithEscapedRegexDelimiter)
{
    CheckResult(ApplySplit(Strings({"1|2|3|4|5", "1|2|", ""}),
        new ConstVector<std::string_view>(R"(\|)", OMNI_VARCHAR, 3), new ConstVector<int32_t>(3, OMNI_INT, 3)),
        {Parts{"1", "2", "3|4|5"}, Parts{"1", "2", ""}, Parts{""}});
}

TEST(SplitTest, ZeroWidthAnchorsSkipLeadingMatchAndKeepTrailingEmptyField)
{
    CheckResult(ApplySplit(Strings({"abc", "abc", "abc", "", "", ""}),
        Strings({"^", "$", "^|$", "^", "$", "^|$"})),
        {Parts{"abc"}, Parts{"abc", ""}, Parts{"abc", ""}, Parts{""}, Parts{""}, Parts{""}});
}

TEST(SplitTest, LeadingZeroWidthMatchDoesNotConsumeTheLimit)
{
    auto *limits = new Vector<int32_t>(4);
    limits->SetValue(0, 1);
    limits->SetValue(1, 2);
    limits->SetValue(2, 0);
    limits->SetValue(3, -2);
    CheckResult(ApplySplit(Strings({"abc", "abc", "abc", "abc"}),
        new ConstVector<std::string_view>("^|$", OMNI_VARCHAR, 4), limits),
        {Parts{"abc"}, Parts{"abc", ""}, Parts{"abc", ""}, Parts{"abc", ""}});
}

TEST(SplitTest, ZeroWidthSearchPreservesUtf8Fields)
{
    auto *limits = new Vector<int32_t>(6);
    limits->SetValue(0, -1);
    limits->SetValue(1, 2);
    limits->SetValue(2, -1);
    limits->SetValue(3, -1);
    limits->SetValue(4, -1);
    limits->SetValue(5, -1);
    CheckResult(ApplySplit(Strings({u8"中文", u8"中文字", u8"中😀", u8"中a😀", u8"☃:a😀!", "abc"}),
        Strings({"A|", "A|", "^|$", "a|$", R"(\b)", "|"}), limits),
        {Parts{u8"中", u8"文", ""}, Parts{u8"中", u8"文字"}, Parts{u8"中😀", ""}, Parts{u8"中", u8"😀", ""},
         Parts{u8"☃:", "a", u8"😀!"}, Parts{"a", "b", "c", ""}});
}

TEST(SplitTest, NullInputPatternOrLimitPropagatesNull)
{
    auto *limits = new Vector<int32_t>(5);
    limits->SetValue(0, 2);
    limits->SetValue(1, 2);
    limits->SetNull(2);
    limits->SetValue(3, 2);
    limits->SetValue(4, 2);
    CheckResult(ApplySplit(Strings({std::nullopt, "a,b", "a,b", "a,b,c", ""}),
        Strings({"[", std::nullopt, "[", ",", ""}), limits),
        {std::nullopt, std::nullopt, std::nullopt, Parts{"a", "b,c"}, Parts{""}});
    auto *nullLimit = new ConstVector<int32_t>(0, OMNI_INT, 2);
    nullLimit->SetNull(0);
    CheckResult(ApplySplit(Strings({"a,b", ""}), Strings({",", ""}), nullLimit), {std::nullopt, std::nullopt});
}

TEST(SplitTest, InvalidRegexThrowsEvenWithLimitOne)
{
    EXPECT_THROW(ApplySplit(Strings({"a[b"}), Strings({"["})), exception::OmniException);
    EXPECT_THROW(ApplySplit(Strings({""}), new ConstVector<std::string_view>("[", OMNI_VARCHAR, 1)),
        exception::OmniException);
    EXPECT_THROW(ApplySplit(Strings({"a[b"}), Strings({"["}), new ConstVector<int32_t>(1, OMNI_INT, 1)),
        exception::OmniException);
    EXPECT_THROW(ApplySplit(Strings({""}), new ConstVector<std::string_view>("[", OMNI_VARCHAR, 1),
        new ConstVector<int32_t>(1, OMNI_INT, 1)), exception::OmniException);
    CheckResult(ApplySplit(Strings({"a,b", "", std::nullopt}), Strings({"[,;]", "[,;]", "["}),
        new ConstVector<int32_t>(1, OMNI_INT, 3)), {Parts{"a,b"}, Parts{""}, std::nullopt});
}

TEST(SplitTest, CapturingDelimitersAreDiscardedAndMatchesStayInOrder)
{
    CheckResult(ApplySplit(Strings({"|a::b|", "::", "x", "a|::b", "a|b::c"}),
        new ConstVector<std::string_view>(R"((\||::))", OMNI_VARCHAR, 5)),
        {Parts{"", "a", "b", ""}, Parts{"", ""}, Parts{"x"}, Parts{"a", "", "b"}, Parts{"a", "b", "c"}});
}

TEST(SplitTest, ConstantNullPatternAndTrailingNullPreserveArrayOffsets)
{
    auto *nullPattern = new ConstVector<std::string_view>("", OMNI_VARCHAR, 2);
    nullPattern->SetNull(0);
    CheckResult(ApplySplit(Strings({"a,b", ""}), nullPattern), {std::nullopt, std::nullopt});
    CheckResult(ApplySplit(Strings({"a,b", std::nullopt}), new ConstVector<std::string_view>(",", OMNI_VARCHAR, 2)),
        {Parts{"a", "b"}, std::nullopt});
}

TEST(SplitTest, EmptyBatchSkipsInvalidConstantPattern)
{
    CheckResult(ApplySplit(Strings({}), new ConstVector<std::string_view>("[", OMNI_VARCHAR, 0)), {});
}

} // namespace
} // namespace omniruntime::vectorization
