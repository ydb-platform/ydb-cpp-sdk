#include <ydb-cpp-sdk/client/proto/accessor.h>

#include "statement.h"

#include "utils/sql_like.h"
#include "utils/sql_type_map.h"
#include "utils/types.h"
#include "utils/util.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <ranges>
#include <string_view>
#include <tuple>
#include <utility>

namespace NYdb::NOdbc {
namespace {

TColumnMeta C(std::string_view name, SQLSMALLINT type, SQLULEN size,
              SQLSMALLINT nullable = SQL_NULLABLE) {
    return {std::string(name), type, size, nullable};
}

TColumnMeta V(std::string_view name, SQLULEN size = 128,
              SQLSMALLINT nullable = SQL_NULLABLE) {
    return C(name, SQL_VARCHAR, size, nullable);
}

TColumnMeta N(std::string_view name, SQLSMALLINT type,
              SQLSMALLINT nullable = SQL_NULLABLE) {
    const auto* spec = FindSqlTypeSpec(type);
    return C(name, type, spec ? spec->ColumnSize : 0, nullable);
}

const TColumnMeta kColumnsSchema[] = {
    V("TABLE_CAT"),
    V("TABLE_SCHEM"),
    V("TABLE_NAME", 128, SQL_NO_NULLS),
    V("COLUMN_NAME", 128, SQL_NO_NULLS),
    N("DATA_TYPE", SQL_SMALLINT, SQL_NO_NULLS),
    V("TYPE_NAME", 128, SQL_NO_NULLS),
    N("COLUMN_SIZE", SQL_INTEGER),
    N("BUFFER_LENGTH", SQL_INTEGER),
    N("DECIMAL_DIGITS", SQL_SMALLINT),
    N("NUM_PREC_RADIX", SQL_SMALLINT),
    N("NULLABLE", SQL_SMALLINT, SQL_NO_NULLS),
    V("REMARKS", 762),
    V("COLUMN_DEF", 254),
    N("SQL_DATA_TYPE", SQL_SMALLINT, SQL_NO_NULLS),
    N("SQL_DATETIME_SUB", SQL_SMALLINT),
    N("CHAR_OCTET_LENGTH", SQL_INTEGER),
    N("ORDINAL_POSITION", SQL_INTEGER, SQL_NO_NULLS),
    V("IS_NULLABLE", 254, SQL_NO_NULLS),
};

const TColumnMeta kTablesSchema[] = {
    V("TABLE_CAT"),
    V("TABLE_SCHEM"),
    V("TABLE_NAME", 128, SQL_NO_NULLS),
    V("TABLE_TYPE", 128, SQL_NO_NULLS),
    V("REMARKS", 254),
};

const TColumnMeta kTypeInfoSchema[] = {
    V("TYPE_NAME", 128, SQL_NO_NULLS),
    N("DATA_TYPE", SQL_SMALLINT, SQL_NO_NULLS),
    N("COLUMN_SIZE", SQL_INTEGER),
    V("LITERAL_PREFIX"),
    V("LITERAL_SUFFIX"),
    V("CREATE_PARAMS"),
    N("NULLABLE", SQL_SMALLINT, SQL_NO_NULLS),
    N("CASE_SENSITIVE", SQL_SMALLINT, SQL_NO_NULLS),
    N("SEARCHABLE", SQL_SMALLINT, SQL_NO_NULLS),
    N("UNSIGNED_ATTRIBUTE", SQL_SMALLINT),
    N("FIXED_PREC_SCALE", SQL_SMALLINT, SQL_NO_NULLS),
    N("AUTO_UNIQUE_VALUE", SQL_SMALLINT),
    V("LOCAL_TYPE_NAME"),
    N("MINIMUM_SCALE", SQL_SMALLINT),
    N("MAXIMUM_SCALE", SQL_SMALLINT),
    N("SQL_DATA_TYPE", SQL_SMALLINT, SQL_NO_NULLS),
    N("SQL_DATETIME_SUB", SQL_SMALLINT),
    N("NUM_PREC_RADIX", SQL_INTEGER),
    N("INTERVAL_PRECISION", SQL_SMALLINT),
};

const TColumnMeta kStatisticsSchema[] = {
    V("TABLE_CAT"),
    V("TABLE_SCHEM"),
    V("TABLE_NAME", 128, SQL_NO_NULLS),
    N("NON_UNIQUE", SQL_SMALLINT),
    V("INDEX_QUALIFIER"),
    V("INDEX_NAME"),
    N("TYPE", SQL_SMALLINT, SQL_NO_NULLS),
    N("ORDINAL_POSITION", SQL_SMALLINT),
    V("COLUMN_NAME"),
    C("ASC_OR_DESC", SQL_CHAR, 1),
    N("CARDINALITY", SQL_INTEGER),
    N("PAGES", SQL_INTEGER),
    V("FILTER_CONDITION"),
};

using EEntry = NScheme::ESchemeEntryType;
constexpr std::pair<EEntry, std::string_view> kTableTypes[] = {
    {EEntry::Table, "TABLE"}, {EEntry::View, "VIEW"},
    {EEntry::ColumnTable, "COLUMN_TABLE"}, {EEntry::ExternalTable, "EXTERNAL_TABLE"},
    {EEntry::SysView, "SYSTEM VIEW"},
};

bool IsTable(EEntry type) {
    return type == EEntry::Table || type == EEntry::ColumnTable;
}

const TColumnMeta kSpecialColumnsSchema[] = {
    N("SCOPE", SQL_SMALLINT),
    V("COLUMN_NAME", 128, SQL_NO_NULLS),
    N("DATA_TYPE", SQL_SMALLINT, SQL_NO_NULLS),
    V("TYPE_NAME", 128, SQL_NO_NULLS),
    N("COLUMN_SIZE", SQL_INTEGER),
    N("BUFFER_LENGTH", SQL_INTEGER),
    N("DECIMAL_DIGITS", SQL_SMALLINT),
    N("PSEUDO_COLUMN", SQL_SMALLINT, SQL_NO_NULLS),
};

const TColumnMeta kPrimaryKeysSchema[] = {
    V("TABLE_CAT"),
    V("TABLE_SCHEM"),
    V("TABLE_NAME", 128, SQL_NO_NULLS),
    V("COLUMN_NAME", 128, SQL_NO_NULLS),
    N("KEY_SEQ", SQL_SMALLINT, SQL_NO_NULLS),
    V("PK_NAME"),
};

const TColumnMeta kForeignKeysSchema[] = {
    V("PKTABLE_CAT"),
    V("PKTABLE_SCHEM"),
    V("PKTABLE_NAME", 128, SQL_NO_NULLS),
    V("PKCOLUMN_NAME", 128, SQL_NO_NULLS),
    V("FKTABLE_CAT"),
    V("FKTABLE_SCHEM"),
    V("FKTABLE_NAME", 128, SQL_NO_NULLS),
    V("FKCOLUMN_NAME", 128, SQL_NO_NULLS),
    N("KEY_SEQ", SQL_SMALLINT, SQL_NO_NULLS),
    N("UPDATE_RULE", SQL_SMALLINT),
    N("DELETE_RULE", SQL_SMALLINT),
    V("FK_NAME"),
    V("PK_NAME"),
    N("DEFERRABILITY", SQL_SMALLINT),
};

const TColumnMeta kColumnPrivilegesSchema[] = {
    V("TABLE_CAT"),
    V("TABLE_SCHEM"),
    V("TABLE_NAME", 128, SQL_NO_NULLS),
    V("COLUMN_NAME", 128, SQL_NO_NULLS),
    V("GRANTOR"),
    V("GRANTEE", 128, SQL_NO_NULLS),
    V("PRIVILEGE", 128, SQL_NO_NULLS),
    V("IS_GRANTABLE"),
};

TOdbcScalar Null() {
    return std::monostate{};
}

template <class T>
TOdbcScalar I(T value) {
    return static_cast<int64_t>(value);
}

template <class T>
TOdbcScalar Maybe(const std::optional<T>& value) {
    return value ? I(*value) : Null();
}

TOdbcScalar Int32OrNull(uint64_t value) {
    // CARDINALITY is SQL_INTEGER; NULL is safer than reporting a clipped row count.
    return value <= static_cast<uint64_t>(std::numeric_limits<SQLINTEGER>::max())
        ? I(static_cast<SQLINTEGER>(value))
        : Null();
}

std::pair<std::string, bool> GetLiteralPrefix(std::string_view pattern) {
    std::string prefix;
    for (size_t i = 0; i < pattern.size(); ++i) {
        const char ch = pattern[i];
        if (ch == '\\' && i + 1 < pattern.size()
            && (pattern[i + 1] == '%' || pattern[i + 1] == '_'
                || pattern[i + 1] == '\\')) {
            prefix.push_back(pattern[++i]);
        } else if (ch == '%' || ch == '_') {
            return {prefix, true};
        } else {
            prefix.push_back(ch);
        }
    }
    return {prefix, false};
}

bool IsExplicitEmpty(const TMetadataArgument& value) {
    return value && value->empty();
}

bool IsSpecialValue(const TMetadataArgument& value, std::string_view special) {
    return value && *value == special;
}

TOdbcScalar GetSqlDataType(SQLSMALLINT type) {
    return I(IsDateTimeType(type) ? SQL_DATETIME : type);
}

TOdbcScalar GetDateTimeSub(SQLSMALLINT type) {
    switch (type) {
        case SQL_TYPE_DATE: return I(SQL_CODE_DATE);
        case SQL_TYPE_TIME: return I(SQL_CODE_TIME);
        case SQL_TYPE_TIMESTAMP: return I(SQL_CODE_TIMESTAMP);
        default: return Null();
    }
}

TOdbcScalar ColumnDefault(const Ydb::Table::ColumnMeta& column, SQLSMALLINT type, bool ansi) {
    if (!column.has_from_literal()) return Null();
    const auto& literal = column.from_literal();
    const TValue value(TType(literal.type()), literal.value());
    TValueParser parser(value);
    char text[255]{};
    SQLLEN bytes = 0;
    if (ConvertColumn(parser, SQL_C_CHAR, text, sizeof(text), &bytes) != SQL_SUCCESS) return "TRUNCATED";
    if (bytes == SQL_NULL_DATA) return "NULL";
    if (type == SQL_BIT) return literal.value().bool_value() ? "TRUE" : "FALSE";
    if (type == SQL_VARBINARY) {
        // SQL_C_CHAR returns hexadecimal digits for a binary value.
        if (ansi || bytes > 124) return "TRUNCATED";
        std::string binary = "'";
        for (SQLLEN i = 0; i < bytes; i += 2) {
            binary += "\\x";
            binary.append(text + i, 2);
        }
        return binary + "'s";
    }
    if (type != SQL_VARCHAR && type != SQL_GUID && !IsDateTimeType(type)) return std::string(text, bytes);
    std::string quoted = "'";
    for (char c : std::string_view(text, bytes)) {
        if (c == 0) return "TRUNCATED";
        if (c == '\'' || (!ansi && c == '\\')) quoted += ansi ? '\'' : '\\';
        quoted += c;
    }
    quoted += '\'';
    return quoted.size() <= 254 ? quoted : "TRUNCATED";
}

TOdbcScalar GetColumnSize(const TYdbTypeInfo& type) {
    return I(static_cast<SQLINTEGER>(type.ColumnSize));
}

bool ColumnIsNotNull(const NTable::TTableColumn& column, const TYdbTypeInfo& type) {
    return type.Nullable == SQL_NO_NULLS || column.NotNull.value_or(false);
}

TOdbcScalar GetBufferLength(const TYdbTypeInfo& type) {
    switch (type.SqlType) {
        case SQL_BIT: case SQL_TINYINT: return I(sizeof(SQLCHAR));
        case SQL_SMALLINT: return I(sizeof(SQLSMALLINT));
        case SQL_INTEGER: case SQL_REAL: return I(sizeof(SQLINTEGER));
        case SQL_BIGINT: case SQL_DOUBLE: return I(sizeof(SQLBIGINT));
        case SQL_TYPE_DATE: return I(sizeof(SQL_DATE_STRUCT));
        case SQL_TYPE_TIME: return I(sizeof(SQL_TIME_STRUCT));
        case SQL_TYPE_TIMESTAMP: return I(sizeof(SQL_TIMESTAMP_STRUCT));
        case SQL_GUID: return I(sizeof(SQLGUID));
        default: return GetColumnSize(type);
    }
}

TOdbcScalar GetCharOctetLength(const TYdbTypeInfo& type) {
    switch (type.SqlType) {
        case SQL_CHAR: case SQL_VARCHAR: case SQL_LONGVARCHAR:
        case SQL_WCHAR: case SQL_WVARCHAR: case SQL_WLONGVARCHAR:
        case SQL_BINARY: case SQL_VARBINARY:
        case SQL_LONGVARBINARY:
            return GetColumnSize(type);
        default: return Null();
    }
}

std::string GetMetadataCatalogName(const TConnection& connection) {
    std::string catalog = connection.GetCatalogBinding().Catalog;
    // TABLE_CAT is an identifier. The leading slash belongs to YDB's absolute
    // path syntax and is supplied separately as SQL_CATALOG_NAME_SEPARATOR.
    if (catalog.starts_with('/')) {
        catalog.erase(0, 1);
    }
    return catalog;
}

bool MatchesTableTypeFilter(std::string_view filter, std::string_view entryType) {
    if (filter.empty()) {
        return true;
    }
    while (true) {
        const size_t comma = filter.find(',');
        std::string_view token = filter.substr(0, comma);
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.front()))) {
            token.remove_prefix(1);
        }
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back()))) {
            token.remove_suffix(1);
        }
        if (token.size() >= 2 && token.front() == '\'' && token.back() == '\'') {
            token = token.substr(1, token.size() - 2);
        }
        if (token.size() == entryType.size()
            && StartsWithPrefix(entryType.data(), entryType.size(), token.data(), token.size())) {
            return true;
        }
        if (comma == std::string_view::npos) {
            return false;
        }
        filter.remove_prefix(comma + 1);
    }
}

