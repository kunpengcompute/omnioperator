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

/*
 * @Description: Hash Aggregation WithExpr Header
 */

#ifndef GROUP_AGGREGATION_EXPR_H
#define GROUP_AGGREGATION_EXPR_H

#include "operator/operator_factory.h"
#include "operator/projection/projection.h"
#include "operator/aggregation/group_aggregation.h"
#include "type/data_types.h"
#include "one_row_adaptor.h"

namespace omniruntime {
namespace op {
class HashAggregationWithExprOperatorFactory : public OperatorFactory {
public:
    HashAggregationWithExprOperatorFactory(std::vector<omniruntime::expressions::Expr *> &groupByKeys,
                                           uint32_t groupByNum,
                                           std::vector<std::vector<omniruntime::expressions::Expr *>> &aggsKeys,
                                           std::vector<omniruntime::expressions::Expr *> &aggFilters,
                                           DataTypes &sourceDataTypes, std::vector<DataTypes> &aggOutputTypes,
                                           std::vector<uint32_t> &aggFuncTypes, std::vector<uint32_t> &maskColumns,
                                           std::vector<bool> &inputRaws, std::vector<bool> &outputPartial,
                                           const OperatorConfig &operatorConfig);

    ~HashAggregationWithExprOperatorFactory() override;

    static HashAggregationWithExprOperatorFactory *
    CreateAggregationWithExprOperatorFactory(const std::shared_ptr<const AggregationNode> &planNode,
                                             const config::QueryConfig &queryConfig);

    Operator *CreateOperator() override;

private:
    // originalSourceTypes is used to store raw input type which is not handled by projection function
    std::unique_ptr<DataTypes> originSourceTypes;
    // sourceTypes is used to store input type which has been handled by projection function
    std::unique_ptr<DataTypes> sourceTypes;
    std::unique_ptr<DataTypes> groupByTypes;
    std::vector<std::unique_ptr<DataTypes>> aggTypes;
    std::vector<std::unique_ptr<Projection>> projections;
    int32_t aggFilterNum;
    std::vector<SimpleFilter *> aggSimpleFilters;
    HashAggregationOperatorFactory *hashAggOperatorFactory;
};

class HashAggregationWithExprOperator : public Operator {
public:
    HashAggregationWithExprOperator(const DataTypes &originSourceTypes, const type::DataTypes &sourceTypes,
                                    std::vector<std::unique_ptr<Projection>> &projections,
                                    std::vector<SimpleFilter *> &aggSimpleFilters,
                                    HashAggregationOperator *hashAggOperator);

    ~HashAggregationWithExprOperator() override;

    int32_t AddInput(omniruntime::vec::VectorBatch *inputVecBatch) override;

    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override;

    OmniStatus Close() override;

    void ProcessRow(uintptr_t rowValues[], int32_t lens[]);

    OmniStatus Init(const std::vector<type::DataTypeId> &dataTypeIds);

    uint64_t GetSpilledBytes() override;

    uint64_t GetUsedMemBytes() override;

    uint64_t GetTotalMemBytes() override;

    std::vector<uint64_t> GetSpecialMetricsInfo() override;

    uint64_t GetHashMapUniqueKeys() override;

    VectorBatch *AlignSchema(VectorBatch *inputVecBatch) override;

private:
    OneRowAdaptor oneRowAdaptor;
    DataTypes originTypes;
    DataTypes sourceTypes;
    std::vector<std::unique_ptr<Projection>> &projections;
    std::vector<SimpleFilter *> aggSimpleFilters;
    HashAggregationOperator *hashAggOperator;
    bool hasAggFilter = false;
};
} // namespace op
} // namespace omniruntime
#endif // GROUP_AGGREGATION_EXPR_H
