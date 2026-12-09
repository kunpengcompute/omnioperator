/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: LIKE function unit tests.
 *   LIKE(string, pattern) -> boolean.
 *   Pattern: % = zero or more chars, _ = one char; default escape '\\', or LIKE(s, p, escape).
 */

#include <gtest/gtest.h>
#include <memory>
#include <stack>
#include <string>
#include <vector>

#include "test/util/test_util.h"
#include "vectorization/registration/Register.h"
#include "vectorization/VectorFunction.h"
#include "codegen/func_signature.h"
#include "vector/vector_helper.h"
#include "vector/vector.h"
#include "omni_exception.h"
#include "util/like_matcher.h"

using namespace omniruntime;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;
using namespace omniruntime::mem;
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::codegen;
using namespace omniruntime::TestUtil;

class LikeTestEnvironment : public ::testing::Environment {
public:
    void SetUp() override {
        RegisterFunctions::RegisterAllFunctions("");
    }
};

::testing::Environment* const like_test_env =
    ::testing::AddGlobalTestEnvironment(new LikeTestEnvironment);

class LikeFunctionTestHelper {
public:
    static void ValidateBooleanResult(BaseVector* result,
                                     const std::vector<bool>& expected,
                                     int rowSize) {
        auto* resultVec = dynamic_cast<Vector<bool>*>(result);
        ASSERT_NE(resultVec, nullptr) << "Result vector is not boolean type";
        for (int i = 0; i < rowSize; ++i) {
            if (result->IsNull(i)) {
                continue;
            }
            bool actualValue = resultVec->GetValue(i);
            bool expectedValue = expected[i];
            EXPECT_EQ(actualValue, expectedValue)
                << "Row " << i << " expected=" << (expectedValue ? "true" : "false")
                << " actual=" << (actualValue ? "true" : "false");
        }
    }

    static BaseVector* CreateStringVector(const std::vector<std::string>& values) {
        BaseVector* vec = VectorHelper::CreateStringVector(values.size());
        vec->SetIsField(true);
        auto* typedVec = dynamic_cast<Vector<LargeStringContainer<std::string_view>>*>(vec);
        EXPECT_NE(typedVec, nullptr);
        for (size_t i = 0; i < values.size(); ++i) {
            std::string_view sv(values[i]);
            typedVec->SetValue(i, sv);
        }
        return vec;
    }

    static void ExecuteLike(BaseVector* strVec, BaseVector* patternVec, BaseVector*& result) {
        auto signature = std::make_shared<FunctionSignature>("LIKE",
            std::vector<DataTypeId>{OMNI_VARCHAR, OMNI_VARCHAR}, OMNI_BOOLEAN);
        auto function = VectorFunction::Find(signature);
        ASSERT_NE(function, nullptr) << "LIKE function not found for signature";

        auto outputType = std::make_shared<DataType>(OMNI_BOOLEAN);
        ExecutionContext context;
        context.SetResultRowSize(strVec->GetSize());
        std::stack<BaseVector*> args;
        // Apply pops last arg first: push (str, pattern) -> pop order (pattern, str)
        args.push(strVec);
        args.push(patternVec);

        function->Apply(args, outputType, result, &context);
    }

    static void ExecuteLike3(BaseVector* strVec, BaseVector* patternVec, BaseVector* escapeVec, BaseVector*& result) {
        auto signature = std::make_shared<FunctionSignature>("LIKE",
            std::vector<DataTypeId>{OMNI_VARCHAR, OMNI_VARCHAR, OMNI_VARCHAR}, OMNI_BOOLEAN);
        auto function = VectorFunction::Find(signature);
        ASSERT_NE(function, nullptr) << "LIKE(str,pattern,escape) not found";

        auto outputType = std::make_shared<DataType>(OMNI_BOOLEAN);
        ExecutionContext context;
        context.SetResultRowSize(strVec->GetSize());
        std::stack<BaseVector*> args;
        args.push(strVec);
        args.push(patternVec);
        args.push(escapeVec);

        function->Apply(args, outputType, result, &context);
    }
};

