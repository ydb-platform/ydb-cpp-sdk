#pragma once

#include "bindings.h"

#include <string>
#include <string_view>
#include <initializer_list>
#include <optional>
#include <vector>

namespace NYdb::NOdbc {

struct TParamRewriteResult {
    std::string Sql;
    bool Success = true;
    std::string SqlState;
    std::string Message;
};

std::string RewriteOdbcEscapes(const std::string& sql);
std::string AddSqlPreamble(std::string_view sql, std::string_view preamble);

TParamRewriteResult RewriteOdbcSql(
    std::string_view sql,
    const std::vector<TBoundParam>& boundParams,
    bool rewriteEscapes);

std::optional<bool> GetDeclaredParamOptionality(
    std::string_view sql,
    SQLUSMALLINT paramNumber);

std::optional<std::string> BuildParamMetadataQuery(
    std::string_view sql, bool rewriteEscapes, SQLUSMALLINT paramNumber, SQLSMALLINT paramCount);

std::string_view TrimTrailingSqlTrivia(std::string_view sql);
std::string_view GetSqlStatement(std::string_view sql);
bool HasMultipleSqlStatements(std::string_view sql);
bool HasReturningClause(std::string_view sql);

SQLSMALLINT CountOdbcParams(std::string_view sql, bool rewriteEscapes = true);

bool StartsWithSqlStatement(
    std::string_view sql,
    std::initializer_list<std::string_view> keywords);

} // namespace NYdb::NOdbc
