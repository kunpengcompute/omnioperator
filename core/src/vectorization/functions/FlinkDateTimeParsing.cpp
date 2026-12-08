/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Default Flink SQL timestamp parsing and legacy calendar conversion.
 */

#include "FlinkDateTimeParsing.h"

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>
#include <unicode/smpdtfmt.h>
#include <unicode/simpletz.h>
#include <unicode/uchar.h>

#include "SparkDateTimeFormat.h"
#include "type/Timestamp.h"
#include "type/TimestampConversion.h"
#include "type/date32.h"

namespace omniruntime::vectorization::datetime {
namespace {

constexpr int64_t FIRST_JAVA_ZONE_TRANSITION_MILLIS = -2208988800000LL; // 1900-01-01T00:00Z
constexpr char LEGACY_PATTERN[] = "yyyy-MM-dd HH:mm:ss";
constexpr int32_t POWERS_OF_TEN[] = {1, 10, 100, 1000, 10000, 100000, 1000000};

bool Consume(std::string_view &input, char delimiter)
{
    if (input.empty() || input.front() != delimiter) {
        return false;
    }
    input.remove_prefix(1);
    return true;
}

int32_t ReadDigits(std::string_view &input, size_t &count, size_t limit)
{
    int32_t value = 0;
    for (count = 0; count < limit && !input.empty() && input.front() >= '0' && input.front() <= '9'; ++count) {
        value = value * 10 + input.front() - '0';
        input.remove_prefix(1);
    }
    return value;
}

int32_t ReadField(std::string_view &input, int32_t fallback)
{
    size_t count;
    const auto value = ReadDigits(input, count, 2);
    return count == 0 ? fallback : value;
}

bool ConsumeOffset(std::string_view &input, char symbol, size_t width)
{
    if (symbol == 'X' && Consume(input, 'Z')) {
        return width <= 5;
    }
    if (!Consume(input, '+') && !Consume(input, '-')) {
        return false;
    }
    size_t digits;
    const auto hour = ReadDigits(input, digits, 2);
    if (digits != 2 || hour > 23 || width > 5) {
        return false;
    }
    if (width == 1) {
        return ReadDigits(input, digits, 2) <= 59 && digits != 1;
    }
    const bool colon = width % 2 != 0;
    if (colon && !Consume(input, ':')) {
        return false;
    }
    if (ReadDigits(input, digits, 2) > 59 || digits != 2) {
        return false;
    }
    if (width == 4 || (width == 5 && Consume(input, ':'))) {
        return ReadDigits(input, digits, 2) <= 59 && (digits == 2 || (width == 4 && digits == 0));
    }
    return true;
}

struct TimestampFields {
    // Year, month, day, hour, minute, second, nanos.
    std::array<int32_t, 7> values{1970, 1, 1, 0, 0, 0, 0};
    uint8_t present{0};