TTable BuildTypeInfoRows(SQLSMALLINT dataType) {
    if (dataType == SQL_DATE) {
        dataType = SQL_TYPE_DATE;
    } else if (dataType == SQL_TIME) {
        dataType = SQL_TYPE_TIME;
    } else if (dataType == SQL_TIMESTAMP) {
        dataType = SQL_TYPE_TIMESTAMP;
    }

    TTable table;
    for (const TSqlTypeSpec& spec : GetSqlTypeSpecs()) {
        if ((dataType == SQL_ALL_TYPES && !spec.Advertise)
            || (dataType != SQL_ALL_TYPES && spec.Type != dataType)) {
            continue;
        }
        const bool text = spec.ParamType == EParamType::Utf8;
        const bool decimal = spec.ParamType == EParamType::Decimal;
        const std::string typeName(decimal ? "Decimal" : spec.YqlType);
        const bool numeric = decimal
            || (spec.ParamType >= EParamType::Int8 && spec.ParamType <= EParamType::Double);
        const TOdbcScalar literalPrefix = spec.Type == SQL_TYPE_DATE ? TOdbcScalar("{d '")
            : spec.Type == SQL_TYPE_TIME ? TOdbcScalar("{t '")
            : spec.Type == SQL_TYPE_TIMESTAMP ? TOdbcScalar("{ts '")
            : text ? TOdbcScalar("'") : Null();
        const TOdbcScalar literalSuffix = IsDateTimeType(spec.Type) ? TOdbcScalar("'}")
            : text ? TOdbcScalar("'") : Null();
        table.push_back({
            typeName, I(spec.Type), I(decimal ? 35 : static_cast<SQLINTEGER>(spec.ColumnSize)),
            literalPrefix, literalSuffix,
            decimal ? TOdbcScalar("precision,scale") : Null(), I(SQL_NULLABLE),
            I(text), I(SQL_PRED_SEARCHABLE), numeric ? I(SQL_FALSE) : Null(), I(SQL_FALSE), I(SQL_FALSE), typeName,
            numeric ? I(0) : Null(), numeric ? I(decimal ? 35 : 0) : Null(),
            GetSqlDataType(spec.Type), GetDateTimeSub(spec.Type), numeric ? I(10) : Null(), Null(),
        });
    }
    std::ranges::sort(table, {}, [](const auto& row) {
        return std::tie(std::get<int64_t>(row[1]), std::get<std::string>(row[0]));
    });
    return table;
}

} // namespace

