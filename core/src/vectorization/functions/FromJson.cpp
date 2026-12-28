/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: from_json function implementation
 */

#include "FromJson.h"
#include "vector/vector.h"
#include "type/data_type.h"
#include "util/type_util.h"
#include "type/decimal_parse.h"
#include <charconv>

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;

void FromJsonFunction::Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, 
    BaseVector *&result, ExecutionContext *context) const
{
    if (args.empty()) {
        OMNI_THROW("FromJsonFunction Error:", "No arguments provided");
    }

    auto *inputArg = args.top();
    args.pop();
    auto inputGuard = MakeVectorArgGuard(inputArg);

    // Validate output type is ROW
    if (outputType->GetId() != OMNI_ROW) {
        OMNI_THROW("FromJsonFunction Error:", "Output type must be ROW");
    }

    const RowType &rowType = outputType->asRow();
    // Use context->GetResultRowSize() instead of inputArg->GetSize() because
    // input might be a constant vector with size 0, but we need to process the actual row count
    int32_t rowSize = context != nullptr ? context->GetResultRowSize() : inputArg->GetSize();

    // Create result RowVector
    std::vector<std::shared_ptr<BaseVector>> children;
    for (size_t i = 0; i < rowType.Size(); ++i) {
        const DataTypePtr &childType = rowType.childAt(i);
        BaseVector *childVec = VectorHelper::CreateFlatVector(childType->GetId(), rowSize);
        if (!childVec) {
            OMNI_THROW("FromJsonFunction Error:", "Failed to create child vector");
        }
        childVec->SetIsField(true);
        children.emplace_back(std::shared_ptr<BaseVector>(childVec));
    }
    result = new RowVector(rowSize, children);
    if (!result) {
        OMNI_THROW("FromJsonFunction Error:", "Failed to create result RowVector");
    }
    result->SetIsField(true);

    auto *resultVec = static_cast<RowVector *>(result);
    
    for (size_t i = 0; i < rowType.Size(); ++i) {
        resultVec->ChildAt(i)->SetNulls(0, true, rowSize);
    }

    // Process each row
    // For constant vectors, we need to get the value once and apply it to all rows
    bool isConstVector = (inputArg->GetEncoding() == OMNI_ENCODING_CONST);
    std::string_view constJsonStr;
    if (isConstVector && rowSize > 0 && !inputArg->IsNull(0)) {
        constJsonStr = GetStringValue(inputArg, 0);
    }
    
    for (int32_t row = 0; row < rowSize; ++row) {

        // For constant vectors, check null at index 0, otherwise check at row
        int32_t nullCheckIndex = isConstVector ? 0 : row;
        if (inputArg->IsNull(nullCheckIndex)) {
            resultVec->SetNull(row);
            continue;
        }

        // For constant vectors, use the constant value, otherwise get value at row
        std::string_view jsonStr = isConstVector ? constJsonStr : GetStringValue(inputArg, row);
        ParseJsonToRow(jsonStr, rowType, resultVec, row);
    }
}

namespace {
template <typename T>
void Store(BaseVector *field, int row, T value)
{
    static_cast<Vector<T> *>(field)->SetValue(row, value);
    field->SetNotNull(row);
}

template <typename T>
void StoreInteger(BaseVector *field, int row, std::string_view token)
{
    T value;
    const auto end = token.data() + token.size();
    auto parsed = std::from_chars(token.data(), end, value);
    if (parsed.ec == std::errc() && parsed.ptr == end) {
        Store(field, row, value);
    }
}

// Bind top-level fields during the SAX pass. RawNumber receives the exact JSON
// token, so decimals and strings never pass through a binary floating type.
class RowHandler : public rapidjson::BaseReaderHandler<rapidjson::UTF8<>, RowHandler> {
public:
    RowHandler(const RowType &schema, RowVector &result, int row)
        : schema_(schema), result_(result), row_(row) {}

    bool Key(const char *key, rapidjson::SizeType size, bool)
    {
        if (depth_ != 1 || !rootObject_) {
            return writer_ ? writer_->Key(key, size) : true;
        }
        field_ = nullptr;
        for (size_t i = 0; i < schema_.Size(); ++i) {
            if (schema_.nameOf(i) == std::string_view(key, size)) {
                field_ = result_.ChildAt(i).get();
                type_ = schema_.childAt(i).get();
                // Later occurrences replace earlier ones, even with null.
                field_->SetNull(row_);
                break;
            }
        }
        return true;
    }

    bool StartObject() { return Begin(true); }
    bool StartArray() { return Begin(false); }
    bool EndObject(rapidjson::SizeType) { return End(true); }
    bool EndArray(rapidjson::SizeType) { return End(false); }

    bool Null() { return !writer_ || writer_->Null(); }

    bool Bool(bool value)
    {
        if (writer_) return writer_->Bool(value);
        if (depth_ == 1 && field_) {
            if (type_->GetId() == OMNI_BOOLEAN) {
                Store(field_, row_, value);
            } else if (type_->GetId() == OMNI_VARCHAR) {
                SetText(value ? "true" : "false");
            }
        }
        return true;
    }