    bool Set(size_t field, int32_t value)
    {
        const uint8_t mask = 1u << field;
        if ((present & mask) && values[field] != value) {
            return false;
        }
        present |= mask;
        values[field] = value;
        return true;
    }
};

struct TimestampToken {
    char symbol;
    size_t length;
    size_t end;
};

struct TimestampPattern {
    std::vector<TimestampToken> tokens;
    bool supported{true};
    bool valid{true};
};

TimestampPattern CompileTimestampPattern(std::string_view pattern)
{
    TimestampPattern result;
    std::vector<size_t> optionalStarts;
    bool quoted = false;
    for (size_t i = 0; i < pattern.size();) {
        const char symbol = pattern[i++];
        if (symbol == '\'') {
            if (i < pattern.size() && pattern[i] == '\'') {
                result.tokens.push_back({'\'', 0, 0});
                ++i;
            } else {
                quoted = !quoted;
            }
            continue;
        }
        if (quoted) {
            result.tokens.push_back({symbol, 0, 0});
            continue;
        }
        if (symbol == '[') {
            optionalStarts.push_back(result.tokens.size());
            result.tokens.push_back({symbol, 1, 0});
            if (optionalStarts.size() > 32) {
                return {{}, false, false};
            }
        } else if (symbol == ']') {
            if (optionalStarts.empty()) {
                return {{}, false, false};
            }
            result.tokens[optionalStarts.back()].end = result.tokens.size();
            optionalStarts.pop_back();
        } else if ((symbol >= 'A' && symbol <= 'Z') || (symbol >= 'a' && symbol <= 'z')) {
            size_t length = 1;
            while (i < pattern.size() && pattern[i] == symbol) {
                ++i;
                ++length;
            }
            if (std::string_view("GuyDMLdgQqYwWEecFaBhKkHmsSAnNVzOXxZp").find(symbol) == std::string_view::npos ||
                (symbol == 'S' && length > 9) || ((symbol == 'X' || symbol == 'x') && length > 5)) {
                return {{}, false, false};
            }
            if (std::string_view("yuMLdHmsSXx").find(symbol) == std::string_view::npos ||
                ((symbol == 'M' || symbol == 'L') && length > 2)) {
                result.supported = false;
            }
            result.tokens.push_back({symbol, length, 0});
        } else {
            if (symbol == '{' || symbol == '}' || symbol == '#') {
                return {{}, false, false};
            }
            result.tokens.push_back({symbol, 0, 0});
        }
    }
    for (auto start : optionalStarts) {
        result.tokens[start].end = result.tokens.size();
    }
    result.valid = !quoted;
    return result;
}

bool ParseTimestampTokens(const std::vector<TimestampToken> &tokens, size_t begin, size_t end,
    std::string_view &input, TimestampFields &fields)
{
    for (size_t i = begin; i < end; ++i) {
        const auto &token = tokens[i];
        if (token.length == 0) {
            if (!Consume(input, token.symbol)) {
                return false;
            }
        } else if (token.symbol == '[') {
            auto optionalInput = input;
            auto optionalFields = fields;
            if (ParseTimestampTokens(tokens, i + 1, token.end, optionalInput, optionalFields)) {
                input = optionalInput;
                fields = optionalFields;
            }
            i = token.end - 1;
        } else if (token.symbol == 'X' || token.symbol == 'x') {
            if (!ConsumeOffset(input, token.symbol, token.length)) {
                return false;
            }
        } else {
            size_t field;
            switch (token.symbol) {
                case 'y': case 'u': field = 0; break;
                case 'M': case 'L': field = 1; break;
                case 'd': field = 2; break;
                case 'H': field = 3; break;
                case 'm': field = 4; break;
                case 's': field = 5; break;
                default: field = 6; break;
            }
            const bool negative = field == 0 && token.symbol == 'u' && Consume(input, '-');
            const bool extended = field == 0 && token.length >= 4 && Consume(input, '+');
            size_t digits;
            const size_t maxDigits = field == 0 && (extended || token.length == 1) ? 9 :
                (token.length == 1 && field != 6 ? 2 : token.length);
            auto value = ReadDigits(input, digits, std::min(maxDigits, size_t{9}));
            if (digits < token.length || (extended && digits == token.length)) {
                return false;
            }
            if (field == 0 && token.length == 2) {
                value += 2000;
            }
            if (field == 6) {
                for (size_t j = digits; j < 9; ++j) {
                    value *= 10;
                }
            }
            if (!fields.Set(field, negative ? -value : value)) {
                return false;
            }
        }
    }
    return true;
}

std::optional<int64_t> TimestampMillis(int32_t year, int32_t month, int32_t day,
    int32_t hour, int32_t minute, int32_t second, int32_t millis)
{
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 24 || minute > 59 || second > 59 ||
        (hour == 24 && (minute || second || millis))) {
        return std::nullopt;
    }
    // The SMART resolver clamps a day of 1..31 to the end of its month.
    const auto cycles = (year - 1970) / type::util::kYearInterval;
    const auto calendarYear = year - cycles * type::util::kYearInterval;
    const auto *daysPerMonth = type::Date32::IsLeapYear(year) ? type::LEAP_YEAR_OF_DAYS : type::NORMAL_YEAR_OF_DAYS;
    int64_t days;
    if (!type::Date32::DaysSinceEpochFromDate(calendarYear, month, std::min(day, daysPerMonth[month]), days)) {
        return std::nullopt;
    }
    days += static_cast<int64_t>(cycles) * type::util::kDaysPerYearInterval;
    const auto timeOfDay = ((hour * 60 + minute) * 60 + second) * 1000 + millis;
    const auto timestamp = static_cast<__int128>(days) * Timestamp::kSecondsInDay * 1000 + timeOfDay;
    if (timestamp < std::numeric_limits<int64_t>::min() || timestamp > std::numeric_limits<int64_t>::max()) {
        return std::nullopt;
    }
    return static_cast<int64_t>(timestamp);
}

bool HasLegacyTimestampPrefix(const icu::UnicodeString &input)
{
    // SimpleDateFormat permits whitespace before numbers and matches the literals verbatim.
    constexpr char delimiters[] = {'-', '-', ' ', ':', ':', '\0'};
    int32_t offset = 0;
    for (char delimiter : delimiters) {
        while (input.charAt(offset) == ' ' || input.charAt(offset) == '\t') {
            ++offset;
        }
        if (input.charAt(offset) == '-') {
            ++offset;
        }
        const auto begin = offset;
        while (offset < input.length() && u_isdigit(input.char32At(offset))) {
            offset = input.moveIndex32(offset, 1);
        }
        if (offset == begin || (delimiter != '\0' && input.charAt(offset) != delimiter)) {
            return false;
        }
        if (delimiter != '\0') {
            ++offset;
        }
    }
    return true;
}

bool IsLegacyPatternValid(std::string_view pattern)
{
    bool quoted = false;
    for (size_t i = 0; i < pattern.size(); ++i) {
        const auto symbol = pattern[i];
        if (symbol == '\'') {
            quoted = !quoted;
        } else if (!quoted && ((symbol >= 'a' && symbol <= 'z') || (symbol >= 'A' && symbol <= 'Z'))) {
            if (std::string_view("GyYMLwWDdFEuaHkKhmsSzZX").find(symbol) == std::string_view::npos ||
                (symbol == 'X' && pattern.substr(i, 4) == "XXXX")) {
                return false;
            }
        }
    }
    return !quoted;
}

class LegacyFormatter {
public:
    bool SetFormat(std::string_view zone, std::string_view pattern = LEGACY_PATTERN)
    {
        if (formatter_ && zone == zoneId_ && pattern == pattern_) {
            return true;
        }
        if (!IsLegacyPatternValid(pattern)) {
            return false;
        }
        UErrorCode status = U_ZERO_ERROR;
        auto formatter = std::make_unique<icu::SimpleDateFormat>(
            icu::UnicodeString::fromUTF8(pattern), icu::Locale("en_US"), status);
        if (U_FAILURE(status)) {
            return false;
        }
        formatter->setLenient(true);
        formatter->setBooleanAttribute(UDAT_PARSE_PARTIAL_LITERAL_MATCH, false, status);
        if (U_FAILURE(status)) {
            return false;
        }
        const bool bareOffset = !zone.empty() && (zone.front() == '+' || zone.front() == '-');
        const auto id = icu::UnicodeString::fromUTF8(bareOffset ? std::string_view("GMT") : zone);
        auto timeZone = std::unique_ptr<icu::TimeZone>(icu::TimeZone::createTimeZone(id));
        auto standardZone = std::make_unique<icu::SimpleTimeZone>(timeZone->getRawOffset(), id);
        formatter->setTimeZone(*timeZone);
        pattern_ = pattern;
        zoneId_ = zone;
        formatter_ = std::move(formatter);
        timeZone_ = std::move(timeZone);
        standardZone_ = std::move(standardZone);
        fractionPrefix_ = FindPrefix('S');
        offsetPrefix_ = FindPrefix('X');
        return true;
    }

