/* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved. */
#include <gtest/gtest.h>
#include <thread>
#include <atomic>
#include "expression/HiveTypeParser.h"

using omniruntime::type::fbhive::HiveTypeParser;

TEST(HiveTypeParserRegression, RepeatedBasicAndNestedTypes)
{
    HiveTypeParser parser;
    const std::vector<std::string> types = {"int", "bigint", "binary", "boolean", "tinyint", "smallint",
        "float", "double", "varchar", "date", "timestamp", "decimal(18,2)",
        "struct<field_0:int,field_1:int,field_2:int,field_3:int>",
        "array<struct<a:bigint,b:binary>>", "map<string,array<int>>"};
    for (int repeat = 0; repeat < 100; ++repeat) {
        for (const auto &type : types) {
            ASSERT_NE(parser.parse(type), nullptr) << type;
        }
    }
}

TEST(HiveTypeParserRegression, RejectMalformedAndRecover)
{
    HiveTypeParser parser;
    for (const auto &type : {"", "intbinary", "bigint binary", "struct<a:int b:int>",
             "struct<a:int,>", "array<", "struct<a:int"}) {
        EXPECT_THROW(parser.parse(type), std::exception) << type;
        EXPECT_NE(parser.parse("int"), nullptr);
    }
}

TEST(HiveTypeParserRegression, SharedConcurrentInstance)
{
    HiveTypeParser parser;
    std::atomic<int> errors{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 16; ++i) {
        threads.emplace_back([&errors, &parser] {
            try {
                for (int n = 0; n < 1000; ++n) {
                    parser.parse("int");
                    parser.parse("bigint");
                    parser.parse("binary");
                    parser.parse("struct<a:int,b:array<bigint>>");
                }
            } catch (...) { ++errors; }
        });
    }
    for (auto &thread : threads) thread.join();
    EXPECT_EQ(errors.load(), 0);
}