    bool String(const char *str, rapidjson::SizeType size, bool)
    {
        if (writer_) return writer_->String(str, size);
        if (depth_ == 1 && field_) {
            if (type_->GetId() == OMNI_VARCHAR) {
                SetText({str, size});
            } else if (type_->GetId() == OMNI_DECIMAL64 || type_->GetId() == OMNI_DECIMAL128) {
                SetDecimal({str, size});
            }
        }
        return true;
    }

    bool RawNumber(const char *str, rapidjson::SizeType size, bool)
    {
        if (writer_) return writer_->RawValue(str, size, rapidjson::kNumberType);
        if (depth_ != 1 || !field_) return true;
        const std::string_view token(str, size);
        switch (type_->GetId()) {
            case OMNI_VARCHAR: SetText(token); break;
            case OMNI_BYTE: StoreInteger<int8_t>(field_, row_, token); break;
            case OMNI_SHORT: StoreInteger<int16_t>(field_, row_, token); break;
            case OMNI_INT: StoreInteger<int32_t>(field_, row_, token); break;
            case OMNI_LONG: StoreInteger<int64_t>(field_, row_, token); break;
            case OMNI_FLOAT:
            case OMNI_DOUBLE: {
                rapidjson::Document number;
                number.Parse<rapidjson::kParseFullPrecisionFlag>(str, size);
                if (number.IsNumber()) {
                    if (type_->GetId() == OMNI_FLOAT) {
                        Store(field_, row_, number.GetFloat());
                    } else {
                        Store(field_, row_, number.GetDouble());
                    }
                }
                break;
            }
            case OMNI_DECIMAL64:
            case OMNI_DECIMAL128: SetDecimal(token); break;
            default: break;
        }
        return true;
    }

private:
    void SetText(std::string_view value)
    {
        static_cast<Vector<LargeStringContainer<std::string_view>> *>(field_)->SetValue(row_, value);
        field_->SetNotNull(row_);
    }

    void SetDecimal(std::string_view token)
    {
        const auto &dt = static_cast<const DecimalDataType &>(*type_);
        int128_t value;
        if (ParseDecimalRoundUp(token, dt.GetPrecision(), dt.GetScale(), value) == OpStatus::SUCCESS) {
            if (dt.GetId() == OMNI_DECIMAL64) {
                Store(field_, row_, static_cast<int64_t>(value));
            } else {
                Store(field_, row_, Decimal128(value));
            }
        }
    }

    bool Begin(bool object)
    {
        if (depth_ == 0) {
            rootObject_ = object;
        } else if (depth_ == 1 && field_ && type_->GetId() == OMNI_VARCHAR) {
            buffer_.Clear();
            writer_ = std::make_unique<Writer>(buffer_);
        }
        ++depth_;
        return !writer_ || (object ? writer_->StartObject() : writer_->StartArray());
    }

    bool End(bool object)
    {
        --depth_;
        if (writer_) {
            if (object) writer_->EndObject();
            else writer_->EndArray();
            if (depth_ == 1) {
                SetText({buffer_.GetString(), buffer_.GetSize()});
                writer_.reset();
            }
        }
        return true;
    }

    using Writer = rapidjson::Writer<rapidjson::StringBuffer>;
    const RowType &schema_;
    RowVector &result_;
    int row_;
    int depth_ = 0;
    bool rootObject_ = false;
    BaseVector *field_ = nullptr;
    const DataType *type_ = nullptr;
    rapidjson::StringBuffer buffer_;
    std::unique_ptr<Writer> writer_;
};
}

void FromJsonFunction::ParseJsonToRow(const std::string_view &jsonStr, const RowType &rowType,
    RowVector *resultVec, int32_t row) const
{
    rapidjson::MemoryStream stream(jsonStr.data(), jsonStr.size());
    alignas(8) char storage[512];
    using Pool = rapidjson::MemoryPoolAllocator<>;
    Pool pool(storage, sizeof(storage));
    rapidjson::GenericReader<rapidjson::UTF8<>, rapidjson::UTF8<>, Pool> reader(&pool);
    RowHandler handler(rowType, *resultVec, row);
    if (!reader.Parse<rapidjson::kParseNumbersAsStringsFlag>(stream, handler)) {
        if (reader.GetParseErrorCode() == rapidjson::kParseErrorDocumentEmpty) {
            resultVec->SetNull(row);
            return;
        }
        // Discard fields already written before a malformed suffix.
        for (size_t i = 0; i < rowType.Size(); ++i) {
            resultVec->ChildAt(i)->SetNull(row);
        }
    }
    resultVec->SetNotNull(row);
}

std::string_view FromJsonFunction::GetStringValue(BaseVector *vector, int32_t row) const
{
    switch (vector->GetEncoding()) {
        case OMNI_FLAT: {
            auto *stringVector = static_cast<Vector<LargeStringContainer<std::string_view>> *>(vector);
            return stringVector->GetValue(row);
        }
        case OMNI_DICTIONARY: {
            auto *dictVector =
                static_cast<Vector<DictionaryContainer<std::string_view, LargeStringContainer>> *>(vector);
            return dictVector->GetValue(row);
        }
        case OMNI_ENCODING_CONST: {
            auto *constVector = static_cast<ConstVector<std::string_view> *>(vector);
            return constVector->GetConstValue();
        }
        default:
            OMNI_THROW("FromJsonFunction Error:", "Unsupported encoding type");
    }
}

}
