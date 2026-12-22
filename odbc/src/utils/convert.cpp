#include "convert.h"
#include "sql_type_map.h"
#include "util.h"

#include <src/library/decimal/yql_decimal.h>
#include <ydb-cpp-sdk/client/types/exceptions/exceptions.h>
#include <util/charset/wide.h>
#include <util/charset/utf8.h>
#include <util/datetime/base.h>
#include <util/string/cast.h>
#include <util/string/hex.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <sstream>
#include <iomanip>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace NYdb::NOdbc {
namespace {

thread_local const char* LastConvertSqlState = nullptr;

SQLRETURN Error(const char* state = nullptr) {
    LastConvertSqlState = state;
    return SQL_ERROR;
}

template <typename To, typename From>
std::optional<To> CheckedInteger(From value) {
    if (!std::in_range<To>(value)) {
        Error("22003");
        return std::nullopt;
    }
    return static_cast<To>(value);
}

template <typename To>
std::optional<To> ReadInteger(const TBoundParam& param) {
    if (!param.ParameterValuePtr) {
        return std::nullopt;
    }
    const auto value = VisitCInteger(param.ValueType, [&](auto type) {
        using T = typename decltype(type)::type;
        return CheckedInteger<To>(*static_cast<const T*>(param.ParameterValuePtr));
    });
    return value ? *value : std::nullopt;
}

template <typename To>
std::optional<To> NarrowReal(double value) {
    if (std::isfinite(value) && std::abs(value) > std::numeric_limits<To>::max()) {
        Error("22003");
        return std::nullopt;
    }
    return static_cast<To>(value);
}

template <typename To>
std::optional<To> ReadReal(const TBoundParam& param) {
    if (!param.ParameterValuePtr) {
        return std::nullopt;
    }
    if (param.ValueType == SQL_C_FLOAT) {
        return static_cast<To>(*static_cast<const SQLREAL*>(param.ParameterValuePtr));
    }
    if (param.ValueType == SQL_C_DOUBLE) {
        return NarrowReal<To>(*static_cast<const SQLDOUBLE*>(param.ParameterValuePtr));
    }
    return std::nullopt;
}

std::optional<std::string> ReadBytes(const TBoundParam& param) {
    if (!param.ParameterValuePtr) {
        return std::nullopt;
    }
    const char* data = static_cast<const char*>(param.ParameterValuePtr);
    if (!param.StrLenOrIndPtr && param.ValueType == SQL_C_BINARY && param.BufferLength > 0) {
        const auto* end = static_cast<const char*>(std::memchr(data, 0, param.BufferLength));
        return std::string(data, end ? end - data : param.BufferLength);
    }
    SQLLEN length = param.StrLenOrIndPtr ? *param.StrLenOrIndPtr : SQL_NTS;
    if (length == SQL_NTS) {
        return std::string(data);
    }
    if (length < 0) {
        length = param.BufferLength;
    }
    if (length < 0) {
        return std::nullopt;
    }
    return std::string(data, static_cast<size_t>(length));
}

std::optional<std::string> ReadCharacterText(const TBoundParam& param) {
    if (param.ValueType == SQL_C_CHAR) {
        return ReadBytes(param);
    }
    if (param.ValueType != SQL_C_WCHAR || !param.ParameterValuePtr) {
        return std::nullopt;
    }
    const SQLLEN length = param.StrLenOrIndPtr ? *param.StrLenOrIndPtr : SQL_NTS;
    if (length == SQL_NTS) {
        return GetString(static_cast<SQLWCHAR*>(param.ParameterValuePtr), SQL_NTS);
    }
    if (length < 0 || length % static_cast<SQLLEN>(sizeof(SQLWCHAR))) {
        Error("22018");
        return std::nullopt;
    }
    return DecodeWideString({static_cast<const SQLWCHAR*>(param.ParameterValuePtr),
                             static_cast<size_t>(length) / sizeof(SQLWCHAR)});
}

std::optional<std::string> NormalizeIntegerText(std::string_view text, const char* rangeState,
                                                bool* truncated) {
    std::string digits(text);
    int exponent = 0;
    bool largeExponent = false;
    const auto e = digits.find_first_of("eE");
    if (e != std::string::npos) {
        const char* begin = digits.data() + e + 1;
        const char* end = digits.data() + digits.size();
        const bool negative = begin != end && *begin == '-';
        if (begin != end && (*begin == '+' || *begin == '-')) ++begin;
        if (begin == end || !std::isdigit(static_cast<unsigned char>(*begin))) {
            Error("22018");
            return std::nullopt;
        }
        const auto parsed = std::from_chars(begin, end, exponent);
        if (parsed.ptr != end || parsed.ec == std::errc::invalid_argument) {
            Error("22018");
            return std::nullopt;
        }
        largeExponent = parsed.ec == std::errc::result_out_of_range;
        if (negative) exponent = -exponent;
        digits.resize(e);
    }
    const auto dot = digits.find('.');
    const auto fraction = dot == std::string::npos ? 0 : digits.size() - dot - 1;
    if (dot != std::string::npos) digits.erase(dot, 1);
    const size_t sign = digits.starts_with('-') ? 1 : 0;
    if (digits.size() == sign || !std::all_of(digits.begin() + sign, digits.end(), [](unsigned char ch) { return std::isdigit(ch); })) {
        Error("22018");
        return std::nullopt;
    }
    const auto first = digits.find_first_not_of('0', sign);
    if (first == std::string::npos) return "0";
    digits.erase(sign, first - sign);
    const int64_t shift = static_cast<int64_t>(exponent) - static_cast<int64_t>(fraction);
    if (largeExponent || shift > 20) {
        Error(rangeState);
        return std::nullopt;
    }
    if (shift < 0) {
        const size_t size = digits.size() - std::min<size_t>(digits.size() - sign, -shift);
        const bool discarded = digits.find_first_not_of('0', size) != std::string::npos;
        if (truncated) {
            *truncated = discarded;
        } else if (discarded) {
            Error(rangeState);
            return std::nullopt;
        }
        if (size == sign) {
            return "0";
        }
        digits.resize(size);
    } else {
        digits.append(static_cast<size_t>(shift), '0');
    }
    return digits;
}

template <std::integral T>
std::string FixedDecimal(T value) {
    return std::to_string(value);
}

template <std::floating_point T>
std::string FixedDecimal(T value) {
    // The shortest fixed representation of a double needs up to 327 bytes.
    char text[336];
    const auto [end, error] = std::to_chars(text, text + sizeof(text), value, std::chars_format::fixed);
    return error == std::errc{} ? std::string(text, end) : std::string{};
}

std::string ReadNumericStruct(const SQL_NUMERIC_STRUCT& numeric) {
    unsigned __int128 magnitude = 0;
    for (size_t i = 0; i < SQL_MAX_NUMERIC_LEN; ++i) {
        magnitude |= static_cast<unsigned __int128>(numeric.val[i]) << (i * 8);
    }
    std::string digits;
    do {
        digits.push_back(static_cast<char>('0' + magnitude % 10));
        magnitude /= 10;
    } while (magnitude);
    std::reverse(digits.begin(), digits.end());
    const int scale = numeric.scale;
    if (scale < 0) {
        digits.append(static_cast<size_t>(-scale), '0');
    } else if (scale > 0) {
        if (digits.size() <= static_cast<size_t>(scale)) {
            digits.insert(0, static_cast<size_t>(scale) + 1 - digits.size(), '0');
        }
        digits.insert(digits.size() - static_cast<size_t>(scale), 1, '.');
    }
    if (numeric.sign == 0 && digits != "0") {
        digits.insert(digits.begin(), '-');
    }
    return digits;
}

std::string FormatInstant(TInstant value, const char* format, bool fraction);

std::optional<std::string> ReadText(const TBoundParam& param, bool decimal = false) {
    if (!param.ParameterValuePtr) {
        return std::nullopt;
    }
    if (auto text = ReadCharacterText(param)) {
        return text;
    }
    if (param.ValueType == SQL_C_NUMERIC) {
        return ReadNumericStruct(*static_cast<const SQL_NUMERIC_STRUCT*>(param.ParameterValuePtr));
    }
    if (const auto value = VisitCInteger(param.ValueType, [&](auto type) {
            return std::to_string(*static_cast<const typename decltype(type)::type*>(param.ParameterValuePtr));
        })) {
        return value;
    }
    if (param.ValueType == SQL_C_TYPE_DATE || param.ValueType == SQL_C_DATE
        || param.ValueType == SQL_C_TYPE_TIMESTAMP || param.ValueType == SQL_C_TIMESTAMP) {
        const bool date = param.ValueType == SQL_C_TYPE_DATE || param.ValueType == SQL_C_DATE;
        SQL_TIMESTAMP_STRUCT value{};
        if (date) {
            const auto& v = *static_cast<const SQL_DATE_STRUCT*>(param.ParameterValuePtr);
            value = {v.year, v.month, v.day, 0, 0, 0, 0};
        } else {
            value = *static_cast<const SQL_TIMESTAMP_STRUCT*>(param.ParameterValuePtr);
        }
        if (value.year < 1 || value.year > 9999 || value.month > 12 || value.day > 31
            || !std::chrono::year_month_day(std::chrono::year(value.year),
                std::chrono::month(value.month), std::chrono::day(value.day)).ok()
            || value.hour > 23 || value.minute > 59 || value.second > 59 || value.fraction >= 1000000000U) {
            Error("22008");
            return std::nullopt;
        }
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "%04d-%02u-%02u %02u:%02u:%02u",
            value.year, value.month, value.day, value.hour, value.minute, value.second);
        std::string text(buffer, date ? 10 : 19);
        if (value.fraction) {
            char suffix[11];
            std::snprintf(suffix, sizeof(suffix), ".%09u", value.fraction);
            text += suffix;
            while (text.back() == '0') text.pop_back();
        }
        return text;
    }
    if (param.ValueType == SQL_C_TYPE_TIME || param.ValueType == SQL_C_TIME) {
        const auto time = *static_cast<const SQL_TIME_STRUCT*>(param.ParameterValuePtr);
        if (time.hour > 23 || time.minute > 59 || time.second > 59) {
            Error("22008");
            return std::nullopt;
        }
        char text[32];
        std::snprintf(text, sizeof(text), "%02u:%02u:%02u", time.hour, time.minute, time.second);
        return text;
    }
    if (param.ValueType == SQL_C_FLOAT || param.ValueType == SQL_C_DOUBLE) {
        if (decimal) {
            return param.ValueType == SQL_C_DOUBLE
                ? FixedDecimal(*static_cast<const SQLDOUBLE*>(param.ParameterValuePtr))
                : FixedDecimal(*static_cast<const SQLREAL*>(param.ParameterValuePtr));
        }
        const auto text = param.ValueType == SQL_C_FLOAT
            ? FloatToString(*static_cast<const SQLREAL*>(param.ParameterValuePtr))
            : FloatToString(*static_cast<const SQLDOUBLE*>(param.ParameterValuePtr));
        return std::string(text.data(), text.size());
    }
    return std::nullopt;
}

