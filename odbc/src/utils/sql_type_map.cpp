#include "sql_type_map.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace NYdb::NOdbc {
namespace {

constexpr std::array TypeSpecs{
    TSqlTypeSpec{SQL_GUID, "GUID", EParamType::Uuid, "Uuid", 36, true},
    TSqlTypeSpec{SQL_BIGINT, "BIGINT", EParamType::Int64, "Int64", 19, true},
    TSqlTypeSpec{SQL_INTEGER, "INTEGER", EParamType::Int32, "Int32", 10, true},
    TSqlTypeSpec{SQL_SMALLINT, "SMALLINT", EParamType::Int16, "Int16", 5, true},
    TSqlTypeSpec{SQL_DOUBLE, "DOUBLE", EParamType::Double, "Double", 15, true},
    TSqlTypeSpec{SQL_REAL, "REAL", EParamType::Float, "Float", 7, true},
    TSqlTypeSpec{SQL_VARCHAR, "VARCHAR", EParamType::Utf8, "Utf8", 0, true},
    TSqlTypeSpec{SQL_CHAR, "CHAR", EParamType::Utf8, "Utf8", 0, true},
    TSqlTypeSpec{SQL_LONGVARCHAR, "LONGVARCHAR", EParamType::Utf8, "Utf8", 0, false},
    TSqlTypeSpec{SQL_WCHAR, "WCHAR", EParamType::Utf8, "Utf8", 0, false},
    TSqlTypeSpec{SQL_WVARCHAR, "WVARCHAR", EParamType::Utf8, "Utf8", 0, false},
    TSqlTypeSpec{SQL_WLONGVARCHAR, "WLONGVARCHAR", EParamType::Utf8, "Utf8", 0, false},
    TSqlTypeSpec{SQL_BIT, "BIT", EParamType::Bool, "Bool", 1, true},
    TSqlTypeSpec{SQL_TINYINT, "TINYINT", EParamType::Int8, "Int8", 3, true},
    TSqlTypeSpec{SQL_FLOAT, "FLOAT", EParamType::Double, "Double", 15, false},
    TSqlTypeSpec{SQL_DECIMAL, "DECIMAL", EParamType::Decimal, "Decimal(22, 9)", 22, true},
    TSqlTypeSpec{SQL_NUMERIC, "NUMERIC", EParamType::Decimal, "Decimal(22, 9)", 22, false},
    TSqlTypeSpec{SQL_BINARY, "BINARY", EParamType::String, "String", 0, false},
    TSqlTypeSpec{SQL_VARBINARY, "VARBINARY", EParamType::String, "String", 0, true},
    TSqlTypeSpec{SQL_LONGVARBINARY, "LONGVARBINARY", EParamType::String, "String", 0, false},
    TSqlTypeSpec{SQL_TYPE_DATE, "DATE", EParamType::Date, "Date", 10, true},
    TSqlTypeSpec{SQL_TYPE_TIME, "TIME", EParamType::Datetime, "Datetime", 8, true},
    TSqlTypeSpec{SQL_TYPE_TIMESTAMP, "TIMESTAMP", EParamType::Timestamp, "Timestamp", 26, true},
};

std::optional<TParamTypeSpec> UnsignedType(SQLSMALLINT sqlType, const TBoundParam& param) {
    const auto cType = param.ValueType;
    if (!param.Unsigned && cType != SQL_C_UTINYINT && cType != SQL_C_USHORT
        && cType != SQL_C_ULONG && cType != SQL_C_UBIGINT) {
        return std::nullopt;
    }
    switch (sqlType) {
        case SQL_TINYINT: return TParamTypeSpec{EParamType::Uint8, "Uint8"};
        case SQL_SMALLINT: return TParamTypeSpec{EParamType::Uint16, "Uint16"};
        case SQL_INTEGER: return TParamTypeSpec{EParamType::Uint32, "Uint32"};
        case SQL_BIGINT: return TParamTypeSpec{EParamType::Uint64, "Uint64"};
        default: return std::nullopt;
    }
}

SQLSMALLINT CanonicalType(SQLSMALLINT type) {
    if (type == SQL_DATE) {
        return SQL_TYPE_DATE;
    }
    if (type == SQL_TIME) {
        return SQL_TYPE_TIME;
    }
    return type == SQL_TIMESTAMP ? SQL_TYPE_TIMESTAMP : type;
}

} // namespace

std::span<const TSqlTypeSpec> GetSqlTypeSpecs() {
    return TypeSpecs;
}

const TSqlTypeSpec* FindSqlTypeSpec(SQLSMALLINT sqlType) {
    const auto it = std::ranges::find(TypeSpecs, sqlType, &TSqlTypeSpec::Type);
    return it == TypeSpecs.end() ? nullptr : &*it;
}

SQLLEN GetDisplaySize(SQLSMALLINT sqlType, SQLLEN size, bool isUnsigned) {
    switch (sqlType) {
        case SQL_TINYINT: case SQL_SMALLINT: case SQL_INTEGER: case SQL_BIGINT:
            return size + !isUnsigned;
        case SQL_REAL: return 14;
        case SQL_FLOAT: case SQL_DOUBLE: return 24;
        case SQL_DECIMAL: case SQL_NUMERIC: return size + 2;
        default: return size;
    }
}