    std::optional<int64_t> Parse(std::string_view input)
    {
        auto text = icu::UnicodeString::fromUTF8(input);
        if (pattern_ == LEGACY_PATTERN && !HasLegacyTimestampPrefix(text)) {
            return std::nullopt;
        }
        int64_t fraction = 0;
        if (fractionPrefix_.width != 0 && !NormalizeFraction(text, fraction)) {
            return std::nullopt;
        }
        if (offsetPrefix_.width != 0 && !ValidateOffset(text)) {
            return std::nullopt;
        }
        icu::ParsePosition position(0);
        auto millis = formatter_->parse(text, position);
        if (position.getIndex() == 0) {
            return std::nullopt;
        }
        if (offsetPrefix_.width == 0 && millis < FIRST_JAVA_ZONE_TRANSITION_MILLIS) {
            // java.util.TimeZone uses its raw offset before the first supported transition.
            position.setIndex(0);
            formatter_->setTimeZone(*standardZone_);
            const auto standardMillis = formatter_->parse(text, position);
            formatter_->setTimeZone(*timeZone_);
            if (position.getIndex() != 0 && standardMillis < FIRST_JAVA_ZONE_TRANSITION_MILLIS) {
                millis = standardMillis;
            }
        }
        millis += fraction;
        constexpr auto MIN_MILLIS = static_cast<UDate>(std::numeric_limits<int64_t>::min());
        if (!(millis >= MIN_MILLIS && millis < -MIN_MILLIS)) {
            return std::nullopt;
        }
        return static_cast<int64_t>(millis);
    }