std::string FormatDecimalText(const TDecimalValue& decimal) {
    std::string text = decimal.ToString();
    if (text == "nan" || text == "inf" || text == "-inf") {
        return text;
    }
    const size_t point = text.find('.');
    const size_t fraction = point == std::string::npos ? 0 : text.size() - point - 1;
    if (decimal.DecimalType_.Scale > fraction) {
        if (point == std::string::npos) {
            text.push_back('.');
        }
        text.append(decimal.DecimalType_.Scale - fraction, '0');
    }
    return text;
}

using TSqlTime = std::chrono::sys_time<std::chrono::microseconds>;

std::optional<SQL_TIMESTAMP_STRUCT> ParseTemporalText(std::string text, bool timeOnly, bool allowTimeOnly = true) {
    unsigned fraction = 0;
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) { Error("22018"); return std::nullopt; }
    text.erase(text.find_last_not_of(" \t\r\n") + 1);
    text.erase(0, first);
    if (text.size() >= 8 && text[2] == ':' && text[5] == ':') {
        if (!allowTimeOnly) {
            Error("22018");
            return std::nullopt;
        }
        text = (timeOnly ? "1970-01-01T" : FormatInstant(TInstant::Now(), "%Y-%m-%dT", false)) + text;
    }
    std::tm parts = {};
    std::istringstream input(text);
    const auto next = [&] { return input.eof() ? EOF : input.peek(); };
    input >> std::get_time(&parts, "%Y-%m-%d");
    if (!input.fail() && next() != EOF && (next() == 'T' || next() == ' ')) {
        input.get();
        input >> std::get_time(&parts, "%H:%M:%S");
    } else if (timeOnly) {
        Error("22018"); return std::nullopt;
    }
    if (input.fail()) { Error("22018"); return std::nullopt; }
    if (next() == '.') {
        input.get();
        unsigned digits = 0;
        while (next() >= '0' && next() <= '9') {
            const unsigned digit = input.get() - '0';
            if (digits < 9) fraction = fraction * 10 + digit;
            else if (digit != 0) { Error("22008"); return std::nullopt; }
            ++digits;
        }
        if (!digits) { Error("22018"); return std::nullopt; }
        while (digits++ < 9) fraction *= 10;
    }
    if (next() == 'Z') input.get();
    if (next() != EOF) { Error("22018"); return std::nullopt; }
    return SQL_TIMESTAMP_STRUCT{static_cast<SQLSMALLINT>(parts.tm_year + 1900),
        static_cast<SQLUSMALLINT>(parts.tm_mon + 1), static_cast<SQLUSMALLINT>(parts.tm_mday),
        static_cast<SQLUSMALLINT>(parts.tm_hour), static_cast<SQLUSMALLINT>(parts.tm_min),
        static_cast<SQLUSMALLINT>(parts.tm_sec), fraction};
}