struct TStatement::TMetadataName {
    std::string_view Name;
    bool Pattern;
    bool Fold;

    TMetadataName(std::string_view name, bool metadataId, bool patternsAllowed)
        : Name(name), Pattern(patternsAllowed && !metadataId), Fold(metadataId)
    {
        if (!metadataId) return;
        while (Name.ends_with(' ')) Name.remove_suffix(1);
        const auto first = Name.find_first_not_of(' ');
        if (first < Name.size() && Name[first] == '`' && Name.ends_with('`') && Name.size() > first + 1) {
            Name = Name.substr(first + 1, Name.size() - first - 2);
            Fold = false;
        }
    }

    bool StartsWith(std::string_view value, std::string_view prefix) const {
        return Fold ? StartsWithPrefix(value.data(), value.size(), prefix.data(), prefix.size())
                    : value.starts_with(prefix);
    }

    bool Matches(std::string_view value) const {
        return Pattern ? SqlLikeMatch(value, Name) : value.size() == Name.size() && StartsWith(value, Name);
    }
};

template <class Visitor>
void TStatement::WithTableSession(Visitor&& visitor) {
    CheckCancellation();
    auto client = GetConnection().GetTableClient();
    if (!client) {
        throw TOdbcException("HY000", 0, "No client connection");
    }
    auto describe = WithSession<NTable::TTableClient>([&](NTable::TSession session) {
        auto result = visitor(std::move(session));
        CheckCancellation();
        return result;
    });
    NStatusHelpers::ThrowOnError(client->RetryOperationSync(describe,
        MakeExecutionRetrySettings().Idempotent().RetryNotFound(false)));
}