    void Format(std::string &result, int64_t millis)
    {
        const bool historical = millis < FIRST_JAVA_ZONE_TRANSITION_MILLIS;
        if (historical) {
            formatter_->setTimeZone(*standardZone_);
        }
        icu::UnicodeString formatted;
        formatter_->format(static_cast<UDate>(millis), formatted);
        if (historical) {
            formatter_->setTimeZone(*timeZone_);
        }
        result.clear();
        formatted.toUTF8String(result);
    }

private:
    struct PatternPrefix {
        size_t width{0};
        bool finalField{false};
        size_t trailingSpaces{0};
        std::unique_ptr<icu::SimpleDateFormat> formatter;

        int32_t ReadOffset(const icu::UnicodeString &text) const
        {
            int32_t offset = 0;
            if (formatter) {
                icu::ParsePosition position(0);
                formatter->parse(text, position);
                offset = position.getIndex();
                if (offset == 0) {
                    return -1;
                }
            }
            // ICU's prefix parser may leave a trailing space unconsumed.
            for (size_t i = 0; i < trailingSpaces; ++i) {
                if (text.charAt(offset) != ' ') {
                    return -1;
                }
                ++offset;
            }
            return offset;
        }
    };

    PatternPrefix FindPrefix(char field) const
    {
        bool quoted = false;
        for (size_t i = 0; i < pattern_.size(); ++i) {
            if (pattern_[i] == '\'') {
                quoted = !quoted;
            } else if (!quoted && pattern_[i] == field) {
                size_t end = i + 1;
                while (end < pattern_.size() && pattern_[end] == field) {
                    ++end;
                }
                auto prefixEnd = i;
                while (prefixEnd != 0 && pattern_[prefixEnd - 1] == ' ') {
                    --prefixEnd;
                }
                PatternPrefix prefix{end - i, end == pattern_.size(), i - prefixEnd, nullptr};
                if (prefixEnd != 0) {
                    UErrorCode status = U_ZERO_ERROR;
                    prefix.formatter = std::make_unique<icu::SimpleDateFormat>(
                        icu::UnicodeString::fromUTF8(std::string_view(pattern_).substr(0, prefixEnd)),
                        icu::Locale("en_US"), status);
                    if (U_FAILURE(status)) {
                        return {};
                    }
                    prefix.formatter->setLenient(true);
                    prefix.formatter->setBooleanAttribute(UDAT_PARSE_PARTIAL_LITERAL_MATCH, false, status);
                    prefix.formatter->setTimeZone(*timeZone_);
                }
                return prefix;
            }
        }
        return {};
    }