std::optional<TSqlTime> ReadTemporal(const TBoundParam& param, EParamType type) {
    if (!param.ParameterValuePtr) return std::nullopt;
    const bool date = type == EParamType::Date || type == EParamType::Date32;
    const bool time = type == EParamType::Datetime && param.ParameterType != SQL_TYPE_TIMESTAMP
        && param.ParameterType != SQL_TIMESTAMP;
    int year = 1970;
    unsigned month = 1, day = 1, hour = 0, minute = 0, second = 0, fraction = 0;
    if (param.ValueType == SQL_C_CHAR || param.ValueType == SQL_C_WCHAR) {
        const auto text = ReadCharacterText(param);
        if (!text) return std::nullopt;
        const auto fields = ParseTemporalText(*text, time);
        if (!fields) return std::nullopt;
        year = fields->year; month = fields->month; day = fields->day;
        hour = fields->hour; minute = fields->minute; second = fields->second; fraction = fields->fraction;
        if (time) { year = 1970; month = day = 1; }
    } else if (!time && (param.ValueType == SQL_C_TYPE_DATE || param.ValueType == SQL_C_DATE)) {
        const auto& v = *static_cast<const SQL_DATE_STRUCT*>(param.ParameterValuePtr);
        year = v.year; month = v.month; day = v.day;
    } else if (!date && (param.ValueType == SQL_C_TYPE_TIME || param.ValueType == SQL_C_TIME)) {
        if (!time) {
            // ODBC supplies the current date for TIME -> TIMESTAMP. YDB timestamps are UTC.
            const std::chrono::year_month_day today{std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now())};
            year = int(today.year());
            month = unsigned(today.month());
            day = unsigned(today.day());
        }
        const auto& v = *static_cast<const SQL_TIME_STRUCT*>(param.ParameterValuePtr);
        hour = v.hour; minute = v.minute; second = v.second;
    } else if (!time && (param.ValueType == SQL_C_TYPE_TIMESTAMP || param.ValueType == SQL_C_TIMESTAMP)) {
        const auto& v = *static_cast<const SQL_TIMESTAMP_STRUCT*>(param.ParameterValuePtr);
        year = v.year; month = v.month; day = v.day;
        hour = v.hour; minute = v.minute; second = v.second; fraction = v.fraction;
    } else { Error("22007"); return std::nullopt; }
    const std::chrono::year_month_day civil{std::chrono::year(year), std::chrono::month(month), std::chrono::day(day)};
    if (year < 1 || year > 32767 || !civil.ok() || hour > 23 || minute > 59 || second > 59
        || fraction >= 1000000000) {
        Error("22007"); return std::nullopt;
    }
    if ((date && (hour || minute || second || fraction)) || fraction % 1000
        || ((type == EParamType::Datetime || type == EParamType::Datetime64) && fraction)) {
        Error("22008"); return std::nullopt;
    }
    const auto value = std::chrono::sys_days(civil) + std::chrono::hours(hour) + std::chrono::minutes(minute)
        + std::chrono::seconds(second) + std::chrono::microseconds(fraction / 1000);
    if ((type == EParamType::Date || type == EParamType::Datetime || type == EParamType::Timestamp)
        && (value.time_since_epoch().count() < 0 || year >= 2106)) {
        Error("22008"); return std::nullopt;
    }
    return value;
}

template <typename Copy>
SQLRETURN CopyVariable(SQLLEN size, SQLLEN terminator, SQLLEN unit,
                       SQLPOINTER target, SQLLEN bufferLength, SQLLEN* indicator,
                       SQLLEN* offset, Copy copy) {
    if (offset && *offset < 0) {
        return SQL_NO_DATA;
    }
    const SQLLEN start = offset ? *offset : 0;
    if (start < 0 || start > size || start % unit) {
        return Error("HY090");
    }
    const SQLLEN remaining = size - start;
    SQLLEN copied = 0;
    if (target && bufferLength >= terminator) {
        SQLLEN capacity = bufferLength - terminator;
        capacity -= capacity % unit;
        copied = std::min(remaining, capacity);
        if (copied) {
            copy(target, start, copied);
        }
        if (terminator) {
            std::memset(static_cast<char*>(target) + copied, 0, terminator);
        }
    }
    if (offset) {
        *offset = copied == remaining ? -1 : start + copied;
    }
    if (indicator) {
        *indicator = remaining;
    }
    return target && copied < remaining ? SQL_SUCCESS_WITH_INFO : SQL_SUCCESS;
}

SQLRETURN CopyVariable(const void* data, SQLLEN size, SQLLEN terminator, SQLLEN unit,
                       SQLPOINTER target, SQLLEN bufferLength, SQLLEN* indicator,
                       SQLLEN* offset) {
    return CopyVariable(size, terminator, unit, target, bufferLength, indicator, offset,
        [data](SQLPOINTER destination, SQLLEN start, SQLLEN copied) {
            std::memcpy(destination, static_cast<const char*>(data) + start, copied);
        });
}

template <typename Value>
SQLRETURN WriteScalar(Value value, SQLPOINTER target, SQLLEN* indicator) {
    if (target) {
        *static_cast<Value*>(target) = value;
    }
    if (indicator) {
        *indicator = sizeof(Value);
    }
    return SQL_SUCCESS;
}

template <typename Target, typename Source>
SQLRETURN WriteCheckedInteger(Source value, SQLPOINTER target, SQLLEN* indicator) {
    const auto converted = CheckedInteger<Target>(value);
    return converted ? WriteScalar(*converted, target, indicator) : SQL_ERROR;
}

bool IsUnsignedIntegerTarget(SQLSMALLINT type) {
    return type == SQL_C_UTINYINT || type == SQL_C_USHORT
        || type == SQL_C_ULONG || type == SQL_C_UBIGINT;
}

bool IsIntegerTarget(SQLSMALLINT type) {
    return IsUnsignedIntegerTarget(type) || type == SQL_C_TINYINT || type == SQL_C_STINYINT
        || type == SQL_C_SHORT || type == SQL_C_SSHORT || type == SQL_C_LONG
        || type == SQL_C_SLONG || type == SQL_C_SBIGINT || type == SQL_C_BIT;
}

template <typename Source>
SQLRETURN WriteInteger(Source value, SQLSMALLINT type, SQLPOINTER target, SQLLEN* indicator) {
    if (type == SQL_C_BIT) {
        if (value != 0 && value != 1) {
            return Error("22003");
        }
        return WriteScalar<SQLCHAR>(value != 0, target, indicator);
    }
    return VisitCInteger(type, [&](auto targetType) {
        using T = typename decltype(targetType)::type;
        return WriteCheckedInteger<T>(value, target, indicator);
    }).value_or(SQL_ERROR);
}

SQLRETURN WriteReal(double value, SQLSMALLINT type, SQLPOINTER target, SQLLEN* indicator) {
    if (type == SQL_C_DOUBLE) {
        return WriteScalar<SQLDOUBLE>(value, target, indicator);
    }
    const auto narrowed = NarrowReal<SQLREAL>(value);
    return narrowed ? WriteScalar(*narrowed, target, indicator) : SQL_ERROR;
}

template <typename Integer>
std::optional<Integer> TruncateReal(double value) {
    value = std::trunc(value);
    if (!std::isfinite(value) || value < static_cast<double>(std::numeric_limits<Integer>::lowest())
        || value >= std::ldexp(1.0, std::numeric_limits<Integer>::digits)) {
        Error("22003");
        return std::nullopt;
    }
    return static_cast<Integer>(value);
}

SQLRETURN FinishNumericConversion(SQLRETURN result, bool truncated, SQLLEN* offset) {
    if (result == SQL_SUCCESS) {
        if (offset) {
            *offset = -1;
        }
        if (truncated) {
            LastConvertSqlState = "01S07";
            return SQL_SUCCESS_WITH_INFO;
        }
    }
    return result;
}