template <class Visitor>
void TStatement::DescribeTable(const std::string& path, Visitor&& visitor, bool withTableStatistics) {
    WithTableSession([&](NTable::TSession session) {
        auto settings = NTable::TDescribeTableSettings()
            .WithTableStatistics(withTableStatistics).Deadline(QueryDeadline_);
        auto result = session.DescribeTable(path, settings).ExtractValueSync();
        if (result.IsSuccess()) {
            visitor(result.GetTableDescription());
        }
        return TStatus(result);
    });
}

std::vector<TColumnMeta> TStatement::ReadParamMetadata(const TParamMetadataQuery& query) {
    if (!query.Table.empty()) {
        // Even SELECT ... WHERE FALSE can require SELECT ROW on a write-only table.
        std::string path = query.Table;
        if (!path.starts_with('/')) {
            const auto catalog = GetConnection().GetCatalogBinding().Catalog;
            path.insert(0, catalog.empty() || catalog == "/" ? "/" : catalog + "/");
        }
        std::vector<TColumn> params;
        try {
            DescribeTable(path, [&](const auto& description) {
                const auto columns = description.GetTableColumns();
                for (const auto& name : query.Columns) {
                    const auto column = std::ranges::find(columns, name, &NTable::TTableColumn::Name);
                    if (column == columns.end()) return;
                    params.emplace_back(name, column->Type);
                }
            });
            if (params.size() == query.Columns.size()) {
                return MakeColumnMeta(params, true);
            }
        } catch (const NStatusHelpers::TYdbErrorException& error) {
            // Views and targets without DESCRIBE SCHEMA may still support a metadata query.
            const auto status = error.GetStatus().GetStatus();
            if (status != EStatus::UNAUTHORIZED && status != EStatus::SCHEME_ERROR
                && status != EStatus::NOT_FOUND) {
                throw;
            }
        }
    }
    return MakeColumnMeta(ReadQuerySchema(query.Sql).GetColumnsMeta(), true);
}

