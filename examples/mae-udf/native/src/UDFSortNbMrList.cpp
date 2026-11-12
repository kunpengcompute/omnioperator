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
    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &, BaseVector *&result,
        omniruntime::op::ExecutionContext *context) const override
    {
        auto *input = static_cast<ArrayVector *>(args.top());
        args.pop();
        std::unique_ptr<ArrayVector> temporary(input->GetIsField() ? nullptr : input);

        const auto size = context->GetResultRowSize();
        auto output = std::make_unique<ArrayVector>(size);
        auto elements = std::static_pointer_cast<RowVector>(input->GetElementVector());
        auto *rsrp = elements->ChildAt(3).get();
        auto readRsrp = [rsrp](int32_t index) {
            return VectorHelper::GetValueFromVector<int32_t>(rsrp, index);
        };
        std::vector<int> positions;
        for (int32_t row = 0; row < size; ++row) {
            output->SetOffset(row, static_cast<int32_t>(positions.size()));
            if (input->IsNull(row)) {
                continue; // The Hive UDF returns an empty array.
            }
            const auto offset = input->GetOffset(row);
            const auto count = input->GetSize(row);
            if (count > std::numeric_limits<int32_t>::max() - static_cast<int64_t>(positions.size())) {
                throw std::overflow_error("sortNbMrList output exceeds the vector capacity");
            }
            const auto start = positions.size();
            for (auto index = offset; index < offset + count; ++index) {
                const auto keyIndex = rsrp->GetEncoding() == OMNI_ENCODING_CONST ? 0 : index;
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
        const int dummy = 0;
        output->SetElementVector(std::shared_ptr<BaseVector>(elements->CopyPositions(
            positions.empty() ? &dummy : positions.data(), 0, static_cast<int>(positions.size()))));
        result = output.release();
    }
};
} // namespace

std::unique_ptr<VectorFunction> MakeSortNbMrList()
{
    return std::make_unique<SortNbMrListFunction>();
}
} // namespace mae::udf