std::optional<TSqlTime> GetAsTime(TValueParser& parser, EPrimitiveType type) {
    switch (type) {
        case EPrimitiveType::Date: return TSqlTime(std::chrono::microseconds(parser.GetDate().MicroSeconds()));
        case EPrimitiveType::Datetime: return TSqlTime(std::chrono::microseconds(parser.GetDatetime().MicroSeconds()));
        case EPrimitiveType::Timestamp: return TSqlTime(std::chrono::microseconds(parser.GetTimestamp().MicroSeconds()));
        case EPrimitiveType::Date32: return parser.GetDate32();
        case EPrimitiveType::Datetime64: return parser.GetDatetime64();
        case EPrimitiveType::Timestamp64: return parser.GetTimestamp64();
        case EPrimitiveType::TzDate:
        case EPrimitiveType::TzDatetime:
        case EPrimitiveType::TzTimestamp: {
            std::string value = type == EPrimitiveType::TzDate ? parser.GetTzDate()
                : type == EPrimitiveType::TzDatetime ? parser.GetTzDatetime()
                                                     : parser.GetTzTimestamp();
            // ODBC temporal structs have no time zone. Return the local civil value.
            if (const auto comma = value.find(','); comma != std::string::npos) {
                value.resize(comma);
            }
            TInstant instant;
            if (TInstant::TryParseIso8601(value, instant)) {
                return TSqlTime(std::chrono::microseconds(instant.MicroSeconds()));
            }
            break;
        }
        default: return std::nullopt;
    }
    Error("22007");
    return std::nullopt;
}

SQLRETURN WriteTemporal(TValueParser& parser, EPrimitiveType type, SQLSMALLINT targetType,
                        SQLPOINTER target, SQLLEN* indicator, SQLLEN* offset) {
    if (type == EPrimitiveType::Utf8) {
        const bool date = targetType == SQL_C_TYPE_DATE || targetType == SQL_C_DATE;
        const bool time = targetType == SQL_C_TYPE_TIME || targetType == SQL_C_TIME;
        const auto value = ParseTemporalText(std::string(parser.GetUtf8()), time, !date);
        if (!value) {
            return SQL_ERROR;
        }
        const std::chrono::year_month_day civil{std::chrono::year(value->year),
            std::chrono::month(value->month), std::chrono::day(value->day)};
        if (value->year < 1 || !civil.ok() || value->second > 59) {
            return Error("22018");
        }
        if (date) {
            return FinishNumericConversion(
                WriteScalar(SQL_DATE_STRUCT{value->year, value->month, value->day}, target, indicator),
                value->hour || value->minute || value->second || value->fraction, offset);
        }
        if (time) {
            return FinishNumericConversion(
                WriteScalar(SQL_TIME_STRUCT{value->hour, value->minute, value->second}, target, indicator),
                value->fraction != 0, offset);
        }
        return WriteScalar(*value, target, indicator);
    }
    const auto instant = GetAsTime(parser, type);
    struct tm value = {};
    if (!instant) {
        return SQL_ERROR;
    }
    const auto seconds = std::chrono::floor<std::chrono::seconds>(*instant);
    const time_t epoch = seconds.time_since_epoch().count();
    if (!GmTimeR(&epoch, &value) || value.tm_year + 1900 < 1 || value.tm_year + 1900 > 32767) {
        return Error("22007");
    }
    if (targetType == SQL_C_TYPE_DATE || targetType == SQL_C_DATE) {
        SQL_DATE_STRUCT out{static_cast<SQLSMALLINT>(value.tm_year + 1900),
                            static_cast<SQLUSMALLINT>(value.tm_mon + 1),
                            static_cast<SQLUSMALLINT>(value.tm_mday)};
        return FinishNumericConversion(WriteScalar(out, target, indicator),
            *instant != std::chrono::floor<std::chrono::days>(*instant), offset);
    }
    if (targetType == SQL_C_TYPE_TIME || targetType == SQL_C_TIME) {
        SQL_TIME_STRUCT out{static_cast<SQLUSMALLINT>(value.tm_hour),
                            static_cast<SQLUSMALLINT>(value.tm_min),
                            static_cast<SQLUSMALLINT>(value.tm_sec)};
        return FinishNumericConversion(WriteScalar(out, target, indicator), *instant != seconds, offset);
    }
    SQL_TIMESTAMP_STRUCT out{static_cast<SQLSMALLINT>(value.tm_year + 1900),
                             static_cast<SQLUSMALLINT>(value.tm_mon + 1),
                             static_cast<SQLUSMALLINT>(value.tm_mday),
                             static_cast<SQLUSMALLINT>(value.tm_hour),
                             static_cast<SQLUSMALLINT>(value.tm_min),
                             static_cast<SQLUSMALLINT>(value.tm_sec),
                             static_cast<SQLUINTEGER>((*instant - seconds).count()) * 1000};
    return WriteScalar(out, target, indicator);
}

SQLRETURN WriteNumericStruct(std::string text, SQLPOINTER target, SQLLEN* indicator,
                             SQLULEN precision, SQLSMALLINT scale, SQLLEN* offset) {
    if (precision > 38 || !std::in_range<SQLSCHAR>(scale)) {
        return Error("22003");
    }
    bool positive = true;
    if (!text.empty() && (text.front() == '-' || text.front() == '+')) {
        positive = text.front() != '-';
        text.erase(text.begin());
    }
    const auto point = text.find('.');
    const auto integral = static_cast<SQLLEN>(point == std::string::npos ? text.size() : point);
    if (point != std::string::npos) {
        text.erase(point, 1);
    }
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) {
        return Error("22018");
    }
    const auto size = static_cast<size_t>(std::max<SQLLEN>(integral + scale, 0));
    const bool truncated = size < text.size() && text.find_first_not_of('0', size) != std::string::npos;
    text.resize(size, '0');
    const auto digits = std::string_view(text).substr(std::min(text.find_first_not_of('0'), text.size()));
    if (digits.size() > precision) {
        return Error("22003");
    }
    unsigned __int128 magnitude = 0;
    for (const char ch : digits) {
        magnitude = magnitude * 10 + static_cast<unsigned>(ch - '0');
    }
    if (target) {
        auto& out = *static_cast<SQL_NUMERIC_STRUCT*>(target);
        std::memset(&out, 0, sizeof(out));
        out.precision = static_cast<SQLCHAR>(precision);
        out.scale = static_cast<SQLSCHAR>(scale);
        out.sign = positive ? 1 : 0;
        for (size_t i = 0; i < SQL_MAX_NUMERIC_LEN; ++i) {
            out.val[i] = static_cast<SQLCHAR>(magnitude & 0xff);
            magnitude >>= 8;
        }
    }
    if (indicator) {
        *indicator = sizeof(SQL_NUMERIC_STRUCT);
    }
    return FinishNumericConversion(SQL_SUCCESS, truncated, offset);
}