    bool NormalizeFraction(icu::UnicodeString &text, int64_t &fraction) const
    {
        auto begin = fractionPrefix_.ReadOffset(text);
        if (begin < 0) {
            return false;
        }
        while (text.charAt(begin) == ' ' || text.charAt(begin) == '\t') {
            ++begin;
        }
        auto offset = begin;
        const bool negative = text.charAt(offset) == '-';
        offset += negative;
        const auto digitsStart = offset;
        while (offset < text.length()) {
            const auto digit = u_charDigitValue(text.char32At(offset));
            if (digit < 0) {
                break;
            }
            fraction = fraction * 10 + digit;
            if (fraction > std::numeric_limits<int32_t>::max()) {
                return false;
            }
            offset = text.moveIndex32(offset, 1);
        }
        if (offset == digitsStart) {
            return false;
        }
        fraction = negative ? -fraction : fraction;
        // SimpleDateFormat interprets S as an integer count of milliseconds.
        text.replace(begin, offset - begin, UNICODE_STRING_SIMPLE("000"));
        return true;
    }

    bool ValidateOffset(icu::UnicodeString &text) const
    {
        const auto start = offsetPrefix_.ReadOffset(text);
        if (start < 0) {
            return false;
        }
        if (text.charAt(start) == 'Z') {
            return true;
        }
        if (text.charAt(start) != '+' && text.charAt(start) != '-') {
            return false;
        }
        const auto digit = [&text](int32_t offset) { return text.charAt(offset) >= '0' && text.charAt(offset) <= '9'; };
        if (!digit(start + 1) || !digit(start + 2)) {
            return false;
        }
        switch (offsetPrefix_.width) {
            case 1:
                // Java's single X consumes hours only, even when minutes follow.
                if (offsetPrefix_.finalField) {
                    text.truncate(start + 3);
                }
                return true;
            case 2:
                return digit(start + 3) && digit(start + 4);
            case 3:
                return text.charAt(start + 3) == ':' && digit(start + 4) && digit(start + 5);
            default:
                return false;
        }
    }

    std::string pattern_;
    std::string zoneId_;
    std::unique_ptr<icu::SimpleDateFormat> formatter_;
    std::unique_ptr<icu::TimeZone> timeZone_;
    std::unique_ptr<icu::SimpleTimeZone> standardZone_;
    PatternPrefix fractionPrefix_;
    PatternPrefix offsetPrefix_;
};

} // namespace

std::optional<int64_t> ParseFlinkTimestamp(std::string_view input)
{
    const bool extendedYear = Consume(input, '+');
    size_t yearDigits;
    const auto year = ReadDigits(input, yearDigits, extendedYear ? 9 : 4);
    if (year <= 0 || yearDigits < (extendedYear ? 5u : 4u) || !Consume(input, '-')) {
        return std::nullopt;
    }
    size_t monthDigits;
    const auto parsedMonth = ReadDigits(input, monthDigits, 2);
    if (!Consume(input, '-')) {
        return std::nullopt;
    }
    if (monthDigits == 0 && !input.empty() && input.front() >= '0' && input.front() <= '9') {
        // With no month digits, a minus followed by a number is parsed as a negative month.
        return std::nullopt;
    }
    const auto month = monthDigits == 0 ? 1 : parsedMonth;
    const auto day = ReadField(input, 1);
    if (month < 1 || month > 12 || day < 1 || day > 31) {
        return std::nullopt;
    }

    int32_t hour = 0;
    int32_t minute = 0;
    int32_t second = 0;
    int32_t millis = 0;
    if (Consume(input, ' ')) {
        hour = ReadField(input, 0);
        if (!Consume(input, ':')) {
            return std::nullopt;
        }
        minute = ReadField(input, 0);
        if (!Consume(input, ':')) {
            return std::nullopt;
        }
        second = ReadField(input, 0);
        if (Consume(input, '.')) {
            size_t fractionDigits;
            const auto fraction = ReadDigits(input, fractionDigits, 9);
            if (hour == 24 && fraction != 0) {
                return std::nullopt;
            }
            millis = fractionDigits < 3 ? fraction * POWERS_OF_TEN[3 - fractionDigits] :
                fraction / POWERS_OF_TEN[fractionDigits - 3];
        }
    }
    if (!input.empty()) {
        return std::nullopt;
    }
    return TimestampMillis(year, month, day, hour, minute, second, millis);
}

