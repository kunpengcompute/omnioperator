/*
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * OmniOperator is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan
 * PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *         http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 * KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef OMNI_RUNTIME_GROUP_HASHER_H
#define OMNI_RUNTIME_GROUP_HASHER_H
#include <operator/hash_util.h>
#include <type/string_ref.h>
#include <functional>
#include "crc_hasher.h"

namespace omniruntime {
namespace op {
template <class T> struct GroupbyHashCalculator {
    size_t operator()(const T &data) const { return std::hash<T>()(data); }
};

template <> struct GroupbyHashCalculator<omniruntime::type::StringRef> {
    size_t operator()(const omniruntime::type::StringRef &str) const
    {
        return omniruntime::op::HashUtil::HashValue((int8_t *)str.data, str.size);
    }
};

template <> struct GroupbyHashCalculator<int32_t> {
    size_t operator()(const int32_t data) const { return omniruntime::simdutil::CRC32HasherForInt(data); }
};

template <> struct GroupbyHashCalculator<int64_t> {
    size_t operator()(const int64_t data) const { return omniruntime::simdutil::CRC32HasherForInt(data); }
};

template <> struct GroupbyHashCalculator<int16_t> {
    size_t operator()(const int16_t data) const { return omniruntime::simdutil::CRC32HasherForInt(data); }
};
} // namespace op
} // namespace omniruntime

#endif // OMNI_RUNTIME_GROUP_BY_HASHER_H
