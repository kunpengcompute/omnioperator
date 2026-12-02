/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: IS_DECIMAL function implementation.
 *   IS_DECIMAL(string) -> boolean.
 *   Returns true if string can be parsed to a valid numeric, otherwise false.
 *   NULL and empty strings return false.
 *   Aligned with Flink SqlFunctionUtils.isDecimal, which reduces to whether the
 *   string is accepted by Java Double.parseDouble (covers Integer/Long/Double).
 *
 * Uses VectorFunction because the result is never NULL. The result for a NULL
 * operand depends on how Flink codegen represents that operand's type.
 *
 * The parser is hand-written to match Java Double.parseDouble (used by Flink
 * SqlFunctionUtils.isDecimal via isInteger || isLong || isDouble). Differences
 * vs std::stod that must be preserved:
 *   - NaN / Infinity are case-sensitive exact tokens ("NaN", "Infinity"),
 *     with an optional leading +/- (NOT "nan" / "infinity" / "INF").
 *   - Trailing Java type suffixes f/F/d/D are accepted ("1f", "2.5D").
 *   - Trailing dot is accepted ("5.").
 * Hexadecimal floats (0x1p3) are not required for SQL string data and are
 * left unaccepted (Double.parseDouble("0x10") also fails — no 'p' exponent).
 */

#include "vectorization/functions/IsDecimal.h"
#include "vectorization/VectorFunction.h"
#include "vector/vector.h"

#include <stack>

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::op;

namespace {

/// Returns true iff c is an ASCII whitespace char trimmed by Java Double.parseDouble.
ALWAYS_INLINE bool IsJavaAsciiWhitespace(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

/// Returns true iff s (already trimmed) is a Java Double.parseDouble special
/// value. Tokens are case-sensitive exact matches (OpenJDK FloatingDecimal):
///   [+-]? NaN | [+-]? Infinity
bool IsSpecialValue(std::string_view s)
{
    if (!s.empty() && (s[0] == '+' || s[0] == '-')) {
        s = s.substr(1);
    }
    return s == "NaN" || s == "Infinity";
}

/// Returns true iff s (already trimmed) matches the Java Double.parseDouble decimal grammar:
///   [+-]? ( Digits [. [Digits]] | . Digits ) [ (e|E) [+-]? Digits ] [fFdD]
/// At least one digit must appear in the significand and the whole string must be consumed.
bool IsNumericLiteral(std::string_view s)
{
    size_t i = 0;
    size_t len = s.size();

    // optional sign
    if (i < len && (s[i] == '+' || s[i] == '-')) {
        ++i;
    }

    bool seenDigitsBeforeDot = false;
    bool seenDot = false;
    bool seenDigitsAfterDot = false;

    while (i < len && s[i] >= '0' && s[i] <= '9') {
        seenDigitsBeforeDot = true;
        ++i;
    }

    if (i < len && s[i] == '.') {
        seenDot = true;
        ++i;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            seenDigitsAfterDot = true;
            ++i;
        }
    }

    // At least one digit must be present in the significand
    // (Java rejects ".", "+.", "e10", etc.).
    if (!(seenDigitsBeforeDot || seenDigitsAfterDot)) {
        return false;
    }
    if (!seenDot && !seenDigitsBeforeDot) {
        return false;
    }

    // optional exponent: (e|E) [+-]? Digits
    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < len && (s[i] == '+' || s[i] == '-')) {
            ++i;
        }
        bool seenExpDigits = false;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            seenExpDigits = true;
            ++i;
        }
        if (!seenExpDigits) {
            return false;
        }
    }

    // Optional Java type suffix, accepted by Double.parseDouble ("1f", "2.5D").
    if (i < len && (s[i] == 'f' || s[i] == 'F' || s[i] == 'd' || s[i] == 'D')) {
        ++i;
    }

    return i == len;  // must consume the whole string
}

