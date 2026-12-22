#include "utils/convert.h"
#include "utils/types.h"
#undef BOOL

#include <ydb-cpp-sdk/client/params/params.h>

#include <src/api/protos/ydb_value.pb.h>

#include <google/protobuf/text_format.h>

#include <gtest/gtest.h>

#include <cstring>
#include <tuple>

using namespace NYdb::NOdbc;
using namespace NYdb;

template<typename T>
void CheckProto(const T& value, const std::string& expected) {
    std::string protoStr;
    google::protobuf::TextFormat::PrintToString(value, &protoStr);
    ASSERT_EQ(protoStr, expected);
}

TEST(OdbcConvert, Int64ToYdb) {
    SQLBIGINT v = 42;
    TBoundParam param{
        1, // ParamNumber
        SQL_C_SBIGINT, // ValueType
        SQL_BIGINT, // ParameterType
        0, 0, // ColumnSize, DecimalDigits
        &v, // ParameterValuePtr
        sizeof(v), // BufferLength
        nullptr // StrLenOrIndPtr
    };

    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetType().GetProto(), "type_id: INT64\n");
    CheckProto(value->GetProto(), "int64_value: 42\n");
}

TEST(OdbcConvert, UnsignedCSelectsYdbUnsignedType) {
    SQLUBIGINT v = 123;
    TBoundParam param{
        1, SQL_C_UBIGINT, SQL_BIGINT, 0, 0, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetType().GetProto(), "type_id: UINT64\n");
    CheckProto(value->GetProto(), "uint64_value: 123\n");
    EXPECT_EQ(DescribeYdbType(value->GetType()).ColumnSize, 20);
}

TEST(OdbcConvert, VarcharSizeCountsCharacters) {
    char text[] = "A😀B";
    TBoundParam param{1, SQL_C_CHAR, SQL_VARCHAR, 3, 0, text, sizeof(text), nullptr};
    TParamsBuilder builder;
    EXPECT_EQ(ConvertParam(param, builder.AddParam("$p1")), SQL_SUCCESS);
    param.ColumnSize = 2;
    TParamsBuilder invalid;
    EXPECT_EQ(ConvertParam(param, invalid.AddParam("$p1")), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22001");
}

TEST(OdbcConvert, WideStringToYdbUtf8) {
    SQLWCHAR text[] = {'h', 'e', 'l', 'l', 'o', 0};
    SQLLEN length = SQL_NTS;
    TBoundParam param{
        1, SQL_C_WCHAR, SQL_WVARCHAR, 0, 0,
        text, sizeof(text), &length
    };
    TParamsBuilder paramsBuilder;
    ASSERT_EQ(ConvertParam(param, paramsBuilder.AddParam("$p1")), SQL_SUCCESS);
    const auto value = paramsBuilder.Build().GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetType().GetProto(), "type_id: UTF8\n");
    CheckProto(value->GetProto(), "text_value: \"hello\"\n");

    length = sizeof(text);
    TParamsBuilder explicitLength;
    ASSERT_EQ(ConvertParam(param, explicitLength.AddParam("$p1")), SQL_SUCCESS);
    const auto explicitValue = explicitLength.Build().GetValue("$p1");
    ASSERT_TRUE(explicitValue);
    EXPECT_EQ(TValueParser(*explicitValue).GetUtf8(), "hello");

    SQLWCHAR embedded[] = {'a', 0, 'b', 0};
    length = sizeof(embedded);
    param.ParameterValuePtr = embedded;
    param.BufferLength = sizeof(embedded);
    TParamsBuilder embeddedLength;
    ASSERT_EQ(ConvertParam(param, embeddedLength.AddParam("$p1")), SQL_SUCCESS);
    const auto embeddedValue = embeddedLength.Build().GetValue("$p1");
    ASSERT_TRUE(embeddedValue);
    EXPECT_EQ(TValueParser(*embeddedValue).GetUtf8(), std::string("a\0b", 3));
}

TEST(OdbcConvert, NumericStructConvertsToAndFromInteger) {
    SQL_NUMERIC_STRUCT input{};
    input.precision = 2;
    input.sign = 1;
    input.val[0] = 42;
    TParamsBuilder builder;
    const TBoundParam parameter{1, SQL_C_NUMERIC, SQL_INTEGER, 0, 0, &input, sizeof(input), nullptr};
    ASSERT_EQ(ConvertParam(parameter, builder.AddParam("$p1")), SQL_SUCCESS);
    const auto value = builder.Build().GetValue("$p1");
    ASSERT_TRUE(value);
    TValueParser parser(*value);
    EXPECT_EQ(parser.GetInt32(), 42);

    const TNumericFormat format{3, 1};
    SQL_NUMERIC_STRUCT output{};
    ASSERT_EQ(ConvertColumn(parser, SQL_C_NUMERIC, &output, sizeof(output), nullptr, nullptr, &format), SQL_SUCCESS);
    EXPECT_EQ(output.precision, 3);
    EXPECT_EQ(output.scale, 1);
    EXPECT_EQ(output.val[0], 420 & 0xff);
    EXPECT_EQ(output.val[1], 420 >> 8);
}

TEST(OdbcConvert, ApproximateNumericToNumericStruct) {
    const TNumericFormat format{3, 1};
    SQL_NUMERIC_STRUCT output{};
    const auto value = TValueBuilder().Double(-42.75).Build();
    TValueParser parser(value);
    ASSERT_EQ(ConvertColumn(parser, SQL_C_NUMERIC, &output, sizeof(output), nullptr, nullptr, &format),
              SQL_SUCCESS_WITH_INFO);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "01S07");
    EXPECT_EQ(output.sign, 0);
    EXPECT_EQ(output.scale, 1);
    EXPECT_EQ(output.val[0] + 256 * output.val[1], 427);
    EXPECT_EQ(ConvertColumn(TOdbcScalar{std::numeric_limits<double>::infinity()}, SQL_C_NUMERIC,
                            &output, sizeof(output), nullptr), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22003");
}

