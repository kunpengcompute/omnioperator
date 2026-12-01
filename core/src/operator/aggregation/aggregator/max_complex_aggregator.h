/* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved. */
#pragma once
#include "complex_extrema_aggregator.h"

namespace omniruntime::op {
class MaxComplexAggregator : public ComplexExtremaAggregator {
public:
    static std::unique_ptr<Aggregator> Create(const DataTypes &inputTypes, const DataTypes &outputTypes,
        std::vector<int32_t> &channels, bool rawIn, bool partialOut, bool isOverflowAsNull,
        type::DataTypeId colTypeId);
private:
    MaxComplexAggregator(const DataTypes &inputTypes, const DataTypes &outputTypes,
        const std::vector<int32_t> &channels, bool inputRaw, bool outputPartial, bool isOverflowAsNull,
        type::DataTypeId colTypeId, type::DataTypePtr colDataType)
        : ComplexExtremaAggregator(OMNI_AGGREGATION_TYPE_MAX, inputTypes, outputTypes, channels,
            inputRaw, outputPartial, isOverflowAsNull, colTypeId, std::move(colDataType)) {}
};
} // namespace omniruntime::op
