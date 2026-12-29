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

class TParamDeclarations {
public:
    TParamDeclarations() = default;
    explicit TParamDeclarations(std::string_view sql);
    std::optional<bool> operator[](SQLUSMALLINT index) const {
        return index < Params_.size() ? Params_[index].Optional : std::nullopt;
    }
    EWideTemporal Temporal(SQLUSMALLINT index) const {
        return index < Params_.size() ? Params_[index].Temporal : EWideTemporal::None;
    }
private:
    struct TDeclaration {
        std::optional<bool> Optional;
        EWideTemporal Temporal = EWideTemporal::None;
    };
    std::vector<TDeclaration> Params_;
};

TParamRewriteResult RewriteOdbcSql(std::string_view sql, const std::vector<TBoundParam>& boundParams,
                                   bool rewriteEscapes, const TParamDeclarations& declared);

inline TParamRewriteResult RewriteOdbcSql(std::string_view sql, const std::vector<TBoundParam>& boundParams,
                                          bool rewriteEscapes) {
    return RewriteOdbcSql(sql, boundParams, rewriteEscapes, TParamDeclarations(sql));
}

struct TParamMetadataQuery {
    std::string Sql;
    // Direct VALUES bindings can use table metadata without reading any rows.
    std::string Table;
    std::vector<std::string> Columns;
};

std::optional<TParamMetadataQuery> BuildParamMetadataQuery(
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