TEST(LikeTest, BasicMatch) {
    std::vector<std::string> strValues = {"hello", "world", "test"};
    std::vector<std::string> patterns = {"hello", "world", "test"};
    std::vector<bool> expected = {true, true, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, NoMatch) {
    std::vector<std::string> strValues = {"hello", "world", "test"};
    std::vector<std::string> patterns = {"xyz", "abc", "def"};
    std::vector<bool> expected = {false, false, false};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, PercentSuffix) {
    std::vector<std::string> strValues = {"hello", "heat", "hex"};
    std::vector<std::string> patterns = {"he%", "he%", "he%"};
    std::vector<bool> expected = {true, true, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, PercentPrefix) {
    std::vector<std::string> strValues = {"hello", "world", "cold"};
    std::vector<std::string> patterns = {"%lo", "%ld", "%old"};
    std::vector<bool> expected = {true, true, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, PercentBoth) {
    std::vector<std::string> strValues = {"hello", "world", "abc"};
    std::vector<std::string> patterns = {"%el%", "%or%", "%b%"};
    std::vector<bool> expected = {true, true, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, ConstCallerContextContainsLiteralUnderscores) {
    std::vector<std::string> strValues = {
        "prefix/mr_attempt_1700000000000_42_m_7_8/suffix",
        "prefix/mrXattempt_1700000000000_42_m_7_8/suffix",
        "prefix/application_99_1_JId_2_SId_3_4/suffix"
    };
    const std::string pattern = "%mr\\_attempt\\_%";
    std::vector<bool> expected = {true, false, false};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = new ConstVector<std::string_view>(
        std::string_view(pattern), OMNI_VARCHAR, static_cast<int32_t>(strValues.size()));
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, ConstCallerContextPreservesUnderscoreWildcard) {
    std::vector<std::string> strValues = {
        "prefix/mr_attempt_1700000000000_42_m_7_8/suffix",
        "prefix/mrXattempt_1700000000000_42_m_7_8/suffix",
        "prefix/mrattempt_1700000000000_42_m_7_8/suffix"
    };
    // The first underscore is deliberately unescaped and therefore matches
    // exactly one code point, as in the SQL from the reported workload.
    const std::string pattern = "%mr_attempt\\_%";
    std::vector<bool> expected = {true, true, false};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = new ConstVector<std::string_view>(
        std::string_view(pattern), OMNI_VARCHAR, static_cast<int32_t>(strValues.size()));
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, UnderscoreWildcard) {
    std::vector<std::string> strValues = {"a", "ab", "abc", "x"};
    std::vector<std::string> patterns = {"_", "__", "___", "_"};
    std::vector<bool> expected = {true, true, true, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, EscapePercent) {
    std::vector<std::string> strValues = {"100%", "50%"};
    std::vector<std::string> patterns = {"100\\%", "50\\%"};
    std::vector<bool> expected = {true, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, EmptyString) {
    std::vector<std::string> strValues = {"", "", "a"};
    std::vector<std::string> patterns = {"%", "x", "%"};
    std::vector<bool> expected = {true, false, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, NullString) {
    std::vector<std::string> strValues = {"hello", "world", "test"};
    std::vector<std::string> patterns = {"he%", "w%", "t%"};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    strVec->SetNull(1);

    BaseVector* resultVec = nullptr;
    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);

    EXPECT_FALSE(resultVec->IsNull(0)) << "Row 0 should not be NULL";
    EXPECT_TRUE(resultVec->IsNull(1)) << "Row 1 should be NULL (string is NULL)";
    EXPECT_FALSE(resultVec->IsNull(2)) << "Row 2 should not be NULL";

    delete resultVec;
}

TEST(LikeTest, NullPattern) {
    std::vector<std::string> strValues = {"hello", "world", "test"};
    std::vector<std::string> patterns = {"he%", "w%", "t%"};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    patternVec->SetNull(1);

    BaseVector* resultVec = nullptr;
    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);

    EXPECT_FALSE(resultVec->IsNull(0)) << "Row 0 should not be NULL";
    EXPECT_TRUE(resultVec->IsNull(1)) << "Row 1 should be NULL (pattern is NULL)";
    EXPECT_FALSE(resultVec->IsNull(2)) << "Row 2 should not be NULL";

    delete resultVec;
}

TEST(LikeTest, EscapeThreeArg_CustomPercent) {
    std::vector<std::string> strValues = {"100%", "50%"};
    std::vector<std::string> patterns = {"100#%", "50#%"};
    std::vector<bool> expected = {true, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* escapeVec = new ConstVector<std::string_view>(std::string_view("#"), OMNI_VARCHAR, 2);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, EscapeThreeArg_CustomUnderscore) {
    // Exact match for "a_b" / "x_y": literal chars after escaped underscore.
    std::vector<std::string> strValues = {"a_b", "x_y"};
    std::vector<std::string> patterns = {"a$_b", "x$_y"};
    std::vector<bool> expected = {true, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* escapeVec = new ConstVector<std::string_view>(std::string_view("$"), OMNI_VARCHAR, 2);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

// a$_ is only 3 pattern chars: a, $, _. The pair $_ is one literal '_'; there is NO trailing wildcard.
// So it matches the 2-char string "a_" only — not "a_b". For "a_ + any one char" use a$__ (four pattern chars).
TEST(LikeTest, EscapeThreeArg_LiteralUnderscoreOnlyTwoChars) {
    std::vector<std::string> strValues = {"a_", "a_b"};
    std::vector<std::string> patterns = {"a$_", "a$_"};
    std::vector<bool> expected = {true, false};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* escapeVec = new ConstVector<std::string_view>(std::string_view("$"), OMNI_VARCHAR, 2);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, EscapeThreeArg_LiteralUnderscoreThenWildcard) {
    std::vector<std::string> strValues = {"a_b", "a_", "x_y"};
    std::vector<std::string> patterns = {"a$__", "a$__", "x$__"};
    std::vector<bool> expected = {true, false, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* escapeVec = new ConstVector<std::string_view>(std::string_view("$"), OMNI_VARCHAR, 3);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, EscapeThreeArg_BackslashSameAsTwoArg) {
    std::vector<std::string> strValues = {"100%", "x"};
    std::vector<std::string> patterns = {"100\\%", "x"};
    std::vector<bool> expected = {true, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* escapeVec = new ConstVector<std::string_view>(std::string_view("\\", 1), OMNI_VARCHAR, 2);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

// Spark / Gluten may pass ESCAPE as CHAR(n): '/' right-padded with spaces — must accept after trim.
TEST(LikeTest, EscapeThreeArg_EscapeCharPaddedTrailingSpaces) {
    std::string escStorage = "/   ";
    std::vector<std::string> strValues = {"\xe6\xb0\xb4%"};  // 水 + %
    std::vector<std::string> patterns = {"\xe6\xb0\xb4/%"};     // 水/%  ( / escapes % )
    std::vector<bool> expected = {true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* escapeVec = new ConstVector<std::string_view>(
        std::string_view(escStorage.data(), escStorage.size()), OMNI_VARCHAR, 1);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, EscapeThreeArg_PerRowEscapeColumn) {
    std::vector<std::string> strValues = {"100%", "50$"};
    std::vector<std::string> patterns = {"100#%", "50$$"};
    std::vector<std::string> escapes = {"#", "$"};
    std::vector<bool> expected = {true, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* escapeVec = LikeFunctionTestHelper::CreateStringVector(escapes);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, OrderedLiteralSegmentsWithEscape) {
    const std::vector<std::string> values = {
        "foo_bar-middle-baz", "foo_barbaz", "xfoo_barbaz", "foo_barbazx", "fooXbarbaz", "foo_bar\nbaz"
    };
    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(values);
    BaseVector* patternVec = new ConstVector<std::string_view>(
        std::string_view("foo!_bar%%baz"), OMNI_VARCHAR, values.size());
    BaseVector* escapeVec = new ConstVector<std::string_view>(std::string_view("!"), OMNI_VARCHAR, values.size());
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, {true, true, false, false, false, true}, values.size());
    delete resultVec;
}

TEST(LikeTest, DynamicPatternsPreserveAnchorsAndDoNotOverlap) {
    const std::vector<std::string> values = {"abaaba", "ababa", "foo---bar", "xfoo---bar", "ab", "a", "a\nb"};
    const std::vector<std::string> patterns = {"%aba%aba%", "%aba%aba%", "foo%bar", "foo%bar", "%__%", "%__%", "a%b"};
    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(values);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, {true, false, true, false, true, false, true}, values.size());
    delete resultVec;
}

TEST(LikeTest, DynamicRegexCacheSeparatesEscapes) {
    const std::vector<std::string> values = {"a!tailbXc", "a!tailbXc", "a%bXc", "a%bXc"};
    const std::vector<std::string> patterns(values.size(), "a!%b_c");
    const std::vector<std::string> escapes = {"#", "!", "#", "!"};
    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(values);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* escapeVec = LikeFunctionTestHelper::CreateStringVector(escapes);
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, {true, false, false, true}, values.size());
    delete resultVec;
}

TEST(LikeTest, PlainFastPathHandlesUtf8AndEscapedPatterns) {
    using like::TryMatchPlain;
    EXPECT_EQ(TryMatchPlain(u8"中😀", "__", "!"), true);
    EXPECT_EQ(TryMatchPlain(u8"中😀", "%_%_%_", "!"), false);
    EXPECT_EQ(TryMatchPlain(u8"汉北京\n到上海😀", u8"%北京%上海%", "!"), true);
    EXPECT_EQ(TryMatchPlain(u8"上海到北京", u8"%北京%上海%", "!"), false);
    EXPECT_EQ(TryMatchPlain(u8"中文_片段", u8"中文!_%", "!"), true);
    EXPECT_EQ(TryMatchPlain(u8"中文_片段", u8"中文!_%", "#"), std::nullopt);
    EXPECT_EQ(TryMatchPlain("a%mid_b", "a!%%!_b", "!"), true);
    EXPECT_EQ(TryMatchPlain("a!c", "a!!%", "!"), true);
    EXPECT_EQ(TryMatchPlain(u8"中文_内容", u8"中文※_%", u8"※"), true);
    EXPECT_EQ(TryMatchPlain(u8"中\u2028文", u8"中%文", "!"), true);
    EXPECT_EQ(TryMatchPlain("\xed\xa0\x80", "%", "!"), std::nullopt);
}

TEST(LikeTest, ConstantInterleavedWildcardsCountUtf8Characters) {
    const std::vector<std::string> values = {"", u8"😀", u8"中😀", u8"e\u0301", u8"中😀文", "\n\n"};
    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(values);
    BaseVector* patternVec = new ConstVector<std::string_view>(std::string_view("%_%_%"), OMNI_VARCHAR, values.size());
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, {false, false, true, true, true, true}, values.size());
    delete resultVec;
}

TEST(LikeTest, ConstantUtf8OrderedSegmentsWithEscape) {
    const std::vector<std::string> values = {
        u8"北京_到上海", u8"北京_上海", u8"北京X上海", u8"上海到北京_", u8"去北京_再到上海😀"
    };
    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(values);
    BaseVector* patternVec = new ConstVector<std::string_view>(
        std::string_view(u8"%北京!_%上海%"), OMNI_VARCHAR, values.size());
    BaseVector* escapeVec = new ConstVector<std::string_view>(std::string_view("!"), OMNI_VARCHAR, values.size());
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, {true, true, false, false, true}, values.size());
    delete resultVec;
}

TEST(LikeTest, EscapeThreeArg_NullEscape) {
    std::vector<std::string> strValues = {"a", "b"};
    std::vector<std::string> patterns = {"a", "b"};
    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = LikeFunctionTestHelper::CreateStringVector(patterns);
    BaseVector* escapeVec = new ConstVector<std::string_view>(std::string_view("#"), OMNI_VARCHAR, 2);
    escapeVec->SetNull(0);

    BaseVector* resultVec = nullptr;
    LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, resultVec);

    EXPECT_TRUE(resultVec->IsNull(0));
    EXPECT_TRUE(resultVec->IsNull(1));

    delete resultVec;
}

TEST(LikeTest, EscapeThreeArg_InvalidEscapeLength) {
    for (const std::string escape : {"", "##", "  "}) {
        for (bool constant : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "escape=" << escape << ", constant=" << constant);
            auto* strVec = LikeFunctionTestHelper::CreateStringVector({"a"});
            auto* patternVec = LikeFunctionTestHelper::CreateStringVector({"a"});
            BaseVector* escapeVec = constant ? static_cast<BaseVector*>(
                new ConstVector<std::string_view>(escape, OMNI_VARCHAR, 1)) :
                LikeFunctionTestHelper::CreateStringVector({escape});
            BaseVector* result = nullptr;
            EXPECT_THROW(LikeFunctionTestHelper::ExecuteLike3(strVec, patternVec, escapeVec, result),
                exception::OmniException);
            EXPECT_EQ(result, nullptr);
        }
    }
}

TEST(LikeTest, InvalidEscapeSequencesFailForConstantAndDynamicPatterns) {
    for (bool constant : {false, true}) {
        for (const std::string_view pattern : {"a!", "a!x", "a!%_!"}) {
            auto* input = LikeFunctionTestHelper::CreateStringVector({"a"});
            BaseVector* patterns = constant ? static_cast<BaseVector*>(
                new ConstVector<std::string_view>(pattern, OMNI_VARCHAR, 1)) :
                LikeFunctionTestHelper::CreateStringVector({std::string(pattern)});
            auto* escape = new ConstVector<std::string_view>("!", OMNI_VARCHAR, 1);
            BaseVector* result = nullptr;
            EXPECT_THROW(LikeFunctionTestHelper::ExecuteLike3(input, patterns, escape, result),
                exception::OmniException);
            EXPECT_EQ(result, nullptr);
        }
    }
}

TEST(LikeTest, DefaultEscapeRejectsTrailingOrUnsupportedSequences) {
    for (const std::string_view pattern : {R"(a\)", R"(a\x)"}) {
        auto* input = LikeFunctionTestHelper::CreateStringVector({"a"});
        auto* patterns = new ConstVector<std::string_view>(pattern, OMNI_VARCHAR, 1);
        BaseVector* result = nullptr;
        EXPECT_THROW(LikeFunctionTestHelper::ExecuteLike(input, patterns, result), exception::OmniException);
        EXPECT_EQ(result, nullptr);
    }
}

TEST(LikeTest, NullInputDefersInvalidEscapeValidation) {
    auto* input = LikeFunctionTestHelper::CreateStringVector({"", "a%"});
    input->SetNull(0);
    auto* patterns = LikeFunctionTestHelper::CreateStringVector({"a!", "a!%"});
    auto* escape = new ConstVector<std::string_view>("!", OMNI_VARCHAR, 2);
    BaseVector* result = nullptr;
    LikeFunctionTestHelper::ExecuteLike3(input, patterns, escape, result);
    const std::unique_ptr<BaseVector> ownedResult(result);
    auto* values = dynamic_cast<Vector<bool>*>(result);
    ASSERT_NE(values, nullptr);
    EXPECT_TRUE(values->IsNull(0));
    EXPECT_FALSE(values->IsNull(1));
    EXPECT_TRUE(values->GetValue(1));
}

TEST(LikeTest, SpaceCanBeUsedAsTheEscapeCharacter) {
    auto* input = LikeFunctionTestHelper::CreateStringVector({"a_% ", "abc"});
    auto* pattern = new ConstVector<std::string_view>("a _ %  ", OMNI_VARCHAR, 2);
    auto* escape = new ConstVector<std::string_view>(" ", OMNI_VARCHAR, 2);
    BaseVector* result = nullptr;
    LikeFunctionTestHelper::ExecuteLike3(input, pattern, escape, result);
    const std::unique_ptr<BaseVector> ownedResult(result);
    LikeFunctionTestHelper::ValidateBooleanResult(result, {true, false}, 2);
}

TEST(LikeTest, NewlineMatchesPercentWithConstantPattern) {
    std::vector<std::string> strValues = {"a\nb", "a\n\nb", "ab", "aXc"};
    const std::string pattern = "a%b";
    std::vector<bool> expected = {true, true, true, false};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = new ConstVector<std::string_view>(
        std::string_view(pattern), OMNI_VARCHAR, static_cast<int32_t>(strValues.size()));
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, NewlineMatchesUnderscoreThroughRegexPath) {
    std::vector<std::string> strValues = {"x\nyQz", "xz", "x\nz"};
    const std::string pattern = "x_%z";
    std::vector<bool> expected = {true, false, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = new ConstVector<std::string_view>(
        std::string_view(pattern), OMNI_VARCHAR, static_cast<int32_t>(strValues.size()));
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, EscapedAndUnescapedWildcardsWithLineTerminators) {
    const std::vector<std::string> inputs = {
        "foo\nbar", "foo\r\nbar", "foo\r\nbar", u8"中\u2028文", u8"中\u2029文", "foo_\nbar", "fooX\nbar",
        "a.%\nz", "aX%\nz"
    };
    const std::vector<std::string> patterns = {
        "foo_bar", "foo_bar", "foo__bar", u8"中_文", u8"中%文", "foo!_%bar", "foo!_%bar", "a.!%_z", "a.!%_z"
    };
    auto* input = LikeFunctionTestHelper::CreateStringVector(inputs);
    auto* pattern = LikeFunctionTestHelper::CreateStringVector(patterns);
    auto* escape = new ConstVector<std::string_view>("!", OMNI_VARCHAR, inputs.size());
    BaseVector* result = nullptr;
    LikeFunctionTestHelper::ExecuteLike3(input, pattern, escape, result);
    const std::unique_ptr<BaseVector> ownedResult(result);
    ASSERT_NE(result, nullptr);
    ASSERT_EQ(result->GetSize(), inputs.size());
    for (int32_t row = 0; row < result->GetSize(); ++row) {
        EXPECT_FALSE(result->IsNull(row)) << row;
    }
    LikeFunctionTestHelper::ValidateBooleanResult(result,
        {true, false, true, true, true, true, false, true, false}, inputs.size());
}

// `_` consumes exactly one UTF-8 code point, so 3- and 4-byte characters are one wildcard match.
// This exercises the byte span (1..4 bytes per `_`) used to bound the relaxed suffix matcher.
TEST(LikeTest, RelaxedSuffixWithMultibyteUnderscore) {
    std::vector<std::string> strValues = {"x\xe4\xb8\xad\xf0\x9f\x98\x80",  // x + 中 + 😀
                                          "\xf0\x9f\x98\x80\xf0\x9f\x98\x80",  // 😀😀
                                          "\xf0\x9f\x98\x80",                  // 😀 only
                                          "\xe4\xb8\xad"};                     // 中 only
    const std::string pattern = "%_\xf0\x9f\x98\x80";  // "%_😀"
    std::vector<bool> expected = {true, true, false, false};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = new ConstVector<std::string_view>(
        std::string_view(pattern), OMNI_VARCHAR, static_cast<int32_t>(strValues.size()));
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, RelaxedSuffixWithMultibyteUnderscoreCjk) {
    std::vector<std::string> strValues = {"ab\xe4\xb8\xad", "\xe4\xb8\xad", "x\xe4\xb8\xad"};  // ab中, 中, x中
    const std::string pattern = "%_\xe4\xb8\xad";  // "%_中"
    std::vector<bool> expected = {true, false, true};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = new ConstVector<std::string_view>(
        std::string_view(pattern), OMNI_VARCHAR, static_cast<int32_t>(strValues.size()));
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

// Substring shape ("%<body>%"): the body starts with a multi-byte literal followed by `_`, so the
// anchor lookup and the code-point walk must agree on the byte offsets.
TEST(LikeTest, RelaxedSubstringWithMultibyteBody) {
    std::vector<std::string> strValues = {
        "xx\xf0\x9f\x98\x80\xe4\xb8\xadyy",  // xx😀中yy
        "xx\xf0\x9f\x98\x80yy",              // xx😀yy
        "xx\xf0\x9f\x98\x80"                 // xx😀 (no trailing code point for `_`)
    };
    const std::string pattern = "%\xf0\x9f\x98\x80_%";  // "%😀_%"
    std::vector<bool> expected = {true, true, false};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = new ConstVector<std::string_view>(
        std::string_view(pattern), OMNI_VARCHAR, static_cast<int32_t>(strValues.size()));
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

// Candidate budget: "%<30 underscores>abc" has a 91-wide start window (4 bytes per `_`), so both
// rows exceed the 64-attempt budget and must fall back to RE2. The first row really matches at the
// last window position (the 91st candidate), the second one never matches.
TEST(LikeTest, RelaxedSuffixCandidateBudgetFallsBackToRegex) {
    std::string tailMatch(196, 'x');
    tailMatch += "abc";
    std::string noMatch(300, 'x');
    std::vector<std::string> strValues = {tailMatch, noMatch};
    std::string pattern = "%";
    pattern.append(30, '_');
    pattern += "abc";
    std::vector<bool> expected = {true, false};

    BaseVector* strVec = LikeFunctionTestHelper::CreateStringVector(strValues);
    BaseVector* patternVec = new ConstVector<std::string_view>(
        std::string_view(pattern), OMNI_VARCHAR, static_cast<int32_t>(strValues.size()));
    BaseVector* resultVec = nullptr;

    LikeFunctionTestHelper::ExecuteLike(strVec, patternVec, resultVec);
    LikeFunctionTestHelper::ValidateBooleanResult(resultVec, expected, strValues.size());

    delete resultVec;
}

TEST(LikeTest, ConstantAndDynamicPatternsMatchOnlyAtUtf8Boundaries) {
    const std::vector<std::string> inputs = {
        u8"中x", u8"😀x", u8"中Ax", u8"中😀x", "abx", "x", u8"中😀xy"
    };
    const auto evaluate = [&inputs](BaseVector* pattern) {
        auto* input = LikeFunctionTestHelper::CreateStringVector(inputs);
        BaseVector* result = nullptr;
        LikeFunctionTestHelper::ExecuteLike(input, pattern, result);
        return std::unique_ptr<BaseVector>(result);
    };

    for (const std::string pattern : {"%__x%", "%__x"}) {
        SCOPED_TRACE(pattern);
        const std::vector<bool> expected = {false, false, true, true, true, false, pattern.back() == '%'};
        const auto constant = evaluate(new ConstVector<std::string_view>(pattern, OMNI_VARCHAR, inputs.size()));
        const auto dynamic = evaluate(LikeFunctionTestHelper::CreateStringVector(
            std::vector<std::string>(inputs.size(), pattern)));
        auto* constantValues = dynamic_cast<Vector<bool>*>(constant.get());
        auto* dynamicValues = dynamic_cast<Vector<bool>*>(dynamic.get());
        ASSERT_NE(constantValues, nullptr);
        ASSERT_NE(dynamicValues, nullptr);
        ASSERT_EQ(constantValues->GetSize(), inputs.size());
        ASSERT_EQ(dynamicValues->GetSize(), inputs.size());
        for (size_t row = 0; row < inputs.size(); ++row) {
            SCOPED_TRACE(inputs[row]);
            ASSERT_FALSE(constantValues->IsNull(row));
            ASSERT_FALSE(dynamicValues->IsNull(row));
            EXPECT_EQ(constantValues->GetValue(row), expected[row]);
            EXPECT_EQ(constantValues->GetValue(row), dynamicValues->GetValue(row));
        }
    }
}

TEST(LikeTest, RegexMetacharactersAreLiteral) {
    auto* input = LikeFunctionTestHelper::CreateStringVector({"a.[x]+$", "abx", "prefix a.[x]+$", "a.[x]+$ suffix"});
    auto* pattern = LikeFunctionTestHelper::CreateStringVector({"a.[x]+$", "a.[x]+$", "%a.[x]+$", "%a.[x]+$"});
    BaseVector* result = nullptr;
    LikeFunctionTestHelper::ExecuteLike(input, pattern, result);
    const std::unique_ptr<BaseVector> ownedResult(result);
    ASSERT_NE(result, nullptr);
    ASSERT_EQ(result->GetSize(), 4);
    for (int32_t row = 0; row < result->GetSize(); ++row) {
        EXPECT_FALSE(result->IsNull(row)) << row;
    }
    LikeFunctionTestHelper::ValidateBooleanResult(result, {true, false, true, false}, 4);
}

TEST(LikeTest, MultibyteEscapeMatchesWithConstantAndPerRowPatterns) {
    const auto check = [](BaseVector* pattern, BaseVector* escape) {
        auto* input = LikeFunctionTestHelper::CreateStringVector({u8"100%中", u8"100x中", u8"100%😀", ""});
        input->SetNull(3);
        BaseVector* result = nullptr;
        LikeFunctionTestHelper::ExecuteLike3(input, pattern, escape, result);
        const std::unique_ptr<BaseVector> ownedResult(result);
        ASSERT_NE(result, nullptr);
        ASSERT_EQ(result->GetSize(), 4);
        for (int32_t row = 0; row < result->GetSize(); ++row) {
            EXPECT_EQ(result->IsNull(row), row == 3) << row;
        }
        LikeFunctionTestHelper::ValidateBooleanResult(result, {true, false, true, false}, 4);
    };
    check(new ConstVector<std::string_view>(u8"100界%_", OMNI_VARCHAR, 4),
        new ConstVector<std::string_view>(u8"界", OMNI_VARCHAR, 4));
    check(LikeFunctionTestHelper::CreateStringVector({u8"100界%_", u8"100界%_", u8"100雪%_", u8"100雪%_"}),
        LikeFunctionTestHelper::CreateStringVector({u8"界", u8"界", u8"雪", u8"雪"}));
}

TEST(LikeTest, EmptyBatchSkipsInvalidConstantEscape) {
    auto* input = LikeFunctionTestHelper::CreateStringVector({});
    auto* pattern = new ConstVector<std::string_view>("a%", OMNI_VARCHAR, 0);
    auto* escape = new ConstVector<std::string_view>("xx", OMNI_VARCHAR, 0);
    BaseVector* result = nullptr;
    LikeFunctionTestHelper::ExecuteLike3(input, pattern, escape, result);
    const std::unique_ptr<BaseVector> ownedResult(result);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->GetSize(), 0);
}
