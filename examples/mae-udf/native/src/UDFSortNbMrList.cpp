#include "udf/MaeUdfRegistry.h"
#include "vector/array_vector.h"
#include "vector/row_vector.h"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace mae::udf {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;

namespace {
class SortNbMrListFunction final : public VectorFunction {
public:
    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        omniruntime::op::ExecutionContext *context) const override
    {
        if (args.empty()) {
            throw std::invalid_argument("sortNbMrList requires one array argument");
        }
        auto *input = dynamic_cast<ArrayVector *>(args.top());
        if (!input) {
            throw std::invalid_argument("sortNbMrList received an invalid array vector");
        }
        args.pop();
        std::unique_ptr<ArrayVector> temporary(input->GetIsField() ? nullptr : input);

        const auto size = context->GetResultRowSize();
        if (size < 0 || size > input->GetSize()) {
            throw std::invalid_argument("sortNbMrList received an invalid input batch size");
        }
        auto output = std::make_unique<ArrayVector>(size);
        auto elements = std::dynamic_pointer_cast<RowVector>(input->GetElementVector());
        if (!elements || elements->ChildSize() != 6 || !elements->ChildAt(3)) {
            throw std::invalid_argument("sortNbMrList requires an array of six-field neighbor structs");
        }
        auto *rsrp = elements->ChildAt(3).get();
        const bool constantRsrp = rsrp->GetEncoding() == OMNI_ENCODING_CONST;
        if (rsrp->GetTypeId() != OMNI_INT ||
            rsrp->GetSize() < (constantRsrp && elements->GetSize() > 0 ? 1 : elements->GetSize())) {
            throw std::invalid_argument("sortNbMrList received an invalid RSRP vector");
        }
        auto readRsrp = [rsrp](int32_t index) {
            return VectorHelper::GetValueFromVector<int32_t>(rsrp, index);
        };
        std::vector<int> positions;
        for (int32_t row = 0; row < size; ++row) {
            output->SetOffset(row, static_cast<int32_t>(positions.size()));
            if (input->IsNull(row)) {
                continue; // Scala UdfUtils.sortNbMrList returns an empty sequence for a NULL array.
            }
            const auto offset = input->GetOffset(row);
            const auto count = input->GetSize(row);
            if (offset < 0 || count < 0 || offset > elements->GetSize() || count > elements->GetSize() - offset) {
                throw std::invalid_argument("sortNbMrList received invalid neighbor array offsets");
            }
            if (count > std::numeric_limits<int32_t>::max() - static_cast<int64_t>(positions.size())) {
                throw std::overflow_error("sortNbMrList output exceeds the vector capacity");
            }
            const auto start = positions.size();
            for (auto index = offset; index < offset + count; ++index) {
                const auto keyIndex = constantRsrp ? 0 : index;
                if (elements->IsNull(index) || rsrp->IsNull(keyIndex)) {
                    throw std::invalid_argument("sortNbMrList requires non-NULL neighbors and RSRP keys");
                }
                positions.push_back(static_cast<int>(index));
            }
            std::stable_sort(positions.begin() + start, positions.end(), [&](int left, int right) {
                return readRsrp(left) > readRsrp(right);
            });
        }
        output->SetOffset(size, static_cast<int32_t>(positions.size()));
        const auto arrayType = std::dynamic_pointer_cast<ArrayType>(outputType);
        if (!arrayType || arrayType->ElementType()->GetId() != OMNI_ROW) {
            throw std::invalid_argument("sortNbMrList requires an array of structs as its result type");
        }
        const auto &elementType = arrayType->ElementType();
        const auto count = static_cast<int32_t>(positions.size());
        auto sorted = std::unique_ptr<RowVector>(
            static_cast<RowVector *>(VectorHelper::CreateComplexVector(elementType.get(), count)));
        if (sorted->ChildSize() != elements->ChildSize()) {
            throw std::invalid_argument("sortNbMrList input and result field counts differ");
        }
        for (int32_t field = 0; field < sorted->ChildSize(); ++field) {
            auto *source = elements->ChildAt(field).get();
            auto *target = sorted->ChildAt(field).get();
            if (!source || source->GetTypeId() != target->GetTypeId()) {
                throw std::invalid_argument("sortNbMrList received an invalid neighbor field vector");
            }
            const bool constant = source->GetEncoding() == OMNI_ENCODING_CONST;
            if (count > 0 && source->GetSize() < (constant ? 1 : elements->GetSize())) {
                throw std::invalid_argument("sortNbMrList received a truncated neighbor field vector");
            }
            // ConstVector does not implement CopyPositions. Materialize each field in the output encoding.
            for (int32_t index = 0; index < count; ++index) {
                const auto sourceIndex = constant ? 0 : positions[index];
                if (source->IsNull(sourceIndex)) {
                    target->SetNull(index);
                } else {
                    VectorHelper::CopyValue(source, sourceIndex, target, index);
                }
            }
        }
        output->SetElementVector(std::shared_ptr<RowVector>(std::move(sorted)));
        result = output.release();
    }
};
} // namespace

std::unique_ptr<VectorFunction> MakeSortNbMrList()
{
    return std::make_unique<SortNbMrListFunction>();
}
} // namespace mae::udf
