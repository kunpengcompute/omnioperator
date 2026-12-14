/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: regexp_extract codegen function tests
 */
#include <limits>
#include <string>
#include <string_view>

#include "gtest/gtest.h"
#include "codegen/functions/stringfunctions.h"
#include "operator/execution_context.h"

namespace omniruntime {
namespace {
using namespace omniruntime::codegen::function;
using namespace omniruntime::op;

TEST(RegexpExtractCodegenTest, InvalidGroupReportsErrorOnlyWhenPatternMatches)
{
    for (const std::string_view pattern : {"needle", "(needle)"}) {
        for (const int32_t group : {-1, 2, std::numeric_limits<int32_t>::max()}) {
            SCOPED_TRACE(::testing::Message() << "pattern=" << pattern << ", group=" << group);
            // An invalid group must never size the capture buffer, even when the regex matches.
            ExecutionContext matchingContext;
            int32_t outLen = -1;
            EXPECT_EQ(Re2SearchAndExtract(reinterpret_cast<int64_t>(&matchingContext), "a needle", 8,
                pattern.data(), static_cast<int32_t>(pattern.size()), group, false, &outLen), nullptr);
            EXPECT_EQ(outLen, 0);
            EXPECT_TRUE(matchingContext.HasError());
            EXPECT_EQ(matchingContext.GetError(),
                "No group " + std::to_string(group) + " in regex '" + std::string(pattern) + "'");

            ExecutionContext nonMatchingContext;
            outLen = -1;
            EXPECT_NE(Re2SearchAndExtract(reinterpret_cast<int64_t>(&nonMatchingContext), "abc", 3,
                pattern.data(), static_cast<int32_t>(pattern.size()), group, false, &outLen), nullptr);
            EXPECT_EQ(outLen, 0);
            EXPECT_FALSE(nonMatchingContext.HasError());
        }
    }
}

TEST(RegexpExtractCodegenTest, EmptyPatternReturnsNonNullEmptyStringForGroupZero)
{
    ExecutionContext context;
    const auto contextPtr = reinterpret_cast<int64_t>(&context);
    for (const std::string_view input : {std::string_view("abc"), std::string_view()}) {
        int32_t outLen = -1;
        EXPECT_NE(Re2SearchAndExtract(contextPtr, input.data(), static_cast<int32_t>(input.size()),
            nullptr, 0, 0, false, &outLen), nullptr);
        EXPECT_EQ(outLen, 0);
        EXPECT_FALSE(context.HasError());
    }
}

TEST(RegexpExtractCodegenTest, EmptyPatternMatchesEvenEmptyInputForGroupValidation)
{
    for (const int32_t group : {-1, 1}) {
        ExecutionContext context;
        const auto contextPtr = reinterpret_cast<int64_t>(&context);
        int32_t outLen = -1;
        EXPECT_EQ(Re2SearchAndExtract(contextPtr, nullptr, 0, nullptr, 0, group, true, &outLen), nullptr);
        EXPECT_EQ(outLen, 0);
        EXPECT_FALSE(context.HasError());

        outLen = -1;
        EXPECT_EQ(Re2SearchAndExtract(contextPtr, nullptr, 0, nullptr, 0, group, false, &outLen), nullptr);
        EXPECT_EQ(outLen, 0);
        EXPECT_TRUE(context.HasError());
        EXPECT_EQ(context.GetError(), "No group " + std::to_string(group) + " in regex ''");
    }
}

TEST(RegexpExtractCodegenTest, OptionalUnmatchedGroupReturnsEmptyWithoutCopy)
{
    ExecutionContext context;
    const auto contextPtr = reinterpret_cast<int64_t>(&context);
    const std::string input = "b";
    const std::string pattern = "(a)?b";
    int32_t outLen = -1;

    const char *result = Re2SearchAndExtract(contextPtr, input.data(), static_cast<int32_t>(input.size()),
        pattern.data(), static_cast<int32_t>(pattern.size()), 1, false, &outLen);

    EXPECT_NE(result, nullptr);
    EXPECT_EQ(outLen, 0);
    EXPECT_FALSE(context.HasError());
}

TEST(RegexpExtractCodegenTest, CallerContextReturnsViewIntoInput)
{
    ExecutionContext context;
    const auto contextPtr = reinterpret_cast<int64_t>(&context);
    const std::string input =
        "prefix/application_1700000000000_42_JId_7_SId_8_9/suffix";
    const std::string pattern =
        R"((application_\d+_\d+_JId_\d+_SId_\d+_\d+))";
    const std::string expected = "application_1700000000000_42_JId_7_SId_8_9";
    int32_t outLen = -1;

    const char *result = Re2SearchAndExtract(contextPtr, input.data(), static_cast<int32_t>(input.size()),
        pattern.data(), static_cast<int32_t>(pattern.size()), 1, false, &outLen);

    ASSERT_NE(result, nullptr);
    EXPECT_EQ(std::string_view(result, static_cast<size_t>(outLen)), expected);
    EXPECT_EQ(result, input.data() + input.find(expected));
    EXPECT_FALSE(context.HasError());
}

TEST(RegexpExtractCodegenTest, LiteralFastPathReturnsViewIntoInput)
{
    ExecutionContext context;
    const auto contextPtr = reinterpret_cast<int64_t>(&context);
    const std::string input = "prefix-application_-suffix";
    const std::string pattern = "application_";
    int32_t outLen = -1;

    const char *result = Re2SearchAndExtract(contextPtr, input.data(), static_cast<int32_t>(input.size()),
        pattern.data(), static_cast<int32_t>(pattern.size()), 0, false, &outLen);

    ASSERT_NE(result, nullptr);
    EXPECT_EQ(std::string_view(result, static_cast<size_t>(outLen)), pattern);
    EXPECT_EQ(result, input.data() + 7);
    EXPECT_FALSE(context.HasError());
}

} // namespace
} // namespace omniruntime
