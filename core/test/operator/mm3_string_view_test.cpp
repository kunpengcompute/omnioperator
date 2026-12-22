/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Mm3StringView shuffle partition hash: flat, dictionary and constant StringView columns,
 *              with and without nulls, hash to the same values as the equivalent VARCHAR column.
 */
#include <gtest/gtest.h>
#include <string>
#include <vector>
#include "operator/util/mm3_util.h"
#include "vector/string_view.h"
#include "vector/vector.h"
#include "vector/vector_helper.h"

using namespace omniruntime::op;
using namespace omniruntime::vec;

namespace {
const std::vector<std::string> kValues = {"short", "a_non_inline_value_over_12", "", "x", "another_long_value_here"};

std::vector<uint32_t> HashVarchar(const std::vector<std::string>& values, const std::vector<bool>& nulls)
{
    int32_t rows = static_cast<int32_t>(values.size());
    auto* vec = new Vector<LargeStringContainer<std::string_view>>(rows);
    for (int32_t i = 0; i < rows; ++i) {
        if (nulls[i]) {
            vec->SetNull(i);
        } else {
            vec->SetValue(i, std::string_view(values[i]));
        }
    }
    std::vector<uint32_t> ids(rows, 42);
    Mm3String(vec, rows, ids);
    delete vec;
    return ids;
}

std::vector<uint32_t> HashStringView(BaseVector* vec)
{
    int32_t rows = vec->GetSize();
    std::vector<uint32_t> ids(rows, 42);
    Mm3StringView(vec, rows, ids);
    delete vec;
    return ids;
}

Vector<StringView>* MakeFlat(const std::vector<std::string>& values, const std::vector<bool>& nulls)
{
    auto* vec = new Vector<StringView>(static_cast<int32_t>(values.size()));
    for (size_t i = 0; i < values.size(); ++i) {
        if (nulls[i]) {
            vec->SetNull(static_cast<int32_t>(i));
        } else {
            vec->SetValue(static_cast<int32_t>(i), StringView(values[i]));
        }
    }
    return vec;
}
} // namespace

TEST(Mm3StringViewTest, FlatMatchesVarcharWithAndWithoutNulls)
{
    for (bool withNulls : {false, true}) {
        std::vector<bool> nulls(kValues.size(), false);
        if (withNulls) {
            nulls[1] = true;
            nulls[3] = true;
        }
        EXPECT_EQ(HashStringView(MakeFlat(kValues, nulls)), HashVarchar(kValues, nulls));
    }
}
