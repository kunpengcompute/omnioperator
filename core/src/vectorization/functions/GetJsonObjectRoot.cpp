/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: get_json_object root path extraction
 */

#include "GetJsonObject.h"
#include "codegen/functions/dtoa.h"
#include "rapidjson/memorystream.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "util/relaxed_json.h"
#include <cstring>

namespace omniruntime::vectorization {
namespace {
using Pool = rapidjson::MemoryPoolAllocator<>;
// Spark reads the first JSON value. Stream it directly to a compact writer:
// a root string is returned unquoted, while nested strings stay JSON strings.
using RootBuffer = rapidjson::GenericStringBuffer<rapidjson::UTF8<>, Pool>;
class RootWriter : public rapidjson::Writer<RootBuffer, rapidjson::UTF8<>, rapidjson::UTF8<>, Pool> {
    using Base = rapidjson::Writer<RootBuffer, rapidjson::UTF8<>, rapidjson::UTF8<>, Pool>;
public:
    RootWriter(RootBuffer &buffer, Pool &pool) : Base(buffer, &pool, 8) {}

    bool RawNumber(const char *str, rapidjson::SizeType size, bool)
    {
        std::string_view token(str, size);
        if (token.find_first_of(".eE") == token.npos) {
            return token == "-0" ? RawValue("0", 1, rapidjson::kNumberType)
                                 : RawValue(str, size, rapidjson::kNumberType);
        }
        rapidjson::Document number;
        number.Parse<rapidjson::kParseFullPrecisionFlag>(str, size);
        if (number.HasParseError() || !number.IsNumber()) {
            return false;
        }
        char buffer[32];
        auto length = codegen::function::DoubleToString::DoubleToStringConverter(number.GetDouble(), buffer);
        return RawValue(buffer, length, rapidjson::kNumberType);
    }

    bool String(const char *str, rapidjson::SizeType size, bool copy)
    {
        if (level_stack_.Empty()) {
            std::memcpy(os_->Push(size), str, size);
            return true;
        }
        return Base::String(str, size, copy);
    }
};

// Jackson's UTF-8 generator writes supplementary characters as UTF-16 escapes.
static void EscapeSupplementary(std::string_view &value, std::string &out)
{
    size_t i = 0;
    while (i + 3 < value.size()) {
        if (static_cast<unsigned char>(value[i]) < 0xf0) {
            ++i;
            continue;
        }
        rapidjson::StringStream stream(value.data() + i);
        unsigned code;
        if (!rapidjson::UTF8<>::Decode(stream, &code)) {
            ++i;
            continue;
        }
        out.append(value.data(), i);
        json::AppendUnicodeEscape(out, 0xd800 + ((code - 0x10000) >> 10));
        json::AppendUnicodeEscape(out, 0xdc00 + (code & 0x3ff));
        value.remove_prefix(i + 4);
        i = 0;
    }
    if (!out.empty()) {
        out.append(value);
        value = out;
    }
}

static bool WriteRoot(std::string_view input, Vector<LargeStringContainer<std::string_view>> *result, int32_t row)
{
    if (input.empty()) {
        return false;
    }
    alignas(8) char storage[2048];
    Pool pool(storage, sizeof(storage));
    rapidjson::GenericReader<rapidjson::UTF8<>, rapidjson::UTF8<>, Pool> reader(&pool);
    rapidjson::MemoryStream stream(input.data(), input.size());
    RootBuffer buffer(&pool);
    RootWriter writer(buffer, pool);
    constexpr unsigned flags = rapidjson::kParseNumbersAsStringsFlag | rapidjson::kParseStopWhenDoneFlag |
        rapidjson::kParseIterativeFlag | rapidjson::kParseValidateEncodingFlag;
    if (!reader.Parse<flags>(stream, writer)) {
        return false;
    }
    std::string_view value(buffer.GetString(), buffer.GetSize());
    std::string escaped;
    size_t first = input.find_first_not_of(" \r\n\t");
    if (first != input.npos && (input[first] == '{' || input[first] == '[')) {
        EscapeSupplementary(value, escaped);
    }
    result->SetValue(row, value);
    result->SetNotNull(row);
    return true;
}
} // namespace

void GetJsonObjectFunction::ProcessRoot(std::string_view json, Vector<LargeStringContainer<std::string_view>> *result,
    int32_t row)
{
    if (WriteRoot(json, result, row)) {
        return;
    }
    if (!json::RetryRelaxedJson(json, [&](std::string_view text) { return WriteRoot(text, result, row); })) {
        result->SetNull(row);
    }
}
} // namespace omniruntime::vectorization