SQLRETURN TStatement::Columns(const TMetadataArgument& catalogName,
                              const TMetadataArgument& schemaName,
                              const TMetadataArgument& tableName,
                              const TMetadataArgument& columnName) {
    if (Attributes_.GetMetadataId() == SQL_TRUE
        && (!catalogName || !schemaName || !tableName || !columnName)) {
        return AddError("HY009", 0, "Identifier arguments must not be null");
    }
    ResetForMetadata();
    const bool patternsAllowed = Attributes_.GetMetadataId() != SQL_TRUE;
    if (!MetadataNamespaceMatches(catalogName, schemaName, false, patternsAllowed)) {
        SetCursor(CreateVirtualCursor(kColumnsSchema));
        return SQL_SUCCESS;
    }

    const std::string catalog = GetMetadataCatalogName(GetConnection());
    TTable table;
    const TMetadataName columnFilter(columnName ? std::string_view(*columnName) : std::string_view{},
                                     Attributes_.GetMetadataId(), patternsAllowed);
    for (const auto& entry : GetMetadataEntries(tableName, patternsAllowed)) {
        const auto appendColumn = [&](size_t index, const std::string& name, const TType& ydbType, bool notNull,
                                      const Ydb::Table::ColumnMeta* column = nullptr) {
            if (columnName && !columnFilter.Matches(name)) {
                return;
            }
            const auto type = DescribeYdbType(ydbType);
            notNull = notNull || type.Nullable == SQL_NO_NULLS;
            table.push_back({
                catalog, Null(), GetMetadataTableName(entry.Name), name, I(type.SqlType),
                type.TypeName, GetColumnSize(type), GetBufferLength(type), Maybe(type.DecimalDigits),
                Maybe(type.Radix), I(notNull ? SQL_NO_NULLS : SQL_NULLABLE), Null(),
                column ? ColumnDefault(*column, type.SqlType, GetConnection().UsesAnsiSql()) : Null(),
                GetSqlDataType(type.SqlType), GetDateTimeSub(type.SqlType),
                GetCharOctetLength(type), I(static_cast<SQLINTEGER>(index + 1)),
                std::string(notNull ? "NO" : "YES"),
            });
        };
        try {
            if (entry.Type == EEntry::View) {
                std::string query = "SELECT * FROM `";
                for (const char ch : entry.Name) {
                    if (ch == '`' || ch == '\\') {
                        query.push_back('\\');
                    }
                    query.push_back(ch);
                }
                const auto schema = ReadQuerySchema(query + "` WHERE FALSE");
                const auto& columns = schema.GetColumnsMeta();
                for (size_t index = 0; index < columns.size(); ++index) {
                    appendColumn(index, columns[index].Name, columns[index].Type, false);
                }
                continue;
            }
            if (entry.Type == EEntry::ExternalTable) {
                WithTableSession([&](NTable::TSession session) -> TStatus {
                    const auto result = session.DescribeExternalTable(entry.Name,
                        NTable::TDescribeExternalTableSettings().Deadline(QueryDeadline_)).ExtractValueSync();
                    if (result.IsSuccess()) {
                        const auto description = result.GetExternalTableDescription();
                        const auto& columns = TProtoAccessor::GetProto(description).columns();
                        for (int index = 0; index < columns.size(); ++index) {
                            const auto& column = columns[index];
                            appendColumn(index, column.name(), TType(column.type()), column.not_null());
                        }
                    }
                    return TStatus(result);
                });
                continue;
            }
            if (!IsTable(entry.Type) && entry.Type != EEntry::SysView) {
                continue;
            }
            DescribeTable(entry.Name, [&](const auto& description) {
                const auto& columns = TProtoAccessor::GetProto(description).columns();
                for (int index = 0; index < columns.size(); ++index) {
                    const auto& column = columns[index];
                    appendColumn(index, column.name(), TType(column.type()), column.not_null(), &column);
                }
            });
        } catch (const NStatusHelpers::TYdbErrorException& error) {
            // YDB also reports hidden view dependencies as missing tables.
            const auto code = error.GetStatus().GetStatus();
            const bool hiddenView = entry.Type == EEntry::View && code == EStatus::SCHEME_ERROR;
            if ((code != EStatus::UNAUTHORIZED && !hiddenView)
                || (tableName && (!patternsAllowed || !GetLiteralPrefix(*tableName).second))) {
                throw;
            }
        }
    }
    SetCursor(CreateVirtualCursor(kColumnsSchema, std::move(table)));
    return SQL_SUCCESS;
}