SQLRETURN WriteText(std::string_view text, SQLSMALLINT type, SQLPOINTER target,
                    SQLLEN bufferLength, SQLLEN* indicator, SQLLEN* offset, TWideDataCache* wideCache = nullptr) {
    if (type == SQL_C_CHAR || type == SQL_C_BINARY) {
        return CopyVariable(text.data(), text.size(), type == SQL_C_CHAR, 1, target, bufferLength, indicator, offset);
    }
    if (type != SQL_C_WCHAR) {
        return SQL_ERROR;
    }
    const auto copy = [&](const auto& units) {
        constexpr SQLLEN unit = sizeof(SQLWCHAR);
        SQLLEN size = bufferLength;
        if constexpr (unit == 2) {
            const SQLLEN start = offset ? *offset : 0;
            const SQLLEN count = bufferLength / unit - 1;
            if (target && start >= 0 && count > 0 && start / unit + count < static_cast<SQLLEN>(units.size())
                && IsW16SurrogateLead(units[start / unit + count - 1])) {
                size -= unit;
            }
        }
        return CopyVariable(units.data(), units.size() * unit, unit, unit, target, size, indicator, offset);
    };
    if (wideCache && *wideCache) {
        return copy(**wideCache);
    }
    const auto write = [&](const auto& units) {
        const auto result = copy(units);
        if (wideCache && result == SQL_SUCCESS_WITH_INFO) {
            wideCache->emplace(units.begin(), units.end());
        }
        return result;
    };
    try {
        const TUtf16String wide = UTF8ToWide(text);
        static_assert(sizeof(SQLWCHAR) == 2 || sizeof(SQLWCHAR) == 4);
        if constexpr (sizeof(TUtf16String::value_type) == sizeof(SQLWCHAR)) {
            return write(wide);
        } else {
            std::basic_string<SQLWCHAR> odbcWide;
            odbcWide.reserve(wide.size());
            for (size_t i = 0; i < wide.size(); ++i) {
                uint32_t codePoint = wide[i];
                if (codePoint >= 0xd800 && codePoint <= 0xdbff) {
                    if (i + 1 >= wide.size()
                        || wide[i + 1] < 0xdc00 || wide[i + 1] > 0xdfff) {
                        return Error("22018");
                    }
                    codePoint = 0x10000
                        + ((codePoint - 0xd800) << 10)
                        + (wide[++i] - 0xdc00);
                } else if (codePoint >= 0xdc00 && codePoint <= 0xdfff) {
                    return Error("22018");
                }
                odbcWide.push_back(static_cast<SQLWCHAR>(codePoint));
            }
            return write(odbcWide);
        }
    } catch (...) {
        return Error("22018");
    }
}

template <typename Number>
SQLRETURN WriteNumberText(Number value, SQLSMALLINT type, SQLPOINTER target,
                          SQLLEN bufferLength, SQLLEN* indicator, SQLLEN* offset) {
    char text[128];
    const auto [end, error] = std::to_chars(text, text + sizeof(text), value);
    if (error != std::errc{}) return Error("22003");
    return WriteText(std::string_view(text, end - text), type, target, bufferLength, indicator, offset);
}

template <typename Integer>
std::optional<Integer> ParseDecimalInteger(const std::string& text) {
    try {
        const std::string integral = text.substr(0, text.find('.'));
        if constexpr (std::is_unsigned_v<Integer>) {
            if (!integral.empty() && integral.front() == '-') {
                throw std::out_of_range("negative");
            }
        }
        size_t parsed = 0;
        const Integer value = std::is_unsigned_v<Integer>
            ? static_cast<Integer>(std::stoull(integral, &parsed))
            : static_cast<Integer>(std::stoll(integral, &parsed));
        if (parsed != integral.size()) {
            throw std::invalid_argument("decimal");
        }
        return value;
    } catch (...) {
        Error("22003");
        return std::nullopt;
    }
}

SQLRETURN ConvertDecimal(TValueParser& parser, SQLSMALLINT type, SQLPOINTER target,
                         SQLLEN bufferLength, SQLLEN* indicator, SQLLEN* offset, const TNumericFormat* numeric) {
    const TDecimalValue decimal = parser.GetDecimal();
    const std::string text = FormatDecimalText(decimal);
    if (type == SQL_C_DOUBLE || type == SQL_C_FLOAT) {
        double value;
        return TryFromString(text.data(), text.size(), value)
            ? WriteReal(value, type, target, indicator) : Error("22003");
    }
    if (type == SQL_C_NUMERIC) {
        const auto precision = numeric && numeric->Precision ? numeric->Precision : decimal.DecimalType_.Precision;
        return WriteNumericStruct(text, target, indicator, precision,
                                  numeric ? numeric->Scale : decimal.DecimalType_.Scale, offset);
    }
    if (IsIntegerTarget(type)) {
        const auto write = [&]<typename Integer>() -> SQLRETURN {
            const auto value = ParseDecimalInteger<Integer>(text);
            return value ? WriteInteger(*value, type, target, indicator) : SQL_ERROR;
        };
        const SQLRETURN result = IsUnsignedIntegerTarget(type)
            ? write.template operator()<uint64_t>() : write.template operator()<int64_t>();
        const size_t point = text.find('.');
        return FinishNumericConversion(result,
            point != std::string::npos && text.find_first_not_of('0', point + 1) != std::string::npos, offset);
    }
    return WriteText(text, type, target, bufferLength, indicator, offset);
}

template <typename Value>
TOdbcScalar MakeScalar(Value value) {
    if constexpr (std::is_floating_point_v<Value>) {
        return double(value);
    } else if constexpr (std::is_unsigned_v<Value>) {
        return uint64_t(value);
    } else {
        return int64_t(value);
    }
}

template <typename Value>
std::optional<Value> ReadScalarText(std::string_view text, const char* rangeState, bool* truncated = nullptr) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        Error("22018");
        return std::nullopt;
    }
    const char* begin = text.data() + first;
    const char* end = text.data() + text.find_last_not_of(" \t\r\n") + 1;
    if (*begin == '+') {
        if (++begin == end || *begin == '+' || *begin == '-') {
            Error("22018");
            return std::nullopt;
        }
    }
    Value value{};
    if constexpr (std::is_floating_point_v<Value>) {
        if (std::string_view(begin, end - begin).find_first_of("xX") == std::string_view::npos
                && TryFromString<Value>(begin, end - begin, value)) {
            if (std::isfinite(value)) {
                return value;
            }
            Error("22003");
        } else {
            Error("22018");
        }
    } else {
        auto parsed = std::from_chars(begin, end, value);
        if (parsed.ec == std::errc{} && parsed.ptr == end) {
            return value;
        }
        if (parsed.ptr != end) {
            const auto integer = NormalizeIntegerText(std::string_view(begin, end - begin), rangeState, truncated);
            if (!integer) {
                return std::nullopt;
            }
            parsed = std::from_chars(integer->data(), integer->data() + integer->size(), value);
            if (parsed.ec == std::errc{} && parsed.ptr == integer->data() + integer->size()) {
                return value;
            }
            if constexpr (std::is_unsigned_v<Value>) {
                if (integer->starts_with('-')) {
                    Error(rangeState);
                    return std::nullopt;
                }
            }
        }
        Error(parsed.ec == std::errc::result_out_of_range ? rangeState : "22018");
    }
    return std::nullopt;
}

template <typename Value>
std::optional<Value> ReadScalar(const TBoundParam& param) {
    if (!param.ParameterValuePtr) return std::nullopt;
    if (param.ValueType == SQL_C_CHAR || param.ValueType == SQL_C_WCHAR || param.ValueType == SQL_C_NUMERIC) {
        const auto text = ReadText(param);
        return text ? ReadScalarText<Value>(*text, param.ValueType == SQL_C_NUMERIC ? "22003" : "22001")
                    : std::nullopt;
    }
    if constexpr (std::is_floating_point_v<Value>) {
        if (const auto value = ReadReal<Value>(param)) return value;
        return VisitCInteger(param.ValueType, [&](auto type) {
            return static_cast<Value>(*static_cast<const typename decltype(type)::type*>(param.ParameterValuePtr));
        });
    } else {
        if (const auto real = ReadReal<double>(param)) {
            return TruncateReal<Value>(*real);
        }
        return ReadInteger<Value>(param);
    }
}

