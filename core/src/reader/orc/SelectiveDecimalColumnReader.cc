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

#include "SelectiveDecimalColumnReader.hh"

#include <algorithm>

#include "OmniRLEv2.hh"
#include "reader/common/Filter.h"
#include "type/data_type.h"
#include "type/decimal128.h"
#include "util/bit_util.h"
#include "util/omni_exception.h"
#include "vector/vector.h"

namespace omniruntime::reader {

using omniruntime::type::Decimal128;
using omniruntime::vec::Vector;

namespace {

// Rows covered by one decoder entry on the projection path.
//
// Skipping a decimal value still walks its varint continuation bits, so a skip never saves the
// byte scan, only the value write. That rules out following the surviving rows: decoding one
// contiguous run at a time makes the number of decoder entries track how badly the batch is
// fragmented, which on TPC-DS Q23b meant ~122 entries per 4096-row batch at a 96% pass rate.
// Walking fixed chunks instead caps the entries at rowsToRead/kChunkRows no matter how the
// survivors fall, while keeping the batched varint / un-zigzag / un-scale kernels fed. A chunk
// with no survivors is still skipped whole, so low pass rates keep their savings.
constexpr uint64_t kChunkRows = 256;

} // namespace

SelectiveDecimalColumnReader::SelectiveDecimalColumnReader(codegen::ScanSpec *spec,
                                                           const ::orc::Type *orcType,
                                                           std::unique_ptr<::orc::ColumnReader> inner)
    : SelectiveColumnReader(spec, orcType, std::move(inner))
{
    // A missing inner reader is left unset so read() can reject an unsupported filter before
    // touching the decoder. Decimal128 and Hive 11 readers derive from the decimal64 reader.
    if (inner_ == nullptr) {
        return;
    }
    decInner_ = dynamic_cast<OmniDecimal64ColumnReader *>(inner_);
    if (decInner_ == nullptr) {
        throw omniruntime::exception::OmniException(
            "OPERATOR_RUNTIME_ERROR",
            "SelectiveDecimalColumnReader requires OmniDecimal64ColumnReader as inner");
    }
    isHive11_ = dynamic_cast<OmniDecimalHive11ColumnReader *>(inner_) != nullptr;
    dec128Inner_ = dynamic_cast<OmniDecimal128ColumnReader *>(inner_);
}

void SelectiveDecimalColumnReader::EnsureNullsScratch(uint64_t rowsToRead)
{
    const size_t words = static_cast<size_t>(BitUtil::Nwords(static_cast<int32_t>(rowsToRead))) + 1;
    if (nullsScratch_.size() < words) {
        nullsScratch_.resize(words);
    }
}

template <typename T>
void SelectiveDecimalColumnReader::CompactChunk(const T *values, uint64_t chunkStart, uint64_t chunkEnd,
                                                common::RowSet activeRows, size_t &activeIdx, int &destOff,
                                                const uint64_t *nulls)
{
    auto *out = static_cast<Vector<T> *>(decoded_.get());

    if (nulls == nullptr) {
        // Value index is the row offset, so touch only the surviving rows.
        while (activeIdx < activeRows.size() &&
               static_cast<uint64_t>(activeRows[activeIdx]) < chunkEnd) {
            const uint64_t row = static_cast<uint64_t>(activeRows[activeIdx++]);
            out->SetValue(destOff, values[row - chunkStart]);
            out->SetNotNull(destOff);
            ++destOff;
        }
        return;
    }

    // With nulls the value index is the count of non-null rows before 'row', so the whole chunk
    // has to be walked to keep it.
    uint64_t valueIdx = 0;
    for (uint64_t row = chunkStart; row < chunkEnd; ++row) {
        const bool isNull = BitUtil::IsBitSet(nulls, static_cast<int32_t>(row));
        if (activeIdx < activeRows.size() && static_cast<uint64_t>(activeRows[activeIdx]) == row) {
            if (isNull) {
                out->SetNull(destOff);
            } else {
                out->SetValue(destOff, values[valueIdx]);
                out->SetNotNull(destOff);
            }
            ++destOff;
            ++activeIdx;
        }
        if (!isNull) {
            ++valueIdx;
        }
    }
}

void SelectiveDecimalColumnReader::DecodeChunkIntoDense(uint64_t chunkStart, uint64_t chunkEnd,
                                                        uint64_t nonNulls, common::RowSet activeRows,
                                                        size_t &activeIdx, int &destOff,
                                                        const uint64_t *nulls, int omniTypeId)
{
    const auto typeId = static_cast<type::DataTypeId>(omniTypeId);

    if (typeId == type::OMNI_DECIMAL128) {
        if (dec128Inner_ == nullptr) {
            throw omniruntime::exception::OmniException(
                "OPERATOR_RUNTIME_ERROR",
                "SelectiveDecimalColumnReader DECIMAL128 requires OmniDecimal128ColumnReader");
        }
        if (chunkScratch128_.size() < nonNulls) {
            chunkScratch128_.resize(nonNulls);
        }
        // nonNulls == 0 means every surviving row in the chunk is null; nothing to decode, and
        // CompactChunk never reads the buffer.
        if (nonNulls > 0) {
            dec128Inner_->decodeNonNullDecimal128(chunkScratch128_.data(), nonNulls);
        }
        CompactChunk<Decimal128>(chunkScratch128_.data(), chunkStart, chunkEnd, activeRows, activeIdx,
                                 destOff, nulls);
        return;
    }

    if (typeId != type::OMNI_DECIMAL64) {
        throw omniruntime::exception::OmniException(
            "EXPRESSION_NOT_SUPPORT",
            "SelectiveDecimalColumnReader unsupported omniTypeId: " + std::to_string(omniTypeId));
    }

    if (chunkScratch64_.size() < nonNulls) {
        chunkScratch64_.resize(nonNulls);
    }
    if (nonNulls > 0) {
        decInner_->decodeNonNullDecimal64(chunkScratch64_.data(), nonNulls);
    }
    CompactChunk<int64_t>(chunkScratch64_.data(), chunkStart, chunkEnd, activeRows, activeIdx, destOff,
                          nulls);
}

void SelectiveDecimalColumnReader::ReadFullBatch(uint64_t rowsToRead, common::RowSet activeRows, int omniTypeId)
{
    NoteBulkPath();
    decoded_ = makeNewVector(rowsToRead, orcType_, static_cast<type::DataTypeId>(omniTypeId));
    inner_->next(decoded_.get(), rowsToRead, nullptr, omniTypeId);
    decodedBase_ = 0;
    if (activeRows.size() == rowsToRead) {
        mat_ = Materialization::kDense;
        visitedRows_ = activeRows;
    } else {
        mat_ = Materialization::kBatchIndexed;
    }
}

void SelectiveDecimalColumnReader::ReadProjectionDense(uint64_t rowsToRead, common::RowSet activeRows,
                                                       int omniTypeId)
{
    if (activeRows.empty()) {
        skipBatch(rowsToRead, omniTypeId);
        mat_ = Materialization::kDense;
        visitedRows_ = activeRows;
        return;
    }

    if (activeRows.size() == rowsToRead) {
        ReadFullBatch(rowsToRead, activeRows, omniTypeId);
        return;
    }

    EnsureNullsScratch(rowsToRead);
    const bool hasNulls = decInner_->readNullsForBatch(rowsToRead, nullsScratch_.data());
    const uint64_t *nulls = hasNulls ? nullsScratch_.data() : nullptr;

    decoded_ = makeNewVector(activeRows.size(), orcType_, static_cast<type::DataTypeId>(omniTypeId));

    size_t activeIdx = 0;
    int destOff = 0;
    uint64_t decodedChunks = 0;
    for (uint64_t chunkStart = 0; chunkStart < rowsToRead; chunkStart += kChunkRows) {
        const uint64_t chunkEnd = std::min(chunkStart + kChunkRows, rowsToRead);
        const uint64_t nonNulls =
            hasNulls ? OmniRleDecoderV2::CountNonNull(nulls, chunkStart, chunkEnd) : (chunkEnd - chunkStart);

        if (activeIdx >= activeRows.size() || static_cast<uint64_t>(activeRows[activeIdx]) >= chunkEnd) {
            if (nonNulls > 0) {
                decInner_->skipNonNullValues(nonNulls);
            }
            continue;
        }

        if (nonNulls > 0) {
            ++decodedChunks;
        }
        DecodeChunkIntoDense(chunkStart, chunkEnd, nonNulls, activeRows, activeIdx, destOff, nulls,
                             omniTypeId);
    }
    NoteSelectivePath(decodedChunks);

    if (destOff != static_cast<int>(activeRows.size())) {
        throw omniruntime::exception::OmniException(
            "OPERATOR_RUNTIME_ERROR",
            "SelectiveDecimalColumnReader: wrote " + std::to_string(destOff) + " values, expected " +
                std::to_string(activeRows.size()));
    }

    mat_ = Materialization::kDense;
    visitedRows_ = activeRows;
}

void SelectiveDecimalColumnReader::skipBatch(uint64_t rowsToRead, int omniTypeId)
{
    if (isHive11_) {
        SelectiveColumnReader::skipBatch(rowsToRead, omniTypeId);
        return;
    }
    if (rowsToRead == 0) {
        decoded_.reset();
        return;
    }
    EnsureNullsScratch(rowsToRead);
    const bool hasNulls = decInner_->readNullsForBatch(rowsToRead, nullsScratch_.data());
    const uint64_t n = hasNulls
        ? OmniRleDecoderV2::CountNonNull(nullsScratch_.data(), 0, rowsToRead)
        : rowsToRead;
    if (n > 0) {
        decInner_->skipNonNullValues(n);
    }
    decoded_.reset();
}

void SelectiveDecimalColumnReader::read(uint64_t rowsToRead, common::RowSet activeRows, int omniTypeId)
{
    const auto *filter = hasFilter() ? spec_->filter() : nullptr;
    bool acceptsNull = false;
    bool acceptsNonNull = false;
    if (filter != nullptr) {
        switch (filter->kind()) {
            case ::common::FilterKind::kAlwaysFalse:
                break;
            case ::common::FilterKind::kAlwaysTrue:
                acceptsNull = true;
                acceptsNonNull = true;
                break;
            case ::common::FilterKind::kIsNull:
                acceptsNull = true;
                break;
            case ::common::FilterKind::kIsNotNull:
                acceptsNonNull = true;
                break;
            default:
                throw omniruntime::exception::OmniException(
                    "EXPRESSION_NOT_SUPPORT",
                    "SelectiveDecimalColumnReader unsupported filter kind: " +
                        std::to_string(static_cast<int>(filter->kind())) +
                        ", omniTypeId: " + std::to_string(omniTypeId));
        }
    }

    if (filter == nullptr) {
        if (isHive11_) {
            ReadFullBatch(rowsToRead, activeRows, omniTypeId);
        } else {
            ReadProjectionDense(rowsToRead, activeRows, omniTypeId);
        }
        return;
    }

    ReadFullBatch(rowsToRead, activeRows, omniTypeId);
    mat_ = Materialization::kBatchIndexed;

    outputRows_.clear();
    outputRows_.reserve(activeRows.size());
    for (auto row : activeRows) {
        if (decoded_->IsNull(row)) {
            if (acceptsNull) {
                outputRows_.push_back(row);
            }
            continue;
        }
        if (acceptsNonNull) {
            outputRows_.push_back(row);
        }
    }
}

} // namespace omniruntime::reader
