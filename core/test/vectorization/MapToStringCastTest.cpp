/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Unit test for Spark-style map to string cast
 */

#include <gtest/gtest.h>

#include "vectorization/functions/Cast.h"

using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;

TEST(MapToStringCastTest, PreservesOrderAndDistinguishesNullAndEmpty)
{
    using StringVector = Vector<LargeStringContainer<std::string_view>>;
    auto keys = std::make_shared<StringVector>(3);
    auto values = std::make_shared<StringVector>(3);
    keys->SetValue(0, std::string_view("z"));
    keys->SetValue(1, std::string_view("a"));
    keys->SetValue(2, std::string_view("x"));
    values->SetValue(0, std::string_view("text"));
    values->SetNull(1);
    values->SetValue(2, std::string_view(""));
    auto *maps = new MapVector(4, keys, values);
    maps->SetSize(0, 2);
    maps->SetSize(1, 0);
    maps->SetNull(2);
    maps->SetSize(3, 1);

    auto stringType = std::make_shared<DataType>(OMNI_VARCHAR);
    CastFunction cast(std::make_shared<MapType>(stringType, stringType), stringType);
    ExecutionContext context;
    context.SetResultRowSize(4);
    std::stack<BaseVector *> args;
    args.push(maps);
    BaseVector *result = nullptr;
    cast.Apply(args, stringType, result, &context);
    std::unique_ptr<BaseVector> output(result);
    ASSERT_NE(output, nullptr);
    EXPECT_FALSE(output->IsNull(0));
    EXPECT_EQ(VectorHelper::GetStringValueFromVector(output.get(), 0), "{z -> text, a -> null}");
    EXPECT_FALSE(output->IsNull(1));
    EXPECT_EQ(VectorHelper::GetStringValueFromVector(output.get(), 1), "{}");
    EXPECT_TRUE(output->IsNull(2));
    EXPECT_FALSE(output->IsNull(3));
    EXPECT_EQ(VectorHelper::GetStringValueFromVector(output.get(), 3), "{x -> }");
}
