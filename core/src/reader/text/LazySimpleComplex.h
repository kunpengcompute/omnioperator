/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 */
#pragma once

#include <optional>

#include "reader/text/TextFormatOptions.h"
#include "reader/text/TextValueConverter.h"

namespace omniruntime::reader::text {

bool IsLazySimpleComplexType(type::DataTypeId type);
void ValidateLazySimpleSeparators(const type::RowType& schema, const LazySimpleOptions& options);

std::unique_ptr<vec::BaseVector> DecodeLazySimpleColumn(
    const std::vector<std::optional<std::string>>& raw,
    const type::DataTypePtr& type,
    const LazySimpleOptions& options,
    const TextValueConverter& converter,
    const std::vector<std::string>& timestampFormats, mem::OmniTaskMemoryPool* pool);

class LazySimpleColumnEncoder {
public:
    LazySimpleColumnEncoder(
        vec::BaseVector* vector, const type::DataTypePtr& type, int64_t begin, int64_t end,
        const TextValueConverter& converter);

    void Append(int64_t row, size_t level, const LazySimpleOptions& options, std::string& out) const;

private:
    vec::BaseVector* vector_;
    int64_t begin_;
    std::unique_ptr<vec::BaseVector> strings_;
    std::vector<LazySimpleColumnEncoder> children_;
    bool escapeLeaf_ = false;
};

} // namespace omniruntime::reader::text
