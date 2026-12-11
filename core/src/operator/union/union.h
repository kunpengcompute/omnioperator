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

#ifndef __UNION_H__
#define __UNION_H__

#include <vector>
#include <memory>
#include "plannode/planNode.h"
#include "operator/operator.h"
#include "operator/operator_factory.h"
#include "type/data_type_serializer.h"

namespace omniruntime {
namespace op {
class UnionOperatorFactory : public OperatorFactory {
public:
    UnionOperatorFactory(const type::DataTypes &sourceTypes, int32_t sourceTypesCount, bool isDistinct);

    ~UnionOperatorFactory() override;

    static UnionOperatorFactory *CreateUnionOperatorFactory(const type::DataTypes &sourceTypesField,
                                                            int32_t sourceTypesCountField, bool distinct);

    static UnionOperatorFactory *CreateUnionOperatorFactory(std::shared_ptr<const UnionNode> planNode);

    Operator *CreateOperator() override;

private:
    type::DataTypes sourceTypes;
    int32_t sourceTypesCount;
    bool isDistinct;
};

class UnionOperator : public Operator {
public:
    UnionOperator(const type::DataTypes &sourceTypes, int32_t sourceTypesCount, bool isDistinct);

    ~UnionOperator() override;

    int32_t AddInput(omniruntime::vec::VectorBatch *vecBatch) override;

    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override;

    OmniStatus Close() override;

    BlockingReason IsBlocked(ContinueFuture *future) override;

    void noMoreInput() override
    {
        inputOperatorCnt_--;
        if (inputOperatorCnt_ <= 0) {
            noMoreInput_ = true;
        }
    }

private:
    type::DataTypes sourceTypes;
    int32_t sourceTypesCount;
    bool isDistinct;
    std::vector<vec::VectorBatch *> inputVecBatches;
    int32_t vecBatchCount = 0;
    int32_t vecBatchIndex = 0;
};

class UnionBuildOperator : public Operator {
public:
    explicit UnionBuildOperator(std::shared_ptr<Operator> unionOperator) : unionOperator(unionOperator) {}

    ~UnionBuildOperator() override = default;

    int32_t AddInput(omniruntime::vec::VectorBatch *vecBatch) override { return unionOperator->AddInput(vecBatch); }

    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override
    {
        if (noMoreInput_) {
            SetStatus(OMNI_STATUS_FINISHED);
        }
        return 0;
    }

    void noMoreInput() override
    {
        noMoreInput_ = true;
        unionOperator->noMoreInput();
    }

private:
    std::shared_ptr<Operator> unionOperator;
};
} // namespace op
} // namespace omniruntime

#endif // __UNION_H__
