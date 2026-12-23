/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: HashAggregation grouping on StringView keys must group exactly like VARCHAR keys.
 *
 * Covers the StringView key-compare path of the grouping hash table (BatchCompareStringViewDecoded /
 * CompareStringViewFromRow / CompareKeysWithDecode): flat, dictionary and constant input layouts,
 * nulls, empty strings, inline (<= 12 bytes) and non-inline values, the 12/13-byte boundary, and
 * non-inline keys that share the 4-byte descriptor prefix (and the first 8 bytes, like TPC-DS *_id
 * columns) but differ later. Many distinct keys over several batches, so later batches compare
 * against existing groups and hash-tag collisions reach the unequal path. Single-key and multi-key
 * (merged VARCHAR slot) groupings.
 */

#include <gtest/gtest.h>
#include <map>
#include <string>
#include <vector>
#include "operator/aggregation/group_aggregation.h"
#include "operator/operator.h"
#include "util/test_agg_util.h"
#include "util/test_util.h"
#include "util/type_util.h"
#include "vector/vector_helper.h"

namespace omniruntime {
using namespace omniruntime::vec;
using namespace omniruntime::op;
using namespace omniruntime::TestUtil;

namespace {
constexpr int32_t kBatches = 9;
constexpr int32_t kRowsPerBatch = 1024;
constexpr int32_t kDistinct = 700;
const std::string kNullKey = "<NULL>";

std::string Pad(std::string s, size_t len, char fill)
{
    if (s.size() < len) {
        s.append(len - s.size(), fill);
    }
    return s;
}

// A key value per index; std::nullopt-like marker via kNullKey for nulls.
std::string KeyFor(int32_t k, int32_t variant)
{
    switch ((k + variant) % 7) {
        case 0:
            return ""; // empty
        case 1:
            return "k" + std::to_string(k); // inline, short
        case 2:
            return Pad("i" + std::to_string(k), 12, 'x'); // inline, exactly 12
        case 3:
            return Pad("j" + std::to_string(k), 13, 'y'); // non-inline, exactly 13
        case 4:
            return "AAAAAAAA" + Pad(std::to_string(k), 8, 'A'); // 16B, same first 8 bytes
        case 5:
            return "abcd" + std::to_string(k) + "@example-domain.com"; // long, same 4-byte prefix
        default:
            return std::to_string(k) + ".first.last@mail.example"; // long, varied prefix
    }
}

int32_t KeyIndex(int32_t batch, int32_t row)
{
    return static_cast<int32_t>((static_cast<int64_t>(row) * 7919 + batch * 31) % kDistinct);
}

bool IsNullRow(int32_t batch, int32_t row)
{
    return (row + batch) % 37 == 0;
}

enum class Layout {
    Flat,
    Dictionary,
    Constant
};

Layout LayoutFor(int32_t batch)
{
    switch (batch % 3) {
        case 0:
            return Layout::Flat;
        case 1:
            return Layout::Dictionary;
        default:
            return Layout::Constant;
    }
}

// Values of one key column for one batch, as strings (kNullKey for null rows).
std::vector<std::string> ColumnValues(int32_t batch, int32_t variant, Layout layout)
{
    std::vector<std::string> values(kRowsPerBatch);
    for (int32_t row = 0; row < kRowsPerBatch; ++row) {
        if (layout == Layout::Constant) {
            values[row] = KeyFor(batch * 13 + variant, variant);
        } else {
            values[row] = IsNullRow(batch, row) ? kNullKey : KeyFor(KeyIndex(batch, row), variant);
        }
    }
    return values;
}

BaseVector* BuildVarcharColumn(const std::vector<std::string>& values)
{
    auto* col = new Vector<LargeStringContainer<std::string_view>>(static_cast<int32_t>(values.size()));
    for (size_t row = 0; row < values.size(); ++row) {
        if (values[row] == kNullKey) {
            col->SetNull(static_cast<int32_t>(row));
        } else {
            std::string_view sv(values[row]);
            col->SetValue(static_cast<int32_t>(row), sv);
        }
    }
    return col;
}

BaseVector* BuildStringViewColumn(const std::vector<std::string>& values, Layout layout)
{
    const auto size = static_cast<int32_t>(values.size());
    if (layout == Layout::Constant) {
        return new ConstVector<StringView>(StringView(values[0]), OMNI_STRING_VIEW, size);
    }
    if (layout == Layout::Flat) {
        auto* col = new Vector<StringView>(size);
        for (int32_t row = 0; row < size; ++row) {
            if (values[row] == kNullKey) {
                col->SetNull(row);
            } else {
                col->SetValue(row, StringView(values[row]));
            }
        }
        return col;
    }
    // Dictionary: distinct values in a flat dictionary vector, ids per row; null rows point at a
    // null dictionary entry.
    std::map<std::string, int32_t> positions;
    std::vector<std::string> distinct;
    std::vector<int32_t> ids(size);
    for (int32_t row = 0; row < size; ++row) {
        auto it = positions.find(values[row]);
        if (it == positions.end()) {
            it = positions.emplace(values[row], static_cast<int32_t>(distinct.size())).first;
            distinct.push_back(values[row]);
        }
        ids[row] = it->second;
    }
    auto* dictionary = new Vector<StringView>(static_cast<int32_t>(distinct.size()));
    for (size_t i = 0; i < distinct.size(); ++i) {
        if (distinct[i] == kNullKey) {
            dictionary->SetNull(static_cast<int32_t>(i));
        } else {
            dictionary->SetValue(static_cast<int32_t>(i), StringView(distinct[i]));
        }
    }
    auto* result = VectorHelper::CreateDictionaryVector(ids.data(), size, dictionary, OMNI_STRING_VIEW);
    delete dictionary; // the dictionary container shares its buffers
    return result;
}

std::string ReadKey(BaseVector* vector, int32_t row)
{
    if (vector->IsNull(row)) {
        return kNullKey;
    }
    const auto encoding = vector->GetEncoding();
    if (vector->GetTypeId() == OMNI_STRING_VIEW) {
        StringView value;
        if (encoding == OMNI_DICTIONARY) {
            value = static_cast<Vector<DictionaryContainer<StringView>>*>(vector)->GetValue(row);
        } else if (encoding == OMNI_ENCODING_CONST) {
            value = static_cast<ConstVector<StringView>*>(vector)->GetConstValue();
        } else {
            value = static_cast<Vector<StringView>*>(vector)->GetValue(row);
        }
        return std::string(value.data(), value.size());
    }
    if (encoding == OMNI_DICTIONARY) {
        return std::string(static_cast<Vector<DictionaryContainer<std::string_view>>*>(vector)->GetValue(row));
    }
    return std::string(static_cast<Vector<LargeStringContainer<std::string_view>>*>(vector)->GetValue(row));
}

using GroupCounts = std::map<std::vector<std::string>, int64_t>;

// Runs count(c) GROUP BY the key columns over all batches; key columns are VARCHAR or StringView.
GroupCounts RunGroupBy(int32_t keyCount, bool stringView)
{
    std::vector<uint32_t> groupCols;
    std::vector<DataTypePtr> groupTypes;
    for (int32_t k = 0; k < keyCount; ++k) {
        groupCols.push_back(static_cast<uint32_t>(k));
        groupTypes.push_back(stringView ? StringViewType() : VarcharType(64));
    }
    auto factory = CreateHashAggregationOperatorFactory(
        groupCols, groupTypes, std::vector<uint32_t>({OMNI_AGGREGATION_TYPE_COUNT_COLUMN}),
        std::vector<uint32_t>({static_cast<uint32_t>(keyCount)}), std::vector<DataTypePtr>({IntType()}),
        std::vector<DataTypePtr>({LongType()}), std::vector<uint32_t>(), true, false, false);
    auto* op = factory->CreateOperator(nullptr);
    op->Init();

    for (int32_t batch = 0; batch < kBatches; ++batch) {
        // The VARCHAR reference always reads flat values; StringView rotates through the layouts.
        const Layout layout = stringView ? LayoutFor(batch) : Layout::Flat;
        auto* vecBatch = new VectorBatch(kRowsPerBatch);
        for (int32_t k = 0; k < keyCount; ++k) {
            // Same values for both runs (a constant batch is one repeated value in the reference).
            auto values = ColumnValues(batch, k, LayoutFor(batch));
            vecBatch->Append(stringView ? BuildStringViewColumn(values, layout) : BuildVarcharColumn(values));
        }
        auto* countInput = new Vector<int32_t>(kRowsPerBatch);
        for (int32_t row = 0; row < kRowsPerBatch; ++row) {
            countInput->SetValue(row, row);
        }
        vecBatch->Append(countInput);
        op->AddInput(vecBatch);
    }

    GroupCounts result;
    while (op->GetStatus() != OMNI_STATUS_FINISHED) {
        VectorBatch* output = nullptr;
        op->GetOutput(&output);
        if (output == nullptr) {
            continue;
        }
        for (int32_t row = 0; row < output->GetRowCount(); ++row) {
            std::vector<std::string> key;
            for (int32_t k = 0; k < keyCount; ++k) {
                key.push_back(ReadKey(output->Get(k), row));
            }
            const int64_t count = static_cast<Vector<int64_t>*>(output->Get(keyCount))->GetValue(row);
            EXPECT_TRUE(result.emplace(key, count).second) << "duplicate group in output";
        }
        VectorHelper::FreeVecBatch(output);
    }
    op::Operator::DeleteOperator(op);
    return result;
}

// The expected groups computed directly from the generated values (count of non-null input = rows).
GroupCounts ExpectedGroups(int32_t keyCount)
{
    GroupCounts expected;
    for (int32_t batch = 0; batch < kBatches; ++batch) {
        std::vector<std::vector<std::string>> columns;
        for (int32_t k = 0; k < keyCount; ++k) {
            columns.push_back(ColumnValues(batch, k, LayoutFor(batch)));
        }
        for (int32_t row = 0; row < kRowsPerBatch; ++row) {
            std::vector<std::string> key;
            for (int32_t k = 0; k < keyCount; ++k) {
                key.push_back(columns[k][row]);
            }
            expected[key] += 1;
        }
    }
    return expected;
}
} // namespace

TEST(HashAggStringViewKeyCompare, single_key_groups_like_varchar)
{
    const auto expected = ExpectedGroups(1);
    const auto varchar = RunGroupBy(1, false);
    const auto stringView = RunGroupBy(1, true);
    EXPECT_EQ(varchar, expected);
    EXPECT_EQ(stringView, expected);
    EXPECT_GT(expected.size(), static_cast<size_t>(kDistinct / 2));
}

TEST(HashAggStringViewKeyCompare, multi_key_merged_slot_groups_like_varchar)
{
    const auto expected = ExpectedGroups(3);
    const auto varchar = RunGroupBy(3, false);
    const auto stringView = RunGroupBy(3, true);
    EXPECT_EQ(varchar, expected);
    EXPECT_EQ(stringView, expected);
}

TEST(HashAggStringViewKeyCompare, prefix_shortcut_matches_full_compare)
{
    // Row slot format: [lenSize=1][len][bytes]. Equal keys, equal-length keys differing only after the
    // 4-byte prefix, keys differing inside the prefix, and inline vs non-inline lengths.
    auto slot = [](const std::string& s) {
        std::string row;
        row.push_back(static_cast<char>(1));
        row.push_back(static_cast<char>(s.size()));
        row += s;
        return row;
    };
    const std::vector<std::string> keys = {"",
                                           "a",
                                           "abcd",
                                           "abcdefghijkl",
                                           "abcdefghijklm",
                                           "abcdefghijklX",
                                           "AAAAAAAABAAAAAAA",
                                           "AAAAAAAACAAAAAAA",
                                           "Xbcdefghijklm",
                                           "abcd@example-domain.com"};
    for (const auto& rowKey : keys) {
        const std::string row = slot(rowKey);
        for (const auto& input : keys) {
            StringView sv(input);
            const bool expected = rowKey == input;
            EXPECT_EQ(
                TaperColumnSerializeHandler::CompareStringViewFromRow(reinterpret_cast<const uint8_t*>(row.data()), sv),
                expected)
                << "row=" << rowKey << " input=" << input;
        }
    }
}
} // namespace omniruntime
