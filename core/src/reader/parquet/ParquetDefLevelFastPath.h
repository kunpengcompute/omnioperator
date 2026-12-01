/**
 * Copyright (C) 2023-2023. Huawei Technologies Co., Ltd. All rights reserved.
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <cstdint>
#include <limits>

#include <arrow/util/bit_stream_utils.h>
#include <arrow/util/bit_util.h>
#include <arrow/util/ubsan.h>
#include <parquet/types.h>

namespace omniruntime::reader {

inline bool RleDefinitionLevelsAllPresent(const uint8_t* data, int num_bytes, int bit_width, int num_values, int16_t max_level) {
    if (data == nullptr || num_bytes <= 0 || num_values <= 0 || bit_width <= 0 || bit_width > 32) {
        return false;
    }
    ::arrow::bit_util::BitReader reader(data, num_bytes);
    const int byte_width = static_cast<int>(::arrow::bit_util::BytesForBits(bit_width));
    int remaining = num_values;
    while (remaining > 0) {
        uint32_t indicator = 0;
        if (!reader.GetVlqInt(&indicator)) {
            return false;
        }
        if (indicator & 1u) {
            return false;
        }
        const uint32_t count = indicator >> 1;
        if (count == 0 || count > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
            return false;
        }
        uint32_t value = 0;
        if (!reader.GetAligned<uint32_t>(byte_width, &value)) {
            return false;
        }
        if (value != static_cast<uint32_t>(max_level)) {
            return false;
        }
        if (count >= static_cast<uint32_t>(remaining)) {
            return true;
        }
        remaining -= static_cast<int>(count);
    }
    return true;
}

inline bool CanUseAllPresentFastPath(int16_t max_def_level, int16_t max_rep_level) {
    return max_rep_level == 0 && max_def_level == 1;
}

inline bool DataPageV1DefinitionLevelsAllPresent(const uint8_t* data, int data_size, int16_t max_def_level,
                                                 int num_values, ::parquet::Encoding::type encoding) {
    if (!CanUseAllPresentFastPath(max_def_level, /*max_rep_level=*/0) || encoding != ::parquet::Encoding::RLE) {
        return false;
    }
    if (data == nullptr || data_size < 4) {
        return false;
    }
    const int32_t num_bytes = ::arrow::util::SafeLoadAs<int32_t>(data);
    if (num_bytes <= 0 || num_bytes > data_size - 4) {
        return false;
    }
    const int bit_width = ::arrow::bit_util::Log2(static_cast<uint64_t>(max_def_level) + 1);
    return RleDefinitionLevelsAllPresent(data + 4, num_bytes, bit_width, num_values, max_def_level);
}

}  // namespace omniruntime::reader