template <typename Put>
void PutParamValue(TParamValueBuilder& builder, bool optional, Put&& put) {
    if (optional) {
        builder.BeginOptional();
    }
    put(builder);
    if (optional) {
        builder.EndOptional();
    }
}

template <typename Result, typename ScalarType, typename Fn>
std::optional<Result> VisitScalar(ScalarType type, Fn&& fn) {
#define ODBC_VISIT_SCALAR(name, cppType, sqlType, isUnsigned)                      \
    case ScalarType::name:                                                        \
        return fn.template operator()<cppType>(                                   \
            [](TValueParser& parser) { return parser.Get##name(); },              \
            [](TParamValueBuilder& builder, cppType value, bool optional) {       \
                PutParamValue(builder, optional,                                  \
                    [&](TParamValueBuilder& item) { item.name(value); });          \
            });
    switch (type) {
        YDB_ODBC_SCALAR_TYPES(ODBC_VISIT_SCALAR)
        default:
            return std::nullopt;
    }
#undef ODBC_VISIT_SCALAR
}

std::optional<EPrimitiveType> ParamPrimitive(EParamType type) {
#define ODBC_PARAM_PRIMITIVE(name, cppType, sqlType, isUnsigned) \
    case EParamType::name:                                      \
        return EPrimitiveType::name;
    switch (type) {
        YDB_ODBC_SCALAR_TYPES(ODBC_PARAM_PRIMITIVE)
        case EParamType::Bool:
            return EPrimitiveType::Bool;
        case EParamType::Utf8:
            return EPrimitiveType::Utf8;
        case EParamType::String:
            return EPrimitiveType::String;
        case EParamType::Date:
            return EPrimitiveType::Date;
        case EParamType::Datetime:
            return EPrimitiveType::Datetime;
        case EParamType::Timestamp:
            return EPrimitiveType::Timestamp;
        case EParamType::Uuid: return EPrimitiveType::Uuid;
        case EParamType::Date32: return EPrimitiveType::Date32;
        case EParamType::Datetime64: return EPrimitiveType::Datetime64;
        case EParamType::Timestamp64: return EPrimitiveType::Timestamp64;
        case EParamType::Decimal:
            return std::nullopt;
    }
#undef ODBC_PARAM_PRIMITIVE
    return std::nullopt;
}

std::optional<TOdbcScalar> PrimitiveScalar(TValueParser& parser, EPrimitiveType type) {
    if (auto scalar = VisitScalar<TOdbcScalar>(type, [&]<typename T>(auto get, auto) {
            return MakeScalar(get(parser));
        })) {
        return *scalar;
    }
    switch (type) {
        case EPrimitiveType::Bool: return TOdbcScalar{int64_t(parser.GetBool())};
        case EPrimitiveType::Interval: return TOdbcScalar{parser.GetInterval()};
        case EPrimitiveType::Interval64: return TOdbcScalar{parser.GetInterval64().count()};
        case EPrimitiveType::Uuid: return TOdbcScalar{parser.GetUuid().ToString()};
        default: return std::nullopt;
    }
}

std::optional<std::string_view> PrimitiveText(TValueParser& parser, EPrimitiveType type) {
    switch (type) {
        case EPrimitiveType::Utf8: return parser.GetUtf8();
        case EPrimitiveType::String: return parser.GetString();
        case EPrimitiveType::Yson: return parser.GetYson();
        case EPrimitiveType::Json: return parser.GetJson();
        case EPrimitiveType::JsonDocument: return parser.GetJsonDocument();
        case EPrimitiveType::DyNumber: return parser.GetDyNumber();
        default: return std::nullopt;
    }
}

std::string FormatInstant(TInstant value, const char* format, bool fraction) {
    const TString formatted = value.FormatGmTime(format);
    std::string text(formatted.data(), formatted.size());
    if (fraction && value.MicroSecondsOfSecond()) {
        char suffix[8] = {};
        std::snprintf(suffix, sizeof(suffix), ".%06u", value.MicroSecondsOfSecond());
        text += suffix;
    }
    return text;
}

std::optional<std::string> TemporalText(TValueParser& parser, EPrimitiveType type) {
    switch (type) {
        case EPrimitiveType::Date:
            return FormatInstant(parser.GetDate(), "%Y-%m-%d", false);
        case EPrimitiveType::Datetime:
            return FormatInstant(parser.GetDatetime(), "%Y-%m-%d %H:%M:%S", false);
        case EPrimitiveType::Timestamp:
            return FormatInstant(parser.GetTimestamp(), "%Y-%m-%d %H:%M:%S", true);
        case EPrimitiveType::Date32:
        case EPrimitiveType::Datetime64:
        case EPrimitiveType::Timestamp64: {
            using namespace std::chrono;
            const auto instant = *GetAsTime(parser, type);
            const auto day = floor<days>(instant);
            // Shift by complete Gregorian cycles to stay within chrono::year's range.
            constexpr days cycle{146097};
            const auto cycles = day.time_since_epoch() / cycle;
            const year_month_day date{day - cycles * cycle};
            const int year = int(date.year()) + 400 * cycles;
            char text[48];
            const int length = std::snprintf(text, sizeof(text), "%s%04d-%02u-%02u",
                year > 0 ? "" : "-", year > 0 ? year : 1 - year, unsigned(date.month()), unsigned(date.day()));
            if (type != EPrimitiveType::Date32) {
                const hh_mm_ss time{instant - day};
                std::snprintf(text + length, sizeof(text) - length, " %02u:%02u:%02u.%06u",
                    unsigned(time.hours().count()), unsigned(time.minutes().count()),
                    unsigned(time.seconds().count()), unsigned(time.subseconds().count()));
            }
            return text;
        }
        case EPrimitiveType::TzDate: return parser.GetTzDate();
        case EPrimitiveType::TzDatetime: return parser.GetTzDatetime();
        case EPrimitiveType::TzTimestamp: return parser.GetTzTimestamp();
        default: return std::nullopt;
    }
}

template <typename Value, typename Put>
bool PutValue(std::optional<Value> value, Put put) {
    if (!value) {
        return false;
    }
    put(*value);
    return true;
}

bool ConvertParamValue(
    const TBoundParam& param,
    EParamType type,
    TParamValueBuilder& builder,
    bool optional)
{
    if (auto converted = VisitScalar<bool>(type, [&]<typename T>(auto, auto put) {
            return PutValue(ReadScalar<T>(param), [&](T value) {
                put(builder, value, optional);
            });
        })) {
        return *converted;
    }
    switch (type) {
        case EParamType::Uuid: {
            if (param.ValueType == SQL_C_GUID && param.ParameterValuePtr) {
                const auto& guid = *static_cast<const SQLGUID*>(param.ParameterValuePtr);
                const uint64_t low = guid.Data1 | (uint64_t{guid.Data2} << 32) | (uint64_t{guid.Data3} << 48);
                uint64_t high = 0;
                for (size_t i = 0; i < 8; ++i) {
                    high |= uint64_t{guid.Data4[i]} << (8 * i);
                }
                PutParamValue(builder, optional, [&](TParamValueBuilder& item) { item.Uuid(TUuidValue(low, high)); });
                return true;
            }
            const auto text = ReadCharacterText(param);
            if (!text) {
                return false;
            }
            try {
                const TUuidValue uuid(*text);
                PutParamValue(builder, optional, [&](TParamValueBuilder& item) { item.Uuid(uuid); });
                return true;
            } catch (const TContractViolation&) {
                Error("22018");
                return false;
            }
        }
        case EParamType::Bool: {
            const auto value = ReadScalar<double>(param);
            if (!value) {
                return false;
            }
            if (*value == 0 || *value == 1) {
                if ((param.ValueType == SQL_C_CHAR || param.ValueType == SQL_C_WCHAR)
                    && !ReadScalar<int64_t>(param)) return false;
                PutParamValue(builder, optional,
                    [&](TParamValueBuilder& item) { item.Bool(*value != 0); });
                return true;
            }
            Error(*value > 0 && *value < 2 ? "22001" : "22003");
            return false;
        }
        case EParamType::Utf8: {
            const auto value = param.ValueType == SQL_C_BINARY ? ReadBytes(param) : ReadText(param);
            if (!value) return false;
            if (param.ColumnSize && value->size() > param.ColumnSize) {
                size_t chars = 0;
                if (!GetNumberOfUTF8Chars(value->data(), value->size(), chars)) {
                    Error("22018");
                    return false;
                }
                if (chars > param.ColumnSize) {
                    Error("22001");
                    return false;
                }
            }
            PutParamValue(builder, optional, [&](TParamValueBuilder& item) { item.Utf8(*value); });
            return true;
        }
        case EParamType::String: {
            auto value = param.ValueType == SQL_C_BINARY ? ReadBytes(param) : ReadCharacterText(param);
            if (value && param.ValueType != SQL_C_BINARY) {
                try {
                    const auto bytes = HexDecode(value->data(), value->size());
                    value = std::string(bytes.data(), bytes.size());
                } catch (const yexception&) {
                    Error("22018");
                    return false;
                }
            }
            if (value) {
                PutParamValue(builder, optional,
                    [&](TParamValueBuilder& item) { item.String(*value); });
            }
            return value.has_value();
        }
        case EParamType::Date:
        case EParamType::Datetime:
        case EParamType::Timestamp:
        case EParamType::Date32:
        case EParamType::Datetime64:
        case EParamType::Timestamp64: {
            const auto value = ReadTemporal(param, type);
            if (!value) {
                return false;
            }
            PutParamValue(builder, optional, [&](TParamValueBuilder& item) {
                if (type == EParamType::Date) {
                    item.Date(TInstant::MicroSeconds(value->time_since_epoch().count()));
                } else if (type == EParamType::Datetime) {
                    item.Datetime(TInstant::MicroSeconds(value->time_since_epoch().count()));
                } else if (type == EParamType::Date32) {
                    item.Date32(std::chrono::floor<std::chrono::days>(*value));
                } else if (type == EParamType::Datetime64) {
                    item.Datetime64(std::chrono::floor<std::chrono::seconds>(*value));
                } else if (type == EParamType::Timestamp64) {
                    item.Timestamp64(*value);
                } else {
                    item.Timestamp(TInstant::MicroSeconds(value->time_since_epoch().count()));
                }
            });
            return true;
        }
        default: return false;
    }
}

} // namespace

