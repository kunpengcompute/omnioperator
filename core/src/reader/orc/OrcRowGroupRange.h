/*
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements. See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.
 * The ASF licenses this file to you under the Apache License, Version 2.0.
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef OMNI_ORC_ROW_GROUP_RANGE_H
#define OMNI_ORC_ROW_GROUP_RANGE_H

#include "RegionCoalescer.h"

namespace omniruntime::reader {

struct RowGroupRun {
    int first;
    int next;
};

// Bound the end of a selected run as in Apache ORC's RecordReaderUtils.
// The following index position may be inside the last RLE run or compression block.
// A zero result means to prefetch whole streams when the compression block size is unavailable.
inline uint64_t rowGroupEndPadding(bool compressed, uint64_t blockSize)
{
    constexpr uint64_t maxLiteralBytes = 512 * sizeof(uint64_t);
    constexpr uint64_t compressionHeaderBytes = 3;
    if (!compressed) {
        return 2 + maxLiteralBytes;
    }
    if (blockSize == 0) {
        return 0;
    }
    return (2 + (maxLiteralBytes - 1) / blockSize) * (compressionHeaderBytes + blockSize);
}

template <typename GroupOffset>
void appendRowGroupRegions(std::vector<IoRegion> &regions, IoRegion stream, const std::vector<RowGroupRun> &runs,
                           int numGroups, uint64_t endPadding, GroupOffset groupOffset)
{
    uint64_t covered = 0;
    for (const auto &[first, next] : runs) {
        const auto start = first == 0 ? 0 : groupOffset(first);
        const auto end = next == numGroups ? stream.length
            : std::min(stream.length, groupOffset(next) + endPadding);
        const auto unread = std::max(start, covered);
        if (unread < end) {
            regions.push_back({stream.offset + unread, end - unread});
            covered = end;
        }
    }
}

}
#endif
