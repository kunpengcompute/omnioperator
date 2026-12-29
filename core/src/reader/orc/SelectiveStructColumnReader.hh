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

// Selective struct orchestration: filter cols shrink rows → project cols decode → compact by channel.

#ifndef OMNI_READER_ORC_SELECTIVE_STRUCT_COLUMN_READER_HH
#define OMNI_READER_ORC_SELECTIVE_STRUCT_COLUMN_READER_HH

#include <functional>
#include <memory>
#include <vector>

// StripeStream.hh needs ColumnReader etc. forward decls; include after SelectiveColumnReader.hh.
#include "SelectiveColumnReader.hh"
#include "orc/StripeStream.hh"
#include "orc/Type.hh"
#include "codegen/ScanSpec.h"
#include "reader/common/JulianGregorianRebase.h"

namespace omniruntime::reader {

class SelectiveStructColumnReader {
public:
    // 'pathStats' may be null; it outlives the reader so per-stripe rebuilds keep accumulating.
    SelectiveStructColumnReader(const ::orc::Type &rootType,
                                ::orc::StripeStreams &stripe,
                                codegen::ScanSpec *rootSpec,
                                common::JulianGregorianRebase *julian,
                                int64_t rawOffsetMicros,
                                ScanPathStats *pathStats = nullptr);

    uint64_t read(uint64_t rowsToRead, std::vector<vec::BaseVector *> &outBatch, int *omniTypeId);

    // Tells the columns whose filter 'isProvenAlwaysTrue' accepts to stop acting as filter
    // columns for this stripe. Returns how many were demoted.
    size_t DemoteFiltersProvenAlwaysTrue(
        const std::function<bool(const codegen::ScanSpec *)> &isProvenAlwaysTrue);

    void seekToRowGroup(std::unordered_map<uint64_t, ::orc::PositionProvider> &positions);

private:
    std::vector<std::unique_ptr<SelectiveColumnReader>> children_;
    int numOutputChannels_ = 0;
    // [0, n) identity row set, grown to the largest batch seen and sliced per batch.
    std::vector<common::vector_size_t> active_;
    std::vector<common::vector_size_t> survivors_;
    // Per-batch child classification, kept as members so the batch loop allocates nothing.
    std::vector<int> filteredChildren_;
    std::vector<int> projectedChildren_;
};

} // namespace omniruntime::reader

#endif // OMNI_READER_ORC_SELECTIVE_STRUCT_COLUMN_READER_HH
