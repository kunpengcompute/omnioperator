#include "udf/MaeUdfRegistry.h"
#include "udf/MaeUdfFunctions.h"

#include <algorithm>
#include <memory>
#include <type_traits>

namespace mae::udf {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;

namespace {
// ExprEval pushes arguments left-to-right. Readers in this adapter never own
// vectors; release each non-field temporary once, including on exceptions.
class Arguments {
public:
    Arguments(std::stack<BaseVector *> &stack, size_t count)
    {
        if (stack.size() < count) {
            throw std::invalid_argument("MAE UDF: insufficient arguments");
        }
        values_.resize(count);
        for (size_t i = count; i > 0; --i) {
            values_[i - 1] = stack.top();
            stack.pop();
        }
    }

    ~Arguments()
    {
        for (size_t i = 0; i < values_.size(); ++i) {
            auto *value = values_[i];
            if (value != nullptr && std::find(values_.begin(), values_.begin() + i, value) == values_.begin() + i &&
                !value->GetIsField()) {
                delete value;
            }
        }
    }

    bool Null(size_t index, int32_t row) const
    {
        auto *v = values_.at(index);
        return v->IsNull(v->GetEncoding() == OMNI_ENCODING_CONST ? 0 : row);
    }

    Int IntValue(size_t index, int32_t row) const
    {
        if (Null(index, row)) {
            return std::nullopt;
        }
        return VectorHelper::GetValueFromVector<int32_t>(values_.at(index), row);
    }

    Long LongValue(size_t index, int32_t row) const
    {
        if (Null(index, row)) {
            return std::nullopt;
        }
        auto *v = values_.at(index);
        return v->GetTypeId() == OMNI_INT ? static_cast<int64_t>(VectorHelper::GetValueFromVector<int32_t>(v, row)) :
            VectorHelper::GetValueFromVector<int64_t>(v, row);
    }

    Binary BinaryValue(size_t index, int32_t row) const
    {
        if (Null(index, row)) {
            return std::nullopt;
        }
        return VectorHelper::GetStringValueFromVector(values_.at(index), row);
    }

private:
    std::vector<BaseVector *> values_;
};

template <typename T>
void Write(BaseVector *output, int32_t row, const std::optional<T> &value)
{
    if (!value) {
        output->SetNull(row);
        return;
    }
    output->SetNotNull(row);
    if constexpr (std::is_same_v<T, std::string>) {
        static_cast<Vector<LargeStringContainer<std::string_view>> *>(output)->SetValue(row, std::string_view(*value));
    } else {
        static_cast<Vector<T> *>(output)->SetValue(row, *value);
    }
}

class MaeScalarFunction final : public VectorFunction {
public:
    explicit MaeScalarFunction(Signature signature) : signature_(std::move(signature)) {}

    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        omniruntime::op::ExecutionContext *context) const override
    {
        Arguments input(args, signature_.inputs.size());
        const auto size = context->GetResultRowSize();
        auto output = std::unique_ptr<BaseVector>(VectorHelper::CreateFlatVector(outputType->GetId(), size));
        for (int32_t row = 0; row < size; ++row) {
            auto i = [&](size_t n) { return input.IntValue(n, row); };
            auto l = [&](size_t n) { return input.LongValue(n, row); };
            auto b = [&](size_t n) { return input.BinaryValue(n, row); };
            switch (signature_.id) {
                case ScalarId::CalcImeisvType: Write(output.get(), row, CalcImeisvType(b(0))); break;
                case ScalarId::ExtractGNodeBSigUTCTime:
                    Write(output.get(), row, ExtractGNodeBSigUTCTime(l(0), i(1), i(2))); break;
                case ScalarId::ExtractTacFromIMEISV:
                    Write(output.get(), row, ExtractTacFromIMEISV(b(0), i(1), i(2), i(3))); break;
                case ScalarId::GenCGIStr: Write(output.get(), row, GenCGIStr(l(0))); break;
                case ScalarId::GenCgi: Write(output.get(), row, GenCgi(l(0), l(1), i(2))); break;
                case ScalarId::GenNeId: Write(output.get(), row, GenNeId(i(0))); break;
                case ScalarId::GenNrCellKey: Write(output.get(), row, GenNrCellKey(l(0), l(1))); break;
                case ScalarId::GetChangeAbnormalMrCnt:
                    Write(output.get(), row, GetChangeAbnormalMrCnt(i(0), i(1))); break;
                case ScalarId::GetChangeMrCnt: Write(output.get(), row, GetChangeMrCnt(i(0))); break;
                case ScalarId::GetModifyAbnormalMrCnt:
                    Write(output.get(), row, GetModifyAbnormalMrCnt(i(0), i(1), l(2), i(3), i(4), i(5))); break;
                case ScalarId::GetModifyMrCnt:
                    Write(output.get(), row, GetModifyMrCnt(i(0), l(1), i(2), i(3), i(4))); break;
                case ScalarId::ShardByLonLat: Write(output.get(), row, ShardByLonLat(l(0), l(1))); break;
                case ScalarId::TranferDRsrp: Write(output.get(), row, TranferDRsrp(i(0))); break;
                case ScalarId::TranferDRsrq: Write(output.get(), row, TranferDRsrq(i(0))); break;
                case ScalarId::TranferDSinr: Write(output.get(), row, TranferDSinr(i(0))); break;
            }
        }
        result = output.release();
    }

private:
    Signature signature_;
};
} // namespace

std::unique_ptr<VectorFunction> MakeScalarFunction(const Signature &signature)
{
    return std::make_unique<MaeScalarFunction>(signature);
}
} // namespace mae::udf