TEST(OdbcConvert, CharacterResultsConvertToIntegerWithDiagnostics) {
    SQLINTEGER output = 0;
    for (const auto& [text, expected] : {
            std::pair{" 42.75 ", "01S07"}, {"2147483648", "22003"}, {"4 cats", "22018"}}) {
        SCOPED_TRACE(text);
        const auto value = TValueBuilder().Utf8(text).Build();
        TValueParser parser(value);
        EXPECT_EQ(ConvertColumn(parser, SQL_C_SLONG, &output, sizeof(output), nullptr),
                  expected[0] == '0' ? SQL_SUCCESS_WITH_INFO : SQL_ERROR);
        EXPECT_STREQ(ConsumeLastConvertSqlState(), expected);
    }
    EXPECT_EQ(output, 42);
}

TEST(OdbcConvert, CharacterResultsConvertToTemporalStructs) {
    const auto value = TValueBuilder().Utf8("2026-01-02 03:04:05.123456789").Build();
    TValueParser parser(value);
    SQL_TIMESTAMP_STRUCT timestamp{};
    EXPECT_EQ(ConvertColumn(parser, SQL_C_TYPE_TIMESTAMP, &timestamp, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(timestamp.fraction, 123456789U);
    SQL_DATE_STRUCT date{};
    EXPECT_EQ(ConvertColumn(parser, SQL_C_TYPE_DATE, &date, 0, nullptr), SQL_SUCCESS_WITH_INFO);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "01S07");
    EXPECT_EQ(date.year, 2026);
    EXPECT_EQ(date.month, 1);
    EXPECT_EQ(date.day, 2);
    const auto invalid = TValueBuilder().Utf8("2026-02-31").Build();
    TValueParser invalidParser(invalid);
    EXPECT_EQ(ConvertColumn(invalidParser, SQL_C_TYPE_DATE, &date, 0, nullptr), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22018");
}

TEST(OdbcConvert, WideChunksReuseTranscodedText) {
    const auto value = TValueBuilder().Utf8("A中B").Build();
    TValueParser parser(value);
    SQLLEN offset = 0, bytes = 0;
    SQLWCHAR part[3] = {};
    TWideDataCache cache;
    ASSERT_EQ(ConvertColumn(parser, SQL_C_WCHAR, part, sizeof(part), &bytes, &offset, nullptr, &cache), SQL_SUCCESS_WITH_INFO);
    ASSERT_TRUE(cache);
    EXPECT_EQ(part[1], 0x4e2d);
    EXPECT_EQ(ConvertColumn(parser, SQL_C_WCHAR, part, sizeof(part), &bytes, &offset, nullptr, &cache), SQL_SUCCESS);
    EXPECT_EQ(part[0], 'B');
    EXPECT_EQ(bytes, sizeof(SQLWCHAR));
}

TEST(OdbcConvert, BinaryYsonPreservesBytes) {
    const std::string yson("\x01\x04\xff\x00", 4);
    const auto value = TValueBuilder().Yson(yson).Build();
    EXPECT_EQ(DescribeYdbType(value.GetType()).SqlType, SQL_VARBINARY);
    TValueParser parser(value);
    char bytes[4]{};
    SQLLEN length = 0;
    ASSERT_EQ(ConvertColumn(parser, SQL_C_BINARY, bytes, sizeof(bytes), &length), SQL_SUCCESS);
    EXPECT_EQ(std::string(bytes, length), yson);
}

TEST(OdbcConvert, Utf8ChunksKeepBinaryBytesAndWholeWideCharacters) {
    const auto value = TValueBuilder().Utf8("A😀").Build();
    TValueParser parser(value);
    SQLLEN offset = 0, bytes = 0;
    char data[5]{};
    ASSERT_EQ(ConvertColumn(parser, SQL_C_BINARY, data, 2, &bytes, &offset), SQL_SUCCESS_WITH_INFO);
    EXPECT_EQ(bytes, 5);
    ASSERT_EQ(ConvertColumn(parser, SQL_C_BINARY, data + 2, 3, &bytes, &offset), SQL_SUCCESS);
    EXPECT_EQ(bytes, 3);
    EXPECT_EQ(std::string(data, 5), "A😀");

    offset = 0;
    SQLWCHAR part[3]{};
    if constexpr (sizeof(SQLWCHAR) == 2) {
        ASSERT_EQ(ConvertColumn(parser, SQL_C_WCHAR, part, sizeof(part), &bytes, &offset), SQL_SUCCESS_WITH_INFO);
        EXPECT_EQ(part[0], 'A');
        EXPECT_EQ(part[1], 0);
        ASSERT_EQ(ConvertColumn(parser, SQL_C_WCHAR, part, 2 * sizeof(SQLWCHAR), &bytes, &offset), SQL_SUCCESS_WITH_INFO);
        EXPECT_EQ(bytes, 2 * sizeof(SQLWCHAR));
        EXPECT_EQ(part[0], 0);
        EXPECT_EQ(offset, sizeof(SQLWCHAR));
        ASSERT_EQ(ConvertColumn(parser, SQL_C_WCHAR, part, sizeof(part), &bytes, &offset), SQL_SUCCESS);
        EXPECT_EQ(part[0], 0xd83d);
        EXPECT_EQ(part[1], 0xde00);
    } else {
        ASSERT_EQ(ConvertColumn(parser, SQL_C_WCHAR, part, sizeof(part), &bytes, &offset), SQL_SUCCESS);
        EXPECT_EQ(part[1], 0x1f600);
    }
}

TEST(OdbcConvert, WideDatesKeepTheFullYearAsText) {
    for (const auto& [days, expected] : {std::pair{13890172, "40000-01-01"}, {-719528, "-0001-01-01"}}) {
        const auto value = TValueBuilder().Date32(std::chrono::sys_time<TWideDays>(TWideDays(days))).Build();
        TValueParser parser(value);
        char text[32] = {};
        ASSERT_EQ(ConvertColumn(parser, SQL_C_CHAR, text, sizeof(text), nullptr), SQL_SUCCESS);
        EXPECT_STREQ(text, expected);
        SQL_DATE_STRUCT date{};
        EXPECT_EQ(ConvertColumn(parser, SQL_C_TYPE_DATE, &date, 0, nullptr), SQL_ERROR);
        EXPECT_STREQ(ConsumeLastConvertSqlState(), "22007");
    }
}

TEST(OdbcConvert, TimestampConversionsReportDiscardedFields) {
    SQL_DATE_STRUCT input{2025, 1, 2};
    TParamsBuilder builder;
    const TBoundParam parameter{1, SQL_C_TYPE_DATE, SQL_TYPE_TIMESTAMP, 0, 0, &input, sizeof(input), nullptr};
    ASSERT_EQ(ConvertParam(parameter, builder.AddParam("$p1")), SQL_SUCCESS);
    const auto midnight = builder.Build().GetValue("$p1");
    ASSERT_TRUE(midnight);
    EXPECT_EQ(TValueParser(*midnight).GetTimestamp(), TInstant::ParseIso8601("2025-01-02T00:00:00Z"));

    SQL_TIMESTAMP_STRUCT ts{2025, 1, 2, 0, 0, 0, 0};
    const TBoundParam asDate{1, SQL_C_TYPE_TIMESTAMP, SQL_TYPE_DATE, 0, 0, &ts, sizeof(ts), nullptr};
    TParamsBuilder dates;
    ASSERT_EQ(ConvertParam(asDate, dates.AddParam("$p1")), SQL_SUCCESS);
    EXPECT_EQ(TValueParser(*dates.Build().GetValue("$p1")).GetDate(), TInstant::ParseIso8601("2025-01-02T00:00:00Z"));
    ts.second = 1;
    TParamsBuilder invalid;
    EXPECT_EQ(ConvertParam(asDate, invalid.AddParam("$p1")), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22008");

    const auto timestamp = TValueBuilder().Timestamp(TInstant::ParseIso8601("2025-01-02T03:04:05.123456Z")).Build();
    TValueParser parser(timestamp);
    SQL_DATE_STRUCT date{};
    SQL_TIME_STRUCT time{};
    EXPECT_EQ(ConvertColumn(parser, SQL_C_TYPE_DATE, &date, sizeof(date), nullptr), SQL_SUCCESS_WITH_INFO);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "01S07");
    EXPECT_EQ(date.day, input.day);
    EXPECT_EQ(ConvertColumn(parser, SQL_C_TYPE_TIME, &time, sizeof(time), nullptr), SQL_SUCCESS_WITH_INFO);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "01S07");
    EXPECT_EQ(time.second, 5);
    EXPECT_EQ(DescribeYdbType(timestamp.GetType()).DecimalDigits, 6);
}

TEST(OdbcConvert, TimeStructToYdbTimestamp) {
    SQL_TIME_STRUCT time{12, 34, 56};
    const TBoundParam param{1, SQL_C_TYPE_TIME, SQL_TYPE_TIMESTAMP, 0, 0, &time, sizeof(time), nullptr};
    TParamsBuilder builder;
    ASSERT_EQ(ConvertParam(param, builder.AddParam("$p1")), SQL_SUCCESS);
    const auto value = builder.Build().GetValue("$p1");
    ASSERT_TRUE(value);
    const auto timestamp = TValueParser(*value).GetTimestamp();
    EXPECT_EQ(timestamp.MicroSeconds() % 86400000000ULL, 45296000000ULL);
    EXPECT_GT(timestamp.Days(), 0u);

    time.hour = 24;
    TParamsBuilder invalid;
    EXPECT_EQ(ConvertParam(param, invalid.AddParam("$p1")), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22007");
}

TEST(OdbcConvert, TimestampStructToYdbTimestamp) {
    SQL_TIMESTAMP_STRUCT timestamp{2024, 6, 15, 14, 30, 20, 123456000};
    TBoundParam param{
        1, SQL_C_TYPE_TIMESTAMP, SQL_TYPE_TIMESTAMP, 0, 0,
        &timestamp, sizeof(timestamp), nullptr
    };
    TParamsBuilder paramsBuilder;
    ASSERT_EQ(ConvertParam(param, paramsBuilder.AddParam("$p1")), SQL_SUCCESS);
    const auto value = paramsBuilder.Build().GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetType().GetProto(), "type_id: TIMESTAMP\n");
    TValueParser timestampParser(*value);
    EXPECT_EQ(timestampParser.GetTimestamp(), TInstant::MicroSeconds(1718461820123456));
    for (const auto& [fraction, state] : {
            std::pair<SQLUINTEGER, const char*>{123456001, "22008"},
            {999999999, "22008"}, {1000000000, "22007"}}) {
        timestamp.fraction = fraction;
        TParamsBuilder invalid;
        EXPECT_EQ(ConvertParam(param, invalid.AddParam("$p1")), SQL_ERROR);
        EXPECT_STREQ(ConsumeLastConvertSqlState(), state);
    }

    SQL_DATE_STRUCT date{1960, 2, 29}, fetched{};
    TBoundParam wideDate{1, SQL_C_TYPE_DATE, SQL_TYPE_DATE, 0, 0, &date, sizeof(date), nullptr};
    wideDate.WideTemporal = EWideTemporal::Date32;
    TParamsBuilder wideBuilder;
    ASSERT_EQ(ConvertParam(wideDate, wideBuilder.AddParam("$date")), SQL_SUCCESS);
    const auto dateValue = wideBuilder.Build().GetValue("$date");
    ASSERT_TRUE(dateValue);
    CheckProto(dateValue->GetType().GetProto(), "type_id: DATE32\n");
    TValueParser dateParser(*dateValue);
    ASSERT_EQ(ConvertColumn(dateParser, SQL_C_TYPE_DATE, &fetched, sizeof(fetched), nullptr), SQL_SUCCESS);
    EXPECT_EQ(fetched.year, 1960);
    EXPECT_EQ(fetched.month, 2);
    EXPECT_EQ(fetched.day, 29);

    timestamp = {1960, 2, 29, 12, 0, 0, 0};
    param.WideTemporal = EWideTemporal::Datetime64;
    TParamsBuilder datetimeBuilder;
    ASSERT_EQ(ConvertParam(param, datetimeBuilder.AddParam("$datetime")), SQL_SUCCESS);
    const auto datetimeValue = datetimeBuilder.Build().GetValue("$datetime");
    ASSERT_TRUE(datetimeValue);
    CheckProto(datetimeValue->GetType().GetProto(), "type_id: DATETIME64\n");
    TValueParser datetimeParser(*datetimeValue);
    EXPECT_EQ(datetimeParser.GetDatetime64(),
        std::chrono::sys_days(std::chrono::year{1960} / 2 / 29) + std::chrono::hours(12));
    for (const SQLUINTEGER fraction : {1U, 1000U, 123456000U}) {
        timestamp.fraction = fraction;
        TParamsBuilder invalid;
        EXPECT_EQ(ConvertParam(param, invalid.AddParam("$datetime")), SQL_ERROR);
        EXPECT_STREQ(ConsumeLastConvertSqlState(), "22008");
    }
    param.IsNullData = true;
    TParamsBuilder nullDatetimeBuilder;
    ASSERT_EQ(ConvertParam(param, nullDatetimeBuilder.AddParam("$datetime")), SQL_SUCCESS);
    const auto nullDatetimeValue = nullDatetimeBuilder.Build().GetValue("$datetime");
    ASSERT_TRUE(nullDatetimeValue);
    CheckProto(nullDatetimeValue->GetType().GetProto(),
        "optional_type {\n  item {\n    type_id: DATETIME64\n  }\n}\n");
    TValueParser nullDatetimeParser(*nullDatetimeValue);
    EXPECT_FALSE(nullDatetimeParser.GetOptionalDatetime64());

    const std::tuple<const char*, SQLSMALLINT, const char*> temporal[] = {
        {"2024-06-15", SQL_TYPE_DATE, ""}, {"14:30:20", SQL_TYPE_TIME, ""},
        {"2024-06-15", SQL_TYPE_TIME, "22018"},
        {" 2024-06-15 14:30:20.123456 ", SQL_TYPE_TIMESTAMP, ""},
        {"2024-06-15 14:30:20.123456789", SQL_TYPE_TIMESTAMP, "22008"},
        {"14:30:20.5", SQL_TYPE_TIMESTAMP, ""},
        {"bad", SQL_TYPE_DATE, "22018"},
    };
    for (const auto& [text, type, state] : temporal) {
        SQLLEN length = SQL_NTS;
        TParamsBuilder builder;
        const TBoundParam parameter{1, SQL_C_CHAR, type, 0, 0, const_cast<char*>(text), 0, &length};
        ASSERT_EQ(ConvertParam(parameter, builder.AddParam("$p1")), *state ? SQL_ERROR : SQL_SUCCESS);
        if (*state) {
            EXPECT_STREQ(ConsumeLastConvertSqlState(), state);
            continue;
        }
        const auto converted = builder.Build().GetValue("$p1");
        TValueParser parser(*converted);
        if (type == SQL_TYPE_DATE) EXPECT_EQ(parser.GetDate(), TInstant::Days(19889));
        else if (type == SQL_TYPE_TIME) EXPECT_EQ(parser.GetDatetime(), TInstant::Seconds(52220));
        else if (text[2] == ':') {
            EXPECT_EQ(parser.GetTimestamp().MicroSeconds() % TDuration::Days(1).MicroSeconds(), 52220500000ULL);
        } else EXPECT_EQ(parser.GetTimestamp(), TInstant::MicroSeconds(1718461820123456));
    }
}

TEST(OdbcConvert, DoubleToYdb) {
    SQLDOUBLE v = 3.14;
    TBoundParam param{
        1, SQL_C_DOUBLE, SQL_DOUBLE, 0, 0, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetType().GetProto(), "type_id: DOUBLE\n");
    CheckProto(value->GetProto(), "double_value: 3.14\n");
}

TEST(OdbcConvert, DoubleToYdbDecimalPreservesPrecisionAndScale) {
    SQLDOUBLE v = 123.456;
    TBoundParam param{
        1, SQL_C_DOUBLE, SQL_DECIMAL, 18, 5, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ASSERT_EQ(ConvertParam(param, paramsBuilder.AddParam("$p1")), SQL_SUCCESS);
    const auto value = paramsBuilder.Build().GetValue("$p1");
    ASSERT_TRUE(value);

    TValueParser parser(*value);
    const auto decimal = parser.GetDecimal();
    EXPECT_EQ(decimal.DecimalType_.Precision, 18);
    EXPECT_EQ(decimal.DecimalType_.Scale, 5);
    EXPECT_EQ(decimal.ToString(), "123.456");

    char text[16] = {};
    SQLLEN textLength = 0;
    ASSERT_EQ(ConvertColumn(parser, SQL_C_CHAR, text, sizeof(text), &textLength), SQL_SUCCESS);
    EXPECT_EQ(textLength, 9);
    EXPECT_STREQ(text, "123.45600");
    SQLDOUBLE output = 0;
    ASSERT_EQ(ConvertColumn(parser, SQL_C_DOUBLE, &output, sizeof(output), nullptr), SQL_SUCCESS);
    EXPECT_DOUBLE_EQ(output, v);

    v = 1e-12;
    param.DecimalDigits = 12;
    TParamsBuilder small;
    ASSERT_EQ(ConvertParam(param, small.AddParam("$p1")), SQL_SUCCESS);
    EXPECT_EQ(TValueParser(*small.Build().GetValue("$p1")).GetDecimal().ToString(), "0.000000000001");
}

TEST(OdbcConvert, DecimalConversionDiagnostics) {
    char text[16] = {};
    TBoundParam param{1, SQL_C_CHAR, SQL_DECIMAL, 5, 2, text, sizeof(text), nullptr};
    for (const auto& [input, state] : {std::pair{"1000", "22003"}, {"1000x", "22018"}, {".", "22018"}, {"1.239", "22001"}}) {
        std::strcpy(text, input);
        TParamsBuilder builder;
        EXPECT_EQ(ConvertParam(param, builder.AddParam("$p1")), SQL_ERROR);
        EXPECT_STREQ(ConsumeLastConvertSqlState(), state);
    }

    std::strcpy(text, "12.7500");
    TParamsBuilder builder;
    ASSERT_EQ(ConvertParam(param, builder.AddParam("$p1")), SQL_SUCCESS);
    const auto value = builder.Build().GetValue("$p1");
    ASSERT_TRUE(value);
    TValueParser parser(*value);
    SQLINTEGER integer = 0;
    SQLLEN offset = 0;
    EXPECT_EQ(ConvertColumn(parser, SQL_C_LONG, &integer, 0, nullptr, &offset), SQL_SUCCESS_WITH_INFO);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "01S07");
    EXPECT_EQ(integer, 12);
    EXPECT_EQ(offset, -1);
}

TEST(OdbcConvert, DecimalSpecialValuesDoNotGetFractionalPadding) {
    for (const char* text : {"nan", "inf", "-inf"}) {
        SCOPED_TRACE(text);
        const auto value = TValueBuilder().Decimal(TDecimalValue(text, 5, 2)).Build();
        TValueParser parser(value);
        char output[16] = {};
        ASSERT_EQ(ConvertColumn(parser, SQL_C_CHAR, output, sizeof(output), nullptr), SQL_SUCCESS);
        EXPECT_STREQ(output, text);
    }
}

TEST(OdbcConvert, UnindicatedCharacterParametersAreNullTerminated) {
    char narrow[8] = "ok";
    SQLWCHAR wide[8] = {'o', 'k'};
    for (const auto& [type, data, size] : {
            std::tuple<SQLSMALLINT, SQLPOINTER, SQLLEN>{SQL_C_CHAR, narrow, sizeof(narrow)},
            {SQL_C_WCHAR, wide, sizeof(wide)}}) {
        TParamsBuilder builder;
        const TBoundParam param{1, type, SQL_VARCHAR, 8, 0, data, size, nullptr};
        ASSERT_EQ(ConvertParam(param, builder.AddParam("$p1")), SQL_SUCCESS);
        const auto value = builder.Build().GetValue("$p1");
        ASSERT_TRUE(value);
        EXPECT_EQ(TValueParser(*value).GetUtf8(), "ok");
    }
}

TEST(OdbcConvert, GuidAndIntervalBindings) {
    const auto guid = TValueBuilder()
        .Uuid(TUuidValue("12345678-9abc-def0-1234-56789abcdef0")).Build();
    TValueParser guidParser(guid);
    SQLGUID value{};
    ASSERT_EQ(ConvertColumn(guidParser, SQL_C_GUID, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value.Data1, 0x12345678);
    EXPECT_EQ(value.Data2, 0x9abc);
    EXPECT_EQ(value.Data3, 0xdef0);
    EXPECT_EQ(value.Data4[0], 0x12);
    EXPECT_EQ(value.Data4[2], 0x56);
    EXPECT_EQ(value.Data4[7], 0xf0);
    SQLLEN length = sizeof(value);
    TBoundParam param{1, SQL_C_GUID, SQL_GUID, 36, 0, &value, sizeof(value), &length};
    TParamsBuilder builder;
    ASSERT_EQ(ConvertParam(param, builder.AddParam("$p1")), SQL_SUCCESS);
    length = SQL_NULL_DATA;
    ASSERT_EQ(ConvertParam(param, builder.AddParam("$p2")), SQL_SUCCESS);
    const auto params = builder.Build();
    EXPECT_EQ(TValueParser(*params.GetValue("$p1")).GetUuid().ToString(), guidParser.GetUuid().ToString());
    EXPECT_FALSE(TValueParser(*params.GetValue("$p2")).GetOptionalUuid());

    for (const auto& interval : {TValueBuilder().Interval(-42).Build(),
                                TValueBuilder().Interval64(TWideMicroseconds(-42)).Build()}) {
        TValueParser parser(interval);
        SQLBIGINT microseconds = 0;
        EXPECT_EQ(ConvertColumn(parser, SQL_C_SBIGINT, &microseconds, 0, nullptr), SQL_SUCCESS);
        EXPECT_EQ(microseconds, -42);
    }
}

TEST(OdbcConvert, DatetimeMetadataIncludesDate) {
    const auto datetime = TValueBuilder().Datetime(TInstant::Seconds(3600)).Build();
    const auto metadata = DescribeYdbType(datetime.GetType());
    EXPECT_EQ(metadata.SqlType, SQL_TYPE_TIMESTAMP);
    EXPECT_EQ(metadata.ColumnSize, 19);
    TValueParser parser(datetime);
    SQL_TIMESTAMP_STRUCT value{};
    ASSERT_EQ(ConvertColumn(parser, SQL_C_TYPE_TIMESTAMP, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value.year, 1970);
    EXPECT_EQ(value.hour, 1);
    EXPECT_EQ(value.fraction, 0);
}

TEST(OdbcConvert, ZonedDateAndTimestampReturnCivilFields) {
    const auto date = TValueBuilder().TzDate("2018-02-07,Europe/Moscow").Build();
    const auto timestamp = TValueBuilder().TzTimestamp("2018-02-07T15:00:00.123456,Europe/Moscow").Build();
    TValueParser dateParser(date), timestampParser(timestamp);
    SQL_DATE_STRUCT day{};
    SQL_TIMESTAMP_STRUCT moment{};
    ASSERT_EQ(ConvertColumn(dateParser, SQL_C_TYPE_DATE, &day, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(day.day, 7);
    ASSERT_EQ(ConvertColumn(timestampParser, SQL_C_TYPE_TIMESTAMP, &moment, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(moment.hour, 15);
    EXPECT_EQ(moment.fraction, 123456000);
}

TEST(OdbcConvert, FloatingPointNarrowingReportsRangeAndFraction) {
    SQLINTEGER integer = 0;
    EXPECT_EQ(ConvertColumn(TOdbcScalar{1.25}, SQL_C_SLONG, &integer, 0, nullptr), SQL_SUCCESS_WITH_INFO);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "01S07");
    EXPECT_EQ(integer, 1);
    EXPECT_EQ(ConvertColumn(TOdbcScalar{2147483648.0}, SQL_C_SLONG, &integer, 0, nullptr), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22003");
    SQLREAL single = 5;
    EXPECT_EQ(ConvertColumn(TOdbcScalar{1e100}, SQL_C_FLOAT, &single, 0, nullptr), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22003");
    EXPECT_EQ(single, 5);
    SQLDOUBLE input = 1e100;
    TBoundParam param{1, SQL_C_DOUBLE, SQL_REAL, 0, 0, &input, 0, nullptr};
    TParamsBuilder builder;
    EXPECT_EQ(ConvertParam(param, builder.AddParam("$p1")), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22003");
}

TEST(OdbcConvert, UnsignedDecimalInputHonorsPrecision) {
    SQLUINTEGER value = 9999;
    TBoundParam param{1, SQL_C_ULONG, SQL_DECIMAL, 3, 0, &value, 0, nullptr};
    TParamsBuilder builder;
    EXPECT_EQ(ConvertParam(param, builder.AddParam("$p1")), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22003");
}

TEST(OdbcConvert, BinaryParametersOnlyUseExplicitLengthForEmbeddedZero) {
    char input[] = {'A', 0, 'B'};
    SQLLEN length = sizeof(input);
    for (SQLLEN* indicator : {static_cast<SQLLEN*>(nullptr), &length}) {
        TBoundParam param{1, SQL_C_BINARY, SQL_BINARY, 0, 0, input, sizeof(input), indicator};
        TParamsBuilder builder;
        ASSERT_EQ(ConvertParam(param, builder.AddParam("$p1")), SQL_SUCCESS);
        const auto value = builder.Build().GetValue("$p1");
        ASSERT_TRUE(value);
        EXPECT_EQ(TValueParser(*value).GetString(), std::string(input, indicator ? sizeof(input) : 1));
    }
}

TEST(OdbcConvert, StringToYdbUtf8) {
    const char* str = "hello";
    SQLLEN len = 5;
    TBoundParam param{
        1, SQL_C_CHAR, SQL_VARCHAR, 0, 0, (SQLPOINTER)str, len, nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetType().GetProto(), "type_id: UTF8\n");
    CheckProto(value->GetProto(), "text_value: \"hello\"\n");
}

TEST(OdbcConvert, StringToYdbBinary) {
    const char* str = "bin\x01\x02";
    SQLLEN len = 5;
    TBoundParam param{
        1, SQL_C_BINARY, SQL_BINARY, 0, 0, (SQLPOINTER)str, len, nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetType().GetProto(), "type_id: STRING\n");
    CheckProto(value->GetProto(), "bytes_value: \"bin\\001\\002\"\n");

    TValueParser parser(*value);
    SQLLEN offset = 0;
    char chunk[4];
    std::string hex;
    for (int i = 0; i < 4; ++i) {
        ASSERT_EQ(ConvertColumn(parser, SQL_C_CHAR, chunk, sizeof(chunk), &len, &offset),
            i == 3 ? SQL_SUCCESS : SQL_SUCCESS_WITH_INFO);
        hex += chunk;
    }
    EXPECT_EQ(hex, "62696e0102");
    EXPECT_EQ(ConvertColumn(parser, SQL_C_CHAR, chunk, sizeof(chunk), &len, &offset), SQL_NO_DATA);
    offset = 0;
    SQLWCHAR wide[4];
    ASSERT_EQ(ConvertColumn(parser, SQL_C_WCHAR, wide, sizeof(wide), &len, &offset), SQL_SUCCESS_WITH_INFO);
    EXPECT_EQ(len, 10 * sizeof(SQLWCHAR));
    EXPECT_EQ(wide[0], '6');
    EXPECT_EQ(wide[1], '2');
    EXPECT_EQ(wide[2], '6');
    ASSERT_EQ(ConvertColumn(parser, SQL_C_WCHAR, wide, sizeof(wide), &len, &offset), SQL_SUCCESS_WITH_INFO);
    EXPECT_EQ(wide[0], '9');
    EXPECT_EQ(wide[1], '6');
    EXPECT_EQ(wide[2], 'e');

    // Binary input to character SQL types preserves its bytes, including NULs.
    char bytes[] = {'a', 0, 'b'};
    SQLLEN length = sizeof(bytes);
    for (SQLSMALLINT type : {SQL_VARCHAR, SQL_WVARCHAR}) {
        TParamsBuilder builder;
        ASSERT_EQ(ConvertParam({1, SQL_C_BINARY, type, 0, 0, bytes, sizeof(bytes), &length},
            builder.AddParam("$p1")), SQL_SUCCESS);
        const auto converted = builder.Build().GetValue("$p1");
        TValueParser text(*converted);
        EXPECT_EQ(text.GetUtf8(), std::string(bytes, sizeof(bytes)));
    }
}

TEST(OdbcConvert, NativeValuesToCharacterParameters) {
    SQLINTEGER integer = 42;
    SQLDOUBLE real = 0.1;
    SQLREAL single = 0.1f;
    SQL_DATE_STRUCT date{1960, 2, 29};
    SQL_TIMESTAMP_STRUCT timestamp{2026, 10, 26, 12, 34, 56, 123456789};
    SQL_TIME_STRUCT time{12, 34, 56};
    const std::pair<TBoundParam, const char*> cases[] = {
        {{1, SQL_C_LONG, SQL_VARCHAR, 0, 0, &integer, 0, nullptr}, "42"},
        {{1, SQL_C_DOUBLE, SQL_VARCHAR, 0, 0, &real, 0, nullptr}, "0.1"},
        {{1, SQL_C_FLOAT, SQL_VARCHAR, 0, 0, &single, 0, nullptr}, "0.1"},
        {{1, SQL_C_TYPE_DATE, SQL_VARCHAR, 0, 0, &date, 0, nullptr}, "1960-02-29"},
        {{1, SQL_C_TYPE_TIMESTAMP, SQL_VARCHAR, 0, 0, &timestamp, 0, nullptr}, "2026-10-26 12:34:56.123456789"},
        {{1, SQL_C_TYPE_TIME, SQL_VARCHAR, 0, 0, &time, 0, nullptr}, "12:34:56"},
    };
    for (const auto& [parameter, expected] : cases) {
        TParamsBuilder builder;
        ASSERT_EQ(ConvertParam(parameter, builder.AddParam("$p1")), SQL_SUCCESS);
        const auto value = builder.Build().GetValue("$p1");
        TValueParser parser(*value);
        EXPECT_EQ(parser.GetUtf8(), expected);
    }
    date.month = 257;
    TParamsBuilder invalid;
    EXPECT_EQ(ConvertParam({1, SQL_C_TYPE_DATE, SQL_VARCHAR, 0, 0, &date, 0, nullptr},
        invalid.AddParam("$p1")), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22008");
}

TEST(OdbcConvert, CharacterToNumericParameters) {
    const std::tuple<const char*, SQLSMALLINT, const char*, int64_t> cases[] = {
        {" +42 ", SQL_INTEGER, "", 42}, {"2147483648", SQL_INTEGER, "22001", 0}, {"bad", SQL_INTEGER, "22018", 0},
        {"+-42", SQL_INTEGER, "22018", 0}, {"1.0", SQL_INTEGER, "", 1}, {"1e2", SQL_INTEGER, "", 100},
        {"1.5", SQL_INTEGER, "22001", 0}, {"1e+-2", SQL_INTEGER, "22018", 0},
        {"9007199254740993.0", SQL_BIGINT, "", 9007199254740993LL},
        {"9.223372036854775807e18", SQL_BIGINT, "", 9223372036854775807LL},
        {"0e999999999999", SQL_INTEGER, "", 0}, {"1.00000000000000000001", SQL_INTEGER, "22001", 0},
        {"1.00000000000000000001", SQL_BIT, "22001", 0},
        {"1.25", SQL_DOUBLE, "", 0}, {"1e999", SQL_DOUBLE, "22003", 0},
        {"0x10", SQL_DOUBLE, "22018", 0}, {"0X2", SQL_BIT, "22018", 0},
    };
    for (const auto& [text, type, state, expected] : cases) {
        SQLLEN length = SQL_NTS;
        const TBoundParam parameter{1, SQL_C_CHAR, type, 10, 0,
            const_cast<char*>(text), 0, &length};
        TParamsBuilder builder;
        EXPECT_EQ(ConvertParam(parameter, builder.AddParam("$p1")), *state ? SQL_ERROR : SQL_SUCCESS);
        if (*state) {
            EXPECT_STREQ(ConsumeLastConvertSqlState(), state);
        } else {
            const auto value = builder.Build().GetValue("$p1");
            TValueParser parser(*value);
            if (type == SQL_INTEGER) EXPECT_EQ(parser.GetInt32(), expected);
            else if (type == SQL_BIGINT) EXPECT_EQ(parser.GetInt64(), expected);
            else EXPECT_EQ(parser.GetDouble(), 1.25);
        }
    }
    SQLINTEGER integer = 42;
    SQLDOUBLE real = 42.75, overflow = 9223372036854775808.0;
    const std::pair<TBoundParam, const char*> numeric[] = {
        {{1, SQL_C_LONG, SQL_DOUBLE, 0, 0, &integer, 0, nullptr}, ""},
        {{1, SQL_C_DOUBLE, SQL_INTEGER, 0, 0, &real, 0, nullptr}, ""},
        {{1, SQL_C_DOUBLE, SQL_BIGINT, 0, 0, &overflow, 0, nullptr}, "22003"},
    };
    for (const auto& [parameter, state] : numeric) {
        TParamsBuilder builder;
        EXPECT_EQ(ConvertParam(parameter, builder.AddParam("$p1")), *state ? SQL_ERROR : SQL_SUCCESS);
        if (*state) EXPECT_STREQ(ConsumeLastConvertSqlState(), state);
        else {
            const auto value = builder.Build().GetValue("$p1");
            TValueParser parser(*value);
            if (parameter.ParameterType == SQL_DOUBLE) EXPECT_EQ(parser.GetDouble(), 42);
            else EXPECT_EQ(parser.GetInt32(), 42);
        }
    }
}

TEST(OdbcConvert, Int64NullToYdb) {
    SQLBIGINT v = 42;
    SQLLEN nullInd = SQL_NULL_DATA;
    TBoundParam param{
        1, SQL_C_SBIGINT, SQL_BIGINT, 0, 0, &v, sizeof(v), &nullInd
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetType().GetProto(), "optional_type {\n  item {\n    type_id: INT64\n  }\n}\n");
    CheckProto(value->GetProto(), "null_flag_value: NULL_VALUE\n");
}

TEST(OdbcConvert, StringNullToYdb) {
    const char* str = "test";
    SQLLEN nullInd = SQL_NULL_DATA;
    TBoundParam param{
        1, SQL_C_CHAR, SQL_VARCHAR, 0, 0, (SQLPOINTER)str, 4, &nullInd
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetType().GetProto(), "optional_type {\n  item {\n    type_id: UTF8\n  }\n}\n");
    CheckProto(value->GetProto(), "null_flag_value: NULL_VALUE\n");
}

TEST(OdbcConvert, Int32ToYdb) {
    SQLINTEGER v = 42;
    TBoundParam param{
        1, SQL_C_LONG, SQL_INTEGER, 0, 0, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetType().GetProto(), "type_id: INT32\n");
    CheckProto(value->GetProto(), "int32_value: 42\n");
}

TEST(OdbcConvert, NonNullValueCanUseOptionalDeclaredType) {
    SQLINTEGER v = 42;
    TBoundParam param{
        1, SQL_C_LONG, SQL_INTEGER, 0, 0, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ASSERT_EQ(ConvertParam(param, paramsBuilder.AddParam("$p1"), true), SQL_SUCCESS);
    const auto value = paramsBuilder.Build().GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetType().GetProto(),
        "optional_type {\n  item {\n    type_id: INT32\n  }\n}\n");
    CheckProto(value->GetProto(), "int32_value: 42\n");
}

TEST(OdbcConvert, Int32NegativeToYdb) {
    SQLINTEGER v = -999;
    TBoundParam param{
        1, SQL_C_LONG, SQL_INTEGER, 0, 0, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "int32_value: -999\n");
}

TEST(OdbcConvert, Int32ZeroToYdb) {
    SQLINTEGER v = 0;
    TBoundParam param{
        1, SQL_C_LONG, SQL_INTEGER, 0, 0, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "int32_value: 0\n");
}

TEST(OdbcConvert, Int32MaxToYdb) {
    SQLINTEGER v = 2147483647;  // INT32_MAX
    TBoundParam param{
        1, SQL_C_LONG, SQL_INTEGER, 0, 0, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "int32_value: 2147483647\n");
}

TEST(OdbcConvert, Int32NullToYdb) {
    SQLINTEGER v = 42;
    SQLLEN nullInd = SQL_NULL_DATA;
    TBoundParam param{
        1, SQL_C_LONG, SQL_INTEGER, 0, 0, &v, sizeof(v), &nullInd
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "null_flag_value: NULL_VALUE\n");
}

TEST(OdbcConvert, Int64NegativeToYdb) {
    SQLBIGINT v = -123456789012345LL;
    TBoundParam param{
        1, SQL_C_SBIGINT, SQL_BIGINT, 0, 0, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "int64_value: -123456789012345\n");
}

TEST(OdbcConvert, Int64ZeroToYdb) {
    SQLBIGINT v = 0;
    TBoundParam param{
        1, SQL_C_SBIGINT, SQL_BIGINT, 0, 0, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "int64_value: 0\n");
}

TEST(OdbcConvert, DoubleNegativeToYdb) {
    SQLDOUBLE v = -2.71828;
    TBoundParam param{
        1, SQL_C_DOUBLE, SQL_DOUBLE, 0, 0, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
}

TEST(OdbcConvert, DoubleZeroToYdb) {
    SQLDOUBLE v = 0.0;
    TBoundParam param{
        1, SQL_C_DOUBLE, SQL_DOUBLE, 0, 0, &v, sizeof(v), nullptr
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "double_value: 0\n");
}

TEST(OdbcConvert, DoubleNullToYdb) {
    SQLDOUBLE v = 3.14;
    SQLLEN nullInd = SQL_NULL_DATA;
    TBoundParam param{
        1, SQL_C_DOUBLE, SQL_DOUBLE, 0, 0, &v, sizeof(v), &nullInd
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "null_flag_value: NULL_VALUE\n");
}

TEST(OdbcConvert, StringEmptyToYdb) {
    const char* str = "";
    SQLLEN len = 0;
    TBoundParam param{
        1, SQL_C_CHAR, SQL_VARCHAR, 0, 0, (SQLPOINTER)str, len, &len
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "text_value: \"\"\n");
}

TEST(OdbcConvert, StringUnicodeToYdb) {
    const char* str = "Привет";
    SQLLEN len = SQL_NTS;
    TBoundParam param{
        1, SQL_C_CHAR, SQL_VARCHAR, 0, 0, (SQLPOINTER)str, 0, &len
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
}

TEST(OdbcConvert, StringWithLengthToYdb) {
    const char* str = "hello world";
    SQLLEN len = 5;  // Only "hello"
    TBoundParam param{
        1, SQL_C_CHAR, SQL_VARCHAR, 0, 0, (SQLPOINTER)str, len, &len
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "text_value: \"hello\"\n");
}

TEST(OdbcConvert, StringNullTerminatedToYdb) {
    const char* str = "test";
    SQLLEN len = SQL_NTS;
    TBoundParam param{
        1, SQL_C_CHAR, SQL_VARCHAR, 0, 0, (SQLPOINTER)str, 0, &len
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "text_value: \"test\"\n");
}


TEST(OdbcConvert, BinaryNullToYdb) {
    const char* data = "\x01\x02\x03";
    SQLLEN nullInd = SQL_NULL_DATA;
    TBoundParam param{
        1, SQL_C_BINARY, SQL_BINARY, 0, 0, (SQLPOINTER)data, 3, &nullInd
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "null_flag_value: NULL_VALUE\n");
}

TEST(OdbcConvert, BinaryEmptyToYdb) {
    const char* data = "";
    SQLLEN len = 0;
    TBoundParam param{
        1, SQL_C_BINARY, SQL_BINARY, 0, 0, (SQLPOINTER)data, len, &len
    };
    TParamsBuilder paramsBuilder;
    ConvertParam(param, paramsBuilder.AddParam("$p1"));
    auto params = paramsBuilder.Build();
    auto value = params.GetValue("$p1");
    ASSERT_TRUE(value);
    CheckProto(value->GetProto(), "bytes_value: \"\"\n");
}

TEST(OdbcConvert, VirtualScalarUsesSharedIntegerConversion) {
    const TOdbcScalar value = int64_t{123};
    SQLSMALLINT result = 0;
    SQLLEN length = 0;

    ASSERT_EQ(ConvertColumn(value, SQL_C_SHORT, &result, sizeof(result), &length), SQL_SUCCESS);
    EXPECT_EQ(result, 123);
    EXPECT_EQ(length, sizeof(result));
}

TEST(OdbcConvert, VirtualScalarPreservesRangeSqlState) {
    const TOdbcScalar value = uint64_t{256};
    SQLCHAR result = 0;

    EXPECT_EQ(ConvertColumn(value, SQL_C_UTINYINT, &result, sizeof(result), nullptr), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22003");
}

TEST(OdbcConvert, VirtualScalarNullRequiresIndicator) {
    const TOdbcScalar value = std::monostate{};

    EXPECT_EQ(ConvertColumn(value, SQL_C_CHAR, nullptr, 0, nullptr), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22002");
}

TEST(OdbcConvert, InvalidUtf8ToWidePreservesConversionState) {
    const TOdbcScalar value = std::string("\xff", 1);
    SQLWCHAR output[2] = {};

    EXPECT_EQ(ConvertColumn(value, SQL_C_WCHAR, output, sizeof(output), nullptr), SQL_ERROR);
    EXPECT_STREQ(ConsumeLastConvertSqlState(), "22018");
}
