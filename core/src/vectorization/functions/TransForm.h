/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: visitor class for expressions
 */

#pragma once
#include "vectorization/VectorFunction.h"
#include "vectorization/ExprEval.h"
#include "vectorization/LambdaCapture.h"
#include "vector/array_vector.h"
#include "type/data_operations.h"
#include "util/debug.h"
#include <vector>
#include <string_view>

namespace omniruntime::vectorization {
    using namespace omniruntime::type;
    using namespace omniruntime::vec;
    using namespace omniruntime::op;

    class TransformVectorFunction : public VectorFunction {
    public:
        explicit TransformVectorFunction () {}

        void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
                   ExecutionContext *context) const override
        {
            BaseVector *arrBaseVec = args.top();
            args.pop();

            const expressions::LambdaExpr *lambdaExpr = context->GetCurrentLambda();
            if (lambdaExpr == nullptr) {
                throw OmniException("TRANSFORM_ERROR", "Lambda expression is null for transform function");
            }
            if (lambdaExpr->GetParamNum() != 1) {
                throw OmniException("TRANSFORM_ERROR", "Transform only support lambda with single parameter");
            }
            expressions::Expr *lambdaBody = lambdaExpr->GetBody();
            if (lambdaBody->GetType() == expressions::ExprType::PARAM_REF_E) {
                result = arrBaseVec;
                return;
            }

            if (arrBaseVec == nullptr) {
                OMNI_THROW("Transform Error:", "transform received null vector argument");
            }

            ArrayVector *srcArrVec = dynamic_cast<ArrayVector*>(arrBaseVec);
            if (!srcArrVec) {
                OMNI_THROW("TRANSFORM_ERROR", "Input vector is not a valid ArrayVector");
            }
            auto srcEleTypeId = srcArrVec->GetElementVector()->GetTypeId();

            auto outArrayType = std::dynamic_pointer_cast<ArrayType>(outputType);
            DataTypePtr outEleType = outArrayType != nullptr ? outArrayType->ElementType() : nullptr;
            auto emptyProjection = [&outEleType, srcEleTypeId](ArrayVector *dstArr) {
                if (outEleType != nullptr) {
                    VectorHelper::EmptyArrayProjection(dstArr, outEleType);
                } else {
                    VectorHelper::EmptyArrayProjection(dstArr, srcEleTypeId);
                }
            };

            int32_t arrRowSize = srcArrVec->GetSize();
            result = new ArrayVector(arrRowSize);
            auto *dstArrVec = dynamic_cast<ArrayVector *>(result);
            if (!dstArrVec) {
                OMNI_THROW("Transform Error:", "Result vector is not an ArrayVector");
            }

            for (int i = 0; i < dstArrVec->GetSize(); ++i) {
                if (srcArrVec->IsNull(i)) {
                    dstArrVec->SetNull(i);
                }
                dstArrVec->SetOffset(i+1,srcArrVec->GetOffset(i+1));
            }

            if (arrRowSize == 0 || srcArrVec->GetNullCount() == arrRowSize) {
                emptyProjection(dstArrVec);
                delete srcArrVec;
                return;
            }

            BaseVector *flatElementVec = srcArrVec->GetElementVector().get();
            flatElementVec->SetIsField(true);
            if (flatElementVec == nullptr || flatElementVec->GetSize() == 0) {
                emptyProjection(dstArrVec);
                delete srcArrVec;
                return;
            }

            context->SetResultRowSize(flatElementVec->GetSize());
            ExprEval lambdaEval(context, true);
            lambdaEval.paramNameToIdxMap = lambdaExpr->paramNameToIdxMap_;
            lambdaEval.lambdaParams_.push_back(flatElementVec);
            std::vector<std::unique_ptr<BaseVector>> capturedOwned;
            BuildLambdaCapturedVectors(context, srcArrVec, flatElementVec->GetSize(), capturedOwned,
                lambdaEval.capturedParams_, lambdaBody, lambdaEval.capturedRootPaths_,
                lambdaEval.capturedRootVectors_);

            const bool hadFilter = context->hasFilter;
            const auto *hadCaptureInputs = context->GetLambdaCaptureInputs();
            const auto *hadCapturePaths = context->GetLambdaCaptureInputPaths();
            const auto *hadCaptureVectors = context->GetLambdaCaptureInputPathVectors();
            context->SetLambdaCaptureInputs(&lambdaEval.capturedParams_, &lambdaEval.capturedRootPaths_,
                &lambdaEval.capturedRootVectors_);
            context->hasFilter = false;
            try {
                lambdaBody->Accept(lambdaEval);
            } catch (...) {
                context->hasFilter = hadFilter;
                context->SetLambdaCaptureInputs(hadCaptureInputs, hadCapturePaths, hadCaptureVectors);
                context->SetResultRowSize(dstArrVec->GetSize());
                throw;
            }
            context->hasFilter = hadFilter;
            context->SetLambdaCaptureInputs(hadCaptureInputs, hadCapturePaths, hadCaptureVectors);
            context->SetResultRowSize(dstArrVec->GetSize());
            BaseVector *flatResultVec = lambdaEval.GetResult();
            if (flatResultVec == nullptr) {
                delete srcArrVec;
                throw OmniException("TRANSFORM_ERROR", "Lambda execute return null result");
            }

            dstArrVec->SetElementVectorFromRaw(flatResultVec);
            delete srcArrVec;
        }
    };
}