/// Returns true iff s is parseable by Java Double.parseDouble.
bool IsParseableAsDouble(std::string_view s)
{
    size_t start = 0;
    size_t end = s.size();
    while (start < end && IsJavaAsciiWhitespace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    while (end > start && IsJavaAsciiWhitespace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    if (start == end) {
        return false;  // empty or all-whitespace
    }
    std::string_view trimmed = s.substr(start, end - start);
    if (IsSpecialValue(trimmed)) {
        return true;
    }
    return IsNumericLiteral(trimmed);
}

/// Returns true iff typeId is a numeric type accepted by Flink's IS_DECIMAL
/// (OperandTypes.NUMERIC). For non-null numeric input Flink's isDecimal returns true.
ALWAYS_INLINE bool IsNumericType(DataTypeId typeId)
{
    return typeId == OMNI_BYTE || typeId == OMNI_SHORT || typeId == OMNI_INT ||
        typeId == OMNI_LONG || typeId == OMNI_FLOAT || typeId == OMNI_DOUBLE ||
        typeId == OMNI_DECIMAL64 || typeId == OMNI_DECIMAL128;
}

class IsDecimalFunction : public VectorFunction {
public:
    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType,
        BaseVector *&result, ExecutionContext *context) const override
    {
        if (args.empty()) {
            OMNI_THROW("IS_DECIMAL Error", "IS_DECIMAL requires 1 argument; got 0");
        }
        BaseVector *inputVec = args.top();
        args.pop();

        int32_t rowSize = inputVec->GetSize();
        result = VectorHelper::CreateFlatVector(outputType->GetId(), rowSize);
        auto *resultVec = static_cast<Vector<bool> *>(result);

        // Flink codegen passes primitive numeric values even for NULL rows. It passes
        // DecimalData for DECIMAL, which isDecimal(Object) does not recognize.
        const auto type = inputVec->GetTypeId();
        const bool numericInput = IsNumericType(type);
        const bool primitiveNumeric = numericInput && type != OMNI_DECIMAL64 && type != OMNI_DECIMAL128;

        for (int32_t row = 0; row < rowSize; ++row) {
            bool value = false;
            if (numericInput) {
                value = primitiveNumeric;
            } else if (!inputVec->IsNull(row)) {
                std::string_view s = GetStringValueFromVector(inputVec, row);
                // Flink semantics: empty string -> false
                value = !s.empty() && IsParseableAsDouble(s);
            }
            resultVec->SetValue(row, value);
            resultVec->SetNotNull(row);
        }

        delete inputVec;
    }

private:
    /// Get string value from a vector supporting flat / const / dictionary encodings.
    static std::string_view GetStringValueFromVector(BaseVector *vec, int32_t row)
    {
        Encoding encoding = vec->GetEncoding();
        if (encoding == OMNI_ENCODING_CONST) {
            auto *constVec = static_cast<ConstVector<std::string_view> *>(vec);
            return constVec->GetConstValue();
        }
        if (encoding == OMNI_FLAT) {
            auto *flatVec = static_cast<Vector<LargeStringContainer<std::string_view>> *>(vec);
            return flatVec->GetValue(row);
        }
        if (encoding == OMNI_DICTIONARY) {
            auto *dictVec = static_cast<Vector<DictionaryContainer<std::string_view, LargeStringContainer>> *>(vec);
            return dictVec->GetValue(row);
        }
        OMNI_THROW("IS_DECIMAL Error", "Unsupported encoding type for string input");
    }
};

}  // namespace

void RegisterIsDecimalFunction(const std::string &name)
{
    auto isDecimalFunction = std::make_shared<IsDecimalFunction>();
    // String input types (CHAR/VARCHAR): parse as numeric per Java Double.parseDouble grammar.
    VectorFunction::RegisterVectorFunction(name, {OMNI_VARCHAR}, OMNI_BOOLEAN, isDecimalFunction);
    VectorFunction::RegisterVectorFunction(name, {OMNI_CHAR}, OMNI_BOOLEAN, isDecimalFunction);
    // Numeric input types accepted by Flink's operand checker.
    VectorFunction::RegisterVectorFunction(name, {OMNI_BYTE}, OMNI_BOOLEAN, isDecimalFunction);
    VectorFunction::RegisterVectorFunction(name, {OMNI_SHORT}, OMNI_BOOLEAN, isDecimalFunction);
    VectorFunction::RegisterVectorFunction(name, {OMNI_INT}, OMNI_BOOLEAN, isDecimalFunction);
    VectorFunction::RegisterVectorFunction(name, {OMNI_LONG}, OMNI_BOOLEAN, isDecimalFunction);
    VectorFunction::RegisterVectorFunction(name, {OMNI_FLOAT}, OMNI_BOOLEAN, isDecimalFunction);
    VectorFunction::RegisterVectorFunction(name, {OMNI_DOUBLE}, OMNI_BOOLEAN, isDecimalFunction);
    VectorFunction::RegisterVectorFunction(name, {OMNI_DECIMAL64}, OMNI_BOOLEAN, isDecimalFunction);
    VectorFunction::RegisterVectorFunction(name, {OMNI_DECIMAL128}, OMNI_BOOLEAN, isDecimalFunction);
}

}  // namespace omniruntime::vectorization
