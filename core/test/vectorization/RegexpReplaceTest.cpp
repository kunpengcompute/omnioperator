/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include <memory>

#include "vectorization/functions/RegexpReplaceFunction.h"
#include "vector/vector.h"

namespace omniruntime::vectorization {
namespace {

using StringVector = Vector<LargeStringContainer<std::string_view>>;

BaseVector *Strings(const std::vector<std::string_view> &rows)
{
    auto *values = static_cast<StringVector *>(VectorHelper::CreateStringVector(rows.size()));
    for (size_t row = 0; row < rows.size(); ++row) {
        values->SetValue(row, rows[row]);
    }
    return values;
}

std::unique_ptr<BaseVector> ApplyReplace(BaseVector *input, BaseVector *pattern, BaseVector *replacement,
    BaseVector *position)
{
    std::stack<BaseVector *> args;
    args.push(input);
    args.push(pattern);
    args.push(replacement);
    args.push(position);
    ExecutionContext context;
    context.SetResultRowSize(input->GetSize());
    BaseVector *result = nullptr;
    RegexpReplaceFunction().Apply(args, std::make_shared<DataType>(OMNI_VARCHAR), result, &context);
    return std::unique_ptr<BaseVector>(result);
}

template <typename T>
BaseVector *Constant(T value, DataTypeId type, int32_t rows)
{
    return new ConstVector<T>(value, type, rows);
}

void Check(BaseVector *result, const std::vector<std::string_view> &expected)
{
    ASSERT_NE(result, nullptr);
    ASSERT_EQ(result->GetSize(), expected.size());
    auto *values = static_cast<StringVector *>(result);
    for (size_t row = 0; row < expected.size(); ++row) {
        EXPECT_FALSE(values->IsNull(row)) << row;
        EXPECT_EQ(values->GetValue(row), expected[row]) << row;
    }
}

TEST(RegexpReplaceTest, ConstantPatternAndReplacementReuseCaptures)
{
    const auto result = ApplyReplace(Strings({"x12-34y", "56-78 90-12", "unchanged"}),
        Constant<std::string_view>("([0-9]+)-([0-9]+)", OMNI_VARCHAR, 3),
        Constant<std::string_view>("$2:$1", OMNI_VARCHAR, 3), Constant(1, OMNI_INT, 3));
    Check(result.get(), {"x34:12y", "78:56 12:90", "unchanged"});
}

TEST(RegexpReplaceTest, ConstantPatternWithReplacementColumn)
{
    auto *replacements = Strings({"<$1>", "$0", "", "unused"});
    replacements->SetNull(3);
    const auto result = ApplyReplace(Strings({"a12", "b34", "c56", "d78"}),
        Constant<std::string_view>("([0-9]+)", OMNI_VARCHAR, 4), replacements, Constant(1, OMNI_INT, 4));
    ASSERT_NE(result, nullptr);
    auto *values = static_cast<StringVector *>(result.get());
    EXPECT_EQ(values->GetValue(0), "a<12>");
    EXPECT_EQ(values->GetValue(1), "b34");
    EXPECT_EQ(values->GetValue(2), "c");
    EXPECT_TRUE(values->IsNull(3));
}

TEST(RegexpReplaceTest, ReplacementWithNamedGroupAndLiteralFullCapture)
{
    const auto result = ApplyReplace(Strings({"id=12", "id=34", "needle needle"}),
        Strings({"id=(?<digit>[0-9]+)", "id=(?<digit>[0-9]+)", "needle"}),
        Strings({"<${digit}>", "${digit}!", "[$0]"}), Constant(1, OMNI_INT, 3));
    Check(result.get(), {"<12>", "34!", "[needle] [needle]"});
}

TEST(RegexpReplaceTest, NamedGroupSyntaxInConstantCharacterClassIsLiteral)
{
    const auto result = ApplyReplace(Strings({"P", "x"}),
        Constant<std::string_view>("[(?<x>)]", OMNI_VARCHAR, 2),
        Constant<std::string_view>("X", OMNI_VARCHAR, 2), Constant(1, OMNI_INT, 2));
    Check(result.get(), {"P", "X"});
}

TEST(RegexpReplaceTest, NamedGroupConversionPreservesLiteralsInDynamicPatterns)
{
    constexpr std::string_view quoted = R"(\Q(?<literal>)\E(?<id>[0-9]+))";
    const auto result = ApplyReplace(Strings({"P", "(?<literal>)12", "(?P<literal>)12", "x34 P56"}),
        Strings({"[(?<x>)]", quoted, quoted, R"([\](?<x>)](?<id>[0-9]+))"}),
        Strings({"X", "<${id}>", "<${id}>", "<${id}>"}), Constant(1, OMNI_INT, 4));
    Check(result.get(), {"P", "<12>", "(?P<literal>)12", "<34> P56"});
}

TEST(RegexpReplaceTest, PositionUsesUtf16UnitsAndChecksBounds)
{
    auto *positions = static_cast<Vector<int32_t> *>(VectorHelper::CreateFlatVector(OMNI_INT, 4));
    positions->SetValue(0, 3);
    positions->SetValue(1, 3);
    positions->SetValue(2, 5);
    positions->SetValue(3, 99);
    const auto result = ApplyReplace(Strings({u8"中aa", u8"😀aa", "aaaa", "aaaa"}),
        Constant<std::string_view>("a", OMNI_VARCHAR, 4),
        Constant<std::string_view>("X", OMNI_VARCHAR, 4), positions);
    Check(result.get(), {u8"中aX", u8"😀XX", "aaaa", "aaaa"});
}

TEST(RegexpReplaceTest, EmptyPatternMatchesUtf16Boundaries)
{
    const auto result = ApplyReplace(Strings({"", "ab", u8"中文", u8"😀"}),
        Constant<std::string_view>("", OMNI_VARCHAR, 4),
        Constant<std::string_view>("-", OMNI_VARCHAR, 4), Constant(1, OMNI_INT, 4));
    Check(result.get(), {"", "-a-b-", u8"-中-文-", "-?-?-"});
}

TEST(RegexpReplaceTest, EmptyMatchAfterNonEmptyMatch)
{
    const auto result = ApplyReplace(Strings({"ab12ab", "aaa", "bbb", "", u8"中文a", u8"a😀b"}),
        Constant<std::string_view>("a*", OMNI_VARCHAR, 6),
        Constant<std::string_view>("_", OMNI_VARCHAR, 6), Constant(1, OMNI_INT, 6));
    Check(result.get(), {"__b_1_2__b_", "__", "_b_b_b_", "", u8"_中_文__", "__?_?_b_"});
}

TEST(RegexpReplaceTest, DynamicPatternsWithEmptyAndNonEmptyMatches)
{
    const auto result = ApplyReplace(Strings({"aaa", "a", "ab", "id=12", "aab", "a"}),
        Strings({"(a*)", "a|$", ".*", "[0-9]+", "a{0,2}", "a?"}),
        Strings({"<$1>", "_", "!", "N", "_", "_"}), Constant(1, OMNI_INT, 6));
    Check(result.get(), {"<aaa><>", "__", "!!", "id=N", "__b_", "__"});
}

TEST(RegexpReplaceTest, EmptyInputSkipsZeroLengthMatches)
{
    auto *positions = new Vector<int32_t>(5);
    positions->SetValue(0, 1);
    positions->SetValue(1, 1);
    positions->SetValue(2, 1);
    positions->SetValue(3, 2);
    positions->SetValue(4, 2);
    const auto result = ApplyReplace(Strings({"", "", "", "", ""}), Strings({"a*", "a+", "", "", "a*"}),
        Constant<std::string_view>("X$0", OMNI_VARCHAR, 5), positions);
    Check(result.get(), {"", "", "", "", ""});
}

TEST(RegexpReplaceTest, EmptyInputSkipsAnchorsInMixedBatch)
{
    const auto result = ApplyReplace(Strings({"", "abc", "", "abc"}), Strings({"^", "^", "$", "$"}),
        Constant<std::string_view>("!", OMNI_VARCHAR, 4), Constant(1, OMNI_INT, 4));
    Check(result.get(), {"", "!abc", "", "abc!"});
}

TEST(RegexpReplaceTest, LiteralReplacementWithGrowthAndStartPosition)
{
    const auto result = ApplyReplace(Strings({"zone-zone-zone", "zone", "", "unchanged"}),
        Constant<std::string_view>("zone", OMNI_VARCHAR, 4),
        Constant<std::string_view>("region", OMNI_VARCHAR, 4), Constant(2, OMNI_INT, 4));
    Check(result.get(), {"zone-region-region", "zone", "", "unchanged"});
}

TEST(RegexpReplaceTest, EscapedAndMultiDigitReplacementReferences)
{
    const auto result = ApplyReplace(Strings({"a12", "a12", "unmatched"}),
        Constant<std::string_view>("([0-9]+)", OMNI_VARCHAR, 3),
        Strings({R"(\$1)", "$10", "${missing}"}), Constant(1, OMNI_INT, 3));
    Check(result.get(), {"a$1", "a120", "unmatched"});
}

TEST(RegexpReplaceTest, InvalidPositionAndUnknownNamedGroupReportErrors)
{
    EXPECT_THROW(ApplyReplace(Strings({"a"}), Constant<std::string_view>("a", OMNI_VARCHAR, 1),
        Constant<std::string_view>("b", OMNI_VARCHAR, 1), Constant(0, OMNI_INT, 1)), exception::OmniException);
    EXPECT_THROW(ApplyReplace(Strings({"id=1"}), Constant<std::string_view>("id=(?<id>[0-9]+)", OMNI_VARCHAR, 1),
        Constant<std::string_view>("${missing}", OMNI_VARCHAR, 1), Constant(1, OMNI_INT, 1)), exception::OmniException);
}

TEST(RegexpReplaceTest, NullInAnyArgumentShortCircuitsEvaluation)
{
    auto *positions = new Vector<int32_t>(5);
    positions->SetValue(0, 0);
    positions->SetValue(1, 0);
    positions->SetValue(2, 0);
    positions->SetNull(3);
    positions->SetValue(4, 1);
    auto *input = Strings({"", "a", "a", "a", "b1 b2"});
    auto *pattern = Strings({"[", "", "[", "[", "([0-9])"});
    auto *replacement = Strings({"X", "X", "", "X", "<$1>"});
    input->SetNull(0);
    pattern->SetNull(1);
    replacement->SetNull(2);

    const auto result = ApplyReplace(input, pattern, replacement, positions);
    ASSERT_NE(result, nullptr);
    ASSERT_EQ(result->GetSize(), 5);
    for (int32_t row = 0; row < 4; ++row) {
        EXPECT_TRUE(result->IsNull(row)) << row;
    }
    ASSERT_FALSE(result->IsNull(4));
    EXPECT_EQ(static_cast<StringVector *>(result.get())->GetValue(4), "b<1> b<2>");
}

TEST(RegexpReplaceTest, InvalidRegexLeavesInputUnchanged)
{
    const auto constantResult = ApplyReplace(Strings({"a[b", "", "last["}),
        Constant<std::string_view>("[", OMNI_VARCHAR, 3),
        Constant<std::string_view>("X", OMNI_VARCHAR, 3), Constant<int32_t>(1, OMNI_INT, 3));
    Check(constantResult.get(), {"a[b", "", "last["});

    const auto dynamicResult = ApplyReplace(Strings({"a[b", "a12", "last["}), Strings({"[", "[0-9]+", "["}),
        Constant<std::string_view>("X", OMNI_VARCHAR, 3), Constant<int32_t>(1, OMNI_INT, 3));
    Check(dynamicResult.get(), {"a[b", "aX", "last["});
}

TEST(RegexpReplaceTest, StartPositionPreservesPrefixAndLimitsAnchoredMatch)
{
    const auto result = ApplyReplace(Strings({u8"中abcabc", "xa a", "123abc", "123abc"}),
        Strings({"abc", "^a", "([0-9]+)", "([a-z]+)"}),
        Strings({"X", "X", "$0!", "[$1]"}), Constant<int32_t>(2, OMNI_INT, 4));
    Check(result.get(), {u8"中XX", "xX a", "123!abc", "123[abc]"});
}

TEST(RegexpReplaceTest, EmptyBatchSkipsInvalidConstantArguments)
{
    const auto result = ApplyReplace(Strings({}), Constant<std::string_view>("[", OMNI_VARCHAR, 0),
        Constant<std::string_view>("X", OMNI_VARCHAR, 0), Constant<int32_t>(0, OMNI_INT, 0));
    Check(result.get(), {});
}

} // namespace
} // namespace omniruntime::vectorization
