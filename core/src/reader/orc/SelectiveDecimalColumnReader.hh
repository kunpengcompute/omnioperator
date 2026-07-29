/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef OMNI_READER_ORC_SELECTIVE_DECIMAL_COLUMN_READER_HH
#define OMNI_READER_ORC_SELECTIVE_DECIMAL_COLUMN_READER_HH

#include <vector>

#include "type/decimal128.h"
#include "SelectiveColumnReader.hh"

namespace omniruntime::reader {

// Decimal value predicates are not pushed from Gluten. Projection materializes
// only survivor rows (PRESENT once, then skip/decode DATA+SCALE).
class SelectiveDecimalColumnReader final : public SelectiveColumnReader {
public:
    SelectiveDecimalColumnReader(codegen::ScanSpec *spec, const ::orc::Type *orcType,
                                 std::unique_ptr<::orc::ColumnReader> inner);

    void read(uint64_t rowsToRead, common::RowSet activeRows, int omniTypeId) override;
    void skipBatch(uint64_t rowsToRead, int omniTypeId) override;

private:
    void EnsureNullsScratch(uint64_t rowsToRead);
    void ReadProjectionDense(uint64_t rowsToRead, common::RowSet activeRows, int omniTypeId);
    void ReadFullBatch(uint64_t rowsToRead, common::RowSet activeRows, int omniTypeId);
    void DecodeChunkIntoDense(uint64_t chunkStart, uint64_t chunkEnd, uint64_t nonNulls,
                              common::RowSet activeRows, size_t &activeIdx, int &destOff,
                              const uint64_t *nulls, int omniTypeId);
    // Writes the chunk's surviving rows into decoded_[destOff...], advancing both cursors.
    // 'values' holds the chunk's non-null values in decode order.
    template <typename T>
    void CompactChunk(const T *values, uint64_t chunkStart, uint64_t chunkEnd, common::RowSet activeRows,
                      size_t &activeIdx, int &destOff, const uint64_t *nulls);

    OmniDecimal64ColumnReader *decInner_ = nullptr;
    OmniDecimal128ColumnReader *dec128Inner_ = nullptr;
    bool isHive11_ = false;
    std::vector<uint64_t> nullsScratch_;
    // One chunk's worth of decoded values, reused for the whole lifetime of the reader.
    std::vector<int64_t> chunkScratch64_;
    std::vector<omniruntime::type::Decimal128> chunkScratch128_;
};

} // namespace omniruntime::reader

#endif // OMNI_READER_ORC_SELECTIVE_DECIMAL_COLUMN_READER_HH
