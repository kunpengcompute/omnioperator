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

#ifndef OMNI_PARQUET_TEST_HELPERS_H
#define OMNI_PARQUET_TEST_HELPERS_H

#include <cstdint>
#include <vector>

namespace omniruntime {
namespace parquet_test {

inline std::vector<uint8_t> EncodeUleb32(uint32_t value) {
    std::vector<uint8_t> out;
    while (value >= 0x80u) {
        out.push_back(static_cast<uint8_t>((value & 0x7fu) | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<uint8_t>(value));
    return out;
}

inline std::vector<uint8_t> EncodeRepeatedRun(uint32_t count, uint32_t value, int byte_width) {
    auto out = EncodeUleb32(count << 1);
    for (int i = 0; i < byte_width; ++i) {
        out.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xffu));
    }
    return out;
}

}  // namespace parquet_test
}  // namespace omniruntime

#endif
