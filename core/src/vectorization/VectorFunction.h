/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: visitor class for expressions
 */

#pragma once

#include <memory>
#include <stack>
#include <algorithm>
#include "vector/vector.h"
#include "operator/execution_context.h"
#include "vector/vector_helper.h"
#include "codegen/func_signature.h"
#include "type/data_type.h"
#include "util/config/QueryConfig.h"

using namespace omniruntime;

namespace omniruntime::vectorization {
using FunctionSignaturePtr = std::shared_ptr<codegen::FunctionSignature>;

struct Hash {
    std::size_t operator ()(const FunctionSignaturePtr &signature) const
    {
        return signature->HashCode();
    }
};

struct Equals {
    bool operator ()(FunctionSignaturePtr s1, const FunctionSignaturePtr s2) const
    {
        return *s1 == *s2;
    }
};

class VectorFunction;
class ReadOnlyVectorFunction;

class SimpleFunctionAdapterFactory {
public:
    virtual std::unique_ptr<VectorFunction> createVectorFunction(const std::vector<type::DataTypeId> &inputTypes,
        const config::QueryConfig &config, const std::vector<vec::BaseVector *> &constantInputs) const = 0;

    virtual ~SimpleFunctionAdapterFactory() = default;
};

using AdapterFunction = SimpleFunctionAdapterFactory;
using FunctionFactory = std::function<std::unique_ptr<AdapterFunction>()>;

using FunctionMap = std::unordered_map<FunctionSignaturePtr, std::shared_ptr<VectorFunction>, Hash, Equals>;

using VectorFunctionFactory = std::function<std::shared_ptr<VectorFunction>(const std::string &name,
    const std::vector<type::DataTypeId> &inputArgs, const config::QueryConfig &config)>;

using FunctionFactoryMap = std::unordered_map<FunctionSignaturePtr, VectorFunctionFactory, Hash, Equals>;

using SimpleFunctionFactory = std::function<std::shared_ptr<VectorFunction>(
    const std::vector<type::DataTypeId> &inputArgs, const config::QueryConfig &config,
    const std::vector<vec::BaseVector *> &constantInputs)>;

using SimpleFunctionFactoryMap = std::unordered_map<FunctionSignaturePtr, FunctionFactory, Hash, Equals>;

using VectorPtr = vec::BaseVector*;

// Owns a BaseVector popped from the Apply args stack. Captureless deleter so the
// unique_ptr type is the same in every TU. unique_ptr skips the deleter for nullptr.
using VectorArgGuard = std::unique_ptr<vec::BaseVector, void (*)(vec::BaseVector *)>;

inline VectorArgGuard MakeVectorArgGuard(vec::BaseVector *p)
{
    return VectorArgGuard(p, [](vec::BaseVector *v) { delete v; });
}

class VectorFunction {
public:
    virtual ~VectorFunction() = default;

    /// Returns true if (1) supports evaluation on all constant inputs of size >
    /// 1; (2) returns flat or constant result when inputs are all flat, all
    /// constant or a mix of flat and constant; (3) guarantees that if all inputs
    /// are not null, the result is also not null.
    virtual bool SupportsFlatNoNullsFastPath() const
    {
        return false;
    }

    virtual void Apply(std::stack<vec::BaseVector *> &args, const type::DataTypePtr &outputType,
        vec::BaseVector *&result, op::ExecutionContext *context) const = 0;

    /// Legacy Apply entries pop their arguments from the stack. Returning true
    /// (the default) means the implementation releases those arguments itself;
    /// false means the caller (ExprEval) retains ownership and releases them
    /// after Apply returns.
    virtual bool ReleasesInputs() const
    {
        return true;
    }

    // Only audited read-only implementations expose the borrowing interface.
    virtual const ReadOnlyVectorFunction *AsReadOnly() const { return nullptr; }

    /// Registers stateless VectorFunction. The same instance will be used for all
    /// expressions.
    /// Returns true iff an new function is inserted
    static bool RegisterVectorFunction(const std::string &name, const std::vector<type::DataTypeId> &paramsType,
        type::DataTypeId returnType, const std::shared_ptr<VectorFunction> &func);

    static bool RegisterVectorFunctionFactory(const std::string &name, const std::vector<type::DataTypeId> &paramsType,
        type::DataTypeId returnType, const VectorFunctionFactory &factory);

