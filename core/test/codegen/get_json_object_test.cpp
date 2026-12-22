/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: get_json_object codegen tests
 */
#include "gtest/gtest.h"
#include "codegen/functions/json_functions.h"

namespace omniruntime::codegen::function {
TEST(GetJsonObjectCodegenTest, SingleQuotedFields)
{
    op::ExecutionContext context;
    auto extract = [&](std::string_view input, std::string_view path) -> std::optional<std::string> {
        bool isNull = false;
        int32_t length = 0;
        const char *value = GetJsonObject(reinterpret_cast<int64_t>(&context), input.data(), input.size(), false,
            path.data(), path.size(), false, &isNull, &length);
        if (isNull) {
            return std::nullopt;
        }
        return std::string(value, length);
    };
    EXPECT_EQ(extract("{'a':1}", "$.a"), "1");
    EXPECT_EQ(extract(R"({'a':'O\'Brien'})", "$.a"), "O'Brien");
    EXPECT_EQ(extract(R"({"a":"O'Brien"})", "$.a"), "O'Brien");
    EXPECT_EQ(extract(R"({"a":[{'x':'ok'}]})", "$.a[0].x"), "ok");
    EXPECT_FALSE(extract("{'a':null}", "$.a"));
    EXPECT_FALSE(extract("{'a':'broken}", "$.a"));
    EXPECT_FALSE(extract("{a:1}", "$.a"));
}

TEST(GetJsonObjectCodegenTest, NumericKeysAreNotArrayIndices)
{
    op::ExecutionContext context;
    auto check = [&](std::string_view input, std::string_view path, const char *expected) {
        bool isNull = false;
        int32_t length = 0;
        const char *value = GetJsonObject(reinterpret_cast<int64_t>(&context), input.data(), input.size(), false,
            path.data(), path.size(), false, &isNull, &length);
        ASSERT_EQ(isNull, expected == nullptr);
        if (expected != nullptr) {
            ASSERT_NE(value, nullptr);
            EXPECT_EQ(std::string(value, length), expected);
        }
    };
    check(R"({"0":7})", "$[0]", nullptr);
    check(R"({"0":7})", "$['0']", "7");
    check(R"({"0":7})", "$.0", "7");
    check("[7]", "$[0]", "7");
    check("[7]", "$['0']", nullptr);
    check("[7]", "$.0", nullptr);
    check("[7]", "$[4294967296]", nullptr);
    check(R"({"a":[{"0":"ok"}]})", "$.a[0]['0']", "ok");
}
} // namespace omniruntime::codegen::function