SQLRETURN TStatement::Tables(const TMetadataArgument& catalogName,
                             const TMetadataArgument& schemaName,
                             const TMetadataArgument& tableName,
                             const TMetadataArgument& tableType) {
    if (Attributes_.GetMetadataId() == SQL_TRUE
        && (!catalogName || !schemaName || !tableName)) {
        return AddError("HY009", 0, "Identifier arguments must not be null");
    }
    ResetForMetadata();

    const bool emptySchema = IsExplicitEmpty(schemaName);
    const bool emptyTable = IsExplicitEmpty(tableName);
    const bool emptyType = IsExplicitEmpty(tableType);
    const bool patternsAllowed = Attributes_.GetMetadataId() != SQL_TRUE;
    if (patternsAllowed && IsSpecialValue(catalogName, SQL_ALL_CATALOGS)
        && emptySchema && emptyTable) {
        SetCursor(CreateVirtualCursor(kTablesSchema, {{
            GetMetadataCatalogName(GetConnection()), Null(), Null(), Null(), Null(),
        }}));
        return SQL_SUCCESS;
    }
    if (patternsAllowed && IsSpecialValue(schemaName, SQL_ALL_SCHEMAS)
        && IsExplicitEmpty(catalogName) && emptyTable) {
        SetCursor(CreateVirtualCursor(kTablesSchema));
        return SQL_SUCCESS;
    }
    if (IsSpecialValue(tableType, SQL_ALL_TABLE_TYPES)
        && IsExplicitEmpty(catalogName) && emptySchema && emptyTable) {
        std::vector<std::string_view> types;
        for (const auto& [_, type] : kTableTypes) {
            types.push_back(type);
        }
        std::ranges::sort(types);
        TTable table;
        for (const std::string_view type : types) {
            table.push_back({Null(), Null(), Null(), std::string(type), Null()});
        }
        SetCursor(CreateVirtualCursor(kTablesSchema, std::move(table)));
        return SQL_SUCCESS;
    }

    if (emptyType) {
        SetCursor(CreateVirtualCursor(kTablesSchema));
        return SQL_SUCCESS;
    }

    if (!MetadataNamespaceMatches(catalogName, schemaName,
                                  patternsAllowed, patternsAllowed)) {
        SetCursor(CreateVirtualCursor(kTablesSchema));
        return SQL_SUCCESS;
    }

    const std::string catalog = GetMetadataCatalogName(GetConnection());
    TTable table;
    const std::string_view typeFilter = tableType ? std::string_view(*tableType) : std::string_view{};
    for (const auto& entry : GetMetadataEntries(tableName, patternsAllowed)) {
        const auto type = GetTableType(entry.Type);
        if (type && (MatchesTableTypeFilter(typeFilter, *type)
            || (entry.Type == EEntry::ColumnTable && MatchesTableTypeFilter(typeFilter, "TABLE")))) {
            table.push_back({catalog, Null(), GetMetadataTableName(entry.Name), *type, Null()});
        }
    }
    std::ranges::sort(table, {}, [](const auto& row) {
        return std::tie(std::get<std::string>(row[3]), std::get<std::string>(row[2]));
    });
    SetCursor(CreateVirtualCursor(kTablesSchema, std::move(table)));
    return SQL_SUCCESS;
}

SQLRETURN TStatement::GetTypeInfo(SQLSMALLINT dataType) {
    ResetForMetadata();
    SetCursor(CreateVirtualCursor(kTypeInfoSchema, BuildTypeInfoRows(dataType)));
    return SQL_SUCCESS;
}

SQLRETURN TStatement::Statistics(const TMetadataArgument& catalogName,
                                 const TMetadataArgument& schemaName,
                                 const TMetadataArgument& tableName,
                                 SQLUSMALLINT unique, SQLUSMALLINT accuracy) {
    if (unique != SQL_INDEX_UNIQUE && unique != SQL_INDEX_ALL) {
        return AddError("HY100", 0, "Invalid index uniqueness option");
    }
    if (accuracy != SQL_QUICK && accuracy != SQL_ENSURE) {
        return AddError("HY101", 0, "Invalid statistics accuracy option");
    }
    if (!tableName) {
        return AddError("HY009", 0, "TableName must not be null");
    }
    if (Attributes_.GetMetadataId() == SQL_TRUE && (!catalogName || !schemaName)) {
        return AddError("HY009", 0, "Identifier arguments must not be null");
    }
    ResetForMetadata();
    if (!MetadataNamespaceMatches(catalogName, schemaName, false, false)
        || tableName->empty()) {
        SetCursor(CreateVirtualCursor(kStatisticsSchema));
        return SQL_SUCCESS;
    }

    auto entries = GetMetadataEntries(tableName, false);
    TTable table;
    if (!entries.empty() && IsTable(entries.front().Type)) {
        const auto& entry = entries.front();
        const std::string catalog = GetMetadataCatalogName(GetConnection());
        const std::string tableNameResult = GetMetadataTableName(entry.Name);
        const bool withTableStatistics = accuracy == SQL_ENSURE;
        DescribeTable(entry.Name, [&](const auto& description) {
            table.push_back({
                catalog, Null(), tableNameResult, Null(), Null(), Null(), I(SQL_TABLE_STAT),
                Null(), Null(), Null(),
                withTableStatistics ? Int32OrNull(description.GetTableRows()) : Null(),
                Null(), Null(),
            });

            auto indexes = description.GetIndexDescriptions();
            const auto indexOrder = [](const auto& index) {
                return std::pair{index.GetIndexType() != NTable::EIndexType::GlobalUnique,
                                 index.GetIndexName()};
            };
            std::ranges::sort(indexes, {}, indexOrder);
            for (const auto& index : indexes) {
                const bool isUnique = index.GetIndexType() == NTable::EIndexType::GlobalUnique;
                if (unique == SQL_INDEX_UNIQUE && !isUnique) {
                    continue;
                }
                SQLSMALLINT ordinal = 1;
                for (const auto& column : index.GetIndexColumns()) {
                    table.push_back({
                        catalog, Null(), tableNameResult, I(isUnique ? SQL_FALSE : SQL_TRUE),
                        Null(), index.GetIndexName(), I(SQL_INDEX_OTHER), I(ordinal++), column,
                        Null(), Null(), Null(), Null(),
                    });
                }
            }
        }, withTableStatistics);
    }
    SetCursor(CreateVirtualCursor(kStatisticsSchema, std::move(table)));
    return SQL_SUCCESS;
}