SQLRETURN ConvertParam(
    const TBoundParam& param,
    TParamValueBuilder& builder,
    bool optional)
{
    LastConvertSqlState = nullptr;
    const auto type = ResolveParamType(param);
    if (!type) {
        return SQL_ERROR;
    }
    if (BoundParamIsNull(param)) {
        TTypeBuilder itemType;
        if (type->Type == EParamType::Decimal) {
            itemType.Decimal(TDecimalType(static_cast<uint8_t>(type->Precision),
                                          static_cast<uint8_t>(type->Scale)));
        } else {
            const auto primitive = ParamPrimitive(type->Type);
            if (!primitive) {
                return SQL_ERROR;
            }
            itemType.Primitive(*primitive);
        }
        builder.EmptyOptional(itemType.Build()).Build();
        return SQL_SUCCESS;
    }
    if (type->Type == EParamType::Decimal) {
        auto text = ReadText(param, true);
        if (!text) {
            return SQL_ERROR;
        }
        if (!std::ranges::all_of(*text, [](unsigned char ch) { return ch <= 127; })
            || !NDecimal::IsValid(*text)) {
            return Error("22018");
        }
        const auto dot = text->find('.');
        const bool reduced = dot != std::string::npos
            && text->find_first_not_of('0', dot + 1 + type->Scale) != std::string::npos;
        if (reduced && (param.ValueType == SQL_C_CHAR || param.ValueType == SQL_C_WCHAR)) {
            return Error("22001");
        }
        if (reduced) {
            text->resize(dot + (type->Scale ? 1 + type->Scale : 0));
        }
        try {
            const TDecimalValue value(*text, static_cast<uint8_t>(type->Precision),
                                      static_cast<uint8_t>(type->Scale));
            const auto decimal = NDecimal::FromHalfs(value.Low_, value.Hi_);
            const bool hasDigits = text->find_first_of("0123456789") != std::string::npos;
            if (hasDigits && NDecimal::IsInf(decimal)) {
                return Error("22003");
            }
            if ((!hasDigits && NDecimal::IsNormal(decimal)) || NDecimal::IsError(decimal)) {
                return Error("22018");
            }
            PutParamValue(builder, optional,
                [&](TParamValueBuilder& item) { item.Decimal(value); });
        } catch (...) {
            return Error("22018");
        }
        builder.Build();
        return FinishNumericConversion(SQL_SUCCESS, reduced, nullptr);
    }
    if (!ConvertParamValue(param, type->Type, builder, optional)) {
        return SQL_ERROR;
    }
    builder.Build();
    return SQL_SUCCESS;
}

SQLRETURN ConvertColumn(const TOdbcScalar& value, SQLSMALLINT targetType, SQLPOINTER targetValue,
                        SQLLEN bufferLength, SQLLEN* strLenOrInd, SQLLEN* offset, const TNumericFormat* numeric, TWideDataCache* wideCache) {
    LastConvertSqlState = nullptr;
    if (bufferLength < 0) {
        return Error("HY090");
    }
    if (std::holds_alternative<std::monostate>(value)) {
        if (!strLenOrInd) {
            return Error("22002");
        }
        *strLenOrInd = SQL_NULL_DATA;
        return SQL_SUCCESS;
    }
    return std::visit(
        [&](const auto& scalar) -> SQLRETURN {
            using T = std::decay_t<decltype(scalar)>;
            if constexpr (std::is_same_v<T, std::string>) {
                return WriteText(
                    scalar, targetType, targetValue, bufferLength, strLenOrInd, offset, wideCache);
            } else if constexpr (std::is_same_v<T, std::monostate>) {
                return SQL_ERROR;
            } else {
                if (targetType == SQL_C_NUMERIC) {
                    if constexpr (std::is_floating_point_v<T>) {
                        if (!std::isfinite(scalar)) return Error("22003");
                    }
                    return WriteNumericStruct(FixedDecimal(scalar), targetValue, strLenOrInd,
                        numeric && numeric->Precision ? numeric->Precision : 38,
                        numeric ? numeric->Scale : 0, offset);
                }
                if (IsIntegerTarget(targetType)) {
                    if constexpr (!std::is_floating_point_v<T>) {
                        return WriteInteger(scalar, targetType, targetValue, strLenOrInd);
                    } else {
                        const auto result = VisitCInteger(targetType, [&](auto type) -> SQLRETURN {
                            using TInteger = typename decltype(type)::type;
                            const auto integer = TruncateReal<TInteger>(scalar);
                            if (!integer || (targetType == SQL_C_BIT && *integer > 1)) {
                                return Error("22003");
                            }
                            return WriteScalar(*integer, targetValue, strLenOrInd);
                        }).value_or(SQL_ERROR);
                        return FinishNumericConversion(result, scalar != std::trunc(scalar), offset);
                    }
                }
                if (targetType == SQL_C_DOUBLE || targetType == SQL_C_FLOAT) {
                    return WriteReal(scalar, targetType, targetValue, strLenOrInd);
                }
                if (targetType == SQL_C_CHAR || targetType == SQL_C_WCHAR) {
                    return WriteNumberText(scalar, targetType, targetValue, bufferLength, strLenOrInd, offset);
                }
                return SQL_ERROR;
            }
        },
        value);
}

