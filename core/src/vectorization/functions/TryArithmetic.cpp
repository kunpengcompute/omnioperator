/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Binary arithmetic vector function
 */

#include "vectorization/functions/TryArithmetic.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <type_traits>

#include <boost/multiprecision/cpp_int.hpp>

#include "type/decimal_operations.h"
#include "util/debug.h"
#include "vector/vector_helper.h"

namespace omniruntime::vectorization {
using namespace omniruntime::expressions;
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::vec;

namespace {

enum class ArithmeticError {
    NONE,
    OVERFLOW,
    DIVIDE_BY_ZERO,
};

template <typename T>
struct CheckedResult {
    T value{};
    ArithmeticError error{ArithmeticError::NONE};

    bool ok() const
    {
        return error == ArithmeticError::NONE;
    }
};

int32_t RowIndex(BaseVector *vector, int32_t row)
{
    return vector->GetEncoding() == OMNI_ENCODING_CONST ? 0 : row;
}

bool IsNullAt(BaseVector *vector, int32_t row)
{
    return vector->IsNull(RowIndex(vector, row));
}

template <typename T>
T ReadValue(BaseVector *vector, int32_t row)
{
    const auto index = RowIndex(vector, row);
    switch (vector->GetEncoding()) {
        case OMNI_FLAT:
            return static_cast<Vector<T> *>(vector)->GetValue(index);
        case OMNI_DICTIONARY:
            return static_cast<Vector<DictionaryContainer<T>> *>(vector)->GetValue(index);
        case OMNI_ENCODING_CONST:
            return static_cast<ConstVector<T> *>(vector)->GetConstValue();
        default:
            OMNI_THROW("BinaryArithmetic Error:", "Unsupported input vector encoding");
    }
    return T{};
}

template <typename T>
void WriteValue(BaseVector *result, int32_t row, const T &value)
{
    auto *flatResult = static_cast<Vector<T> *>(result);
    flatResult->SetValue(row, value);
    flatResult->SetNotNull(row);
}

template <typename T>
T FromUnsignedBits(std::make_unsigned_t<T> value)
{
    T result;
    static_assert(sizeof(result) == sizeof(value));
    std::memcpy(&result, &value, sizeof(result));
    return result;
}

template <typename T>
T WrapAdd(T left, T right)
{
    using Unsigned = std::make_unsigned_t<T>;
    const auto value = static_cast<uint64_t>(static_cast<Unsigned>(left)) +
        static_cast<uint64_t>(static_cast<Unsigned>(right));
    return FromUnsignedBits<T>(static_cast<Unsigned>(value));
}

template <typename T>
T WrapSubtract(T left, T right)
{
    using Unsigned = std::make_unsigned_t<T>;
    const auto value = static_cast<uint64_t>(static_cast<Unsigned>(left)) -
        static_cast<uint64_t>(static_cast<Unsigned>(right));
    return FromUnsignedBits<T>(static_cast<Unsigned>(value));
}

template <typename T>
T WrapMultiply(T left, T right)
{
    using Unsigned = std::make_unsigned_t<T>;
    const auto value = static_cast<uint64_t>(static_cast<Unsigned>(left)) *
        static_cast<uint64_t>(static_cast<Unsigned>(right));
    return FromUnsignedBits<T>(static_cast<Unsigned>(value));
}

template <typename T>
CheckedResult<T> EvalPrimitive(T left, T right, ArithmeticOp operation, ArithmeticEvalMode evalMode)
{
    CheckedResult<T> result;
    if constexpr (std::is_integral_v<T>) {
        if (evalMode == ArithmeticEvalMode::LEGACY) {
            switch (operation) {
                case ArithmeticOp::ADD:
                    result.value = WrapAdd(left, right);
                    return result;
                case ArithmeticOp::SUBTRACT:
                    result.value = WrapSubtract(left, right);
                    return result;
                case ArithmeticOp::MULTIPLY:
                    result.value = WrapMultiply(left, right);
                    return result;
                case ArithmeticOp::DIVIDE:
                    if (right == 0) {
                        result.error = ArithmeticError::DIVIDE_BY_ZERO;
                    } else if (left == std::numeric_limits<T>::min() && right == static_cast<T>(-1)) {
                        result.value = left;
                    } else {
                        result.value = left / right;
                    }
                    return result;
                case ArithmeticOp::INVALID:
                    OMNI_THROW("BinaryArithmetic Error:", "Invalid arithmetic operation");
            }
        }

        bool overflow = false;
        switch (operation) {
            case ArithmeticOp::ADD:
                overflow = __builtin_add_overflow(left, right, &result.value);
                break;
            case ArithmeticOp::SUBTRACT:
                overflow = __builtin_sub_overflow(left, right, &result.value);
                break;
            case ArithmeticOp::MULTIPLY:
                overflow = __builtin_mul_overflow(left, right, &result.value);
                break;
            case ArithmeticOp::DIVIDE:
                if (right == 0) {
                    result.error = ArithmeticError::DIVIDE_BY_ZERO;
                    return result;
                }
                if (left == std::numeric_limits<T>::min() && right == static_cast<T>(-1)) {
                    result.error = ArithmeticError::OVERFLOW;
                    return result;
                }
                result.value = left / right;
                break;
            case ArithmeticOp::INVALID:
                OMNI_THROW("BinaryArithmetic Error:", "Invalid arithmetic operation");
        }
        if (overflow) {
            result.error = ArithmeticError::OVERFLOW;
        }
        return result;
    }

    switch (operation) {
        case ArithmeticOp::ADD:
            result.value = left + right;
            break;
        case ArithmeticOp::SUBTRACT:
            result.value = left - right;
            break;
        case ArithmeticOp::MULTIPLY:
            result.value = left * right;
            break;
        case ArithmeticOp::DIVIDE:
            if (right == static_cast<T>(0)) {
                result.error = ArithmeticError::DIVIDE_BY_ZERO;
                return result;
            }
            result.value = left / right;
            break;
        case ArithmeticOp::INVALID:
            OMNI_THROW("BinaryArithmetic Error:", "Invalid arithmetic operation");
    }
    return result;
}

const DecimalDataType &GetDecimalType(const DataTypePtr &dataType)
{
    auto *decimalType = dataType == nullptr ? nullptr : dynamic_cast<DecimalDataType *>(dataType.get());
    if (decimalType == nullptr) {
        OMNI_THROW("BinaryArithmetic Error:", "Expression decimal type is missing precision and scale");
    }
    return *decimalType;
}

void ValidateDecimalPhysicalType(DataTypeId physicalType, const DecimalDataType &decimalType)
{
    OMNI_CHECK(decimalType.GetId() == OMNI_DECIMAL64 || decimalType.GetId() == OMNI_DECIMAL128,
        "Binary arithmetic logical decimal type has an invalid type id");
    const bool isDecimal64 = decimalType.GetId() == OMNI_DECIMAL64;
    const bool compatibleDecimal64Storage = physicalType == OMNI_DECIMAL64 || physicalType == OMNI_LONG;
    const bool compatibleDecimal128Storage = physicalType == OMNI_DECIMAL128;
    OMNI_CHECK((isDecimal64 && compatibleDecimal64Storage) ||
        (!isDecimal64 && compatibleDecimal128Storage),
        "Binary arithmetic decimal type does not match its vector storage type");
    OMNI_CHECK(isDecimal64 == (decimalType.GetPrecision() <= MAX_DECIMAL64_DIGITS),
        "Binary arithmetic decimal type does not match its precision");
}

void ValidateDecimalVector(const BaseVector *vector, const DecimalDataType &logicalType)
{
    ValidateDecimalPhysicalType(vector->GetTypeId(), logicalType);
    const auto &metadata = vector->GetDataType();
    auto *vectorDecimalType = metadata == nullptr ? nullptr : dynamic_cast<DecimalDataType *>(metadata.get());
    if (vectorDecimalType != nullptr) {
        OMNI_CHECK(*vectorDecimalType == logicalType,
            "Binary arithmetic vector decimal metadata does not match expression type");
    }
}

Decimal128Wrapper<> ReadDecimal(BaseVector *vector, int32_t row, const DecimalDataType &logicalType)
{
    if (logicalType.GetId() == OMNI_DECIMAL64) {
        return Decimal128Wrapper<>(ReadValue<int64_t>(vector, row));
    }
    return Decimal128Wrapper<>(ReadValue<Decimal128>(vector, row));
}

// ---------------------------------------------------------------------------
// Flink-compatible decimal arithmetic (vectorized path only).
//
// Flink evaluates decimal +/-*/ with BigDecimal and then
// DecimalData.fromBigDecimal(bd, precision, scale): it first rounds HALF_UP to
// the result scale and then returns NULL when the result precision overflows.
// Division additionally rounds the exact quotient to 38 significant digits
// (MathContext(38, HALF_UP)) before the final rescale. Divide-by-zero throws.
//
// The helpers below reproduce that ordering with exact integer arithmetic so
// no double rounding is introduced. They are only used when the expression
// evaluator asks for vectorization (Flink Calc sets
// prefer_vectorization_expression=true); other frontends keep the old path.
// ---------------------------------------------------------------------------

struct DecodedDecimal {
    bool negative;
    uint128_t magnitude;
    int32_t scale;
};

DecodedDecimal DecodeDecimal(BaseVector *vector, int32_t row, const DecimalDataType &logicalType)
{
    if (logicalType.GetId() == OMNI_DECIMAL64) {
        const int64_t raw = ReadValue<int64_t>(vector, row);
        if (raw == 0) {
            return { false, 0, logicalType.GetScale() };
        }
        const bool negative = raw < 0;
        const uint128_t magnitude = negative
            ? static_cast<uint128_t>(-static_cast<int128_t>(raw))
            : static_cast<uint128_t>(raw);
        return { negative, magnitude, logicalType.GetScale() };
    }
    const auto wrapper = ReadDecimal(vector, row, logicalType);
    return { wrapper.GetSignum() < 0, wrapper.GetValue(), logicalType.GetScale() };
}

using FlinkBigInt = boost::multiprecision::cpp_int;

FlinkBigInt FromUint128(uint128_t value)
{
    const uint64_t high = static_cast<uint64_t>(value >> 64);
    const uint64_t low = static_cast<uint64_t>(value);
    return (FlinkBigInt(high) << 64) | FlinkBigInt(low);
}

uint128_t ToUint128(const FlinkBigInt &value)
{
    const FlinkBigInt mask = (FlinkBigInt(1) << 64) - 1;
    const FlinkBigInt lowPart = value & mask;
    const FlinkBigInt highPart = (value >> 64) & mask;
    const uint64_t low = lowPart.convert_to<uint64_t>();
    const uint64_t high = highPart.convert_to<uint64_t>();
    return (static_cast<uint128_t>(high) << 64) | static_cast<uint128_t>(low);
}

FlinkBigInt Pow10Big(int32_t exponent)
{
    FlinkBigInt result = 1;
    for (int32_t i = 0; i < exponent; ++i) {
        result *= 10;
    }
    return result;
}

FlinkBigInt AbsBig(const FlinkBigInt &value)
{
    FlinkBigInt result = value;
    if (result < 0) {
        result = -result;
    }
    return result;
}

// Rounds value / 10^delta HALF_UP (away from zero); delta may be negative
// (scale up). Uses arbitrary precision so no intermediate rounding occurs.
FlinkBigInt RescaleHalfUpBig(const FlinkBigInt &value, int32_t delta)
{
    if (delta == 0) {
        return value;
    }
    if (delta < 0) {
        return value * Pow10Big(-delta);
    }
    const FlinkBigInt divisor = Pow10Big(delta);
    FlinkBigInt quotient = value / divisor;
    const FlinkBigInt remainder = value % divisor;
    if (AbsBig(remainder) * 2 >= divisor) {
        quotient += value < 0 ? -1 : 1;
    }
    return quotient;
}

bool IsPrecisionOverflowBig(const FlinkBigInt &value, int32_t precision)
{
    return AbsBig(value) >= FromUint128(TenOfScaleMultipliers[precision]);
}

Decimal128Wrapper<> ToDecimal128WrapperBig(const FlinkBigInt &value, int32_t scale)
{
    const bool negative = value < 0;
    FlinkBigInt magnitude = value;
    if (negative) {
        magnitude = -magnitude;
    }
    Decimal128Wrapper<> wrapper(ToUint128(magnitude));
    if (negative) {
        wrapper.Negate();
    }
    wrapper.SetScale(scale);
    return wrapper;
}

int32_t DecimalDigitCount(uint128_t value)
{
    if (value == 0) {
        return 1;
    }
    for (int32_t power = MAX_SCALE; power > 0; --power) {
        if (value >= TenOfScaleMultipliers[power]) {
            return power + 1;
        }
    }
    return 1;
}

// floor(log10(numerator / denominator)) for non-zero 128-bit magnitudes.
int32_t FloorLog10Ratio(uint128_t numerator, uint128_t denominator)
{
    const int32_t numeratorDigits = DecimalDigitCount(numerator);
    const int32_t denominatorDigits = DecimalDigitCount(denominator);
    const int32_t leading = numeratorDigits - denominatorDigits;
    bool atLeast;
    if (leading >= 0) {
        atLeast = numerator >= denominator * TenOfScaleMultipliers[leading];
    } else {
        atLeast = numerator * TenOfScaleMultipliers[-leading] >= denominator;
    }
    return atLeast ? leading : leading - 1;
}

CheckedResult<Decimal128Wrapper<>> EvalFlinkAddOrSubtract(BaseVector *leftVector, BaseVector *rightVector,
    int32_t row, const DecimalDataType &leftType, const DecimalDataType &rightType,
    const DecimalDataType &outputType, bool isAddition)
{
    const auto left = DecodeDecimal(leftVector, row, leftType);
    const auto right = DecodeDecimal(rightVector, row, rightType);
    const int32_t commonScale = std::max(left.scale, right.scale);

    FlinkBigInt leftValue = FromUint128(left.magnitude) * Pow10Big(commonScale - left.scale);
    FlinkBigInt rightValue = FromUint128(right.magnitude) * Pow10Big(commonScale - right.scale);
    if (left.negative) {
        leftValue = -leftValue;
    }
    if (right.negative) {
        rightValue = -rightValue;
    }

    FlinkBigInt sum = leftValue;
    if (isAddition) {
        sum += rightValue;
    } else {
        sum -= rightValue;
    }
    const int32_t resultScale = outputType.GetScale();
    const FlinkBigInt rescaled = RescaleHalfUpBig(sum, commonScale - resultScale);

    CheckedResult<Decimal128Wrapper<>> result;
    if (IsPrecisionOverflowBig(rescaled, outputType.GetPrecision())) {
        result.error = ArithmeticError::OVERFLOW;
        return result;
    }
    result.value = ToDecimal128WrapperBig(rescaled, resultScale);
    return result;
}

CheckedResult<Decimal128Wrapper<>> EvalFlinkMultiply(BaseVector *leftVector, BaseVector *rightVector, int32_t row,
    const DecimalDataType &leftType, const DecimalDataType &rightType, const DecimalDataType &outputType)
{
    const auto left = DecodeDecimal(leftVector, row, leftType);
    const auto right = DecodeDecimal(rightVector, row, rightType);
    const int32_t fullScale = left.scale + right.scale;
    const int32_t resultScale = outputType.GetScale();

    FlinkBigInt product = FromUint128(left.magnitude) * FromUint128(right.magnitude);
    FlinkBigInt rescaled = RescaleHalfUpBig(product, fullScale - resultScale);
    if (left.negative != right.negative) {
        rescaled = -rescaled;
    }

    CheckedResult<Decimal128Wrapper<>> result;
    if (IsPrecisionOverflowBig(rescaled, outputType.GetPrecision())) {
        result.error = ArithmeticError::OVERFLOW;
        return result;
    }
    result.value = ToDecimal128WrapperBig(rescaled, resultScale);
    return result;
}

CheckedResult<Decimal128Wrapper<>> EvalFlinkDivide(BaseVector *leftVector, BaseVector *rightVector, int32_t row,
    const DecimalDataType &leftType, const DecimalDataType &rightType, const DecimalDataType &outputType)
{
    const auto left = DecodeDecimal(leftVector, row, leftType);
    const auto right = DecodeDecimal(rightVector, row, rightType);

    CheckedResult<Decimal128Wrapper<>> result;
    if (right.magnitude == 0) {
        result.error = ArithmeticError::DIVIDE_BY_ZERO;
        return result;
    }

    const int32_t resultScale = outputType.GetScale();
    if (left.magnitude == 0) {
        Decimal128Wrapper<> zero;
        zero.SetScale(resultScale);
        result.value = zero;
        return result;
    }

    // Emulate BigDecimal.divide(divisor, MathContext(38, HALF_UP)):
    // first round the exact quotient to 38 significant digits ...
    const int32_t exponent = FloorLog10Ratio(left.magnitude, right.magnitude);
    const int32_t significantScale = 37 - exponent;

    const FlinkBigInt dividend = FromUint128(left.magnitude);
    const FlinkBigInt divisor = FromUint128(right.magnitude);
    const FlinkBigInt numerator = dividend * Pow10Big(significantScale);
    FlinkBigInt quotient = numerator / divisor;
    const FlinkBigInt remainder = numerator % divisor;
    if (remainder * 2 >= divisor) {
        quotient += 1;
    }
    int32_t quotientScale = significantScale + left.scale - right.scale;
    const FlinkBigInt tenTo38 = Pow10Big(MAX_SCALE);
    if (quotient == tenTo38) {
        // 10^38 needs one fewer significant digit; the value is unchanged.
        quotient /= 10;
        --quotientScale;
    }

    // ... then rescale to the result scale HALF_UP, matching
    // DecimalData.fromBigDecimal.
    FlinkBigInt rescaled = RescaleHalfUpBig(quotient, quotientScale - resultScale);
    if (left.negative != right.negative) {
        rescaled = -rescaled;
    }
    if (IsPrecisionOverflowBig(rescaled, outputType.GetPrecision())) {
        result.error = ArithmeticError::OVERFLOW;
        return result;
    }
    result.value = ToDecimal128WrapperBig(rescaled, resultScale);
    return result;
}

CheckedResult<Decimal128Wrapper<>> EvalDecimalFlink(BaseVector *leftVector, BaseVector *rightVector, int32_t row,
    const DecimalDataType &leftType, const DecimalDataType &rightType, const DecimalDataType &outputType,
    ArithmeticOp operation)
{
    switch (operation) {
        case ArithmeticOp::ADD:
            return EvalFlinkAddOrSubtract(leftVector, rightVector, row, leftType, rightType, outputType, true);
        case ArithmeticOp::SUBTRACT:
            return EvalFlinkAddOrSubtract(leftVector, rightVector, row, leftType, rightType, outputType, false);
        case ArithmeticOp::MULTIPLY:
            return EvalFlinkMultiply(leftVector, rightVector, row, leftType, rightType, outputType);
        case ArithmeticOp::DIVIDE:
            return EvalFlinkDivide(leftVector, rightVector, row, leftType, rightType, outputType);
        case ArithmeticOp::INVALID:
            OMNI_THROW("BinaryArithmetic Error:", "Invalid arithmetic operation");
    }
    return {};
}

CheckedResult<Decimal128Wrapper<>> EvalDecimal(BaseVector *leftVector, BaseVector *rightVector, int32_t row,
    const DecimalDataType &leftType, const DecimalDataType &rightType, const DecimalDataType &outputType,
    ArithmeticOp operation)
{
    auto left = ReadDecimal(leftVector, row, leftType).SetScale(leftType.GetScale());
    auto right = ReadDecimal(rightVector, row, rightType).SetScale(rightType.GetScale());

    Decimal128Wrapper<> value;
    auto outputScale = outputType.GetScale();
    switch (operation) {
        case ArithmeticOp::ADD:
            DecimalOperations::InternalDecimalAddWithResultScale(left, leftType.GetScale(), leftType.GetPrecision(),
                right, rightType.GetScale(), rightType.GetPrecision(), outputScale, value);
            break;
        case ArithmeticOp::SUBTRACT:
            DecimalOperations::InternalDecimalSubtractWithResultScale(left, leftType.GetScale(),
                leftType.GetPrecision(), right, rightType.GetScale(), rightType.GetPrecision(), outputScale, value);
            break;
        case ArithmeticOp::MULTIPLY:
            DecimalOperations::InternalDecimalMultiplyWithResultScale(left, leftType.GetScale(),
                leftType.GetPrecision(), right, rightType.GetScale(), rightType.GetPrecision(), outputScale, value);
            break;
        case ArithmeticOp::DIVIDE:
            DecimalOperations::InternalDecimalDivide(left, leftType.GetScale(), leftType.GetPrecision(), right,
                rightType.GetScale(), rightType.GetPrecision(), value, outputScale);
            break;
        case ArithmeticOp::INVALID:
            OMNI_THROW("BinaryArithmetic Error:", "Invalid arithmetic operation");
    }

    CheckedResult<Decimal128Wrapper<>> result;
    const auto status = value.IsOverflow(outputType.GetPrecision());
    if (status == OpStatus::DIVIDE_BY_ZERO) {
        result.error = ArithmeticError::DIVIDE_BY_ZERO;
    } else if (status != OpStatus::SUCCESS) {
        result.error = ArithmeticError::OVERFLOW;
    } else {
        result.value = value;
    }
    return result;
}

bool ShouldThrowOnArithmeticError(ArithmeticEvalMode evalMode, ExecutionContext *context)
{
    if (evalMode == ArithmeticEvalMode::ANSI) {
        return true;
    }
    if (evalMode == ArithmeticEvalMode::LEGACY) {
        // Align with the codegen path: legacy arithmetic throws when overflow is not mapped to null.
        return context != nullptr && !context->queryConfigRef().IsOverFlowASNull();
    }
    // TRY keeps its null-on-error semantics regardless of the overflow configuration.
    return false;
}

// Flink decimal semantics: precision overflow produces NULL, while division by
// zero raises an error (BigDecimal throws ArithmeticException). A single flag
// (is_overflow_as_null) cannot express both, so decide on the error kind.
bool ShouldThrowOnDecimalError(ArithmeticEvalMode evalMode, ArithmeticError error)
{
    if (evalMode == ArithmeticEvalMode::ANSI) {
        return true;
    }
    if (evalMode == ArithmeticEvalMode::TRY) {
        return false;
    }
    return error == ArithmeticError::DIVIDE_BY_ZERO;
}

template <typename T>
void ApplyPrimitive(BaseVector *left, BaseVector *right, BaseVector *result, int32_t rowSize,
    ArithmeticOp operation, ArithmeticEvalMode evalMode, ExecutionContext *context)
{
    for (int32_t row = 0; row < rowSize; ++row) {
        if (IsNullAt(left, row) || IsNullAt(right, row)) {
            result->SetNull(row);
            continue;
        }
        const auto checked = EvalPrimitive(
            ReadValue<T>(left, row), ReadValue<T>(right, row), operation, evalMode);
        if (!checked.ok()) {
            if (ShouldThrowOnArithmeticError(evalMode, context)) {
                OMNI_THROW("BinaryArithmetic Error:", "arithmetic failed");
            }
            result->SetNull(row);
            continue;
        }
        WriteValue<T>(result, row, checked.value);
    }
}

void ApplyDecimal(BaseVector *left, BaseVector *right, const DecimalDataType &leftType,
    const DecimalDataType &rightType, const DecimalDataType &outputType, BaseVector *result,
    int32_t rowSize, ArithmeticOp operation, ArithmeticEvalMode evalMode, ExecutionContext *context)
{
    const bool outputIsDecimal64 = outputType.GetId() == OMNI_DECIMAL64;
    ValidateDecimalPhysicalType(outputType.GetId(), outputType);
    // Vectorization is shared by Flink and other frontends (e.g. Spark via
    // JNI), so require the explicit Flink semantic marker. StreamCalcBatch sets
    // decimal_arithmetic_semantics="flink" on the Flink path only.
    const bool flinkSemantics = context != nullptr &&
        context->queryConfigRef().PreferVectorizationExpression() &&
        context->queryConfigRef().DecimalArithmeticSemantics() == "flink";

    for (int32_t row = 0; row < rowSize; ++row) {
        if (IsNullAt(left, row) || IsNullAt(right, row)) {
            result->SetNull(row);
            continue;
        }
        const auto checked = flinkSemantics
            ? EvalDecimalFlink(left, right, row, leftType, rightType, outputType, operation)
            : EvalDecimal(left, right, row, leftType, rightType, outputType, operation);
        if (!checked.ok()) {
            const bool shouldThrow = flinkSemantics
                ? ShouldThrowOnDecimalError(evalMode, checked.error)
                : ShouldThrowOnArithmeticError(evalMode, context);
            if (shouldThrow) {
                OMNI_THROW("BinaryArithmetic Error:", "decimal arithmetic failed");
            }
            result->SetNull(row);
            continue;
        }
        if (outputIsDecimal64) {
            WriteValue<int64_t>(result, row, static_cast<int64_t>(checked.value.ToInt128()));
        } else {
            WriteValue<Decimal128>(result, row, checked.value.ToDecimal128());
        }
    }
}

DataTypePtr CloneArithmeticType(const DataTypePtr &dataType)
{
    OMNI_CHECK(dataType != nullptr, "Binary arithmetic expression type must not be null");
    if (dataType->GetId() == OMNI_DECIMAL64) {
        const auto &decimalType = GetDecimalType(dataType);
        return std::make_shared<Decimal64DataType>(decimalType.GetPrecision(), decimalType.GetScale());
    }
    if (dataType->GetId() == OMNI_DECIMAL128) {
        const auto &decimalType = GetDecimalType(dataType);
        return std::make_shared<Decimal128DataType>(decimalType.GetPrecision(), decimalType.GetScale());
    }
    return std::make_shared<DataType>(dataType->GetId());
}

bool IsPrimitiveNumeric(DataTypeId typeId)
{
    return typeId == OMNI_BYTE || typeId == OMNI_SHORT || typeId == OMNI_INT || typeId == OMNI_LONG ||
        typeId == OMNI_FLOAT || typeId == OMNI_DOUBLE;
}

} // namespace

BinaryArithmeticFunction::BinaryArithmeticFunction(ArithmeticOp operation, ArithmeticEvalMode evalMode,
    const DataTypePtr &leftType, const DataTypePtr &rightType, const DataTypePtr &resultType)
    : operation_(operation), evalMode_(evalMode), leftType_(CloneArithmeticType(leftType)),
      rightType_(CloneArithmeticType(rightType)), resultType_(CloneArithmeticType(resultType))
{}

void BinaryArithmeticFunction::Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType,
    BaseVector *&result, ExecutionContext *context) const
{
    OMNI_CHECK(args.size() >= 2, "Binary arithmetic requires at least two arguments");
    OMNI_CHECK(outputType != nullptr && *outputType == *resultType_,
        "Binary arithmetic output type does not match expression result type");
    std::unique_ptr<BaseVector> right(args.top());
    args.pop();
    std::unique_ptr<BaseVector> left(args.top());
    args.pop();

    const bool leftIsDecimal = leftType_->isDecimal();
    const bool rightIsDecimal = rightType_->isDecimal();
    const bool outputIsDecimal = resultType_->isDecimal();
    OMNI_CHECK(leftIsDecimal == rightIsDecimal && leftIsDecimal == outputIsDecimal,
        "Binary arithmetic input and output type families are incompatible");

    if (leftIsDecimal && rightIsDecimal) {
        ValidateDecimalVector(left.get(), GetDecimalType(leftType_));
        ValidateDecimalVector(right.get(), GetDecimalType(rightType_));
        ValidateDecimalPhysicalType(resultType_->GetId(), GetDecimalType(resultType_));
    } else {
        OMNI_CHECK(left->GetTypeId() == leftType_->GetId() && right->GetTypeId() == rightType_->GetId(),
            "Binary arithmetic primitive vector storage does not match expression type");
    }

    const auto rowSize = context->GetResultRowSize();
    auto resultHolder = std::unique_ptr<BaseVector>(
        VectorHelper::CreateFlatVector(resultType_->GetId(), rowSize));
    if (outputIsDecimal) {
        VectorHelper::SetVectorDataType(resultHolder.get(), resultType_.get());
        ApplyDecimal(left.get(), right.get(), GetDecimalType(leftType_), GetDecimalType(rightType_),
            GetDecimalType(resultType_), resultHolder.get(), rowSize, operation_, evalMode_, context);
        result = resultHolder.release();
        return;
    }

    OMNI_CHECK(leftType_->GetId() == rightType_->GetId() && leftType_->GetId() == resultType_->GetId(),
        "Binary arithmetic primitive types must match");
    switch (resultType_->GetId()) {
        case OMNI_BYTE:
            ApplyPrimitive<int8_t>(
                left.get(), right.get(), resultHolder.get(), rowSize, operation_, evalMode_, context);
            break;
        case OMNI_SHORT:
            ApplyPrimitive<int16_t>(
                left.get(), right.get(), resultHolder.get(), rowSize, operation_, evalMode_, context);
            break;
        case OMNI_INT:
            ApplyPrimitive<int32_t>(
                left.get(), right.get(), resultHolder.get(), rowSize, operation_, evalMode_, context);
            break;
        case OMNI_LONG:
            ApplyPrimitive<int64_t>(
                left.get(), right.get(), resultHolder.get(), rowSize, operation_, evalMode_, context);
            break;
        case OMNI_FLOAT:
            ApplyPrimitive<float>(
                left.get(), right.get(), resultHolder.get(), rowSize, operation_, evalMode_, context);
            break;
        case OMNI_DOUBLE:
            ApplyPrimitive<double>(
                left.get(), right.get(), resultHolder.get(), rowSize, operation_, evalMode_, context);
            break;
        default:
            OMNI_THROW("BinaryArithmetic Error:", "Unsupported primitive type");
    }
    result = resultHolder.release();
}

std::shared_ptr<VectorFunction> CreateBinaryArithmeticFunction(ArithmeticOp operation,
    ArithmeticEvalMode evalMode, const DataTypePtr &leftType, const DataTypePtr &rightType,
    const DataTypePtr &resultType)
{
    if (operation == ArithmeticOp::INVALID || leftType == nullptr || rightType == nullptr || resultType == nullptr) {
        return nullptr;
    }
    const bool allDecimal = leftType->isDecimal() && rightType->isDecimal() && resultType->isDecimal();
    const bool samePrimitive = IsPrimitiveNumeric(leftType->GetId()) && leftType->GetId() == rightType->GetId() &&
        leftType->GetId() == resultType->GetId();
    if (!allDecimal && !samePrimitive) {
        return nullptr;
    }
    return std::make_shared<BinaryArithmeticFunction>(operation, evalMode, leftType, rightType, resultType);
}

} // namespace omniruntime::vectorization