std::optional<int64_t> ParseFlinkTimestamp(std::string_view input, std::string_view pattern)
{
    thread_local std::string lastPattern;
    thread_local TimestampPattern compiled;
    if (pattern != lastPattern) {
        compiled = CompileTimestampPattern(pattern);
        lastPattern = pattern;
    }
    if (!compiled.valid) {
        return std::nullopt;
    }
    if (compiled.supported) {
        auto remaining = input;
        TimestampFields fields;
        if (ParseTimestampTokens(compiled.tokens, 0, compiled.tokens.size(), remaining, fields) && remaining.empty()) {
            const auto &[year, month, day, hour, minute, second, nanos] = fields.values;
            if (year <= 0 && pattern.find('u') == std::string_view::npos) {
                return std::nullopt;
            }
            if (hour != 24 || nanos == 0) {
                if (auto parsed = TimestampMillis(year, month, day, hour, minute, second, nanos / 1000000)) {
                    return parsed;
                }
            }
        }
    } else {
        const auto fallbackPattern = CompileParseFormat(pattern, false);
        int64_t micros;
        if (ParseDateTimeString(input, fallbackPattern, micros)) {
            return micros / 1000 - (micros % 1000 < 0);
        }
    }
    // The Java implementation tries a JDBC-style date or timestamp after a pattern mismatch.
    // A sub-millisecond fraction from that fallback is truncated to the native millis precision.
    while (!input.empty() && static_cast<unsigned char>(input.front()) <= ' ') {
        input.remove_prefix(1);
    }
    while (!input.empty() && static_cast<unsigned char>(input.back()) <= ' ') {
        input.remove_suffix(1);
    }
    if (input.size() < 8 || input[4] != '-') {
        return std::nullopt;
    }
    return ParseFlinkTimestamp(input);
}

std::optional<int64_t> ParseFlinkLegacyTimestamp(std::string_view input, std::string_view zone)
{
    if (input.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        return std::nullopt;
    }
    thread_local LegacyFormatter parser;
    return parser.SetFormat(zone) ? parser.Parse(input) : std::nullopt;
}

std::optional<int64_t> ParseFlinkLegacyTimestamp(
    std::string_view input, std::string_view zone, std::string_view pattern)
{
    if (pattern == LEGACY_PATTERN) {
        return ParseFlinkLegacyTimestamp(input, zone);
    }
    if (input.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        return std::nullopt;
    }
    thread_local LegacyFormatter parser;
    if (!parser.SetFormat(zone, pattern)) {
        throw std::invalid_argument("Invalid UNIX_TIMESTAMP format");
    }
    return parser.Parse(input);
}

bool FormatFlinkLegacyTimestamp(std::string &result, int64_t millis, std::string_view zone)
{
    thread_local LegacyFormatter formatter;
    if (!formatter.SetFormat(zone)) {
        return false;
    }
    formatter.Format(result, millis);
    return true;
}

} // namespace omniruntime::vectorization::datetime