SQLRETURN TStatement::SpecialColumns(const TMetadataArgument& catalogName,
                                     const TMetadataArgument& schemaName,
                                     const TMetadataArgument& tableName, SQLUSMALLINT identifierType,
                                     SQLUSMALLINT, SQLUSMALLINT nullable) {
    if (identifierType != SQL_BEST_ROWID) {
        return AddError("HYC00", 0, "Optional feature not implemented");
    }
    if (nullable != SQL_NO_NULLS && nullable != SQL_NULLABLE) {
        return AddError("HY099", 0, "Nullable type out of range");
    }
    if (!tableName) {
        return AddError("HY009", 0, "TableName must not be null");
    }
    if (Attributes_.GetMetadataId() == SQL_TRUE && (!catalogName || !schemaName)) {
        return AddError("HY009", 0, "Identifier arguments must not be null");
    }
    ResetForMetadata();
    if (!MetadataNamespaceMatches(catalogName, schemaName, false, false)) {
        SetCursor(CreateVirtualCursor(kSpecialColumnsSchema));
        return SQL_SUCCESS;
    }

    auto entries = GetMetadataEntries(tableName, false);
    TTable table;
    if (!entries.empty() && IsTable(entries.front().Type)) {
        DescribeTable(entries.front().Name, [&](const auto& description) {
            const auto& columns = description.GetTableColumns();
            // A partial primary key cannot uniquely identify a row.
            TTable identifierColumns;
            for (const auto& pkName : description.GetPrimaryKeyColumns()) {
                const auto column = std::ranges::find_if(
                    columns, [&](const auto& item) { return item.Name == pkName; });
                if (column == columns.end()) {
                    return;
                }
                const TYdbTypeInfo type = DescribeYdbType(column->Type);
                if (nullable == SQL_NO_NULLS && !ColumnIsNotNull(*column, type)) {
                    return;
                }
                const TOdbcScalar size = GetColumnSize(type);
                identifierColumns.push_back({I(SQL_SCOPE_SESSION), pkName, I(type.SqlType), type.TypeName,
                                            size, GetBufferLength(type), Maybe(type.DecimalDigits), I(SQL_PC_NOT_PSEUDO)});
            }
            table = std::move(identifierColumns);
        });
    }
    SetCursor(CreateVirtualCursor(kSpecialColumnsSchema, std::move(table)));
    return SQL_SUCCESS;
}

SQLRETURN TStatement::PrimaryKeys(const TMetadataArgument& catalogName,
                                  const TMetadataArgument& schemaName,
                                  const TMetadataArgument& tableName) {
    if (!tableName) {
        return AddError("HY009", 0, "TableName must not be null");
    }
    if (Attributes_.GetMetadataId() == SQL_TRUE && (!catalogName || !schemaName)) {
        return AddError("HY009", 0, "Identifier arguments must not be null");
    }
    ResetForMetadata();
    if (!MetadataNamespaceMatches(catalogName, schemaName, false, false)
        || tableName->empty()) {
        SetCursor(CreateVirtualCursor(kPrimaryKeysSchema));
        return SQL_SUCCESS;
    }

    auto entries = GetMetadataEntries(tableName, false);
    TTable table;
    if (!entries.empty() && IsTable(entries.front().Type)) {
        const std::string catalog = GetMetadataCatalogName(GetConnection());
        DescribeTable(entries.front().Name, [&](const auto& description) {
            SQLSMALLINT sequence = 1;
            for (const auto& name : description.GetPrimaryKeyColumns()) {
                table.push_back({catalog, Null(), GetMetadataTableName(entries.front().Name),
                                 name, I(sequence++), Null()});
            }
        });
    }
    SetCursor(CreateVirtualCursor(kPrimaryKeysSchema, std::move(table)));
    return SQL_SUCCESS;
}

SQLRETURN TStatement::ForeignKeys(const std::string&, const std::string&, const std::string&,
                                  const std::string&, const std::string&, const std::string&) {
    ResetForMetadata();
    SetCursor(CreateVirtualCursor(kForeignKeysSchema));
    return SQL_SUCCESS;
}