    static bool RegisterVectorFunctionFactory(
        std::vector<std::shared_ptr<codegen::FunctionSignature>> functionSignatures,
        const VectorFunctionFactory &factory);

    static std::shared_ptr<VectorFunction> Find(const FunctionSignaturePtr &signature,
        const config::QueryConfig &config = config::QueryConfig())
    {
        auto it = functionMap_.find(signature);
        if (it != functionMap_.end()) {
            return it->second;
        }
        auto factory = functionFactoryMap_.find(signature);
        if (factory != functionFactoryMap_.end()) {
            return factory->second(signature->GetName(), signature->GetParams(), config);
        }
        auto simpleFactory = simpleFunctionFactoryMap_.find(signature);
        if (simpleFactory != simpleFunctionFactoryMap_.end()) {
            return simpleFactory->second()->createVectorFunction(signature->GetParams(), config, {});
        }
        return nullptr;
    }

    static std::shared_ptr<VectorFunction> Find(const FunctionSignaturePtr &signature,
        const std::vector<vec::BaseVector *> &constantInputs, const config::QueryConfig &config = config::QueryConfig())
    {
        auto simpleFactory = simpleFunctionFactoryMap_.find(signature);
        if (simpleFactory != simpleFunctionFactoryMap_.end()) {
            return simpleFactory->second()->createVectorFunction(signature->GetParams(), config, constantInputs);
        }
        return nullptr;
    }

    static inline FunctionMap functionMap_;
    static inline FunctionFactoryMap functionFactoryMap_;
    static inline SimpleFunctionFactoryMap simpleFunctionFactoryMap_;
};

// Read-only implementations expose one algorithm. The legacy Apply entry point
// still releases consumed arguments; ExprEval owns temporaries on the borrowed path.
class ReadOnlyVectorFunction : public VectorFunction {
public:
    explicit ReadOnlyVectorFunction(size_t inputCount = 1, bool preserveFieldInputs = false)
        : inputCount_(inputCount), preserveFieldInputs_(preserveFieldInputs) {}
    const ReadOnlyVectorFunction *AsReadOnly() const final { return this; }

    void Apply(std::stack<vec::BaseVector *> &args, const type::DataTypePtr &outputType,
        vec::BaseVector *&result, op::ExecutionContext *context) const final
    {
        const auto depth = args.size();
        const auto count = InputCount(depth, outputType, context);
        // Unary/binary legacy and lambda calls must not copy an entire deque or
        // allocate an argument snapshot. Larger variadic calls own one pointer array.
        vec::BaseVector *local[4];
        std::unique_ptr<vec::BaseVector *[]> extra(count > 4 ? new vec::BaseVector *[count] : nullptr);
        auto **inputs = count > 4 ? extra.get() : local;
        for (size_t i = 0; i < count; ++i) {
            inputs[i] = args.top();
            args.pop();
        }
        for (size_t i = count; i > 0; --i) args.push(inputs[i - 1]);
        struct ConsumedInputs {
            vec::BaseVector **inputs;
            size_t count;
            size_t depth;
            const std::stack<vec::BaseVector *> &remaining;
            bool preserveFields;
            ~ConsumedInputs()
            {
                // named_struct may restore an unrelated stack prefix.
                for (size_t i = 0; i < count && remaining.size() + i < depth; ++i) {
                    auto *input = inputs[i];
                    // A caller-owned field can itself be a slice.
                    if (input != nullptr && (!preserveFields || !input->GetIsField())) {
                        delete input;
                    }
                }
            }
        } consumed{inputs, count, depth, args, preserveFieldInputs_};
        ApplyBorrowed(args, outputType, result, context);
    }

    // Inputs are caller-owned and read-only. Return a separate vector object,
    // whose buffers remain valid after the argument objects have been released.
    virtual void ApplyBorrowed(std::stack<vec::BaseVector *> &args, const type::DataTypePtr &outputType,
        vec::BaseVector *&result, op::ExecutionContext *context) const = 0;

protected:
    virtual size_t InputCount(size_t available, const type::DataTypePtr &, op::ExecutionContext *) const
    {
        return std::min(inputCount_, available);
    }

private:
    size_t inputCount_;
    bool preserveFieldInputs_;
};
}
