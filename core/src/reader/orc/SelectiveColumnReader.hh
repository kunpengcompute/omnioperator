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

// Selective column reader: filter/orchestration layer; decode delegated to inner_.

#ifndef OMNI_READER_ORC_SELECTIVE_COLUMN_READER_HH
#define OMNI_READER_ORC_SELECTIVE_COLUMN_READER_HH

#include <memory>
#include <vector>

#include "orc/ColumnReader.hh"
#include "orc/Type.hh"
#include "codegen/ScanSpec.h"
#include "reader/common/DecodeStats.h"
#include "reader/common/RowSet.h"
#include "vector/vector.h"
#include "OmniColReader.hh"

namespace omniruntime::reader {

class SelectiveColumnReader {
public:
    enum class Materialization : uint8_t {
        // Full batch in decoded_: row r at index (r - decodedBase_).
        kBatchIndexed,
        // Only visited rows in decoded_: decoded_[i] belongs to visitedRows_[i].
        kDense,
    };

    SelectiveColumnReader(codegen::ScanSpec *spec,
                          const ::orc::Type *orcType,
                          std::unique_ptr<::orc::ColumnReader> inner)
        : spec_(spec),
          orcType_(orcType),
          owned_(std::move(inner)),
          inner_(static_cast<OmniColumnReader *>(owned_.get()))
    {}

    virtual ~SelectiveColumnReader() = default;

    // Filter cols shrink activeRows into outputRows_; projection cols materialize activeRows.
    // Must advance inner_ by exactly rowsToRead row positions.
    virtual void read(uint64_t rowsToRead, common::RowSet activeRows, int omniTypeId) = 0;

    // Caller takes ownership. At most once per column per batch (kDense may move decoded_).
    virtual vec::BaseVector *getValues(common::RowSet rows);

    // Advance streams when the batch yields nothing. Do not use ::orc::RleDecoderV2::skip().
    virtual void skipBatch(uint64_t rowsToRead, int omniTypeId)
    {
        auto scratch = makeNewVector(rowsToRead, orcType_,
                                     static_cast<type::DataTypeId>(omniTypeId));
        inner_->next(scratch.get(), rowsToRead, /*incomingNulls*/nullptr, omniTypeId);
        decoded_.reset();
    }

    void seekToRowGroup(std::unordered_map<uint64_t, ::orc::PositionProvider> &positions)
    {
        inner_->seekToRowGroup(positions);
    }

    const std::vector<common::vector_size_t> &outputRows() const { return outputRows_; }

    codegen::ScanSpec *scanSpec() const { return spec_; }

    // A filter the stripe statistics prove cannot reject a row (IsNotNull on a column with no
    // nulls is the common one) must not turn this into a filter column: it would move every
    // column of the scan off the bulk decode path to reject nothing.
    void MarkFilterProvenAlwaysTrue()
    {
        provenAlwaysTrue_ = spec_->filterPtr();
        if (pathStats_ != nullptr) {
            // The per-column summary is the signal used to judge the selective path, so it must
            // not keep reporting a filter this stripe no longer applies.
            pathStats_->filterKind = -1;
        }
    }

    bool hasFilter() const
    {
        if (spec_ == nullptr || !spec_->hasFilter()) {
            return false;
        }
        // Identity, not a sticky flag: a dynamic filter can replace spec_->filter() while this
        // stripe is being read, and nothing has been proven about that one.
        return spec_->filter() != provenAlwaysTrue_.get();
    }

    bool projectOut() const { return spec_ != nullptr && spec_->projectOut(); }
    type::column_index_t channel() const { return spec_->channel(); }

    // Owned by OrcRowReader so counts survive the per-stripe rebuild of the reader tree.
    void SetPathStats(ColumnPathStats *stats) { pathStats_ = stats; }

    void NoteBatch(uint64_t rowsIn, uint64_t rowsOut)
    {
        if (pathStats_ != nullptr) {
            ++pathStats_->batches;
            pathStats_->rowsIn += rowsIn;
            pathStats_->rowsOut += rowsOut;
        }
    }

    void NoteSkipBatch()
    {
        if (pathStats_ != nullptr) {
            ++pathStats_->skipBatches;
        }
    }

protected:
    // A visitor over a sparse row set earns its per-value dispatch by skipping whole encoded runs.
    // Once the survivors are this dense there is almost nothing left to skip, and decoding the
    // batch in bulk and gathering the survivors out of it is the cheaper way to project.
    static constexpr uint64_t kBulkProjectionDensityNum = 7;
    static constexpr uint64_t kBulkProjectionDensityDen = 10;

    static bool SurvivorsAreDenseEnoughForBulk(uint64_t survivors, uint64_t rowsToRead)
    {
        return survivors * kBulkProjectionDensityDen >= rowsToRead * kBulkProjectionDensityNum;
    }

    void NoteBulkPath()
    {
        if (pathStats_ != nullptr) {
            ++pathStats_->bulkBatches;
        }
    }

    void NoteSelectivePath(uint64_t chunks)
    {
        if (pathStats_ != nullptr) {
            ++pathStats_->selectiveBatches;
            pathStats_->selectiveChunks += chunks;
        }
    }

    ColumnPathStats *pathStats_ = nullptr;

    codegen::ScanSpec *spec_;
    // Kept as a shared_ptr so the filter hasFilter() compares against cannot be freed and have a
    // different filter allocated at the same address.
    ::common::FilterPtr provenAlwaysTrue_;
    const ::orc::Type *orcType_;
    std::unique_ptr<::orc::ColumnReader> owned_;
    OmniColumnReader *inner_;

    Materialization mat_ = Materialization::kBatchIndexed;
    std::unique_ptr<vec::BaseVector> decoded_;
    uint64_t decodedBase_ = 0;

    // kDense only: view into outputRows_ or the RowSet passed to read().
    common::RowSet visitedRows_;

    std::vector<common::vector_size_t> outputRows_;
    std::vector<int32_t> positions_;
};

} // namespace omniruntime::reader

#endif // OMNI_READER_ORC_SELECTIVE_COLUMN_READER_HH
