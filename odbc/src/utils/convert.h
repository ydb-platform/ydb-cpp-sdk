#pragma once

#include "bindings.h"

#include <ydb-cpp-sdk/client/params/params.h>

#include "odbc_compat.h"

#include <optional>
#include <string>
#include <variant>

namespace NYdb::NOdbc {

using TOdbcScalar = std::variant<std::monostate, int64_t, uint64_t, double, std::string>;

using TWideDataCache = std::optional<std::basic_string<SQLWCHAR>>;

struct TNumericFormat {
    SQLULEN Precision = 0;
    SQLSMALLINT Scale = 0;
};

SQLRETURN ConvertParam(
    const TBoundParam& param,
    TParamValueBuilder& builder,
    bool optional = false);
SQLRETURN ConvertColumn(const TOdbcScalar& value, SQLSMALLINT targetType, SQLPOINTER targetValue,
                        SQLLEN bufferLength, SQLLEN* strLenOrInd, SQLLEN* offset = nullptr,
                        const TNumericFormat* numeric = nullptr, TWideDataCache* wideCache = nullptr);
SQLRETURN ConvertColumn(TValueParser& parser, SQLSMALLINT targetType, SQLPOINTER targetValue,
                        SQLLEN bufferLength, SQLLEN* strLenOrInd, SQLLEN* offset = nullptr,
                        const TNumericFormat* numeric = nullptr, TWideDataCache* wideCache = nullptr);
const char* ConsumeLastConvertSqlState();

} // namespace NYdb::NOdbc