SQLULEN GetCTypeSize(SQLSMALLINT cType, SQLLEN variableLength) {
    if (cType == SQL_C_CHAR || cType == SQL_C_WCHAR || cType == SQL_C_BINARY) {
        return static_cast<SQLULEN>(std::max<SQLLEN>(variableLength, 0));
    }
    if (const auto size = VisitCInteger(cType, [](auto type) {
            return sizeof(typename decltype(type)::type);
        })) {
        return *size;
    }
    switch (cType) {
        case SQL_C_FLOAT: return sizeof(SQLREAL);
        case SQL_C_DOUBLE: return sizeof(SQLDOUBLE);
        case SQL_C_TYPE_DATE: return sizeof(SQL_DATE_STRUCT);
#if defined(SQL_C_DATE) && SQL_C_DATE != SQL_C_TYPE_DATE
        case SQL_C_DATE: return sizeof(SQL_DATE_STRUCT);
#endif
        case SQL_C_TYPE_TIME: return sizeof(SQL_TIME_STRUCT);
#if defined(SQL_C_TIME) && SQL_C_TIME != SQL_C_TYPE_TIME
        case SQL_C_TIME: return sizeof(SQL_TIME_STRUCT);
#endif
        case SQL_C_TYPE_TIMESTAMP: return sizeof(SQL_TIMESTAMP_STRUCT);
#if defined(SQL_C_TIMESTAMP) && SQL_C_TIMESTAMP != SQL_C_TYPE_TIMESTAMP
        case SQL_C_TIMESTAMP: return sizeof(SQL_TIMESTAMP_STRUCT);
#endif
        case SQL_C_GUID: return sizeof(SQLGUID);
        case SQL_C_NUMERIC: return sizeof(SQL_NUMERIC_STRUCT);
        default: return static_cast<SQLULEN>(std::max<SQLLEN>(variableLength, 0));
    }
}

SQLSMALLINT ResolveCType(SQLSMALLINT cType, SQLSMALLINT sqlType, bool isUnsigned) {
    if (cType != SQL_C_DEFAULT) {
        return cType;
    }
    switch (CanonicalType(sqlType)) {
        case SQL_TINYINT: return isUnsigned ? SQL_C_UTINYINT : SQL_C_STINYINT;
        case SQL_SMALLINT: return isUnsigned ? SQL_C_USHORT : SQL_C_SSHORT;
        case SQL_INTEGER: return isUnsigned ? SQL_C_ULONG : SQL_C_SLONG;
        case SQL_BIGINT: return isUnsigned ? SQL_C_UBIGINT : SQL_C_SBIGINT;
        case SQL_BIT: return SQL_C_BIT;
        case SQL_REAL: return SQL_C_FLOAT;
        case SQL_FLOAT: case SQL_DOUBLE: return SQL_C_DOUBLE;
        case SQL_BINARY: case SQL_VARBINARY: case SQL_LONGVARBINARY: return SQL_C_BINARY;
        case SQL_WCHAR: case SQL_WVARCHAR: case SQL_WLONGVARCHAR: return SQL_C_WCHAR;
        case SQL_TYPE_DATE: return SQL_C_TYPE_DATE;
        case SQL_TYPE_TIME: return SQL_C_TYPE_TIME;
        case SQL_TYPE_TIMESTAMP: return SQL_C_TYPE_TIMESTAMP;
        case SQL_GUID: return SQL_C_GUID;
        default: return SQL_C_CHAR;
    }
}

std::string MapSqlTypeToken(std::string_view sqlType) {
    std::string key(sqlType);
    std::ranges::transform(key, key.begin(), [](unsigned char byte) {
        return static_cast<char>(std::toupper(byte));
    });
    if (key.starts_with("SQL_")) {
        key.erase(0, 4);
    }
    if (key.starts_with("TYPE_")) {
        key.erase(0, 5);
    }
    const auto it = std::ranges::find(TypeSpecs, key, &TSqlTypeSpec::Name);
    return it == TypeSpecs.end() ? key : std::string(it->YqlType);
}

std::optional<TParamTypeSpec> ResolveParamType(const TBoundParam& param) {
    const SQLSMALLINT sqlType = CanonicalType(param.ParameterType);
    const TSqlTypeSpec* spec = FindSqlTypeSpec(sqlType);
    if (!spec) {
        return std::nullopt;
    }
    if (param.WideTemporal == EWideTemporal::Date32 && sqlType == SQL_TYPE_DATE)
        return TParamTypeSpec{EParamType::Date32, "Date32"};
    if (param.WideTemporal == EWideTemporal::Datetime && sqlType == SQL_TYPE_TIMESTAMP)
        return TParamTypeSpec{EParamType::Datetime, "Datetime"};
    if (param.WideTemporal == EWideTemporal::Datetime64 && sqlType == SQL_TYPE_TIMESTAMP)
        return TParamTypeSpec{EParamType::Datetime64, "Datetime64"};
    if (param.WideTemporal == EWideTemporal::Timestamp64 && sqlType == SQL_TYPE_TIMESTAMP)
        return TParamTypeSpec{EParamType::Timestamp64, "Timestamp64"};
    if (auto type = UnsignedType(sqlType, param)) {
        return type;
    }
    if (sqlType == SQL_DECIMAL || sqlType == SQL_NUMERIC) {
        const SQLULEN precision = param.ColumnSize ? param.ColumnSize : 22;
        const SQLSMALLINT scale = param.ColumnSize ? param.DecimalDigits : 9;
        if (!precision || precision > 35 || scale < 0 || static_cast<SQLULEN>(scale) > precision) {
            return std::nullopt;
        }
        return TParamTypeSpec{EParamType::Decimal,
                              "Decimal(" + std::to_string(precision) + ", "
                                  + std::to_string(scale) + ")",
                              precision, scale};
    }
    return TParamTypeSpec{spec->ParamType, std::string(spec->YqlType)};
}

} // namespace NYdb::NOdbc
