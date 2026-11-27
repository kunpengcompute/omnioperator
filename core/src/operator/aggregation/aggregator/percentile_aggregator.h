/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#pragma once

#include "only_aggregator_factory.h"
#include "percentile_options.h"

namespace omniruntime::op {
class PercentileAggregatorFactory final : public AggregatorFactory {
public:
    explicit PercentileAggregatorFactory(PercentileOptions options) : options_(std::move(options)) {}
    std::unique_ptr<Aggregator> CreateAggregator(const type::DataTypes &inputTypes,
        const type::DataTypes &outputTypes, std::vector<int32_t> &channels, bool inputRaw, bool outputPartial,
        bool isOverflowAsNull) override;

private:
    PercentileOptions options_;
};
} // namespace omniruntime::op
