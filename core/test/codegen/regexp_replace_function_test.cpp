/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>

#include "codegen/functions/stringfunctions.h"
#include "operator/execution_context.h"

namespace omniruntime {
namespace {

using codegen::function::RegexpReplace;
using op::ExecutionContext;

void ExpectResult(std::string_view input, std::string_view pattern, std::string_view replacement,
    int32_t position, std::string_view expected)
{
    ExecutionContext context;
    int32_t length = -1;
    const char *result = RegexpReplace(reinterpret_cast<int64_t>(&context), input.data(), input.size(),
        pattern.data(), pattern.size(), replacement.data(), replacement.size(), position, false, &length);
    ASSERT_NE(result, nullptr);
    ASSERT_FALSE(context.HasError());
    ASSERT_EQ(length, expected.size());
    EXPECT_EQ(std::string_view(result, length), expected);
}

TEST(RegexpReplaceCodegenTest, ReusesPatternAcrossReplacementChanges)
{
    ExpectResult("a12", "([0-9]+)", "<$1>", 1, "a<12>");
    ExpectResult("a34", "([0-9]+)", "", 1, "a");
    ExpectResult("a56", "([0-9]+)", "<$1>", 1, "a<56>");
    ExpectResult("needle", "needle", "[$0]", 1, "[needle]");
    ExpectResult("id=12", "id=(?<id>[0-9]+)", "<${id}>", 1, "<12>");
    ExpectResult("a12", "([0-9]+)", R"(\$1)", 1, "a$1");
    ExpectResult("a12", "([0-9]+)", "$10", 1, "a120");
    ExpectResult("none", "[0-9]+", "${missing}", 1, "none");
}

TEST(RegexpReplaceCodegenTest, NamedGroupConversionPreservesCharacterClassAndQuotedLiterals)
{
    ExpectResult("P", "[(?<x>)]", "X", 1, "P");
    ExpectResult("x", "[(?<x>)]", "X", 1, "X");
    constexpr std::string_view quoted = R"(\Q(?<literal>)\E(?<id>[0-9]+))";
    ExpectResult("(?<literal>)12", quoted, "<${id}>", 1, "<12>");
    ExpectResult("(?P<literal>)12", quoted, "<${id}>", 1, "(?P<literal>)12");
    ExpectResult("x34 P56", R"([\](?<x>)](?<id>[0-9]+))", "<${id}>", 1, "<34> P56");
}

TEST(RegexpReplaceCodegenTest, EmptyPatternsAndUtf16Positions)
{
    ExpectResult(u8"😀", "", "-", 1, "-?-?-");
    ExpectResult("", "", "-", 1, "");
    ExpectResult("ab", "", "-", 3, "ab");
    ExpectResult(u8"中aa", "a", "X", 3, u8"中aX");
    ExpectResult(u8"😀aa", "[a]", "X", 3, u8"😀XX");
    ExpectResult("ab", "[ab]", "X", 99, "ab");
}

TEST(RegexpReplaceCodegenTest, EmptyMatchAfterNonEmptyMatch)
{
    ExpectResult("ab12ab", "a*", "_", 1, "__b_1_2__b_");
    ExpectResult("aaa", "(a*)", "<$1>", 1, "<aaa><>");
    ExpectResult("aaa", "(a*)", "", 1, "");
    ExpectResult("xaaa", "a*", "_", 2, "x__");
    ExpectResult("a", R"(a|\b)", "!", 1, "!!");
    ExpectResult("ab", ".*", "_", 1, "__");
    ExpectResult(u8"a😀b", "a*", "_", 1, "__?_?_b_");
    ExpectResult(u8"a😀b", "a*", "", 1, u8"😀b");
    ExpectResult(u8"😀", "^|$", "!", 1, u8"!😀!");
}

TEST(RegexpReplaceCodegenTest, EmptyInputSkipsZeroLengthMatches)
{
    ExpectResult("", "^", "!", 1, "");
    ExpectResult("", "$", "!", 1, "");
    ExpectResult("", "", "X$0", 1, "");
    ExpectResult("", "a*", "X$0", 1, "");
    ExpectResult("", "a+", "X$0", 1, "");
    ExpectResult("", "", "X$0", 2, "");
    ExpectResult("", "a*", "X$0", 2, "");
}

TEST(RegexpReplaceCodegenTest, UnknownNamedGroupSetsContextError)
{
    ExecutionContext context;
    int32_t length = -1;
    const std::string_view pattern = "(?<known>a)";
    const std::string_view replacement = "${missing}";
    EXPECT_EQ(RegexpReplace(reinterpret_cast<int64_t>(&context), "a", 1, pattern.data(), pattern.size(),
        replacement.data(), replacement.size(), 1, false, &length), nullptr);
    EXPECT_EQ(length, 0);
    EXPECT_TRUE(context.HasError());
}

} // namespace
} // namespace omniruntime