SQLRETURN TStatement::ColumnPrivileges(const std::string&, const std::string&,
                                       const std::string&, const std::string&) {
    ResetForMetadata();
    SetCursor(CreateVirtualCursor(kColumnPrivilegesSchema));
    return SQL_SUCCESS;
}

std::vector<NScheme::TSchemeEntry> TStatement::GetMetadataEntries(
    const TMetadataArgument& tableName, bool patternsAllowed) {
    std::vector<NScheme::TSchemeEntry> entries;
    const std::string catalog = GetConnection().GetCatalogBinding().Catalog;
    const std::string prefix = catalog.empty() || catalog == "/" ? "/" : catalog + "/";
    TMetadataName filter(tableName ? std::string_view(*tableName) : std::string_view{},
                         Attributes_.GetMetadataId(), patternsAllowed);
    std::string qualifiedName(filter.Name);
    if (tableName) {
        if (qualifiedName.empty()) return entries;
        if (!qualifiedName.starts_with('/')) qualifiedName.insert(0, prefix);
        if (catalog != "/" && qualifiedName != catalog && !filter.StartsWith(qualifiedName, prefix)) {
            return entries;
        }
        if (patternsAllowed && qualifiedName.starts_with(prefix)) {
            // Only the table part is a pattern. The selected catalog is literal.
            for (size_t i = prefix.size(); i > 0; --i) {
                if (prefix[i - 1] == '_' || prefix[i - 1] == '%' || prefix[i - 1] == '\\') {
                    qualifiedName.insert(i - 1, 1, '\\');
                }
            }
        }
    }

    const auto [literalPrefix, hasWildcard] = patternsAllowed
        ? GetLiteralPrefix(qualifiedName) : std::pair{qualifiedName, false};
    filter.Name = qualifiedName;
    VisitEntry(catalog.empty() ? "/" : catalog, filter, literalPrefix, hasWildcard, entries);
    if (!patternsAllowed && entries.size() > 1) {
        throw TOdbcException("HY000", 0, "Ambiguous table name");
    }
    std::ranges::sort(entries, {}, &NScheme::TSchemeEntry::Name);
    return entries;
}

std::string TStatement::GetMetadataTableName(const std::string& path) const {
    const std::string catalog = GetConnection().GetCatalogBinding().Catalog;
    if (catalog == "/" && path.starts_with('/')) {
        return path.substr(1);
    }
    const std::string prefix = catalog + "/";
    return path.starts_with(prefix) ? path.substr(prefix.size()) : path;
}

bool TStatement::MetadataNamespaceMatches(
    const TMetadataArgument& catalog,
    const TMetadataArgument& schema,
    bool catalogPatternsAllowed,
    bool schemaPatternsAllowed) const {
    const bool metadataId = Attributes_.GetMetadataId() == SQL_TRUE;
    if (schema && !TMetadataName(*schema, metadataId, schemaPatternsAllowed).Matches("")) return false;
    if (!catalog) return true;
    TMetadataName filter(*catalog, metadataId, catalogPatternsAllowed);
    if (filter.Name.starts_with('/')) filter.Name.remove_prefix(1);
    return filter.Matches(GetMetadataCatalogName(GetConnection()));
}

void TStatement::VisitEntry(const std::string& path, const TMetadataName& tableName,
                            std::string_view literalPrefix,
                            bool hasWildcard,
                            std::vector<NScheme::TSchemeEntry>& result, bool wildcardDirectory) {
    auto client = GetConnection().GetSchemeClient();
    if (!client) {
        throw TOdbcException("HY000", 0, "No client connection");
    }
    CheckCancellation();
    auto listing = client->ListDirectory(path, NScheme::TListDirectorySettings().Deadline(QueryDeadline_)).ExtractValueSync();
    if (wildcardDirectory && listing.GetStatus() == EStatus::UNAUTHORIZED) {
        return;
    }
    NStatusHelpers::ThrowOnError(listing);
    for (const auto& entry : listing.GetChildren()) {
        const std::string fullPath = path == "/" ? path + entry.Name : path + "/" + entry.Name;
        if (entry.Type == NScheme::ESchemeEntryType::Directory
            || entry.Type == NScheme::ESchemeEntryType::SubDomain) {
            const bool wildcard = tableName.Name.empty() || (hasWildcard && fullPath.starts_with(literalPrefix));
            if (wildcard || (literalPrefix.size() > fullPath.size()
                && tableName.StartsWith(literalPrefix, fullPath) && literalPrefix[fullPath.size()] == '/')) {
                VisitEntry(fullPath, tableName, literalPrefix, hasWildcard, result, wildcard);
            }
        } else if (tableName.Name.empty() || tableName.Matches(fullPath)) {
            result.push_back(entry);
            result.back().Name = fullPath;
        }
    }
}

std::optional<std::string> TStatement::GetTableType(NScheme::ESchemeEntryType type) {
    for (const auto& [entryType, name] : kTableTypes) {
        if (entryType == type) {
            return std::string(name);
        }
    }
    return std::nullopt;
}

} // namespace NYdb::NOdbc