SQLRETURN ConvertColumn(TValueParser& parser, SQLSMALLINT targetType, SQLPOINTER targetValue,
                        SQLLEN bufferLength, SQLLEN* strLenOrInd, SQLLEN* offset, const TNumericFormat* numeric, TWideDataCache* wideCache) {
    LastConvertSqlState = nullptr;
    if (bufferLength < 0) {
        return Error("HY090");
    }
    if (parser.GetKind() == TTypeParser::ETypeKind::Null || parser.IsNull()) {
        if (!strLenOrInd) {
            return Error("22002");
        }
        *strLenOrInd = SQL_NULL_DATA;
        return SQL_SUCCESS;
    }
    if (parser.GetKind() == TTypeParser::ETypeKind::Optional) {
        parser.OpenOptional();
        const SQLRETURN result = ConvertColumn(
            parser, targetType, targetValue, bufferLength, strLenOrInd, offset, numeric, wideCache);
        parser.CloseOptional();
        return result;
    }
    if (parser.GetKind() == TTypeParser::ETypeKind::Decimal) {
        return ConvertDecimal(parser, targetType, targetValue, bufferLength, strLenOrInd, offset, numeric);
    }
    if (parser.GetKind() != TTypeParser::ETypeKind::Primitive) {
        return SQL_ERROR;
    }
    const EPrimitiveType type = parser.GetPrimitiveType();
    if (type == EPrimitiveType::Uuid && targetType == SQL_C_GUID) {
        const std::string uuid = parser.GetUuid().ToString();
        SQLGUID value{};
        const auto read = [&](auto& part, size_t start, size_t length) {
            std::from_chars(uuid.data() + start, uuid.data() + start + length, part, 16);
        };
        read(value.Data1, 0, 8);
        read(value.Data2, 9, 4);
        read(value.Data3, 14, 4);
        for (size_t i = 0; i < 8; ++i) {
            read(value.Data4[i], i < 2 ? 19 + 2 * i : 20 + 2 * i, 2);
        }
        return WriteScalar(value, targetValue, strLenOrInd);
    }
    if (targetType == SQL_C_TYPE_DATE || targetType == SQL_C_DATE
        || targetType == SQL_C_TYPE_TIME || targetType == SQL_C_TIME
        || targetType == SQL_C_TYPE_TIMESTAMP || targetType == SQL_C_TIMESTAMP) {
        return WriteTemporal(parser, type, targetType, targetValue, strLenOrInd, offset);
    }
    if (targetType == SQL_C_BINARY) {
        const auto bytes = PrimitiveText(parser, type);
        if (!bytes) return SQL_ERROR;
        return CopyVariable(bytes->data(), bytes->size(), 0, 1, targetValue, bufferLength,
                            strLenOrInd, offset);
    }
    if ((type == EPrimitiveType::String || type == EPrimitiveType::Yson)
        && (targetType == SQL_C_CHAR || targetType == SQL_C_WCHAR)) {
        const auto bytes = *PrimitiveText(parser, type);
        const SQLLEN unit = targetType == SQL_C_WCHAR ? sizeof(SQLWCHAR) : 1;
        return CopyVariable(bytes.size() * 2 * unit, unit, unit, targetValue, bufferLength,
            strLenOrInd, offset, [&](SQLPOINTER destination, SQLLEN start, SQLLEN copied) {
                const auto fill = [&]<typename Char>(Char* text) {
                    for (SQLLEN i = 0; i < copied / unit; ++i) {
                        const SQLLEN nibble = start / unit + i;
                        const unsigned char byte = bytes[nibble / 2];
                        text[i] = "0123456789abcdef"[nibble % 2 ? byte & 15 : byte >> 4];
                    }
                };
                if (targetType == SQL_C_WCHAR) fill(static_cast<SQLWCHAR*>(destination));
                else fill(static_cast<char*>(destination));
            });
    }
    if (const auto text = PrimitiveText(parser, type)) {
        if (type == EPrimitiveType::Utf8) {
            if (IsIntegerTarget(targetType)) {
                bool truncated = false;
                const auto result = VisitCInteger(targetType, [&](auto type) -> SQLRETURN {
                    using TInteger = typename decltype(type)::type;
                    const auto value = ReadScalarText<TInteger>(*text, "22003", &truncated);
                    if (!value) {
                        return SQL_ERROR;
                    }
                    if (targetType == SQL_C_BIT && *value > 1) {
                        return Error("22003");
                    }
                    return WriteScalar(*value, targetValue, strLenOrInd);
                }).value_or(SQL_ERROR);
                return FinishNumericConversion(result, truncated, offset);
            }
            if (targetType == SQL_C_FLOAT || targetType == SQL_C_DOUBLE) {
                const auto value = ReadScalarText<double>(*text, "22003");
                return value ? WriteReal(*value, targetType, targetValue, strLenOrInd) : SQL_ERROR;
            }
            if (targetType == SQL_C_NUMERIC) {
                const auto first = text->find_first_not_of(" \t\r\n");
                if (first == std::string_view::npos) {
                    return Error("22018");
                }
                const auto last = text->find_last_not_of(" \t\r\n");
                return WriteNumericStruct(std::string(text->substr(first, last - first + 1)),
                    targetValue, strLenOrInd, numeric && numeric->Precision ? numeric->Precision : 38,
                    numeric ? numeric->Scale : 0, offset);
            }
        }
        return WriteText(*text, targetType, targetValue, bufferLength, strLenOrInd, offset, wideCache);
    }
    if (type == EPrimitiveType::Float && (targetType == SQL_C_CHAR || targetType == SQL_C_WCHAR)) {
        return WriteNumberText(parser.GetFloat(), targetType, targetValue, bufferLength, strLenOrInd, offset);
    }
    if (const auto scalar = PrimitiveScalar(parser, type)) {
        return ConvertColumn(*scalar, targetType, targetValue, bufferLength, strLenOrInd, offset, numeric);
    }
    const auto text = TemporalText(parser, type);
    return text ? WriteText(*text, targetType, targetValue, bufferLength, strLenOrInd, offset)
                : SQL_ERROR;
}

const char* ConsumeLastConvertSqlState() {
    const char* result = LastConvertSqlState;
    LastConvertSqlState = nullptr;
    return result;
}

} // namespace NYdb::NOdbc
