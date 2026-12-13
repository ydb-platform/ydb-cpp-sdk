#include <ydb-cpp-sdk/client/proto/accessor.h>

#include "statement.h"

#include "utils/convert.h"
#include "utils/attr.h"
#include "utils/diag.h"
#include "utils/param_rewrite.h"
#include "utils/sql_type_map.h"
#include "utils/status_util.h"

#include <ydb-cpp-sdk/client/params/params.h>
#include <ydb-cpp-sdk/client/value/value.h>
#include <ydb-cpp-sdk/client/retry/retry.h>
#include <ydb-cpp-sdk/library/issue/yql_issue.h>

#include <util/datetime/base.h>
#include <util/generic/scope.h>

#include <optional>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <limits>
#include <ranges>
#include <string_view>

namespace NYdb::NOdbc {

namespace {

    void AddConversionDiagnostic(TErrorManager& errors, SQLRETURN result,
                                 SQLLEN row = SQL_ROW_NUMBER_UNKNOWN, SQLINTEGER column = SQL_COLUMN_NUMBER_UNKNOWN) {
        const char* state = ConsumeLastConvertSqlState();
        if (result == SQL_SUCCESS_WITH_INFO) {
            errors.AddError(state ? state : "01004", 0,
                state ? "Fractional truncation" : "String data, right truncated", result, row, column);
        } else if (result == SQL_ERROR) {
            errors.AddError(state ? state : "07006", 0,
                state && std::strcmp(state, "22003") == 0 ? "Numeric value out of range" : "Conversion error",
                result, row, column);
        }
    }

    bool ShouldExecute(SQLUSMALLINT operation) {
        // The APD operation array may reuse a row status array from a fetch.
        return operation == SQL_PARAM_PROCEED || operation == SQL_ROW_SUCCESS_WITH_INFO || operation == SQL_ROW_ADDED;
    }

    SQLULEN ParameterSize(const TDescRecord& parameter) {
        return static_cast<SQLULEN>(parameter.Type == SQL_DECIMAL || parameter.Type == SQL_NUMERIC
            ? parameter.Precision : parameter.Length);
    }

    NQuery::TExecuteQueryResult CollectLimitedResults(NQuery::TExecuteQueryIterator stream, SQLULEN maxRows) {
        if (!stream.IsSuccess()) {
            return NQuery::TExecuteQueryResult(std::move(stream));
        }
        std::vector<Ydb::ResultSet> results;
        std::optional<NQuery::TExecStats> stats;
        std::optional<NQuery::TTransaction> transaction;
        std::optional<NScheme::TVirtualTimestamp> commitTimestamp;
        NYdb::NIssue::TIssues issues;
        // Drain the stream to receive its final transaction status and statistics.
        while (true) {
            auto part = stream.ReadNext().ExtractValueSync();
            if (part.HasStats()) {
                stats = part.GetStats();
            }
            if (part.EOS()) {
                break;
            }
            if (!part.IsSuccess()) {
                return {std::move(part), {}, std::move(stats), {}};
            }
            issues.AddIssues(part.GetIssues());
            if (part.GetTransaction()) {
                transaction = part.GetTransaction();
            }
            if (part.GetCommitTimestamp()) {
                commitTimestamp = part.GetCommitTimestamp();
            }
            if (!part.HasResultSet()) {
                continue;
            }
            const auto index = part.GetResultSetIndex();
            if (index >= results.size()) {
                results.resize(index + 1);
            }
            const auto& chunk = TProtoAccessor::GetProto(part.GetResultSet());
            auto& result = results[index];
            if (result.columns().empty()) {
                result.mutable_columns()->CopyFrom(chunk.columns());
            }
            const auto rows = std::min<SQLULEN>(chunk.rows_size(), maxRows - result.rows_size());
            for (SQLULEN row = 0; row < rows; ++row) {
                *result.add_rows() = chunk.rows(static_cast<int>(row));
            }
            result.set_truncated(result.truncated() || chunk.truncated());
        }
        std::vector<TResultSet> sets;
        sets.reserve(results.size());
        for (auto& result : results) {
            sets.emplace_back(std::move(result));
        }
        return {TStatus(EStatus::SUCCESS, std::move(issues)), std::move(sets),
            std::move(stats), std::move(transaction), std::move(commitTimestamp)};
    }

    std::optional<SQLLEN> ExtractAffectedRows(
        const NQuery::TExecuteQueryResult& result, std::string_view query) {
        // Statistics cover the whole query, without statement boundaries or
        // counts for individual results in a batch.
        if (HasMultipleSqlStatements(query) || !result.GetResultSets().empty()) {
            return std::nullopt;
        }
        const auto& stats = result.GetStats();
        if (!stats) {
            return std::nullopt;
        }

        const uint64_t maxSqlLen = static_cast<uint64_t>(std::numeric_limits<SQLLEN>::max());
        std::optional<SQLLEN> affectedRows;
        const auto phases = stats->GetQueryPhases();
        const auto tables = phases | std::views::transform(&NQuery::TQueryPhaseStats::GetTableAccess)
            | std::views::join;
        // An optimized no-op has an execution phase without any table accesses.
        // Deferred writes have no execution phases and retain an unknown count.
        if (!phases.empty() && std::ranges::empty(tables)) {
            affectedRows = 0;
        }
        for (const auto& table : tables) {
            // User tables are schema leaves; descendants are internal index tables.
            if (std::ranges::any_of(tables, [&](const auto& parent) {
                const std::string_view name = table.GetName(), prefix = parent.GetName();
                return !prefix.empty() && name.size() > prefix.size()
                    && name.starts_with(prefix) && name[prefix.size()] == '/';
            })) {
                continue;
            }
            const auto rows = table.GetAffectedRows();
            if (!rows) {
                continue;
            }
            if (*rows > maxSqlLen - affectedRows.value_or(0)) {
                return std::nullopt;
            }
            affectedRows = affectedRows.value_or(0) + *rows;
        }
        return affectedRows;
    }

    std::string BuildResultMetadataQuery(std::string_view query) {
        query = TrimTrailingSqlTrivia(query);
        std::string_view statement = GetSqlStatement(query);
        const std::string_view prologue = query.substr(0, query.size() - statement.size());
        while (!statement.empty() && statement.back() == ';') {
            statement.remove_suffix(1);
            statement = TrimTrailingSqlTrivia(statement);
        }
        return std::string(prologue) + "SELECT * FROM (\n" + std::string(statement)
            + "\n) AS __ydb_odbc_result_metadata WHERE FALSE";
    }

}

TStatement::TStatement(TConnection* conn)
    : THandle(conn)
    , AppRowDesc_(conn, EDescType::AppRow)
    , AppParamDesc_(conn, EDescType::AppParam)
    , ImpRowDesc_(conn, EDescType::ImpRow, this)
    , ImpParamDesc_(conn, EDescType::ImpParam) {
    Attributes_.MetadataId = conn->GetMetadataId();
}

void TStatement::ResetDescriptor(TDescriptor& descriptor) {
    if (AppRowDescPtr_ == &descriptor) {
        SetAppDescriptor(SQL_ATTR_APP_ROW_DESC, nullptr);
    }
    if (AppParamDescPtr_ == &descriptor) {
        SetAppDescriptor(SQL_ATTR_APP_PARAM_DESC, nullptr);
    }
}

void TStatement::SetAppDescriptor(SQLINTEGER attr, TDescriptor* descriptor) {
    auto& current = attr == SQL_ATTR_APP_ROW_DESC ? AppRowDescPtr_ : AppParamDescPtr_;
    if (current != descriptor) {
        current = descriptor;
        if (attr == SQL_ATTR_APP_ROW_DESC) {
            RowGeneration_ = 0;
        } else {
            ParamGeneration_ = 0;
            AtExecValues_.clear();
            InvalidatePreparedColumnMeta();
        }
    }
}

void TStatement::RefreshRowBindings() {
    if (GetAppRowDesc().GetGeneration() != RowGeneration_) {
        GetAppRowDesc().Snapshot(RowBindings_, RowGeneration_);
    }
    if (ImpRowDesc_.GetGeneration() != ImpRowGeneration_) {
        ImpRowDesc_.SnapshotHeader(ImpRowBindings_, ImpRowGeneration_);
    }
}

void TStatement::RefreshParamBindings() {
    const auto paramSchema = ParamBindings_.GetSchemaGeneration();
    const auto impSchema = ImpParamBindings_.GetSchemaGeneration();
    if (GetAppParamDesc().GetGeneration() != ParamGeneration_) {
        GetAppParamDesc().Snapshot(ParamBindings_, ParamGeneration_);
    }
    if (ImpParamDesc_.GetGeneration() != ImpParamGeneration_) {
        ImpParamDesc_.Snapshot(ImpParamBindings_, ImpParamGeneration_);
    }
    if (paramSchema != ParamBindings_.GetSchemaGeneration()
        || impSchema != ImpParamBindings_.GetSchemaGeneration()) {
        InvalidatePreparedColumnMeta();
    }
}

SQLRETURN TStatement::Prepare(const std::string& statementText) {
    IsPrepared_ = false;
    ParamCount_ = 0;
    PreparedQuery_.clear();
    RowCount_ = -1;
    PreparedColumnMeta_.reset();
    ClearResults();
    PreparedQuery_ = GetConnection().PrepareSql(statementText);
    Declarations_ = TParamDeclarations(PreparedQuery_);
    ResetPreparedParamMetadata(
        CountOdbcParams(PreparedQuery_, Attributes_.GetNoScanMode() != SQL_NOSCAN_ON));
    IsPrepared_ = true;
    return SQL_SUCCESS;
}

void TStatement::ResetPreparedParamMetadata(SQLSMALLINT paramCount) {
    GetAppParamDesc().WithLock(ImpParamDesc_, [&](const TDescriptor& app, TDescriptor& desc) {
        // Unbound SQL types belong to the previous prepared statement.
        for (SQLSMALLINT i = desc.GetRecordCount(); i > paramCount; --i) {
            const auto* record = desc.FindRecord(i);
            if (record && (!app.FindRecord(i) || record->Inferred || record->Type == SQL_UNKNOWN_TYPE)) {
                desc.RemoveRecord(i);
            }
        }
        for (SQLUSMALLINT i = 1; i <= paramCount; ++i) {
            if (!app.FindRecord(i)) desc.RemoveRecord(i);
            else desc.RemoveInferredRecord(i);
            auto& record = desc.Record(i);
            if (record.Type == SQL_UNKNOWN_TYPE) {
                record.Nullable = SQL_NULLABLE_UNKNOWN;
            }
            record.WideTemporalType.reset();
            record.Unsigned = false;
        }
    });
    ParamCount_ = paramCount;
}

SQLRETURN TStatement::Execute() {
    if (!IsPrepared_ || PreparedQuery_.empty()) {
        throw TOdbcException("HY007", 0, "No prepared statement");
    }
    ResetAtExec();
    RefreshParamBindings();
    for (SQLUSMALLINT number = 1; number <= ParamCount_; ++number) {
        const auto* record = ImpParamBindings_.FindRecord(number);
        if (record && record->ParameterType != SQL_PARAM_INPUT) {
            throw TOdbcException("HYC00", 0, "Only input parameters are supported");
        }
        if (record && !record->WideTemporalType
            && (record->Type == SQL_TYPE_DATE || record->Type == SQL_TYPE_TIMESTAMP)) {
            try {
                DescribeParam(number, nullptr, nullptr, nullptr, nullptr);
            } catch (const NStatusHelpers::TYdbErrorException&) {
                // The bound type is sufficient without read access to the target table.
            }
        }
    }
    const SQLULEN paramsetSize = ParamCount_ > 0 ? ParamBindings_.GetArraySize() : 1;
    ClearResults();
    RowCount_ = -1;
    if (ParamCount_ > 0) {
        if (auto* processed = ImpParamBindings_.GetRowsProcessedPtr()) {
            *processed = 0;
        }
        if (auto* statuses = ImpParamBindings_.GetArrayStatusPtr()) {
            std::fill_n(statuses, paramsetSize, SQL_PARAM_UNUSED);
        }
    }
    if (paramsetSize > 1
        && !StartsWithSqlStatement(PreparedQuery_, {"SELECT", "INSERT", "UPDATE", "DELETE", "UPSERT", "REPLACE"})) {
        return AddError("HYC00", 0, "Parameter arrays are supported only for SELECT and data-modification statements");
    }
    for (SQLULEN paramSet = 0; paramSet < paramsetSize; ++paramSet) {
        if (FindNextNeedDataParam(paramSet)) {
            if (paramsetSize > 1) {
                return AddError("HYC00", 0, "Data-at-execution parameter arrays are not supported");
            }
            NeedDataParam_ = 0;
            InAtExec_ = true;
            if (auto* processed = ImpParamBindings_.GetRowsProcessedPtr()) *processed = 1;
            return SQL_NEED_DATA;
        }
    }
    return GetConnection().Execute(*this);
}

SQLRETURN TStatement::ExecuteInternal() {
    bool completed = false;
    Y_DEFER {
        if (!completed) {
            try {
                ClearResults();
            } catch (const std::bad_alloc&) {
                InvalidatePreparedColumnMeta();
            }
        }
    };
    RowCount_ = 0;
    bool hasSuccessfulParamSet = false;
    bool rowCountUsable = true;
    const SQLULEN paramsetSize = ParamCount_ > 0 ? ParamBindings_.GetArraySize() : 1;
    SQLUSMALLINT* const operations = ParamCount_ ? ParamBindings_.GetArrayStatusPtr() : nullptr;
    SQLUSMALLINT* const statuses = ParamCount_ ? ImpParamBindings_.GetArrayStatusPtr() : nullptr;
    SQLULEN* const processed = ParamCount_ ? ImpParamBindings_.GetRowsProcessedPtr() : nullptr;
    SQLRETURN result = SQL_SUCCESS;
    for (SQLULEN paramSet = 0; paramSet < paramsetSize; ++paramSet) {
        if (operations && (operations[paramSet] == SQL_PARAM_IGNORE
            || operations[paramSet] == SQL_ROW_UPDATED || operations[paramSet] == SQL_ROW_ERROR)) {
            if (processed) {
                *processed = paramSet + 1;
            }
            continue;
        }
        if (operations && !ShouldExecute(operations[paramSet])) {
            if (statuses) {
                statuses[paramSet] = SQL_PARAM_ERROR;
            }
            if (processed) {
                *processed = paramSet + 1;
            }
            return AddError("HY024", 0, "Invalid parameter operation value");
        }
        std::optional<SQLLEN> affectedRows;
        SQLRETURN rc;
        try {
            rc = ExecuteParamSet(paramSet, affectedRows);
        } catch (...) {
            if (statuses) {
                statuses[paramSet] = SQL_PARAM_ERROR;
            }
            if (processed) {
                *processed = paramSet + 1;
            }
            if (!hasSuccessfulParamSet) {
                RowCount_ = -1;
            }
            throw;
        }
        if (statuses) {
            statuses[paramSet] = rc == SQL_SUCCESS_WITH_INFO
                ? SQL_PARAM_SUCCESS_WITH_INFO
                : rc == SQL_SUCCESS ? SQL_PARAM_SUCCESS : SQL_PARAM_ERROR;
        }
        if (processed) {
            *processed = paramSet + 1;
        }
        if (rc == SQL_ERROR) {
            if (!hasSuccessfulParamSet) {
                RowCount_ = -1;
            }
            return SQL_ERROR;
        }
        hasSuccessfulParamSet = true;
        if (rowCountUsable) {
            if (!affectedRows || *affectedRows > std::numeric_limits<SQLLEN>::max() - RowCount_) {
                RowCount_ = -1;
                rowCountUsable = false;
            } else {
                RowCount_ += *affectedRows;
            }
        }
        if (rc == SQL_SUCCESS_WITH_INFO) {
            result = SQL_SUCCESS_WITH_INFO;
        }
    }
    completed = true;
    if (result == SQL_SUCCESS && paramsetSize == 1 && RowCount_ == 0 && hasSuccessfulParamSet
        && !GetConnection().UsesOdbc2()
        && StartsWithSqlStatement(PreparedQuery_, {"UPDATE", "INSERT", "DELETE"})) {
        return SQL_NO_DATA;
    }
    return result;
}

SQLRETURN TStatement::ExecuteParamSet(
    SQLULEN paramSet,
    std::optional<SQLLEN>& affectedRows)
{
    CheckCancellation();
    auto client = GetConnection().GetClient();
    if (!client) {
        throw TOdbcException("HY000", 0, "No client connection");
    }
    NYdb::TParams params = NYdb::TParamsBuilder().Build();
    const SQLRETURN buildRc = BuildParams(params, paramSet);
    bool truncated = false;
    if (buildRc == SQL_ERROR) {
        return buildRc;
    }

    if (GetConnection().GetAutocommit()) {
        const auto retrySettings = MakeExecutionRetrySettings();

        const auto execute = WithSession<NQuery::TQueryClient>(
            [this, &params, &affectedRows, &truncated, paramSet](NQuery::TSession session) -> NYdb::TStatus {
                NQuery::TExecuteQueryResult result = ExecuteQuery(session, params, paramSet, QueryDeadline_);
                CheckExecutionStatus(result);
                if (!result.IsSuccess()) {
                    return StatusFrom(result);
                }
                affectedRows = ExtractAffectedRows(result, PreparedQuery_);
                truncated = SetResults(result);
                return NYdb::TStatus(EStatus::SUCCESS, NYdb::NIssue::TIssues());
            });
        NStatusHelpers::ThrowOnError(client->RetryQuerySync(execute, retrySettings));
    } else {
        auto session = GetConnection().GetOrCreateTx(*this).GetSession();
        CheckCancellation();
        NQuery::TExecuteQueryResult result = ExecuteQuery(session, params, paramSet, QueryDeadline_);
        NStatusHelpers::ThrowOnError(result);
        // Statistics may include deferred writes from earlier statements in this
        // transaction, so they cannot determine this statement's affected rows.
        truncated = SetResults(result);
    }
    return truncated ? AddError("01000", 0, "YDB truncated the result set", SQL_SUCCESS_WITH_INFO) : buildRc;
}

SQLRETURN TStatement::MoreResults() {
    if (InAtExec_) {
        return AddError("HY010", 0, "Function sequence error");
    }
    RowCount_ = -1;
    if (!RemainingResultSets_.empty()) {
        auto cursor = CreateExecCursor(RemainingResultSets_.front(), AnsiQuery());
        SetCursor(std::move(cursor));
        const bool truncated = RemainingResultSets_.front().Truncated();
        RemainingResultSets_.pop_front();
        return truncated ? AddError("01000", 0, "YDB truncated the result set", SQL_SUCCESS_WITH_INFO) : SQL_SUCCESS;
    }
    ClearResults();
    return SQL_NO_DATA;
}

SQLUSMALLINT TStatement::FindNextNeedDataParam(SQLULEN paramSet) const {
    if (const auto* operations = ParamBindings_.GetArrayStatusPtr();
        ParamCount_ > 0 && operations && !ShouldExecute(operations[paramSet])) {
        return 0;
    }
    for (SQLUSMALLINT i = 1; i <= ParamCount_; ++i) {
        const auto* record = ParamBindings_.FindRecord(i);
        const auto* imp = ImpParamBindings_.FindRecord(i);
        if (record && imp && ParamBindings_.ResolveBinding(*record, paramSet, true,
                ResolveCType(record->Type, imp->Type, imp->Unsigned)).IsDataAtExec()
            && (AtExecValues_.size() <= i || !AtExecValues_[i].Complete)) {
            return i;
        }
    }
    return 0;
}

NYdb::NRetry::TRetryOperationSettings TStatement::MakeExecutionRetrySettings() const {
    NYdb::NRetry::TRetryOperationSettings settings;
    settings.Idempotent(false);
    if (QueryDeadline_ != TDeadline::Max()) {
        const auto remaining = QueryDeadline_.GetTimePoint() - TDeadline::Clock::now();
        if (remaining <= TDeadline::Duration::zero()) {
            throw TOdbcException("HYT00", 0, "Query timeout expired");
        }
        const auto timeout = TDuration::MicroSeconds(std::chrono::ceil<std::chrono::microseconds>(remaining).count());
        // Synchronous SDK backoff can outlast the remaining statement deadline.
        settings.MaxRetries(0).MaxTimeout(timeout).GetSessionClientTimeout(timeout);
    }
    return settings;
}

NQuery::TExecuteQueryResult TStatement::ExecuteQuery(
    NQuery::TSession& session,
    const NYdb::TParams& params,
    SQLULEN paramSet,
    TDeadline deadline)
{
    const std::vector<TBoundParam> activeParams = GetBoundParams(paramSet);
    const TParamRewriteResult rewritten = RewriteOdbcSql(
        PreparedQuery_, activeParams, Attributes_.GetNoScanMode() != SQL_NOSCAN_ON, Declarations_);
    if (!rewritten.Success) {
        throw TOdbcException(rewritten.SqlState, 0, rewritten.Message);
    }
    const bool isDdl = StartsWithSqlStatement(
        rewritten.Sql, {"CREATE", "DROP", "ALTER", "GRANT", "REVOKE"});
    const std::string queryText = GetConnection().WrapQueryForCurrentCatalog(rewritten.Sql);
    NQuery::TExecuteQuerySettings execSettings;
    execSettings.StatsMode(NQuery::EStatsMode::Basic).CollectAffectedRows(true);
    execSettings.Deadline(deadline);
    const auto execute = [&](const NQuery::TTxControl& tx) {
        if (const auto maxRows = Attributes_.GetMaxRows()) {
            execSettings.Format(TResultSet::EFormat::Value).ConcurrentResultSets(true);
            return CollectLimitedResults(
                session.StreamExecuteQuery(queryText, tx, params, execSettings).ExtractValueSync(), maxRows);
        }
        return session.ExecuteQuery(queryText, tx, params, execSettings).ExtractValueSync();
    };
    if (!GetConnection().GetAutocommit()) {
        return execute(NQuery::TTxControl::Tx(*GetConnection().GetTx()).CommitTx(false));
    }
    return execute(isDdl ? NQuery::TTxControl::NoTx()
        : NQuery::TTxControl::BeginTx(GetConnection().MakeTxSettings()).CommitTx());
}



SQLRETURN TStatement::Fetch() {
    return FetchScroll(SQL_FETCH_NEXT, 0);
}

SQLRETURN TStatement::FetchScroll(SQLSMALLINT orientation, SQLLEN offset) {
    if (!Cursor_) {
        return SQL_NO_DATA;
    }
    RefreshRowBindings();
    return FetchRows(orientation, offset, RowBindings_.GetArraySize(),
                     ImpRowBindings_.GetRowsProcessedPtr(), ImpRowBindings_.GetArrayStatusPtr(), false);
}

SQLRETURN TStatement::ExtendedFetch(SQLUSMALLINT orientation, SQLLEN offset,
                                    SQLULEN* fetched, SQLUSMALLINT* statuses) {
    if (!statuses) {
        return AddError("HY009", 0, "Invalid use of null pointer");
    }
    if (!Cursor_) {
        return AddError("24000", 0, "Invalid cursor state");
    }
    RefreshRowBindings();
    return FetchRows(orientation, offset, Attributes_.RowsetSize, fetched, statuses, true);
}

SQLRETURN TStatement::FetchRows(SQLSMALLINT orientation, SQLLEN offset, SQLULEN rowArraySize,
                                SQLULEN* fetched, SQLUSMALLINT* statuses, bool extended) {
    switch (orientation) {
        case SQL_FETCH_NEXT:
        case SQL_FETCH_PRIOR:
        case SQL_FETCH_FIRST:
        case SQL_FETCH_LAST:
        case SQL_FETCH_ABSOLUTE:
        case SQL_FETCH_RELATIVE:
            break;
        default:
            return AddError("HY106", 0, "Fetch type out of range");
    }
    if (Attributes_.CursorType == SQL_CURSOR_FORWARD_ONLY
        && orientation != SQL_FETCH_NEXT) {
        return AddError("HY106", 0, "Fetch type out of range for a forward-only cursor");
    }

    if (fetched) {
        *fetched = 0;
    }
    if (statuses) {
        std::fill_n(statuses, rowArraySize, SQL_ROW_NOROW);
    }

    const TFetchResult fetch = Cursor_->Fetch(
        orientation, offset, rowArraySize, Attributes_.GetMaxRows());
    if (fetch.Rows == 0) {
        GetDataColumn_ = 0;
        GetDataWide_.reset();
        return SQL_NO_DATA;
    }

    SQLRETURN result = SQL_SUCCESS;
    SQLULEN failedRows = 0;
    for (SQLULEN row = 0; row < fetch.Rows; ++row) {
        const SQLULEN rows = row + 1;
        const SQLRETURN rowResult = FillBoundColumns(row, !extended);
        if (fetched) {
            *fetched = rows;
        }
        if (statuses) {
            statuses[row] = rowResult == SQL_SUCCESS_WITH_INFO
                ? SQL_ROW_SUCCESS_WITH_INFO
                : rowResult == SQL_SUCCESS ? SQL_ROW_SUCCESS : SQL_ROW_ERROR;
        }
        if (rowResult == SQL_ERROR) {
            ++failedRows;
            result = extended
                ? AddError("01S01", 0, "Error in row", SQL_SUCCESS_WITH_INFO, rows)
                : SQL_ERROR;
        } else if (rowResult == SQL_SUCCESS_WITH_INFO && result == SQL_SUCCESS) {
            result = SQL_SUCCESS_WITH_INFO;
        }
    }
    if (!extended && failedRows && failedRows < fetch.Rows) {
        result = SQL_SUCCESS_WITH_INFO;
    }
    GetDataColumn_ = 0;
    GetDataWide_.reset();
    if (fetch.OverlappedStart) {
        AddError("01S06", 0, "Attempt to fetch before the result set returned the first rowset",
                 SQL_SUCCESS_WITH_INFO);
        if (result == SQL_SUCCESS) {
            result = SQL_SUCCESS_WITH_INFO;
        }
    }
    return result;
}

SQLRETURN TStatement::GetData(SQLUSMALLINT columnNumber, SQLSMALLINT targetType, 
                              SQLPOINTER targetValue, SQLLEN bufferLength, SQLLEN* strLenOrInd) {
    if (!Cursor_) {
        return SQL_NO_DATA;
    }
    if (Cursor_->IsBlockFetch()) {
        return AddError(Attributes_.CursorType == SQL_CURSOR_FORWARD_ONLY ? "HY109" : "HYC00", 0,
                        "SQLGetData is not supported after a block fetch");
    }
    if (columnNumber < 1 || columnNumber > Cursor_->GetColumnMeta().size()) {
        return AddError("07009", 0, "Invalid descriptor index");
    }
    if (bufferLength < 0) {
        return AddError("HY090", 0, "Invalid string or buffer length");
    }
    if (columnNumber != GetDataColumn_) {
        GetDataColumn_ = columnNumber;
        GetDataOffset_ = 0;
        GetDataWide_.reset();
    }
    if (GetDataOffset_ < 0) {
        return SQL_NO_DATA;
    }
    const auto& column = Cursor_->GetColumnMeta()[columnNumber - 1];
    TNumericFormat numeric;
    if (targetType == SQL_ARD_TYPE) {
        RefreshRowBindings();
        const auto* record = columnNumber <= std::numeric_limits<SQLSMALLINT>::max()
            ? RowBindings_.FindRecord(static_cast<SQLSMALLINT>(columnNumber)) : nullptr;
        if (!record) {
            return AddError("07009", 0, "Invalid descriptor index");
        }
        targetType = record->Type;
        numeric = {static_cast<SQLULEN>(record->Precision), record->Scale};
    }
    targetType = ResolveCType(targetType, column.SqlType, column.Unsigned);
    SQLLEN offset = GetDataOffset_;
    const SQLRETURN rc = Cursor_->GetData(
        0, columnNumber, targetType, targetValue, bufferLength, strLenOrInd,
        &offset, targetType == SQL_C_NUMERIC ? &numeric : nullptr,
        targetType == SQL_C_WCHAR ? &GetDataWide_ : nullptr);
    if (targetValue && SQL_SUCCEEDED(rc)) {
        GetDataOffset_ = rc == SQL_SUCCESS ? -1 : offset;
        if (GetDataOffset_ < 0) {
            GetDataWide_.reset();
        }
    }
    AddConversionDiagnostic(*this, rc);
    return rc;
}

SQLRETURN TStatement::FillBoundColumns(SQLULEN row, bool useOffset) {
    if (!Cursor_) {
        return SQL_NO_DATA;
    }
    SQLRETURN result = SQL_SUCCESS;
    for (int number = 1; number <= RowBindings_.GetRecordCount(); ++number) {
        const auto* col = RowBindings_.FindRecord(static_cast<SQLSMALLINT>(number));
        if (!col || (!col->DataPtr && !col->IndicatorOnly)) {
            continue;
        }
        if (static_cast<size_t>(number) > Cursor_->GetColumnMeta().size()) {
            if (row == 0) {
                AddError("07009", 0, "Invalid descriptor index", SQL_ERROR, SQL_ROW_NUMBER_UNKNOWN, number);
            }
            result = SQL_ERROR;
            continue;
        }
        const auto& metadata = Cursor_->GetColumnMeta()[number - 1];
        const auto targetType = ResolveCType(col->Type, metadata.SqlType, metadata.Unsigned);
        const TResolvedBinding binding = RowBindings_.ResolveBinding(*col, row, useOffset, targetType);
        SQLLEN* indicator = binding.Indicator;
        SQLLEN* length = binding.OctetLength;
        SQLLEN convertedLength = 0;
        const TNumericFormat numeric{static_cast<SQLULEN>(col->Precision), col->Scale};
        SQLRETURN rc = Cursor_->GetData(
            row, static_cast<SQLUSMALLINT>(number), targetType,
            binding.Data, col->OctetLength, &convertedLength, nullptr,
            targetType == SQL_C_NUMERIC ? &numeric : nullptr);
        if (convertedLength == SQL_NULL_DATA) {
            if (!indicator) {
                result = AddError("22002", 0, "Indicator variable required but not supplied", SQL_ERROR, row + 1, number);
                continue;
            } else {
                *indicator = SQL_NULL_DATA;
            }
        } else {
            if (length) {
                *length = convertedLength;
            }
            if (indicator && indicator != length) {
                *indicator = 0;
            }
        }
        AddConversionDiagnostic(*this, rc, row + 1, number);
        if (rc == SQL_SUCCESS_WITH_INFO) {
            if (result == SQL_SUCCESS) {
                result = SQL_SUCCESS_WITH_INFO;
            }
        } else if (rc != SQL_SUCCESS) {
            result = rc;
        }
    }
    return result;
}

SQLRETURN TStatement::BindCol(SQLUSMALLINT columnNumber, SQLSMALLINT targetType, SQLPOINTER targetValue, SQLLEN bufferLength, SQLLEN* strLenOrInd) {
    const bool bound = targetValue || strLenOrInd;
    if (bound && columnNumber < 1) {
        return AddError("07009", 0, "Invalid descriptor index");
    }
    if (Cursor_) {
        const size_t n = Cursor_->GetColumnMeta().size();
        if (bound && n > 0 && static_cast<size_t>(columnNumber) > n) {
            return AddError("07009", 0, "Invalid descriptor index");
        }
    }

    GetAppRowDesc().WithLock([&](TDescriptor& desc) {
        if (!bound) {
            desc.RemoveRecord(static_cast<SQLSMALLINT>(columnNumber));
            return;
        }
        TDescRecord& record = desc.Record(static_cast<SQLSMALLINT>(columnNumber));
        record.Type = targetType;
        record.Length = bufferLength;
        record.OctetLength = bufferLength;
        record.DataPtr = targetValue;
        record.IndicatorOnly = !targetValue;
        record.IndicatorPtr = strLenOrInd;
        record.OctetLengthPtr = strLenOrInd;
    });
    return SQL_SUCCESS;
}

SQLRETURN TStatement::BindParameter(SQLUSMALLINT paramNumber,
                                    SQLSMALLINT inputOutputType,
                                    SQLSMALLINT valueType,
                                    SQLSMALLINT parameterType,
                                    SQLULEN columnSize,
                                    SQLSMALLINT decimalDigits,
                                    SQLPOINTER parameterValuePtr,
                                    SQLLEN bufferLength,
                                    SQLLEN* strLenOrIndPtr) {
    if (inputOutputType != SQL_PARAM_INPUT) {
        throw TOdbcException("HYC00", 0, "Only input parameters are supported");
    }
    if (paramNumber < 1) {
        throw TOdbcException("07009", 0, "Invalid descriptor index");
    }

    if (parameterType == SQL_UNKNOWN_TYPE) {
        throw TOdbcException("HY004", 0, "Invalid SQL data type");
    }
    GetAppParamDesc().WithLock(ImpParamDesc_, [&](TDescriptor& appDesc, TDescriptor& impDesc) {
        if (!parameterValuePtr && !strLenOrIndPtr) {
            appDesc.RemoveRecord(static_cast<SQLSMALLINT>(paramNumber));
            impDesc.RemoveRecord(static_cast<SQLSMALLINT>(paramNumber));
            return;
        }
        TDescRecord& app = appDesc.Record(static_cast<SQLSMALLINT>(paramNumber));
        app.Type = valueType;
        app.Length = bufferLength;
        app.OctetLength = bufferLength;
        app.DataPtr = parameterValuePtr;
        app.IndicatorPtr = strLenOrIndPtr;
        app.OctetLengthPtr = strLenOrIndPtr;
        app.ParameterType = inputOutputType;

        TDescRecord& imp = impDesc.Record(static_cast<SQLSMALLINT>(paramNumber));
        imp.Unsigned = imp.Unsigned && imp.Type == parameterType;
        imp.Type = parameterType;
        imp.Inferred = false;
        imp.Length = static_cast<SQLLEN>(columnSize);
        imp.OctetLength = static_cast<SQLLEN>(columnSize);
        imp.Precision = IsDateTimeType(parameterType) ? decimalDigits : static_cast<SQLSMALLINT>(columnSize);
        imp.Scale = decimalDigits;
        imp.Nullable = SQL_NULLABLE;
        imp.ParameterType = inputOutputType;
    });
    if (AtExecValues_.size() > paramNumber) {
        AtExecValues_[paramNumber] = {};
    }

    InvalidatePreparedColumnMeta();
    return SQL_SUCCESS;
}

std::vector<TBoundParam> TStatement::GetBoundParams(SQLULEN paramSet) const {
    std::vector<TBoundParam> params;
    for (SQLUSMALLINT number = 1; number <= ParamCount_; ++number) {
        const TDescRecord* app = ParamBindings_.FindRecord(number);
        const TDescRecord* imp = ImpParamBindings_.FindRecord(number);
        if (!app || !imp) {
            continue;
        }
        const auto cType = ResolveCType(app->Type, imp->Type, imp->Unsigned);
        const TResolvedBinding binding = ParamBindings_.ResolveBinding(*app, paramSet, true, cType);
        if ((binding.Indicator && *binding.Indicator == SQL_DEFAULT_PARAM)
            || ((!binding.Indicator || *binding.Indicator != SQL_NULL_DATA)
                && binding.OctetLength && *binding.OctetLength == SQL_DEFAULT_PARAM)) {
            throw TOdbcException("07S01", 0, "Default parameters require a procedure call");
        }
        const bool isNullData = binding.Indicator
            && *binding.Indicator == SQL_NULL_DATA;
        const bool atExec = binding.IsDataAtExec();
        const bool atExecNullData = atExec
            && AtExecValues_.size() > static_cast<size_t>(number)
            && AtExecValues_[number].Complete
            && AtExecValues_[number].Indicator == SQL_NULL_DATA;
        TBoundParam param{
            static_cast<SQLUSMALLINT>(number), cType, imp->Type,
            ParameterSize(*imp), imp->Scale, binding.Data, app->OctetLength,
            binding.OctetLength, atExec, isNullData || atExecNullData,
            imp->WideTemporalType.value_or(EWideTemporal::None), imp->Unsigned};
        if (binding.Indicator && *binding.Indicator == SQL_NULL_DATA) {
            param.StrLenOrIndPtr = binding.Indicator;
        }
        params.push_back(std::move(param));
    }
    return params;
}

SQLRETURN TStatement::BuildParams(NYdb::TParams& out, SQLULEN paramSet) {
    SQLRETURN result = SQL_SUCCESS;
    NYdb::TParamsBuilder paramsBuilder;
    const auto convert = [&](const TBoundParam& param) -> SQLRETURN {
        const bool optional = BoundParamIsNull(param)
            || Declarations_[param.ParamNumber].value_or(false);
        const auto rc = ConvertParam(param, paramsBuilder.AddParam("$p" + std::to_string(param.ParamNumber)), optional);
        if (rc == SQL_SUCCESS_WITH_INFO) {
            AddConversionDiagnostic(*this, rc, paramSet + 1, param.ParamNumber);
            result = rc;
        }
        if (rc != SQL_ERROR) {
            return rc;
        }
        const char* state = ConsumeLastConvertSqlState();
        return AddError(
            state ? state : "07006",
            0,
            "Invalid ODBC parameter " + std::to_string(param.ParamNumber)
                + " in parameter set " + std::to_string(paramSet + 1)
                + " (C type " + std::to_string(static_cast<int>(param.ValueType))
                + ", SQL type " + std::to_string(static_cast<int>(param.ParameterType)) + ")",
            SQL_ERROR, paramSet + 1, param.ParamNumber);
    };
    for (const TBoundParam& param : GetBoundParams(paramSet)) {
        if (param.AtExec) {
            if (AtExecValues_.size() <= param.ParamNumber
                || !AtExecValues_[param.ParamNumber].Complete) {
                return AddError("HY000", 0, "Missing data-at-execution parameter value");
            }
            TAtExecValue& value = AtExecValues_[param.ParamNumber];
            SQLLEN indicator = value.Indicator == SQL_NULL_DATA
                ? SQL_NULL_DATA
                : static_cast<SQLLEN>(value.Data.size());
            TBoundParam tmp = param;
            tmp.ParameterValuePtr = value.Data.data();
            tmp.StrLenOrIndPtr = &indicator;
            alignas(std::max_align_t) char fixedData[std::max(sizeof(SQL_NUMERIC_STRUCT), sizeof(SQL_TIMESTAMP_STRUCT))];
            const auto fixedSize = GetCTypeSize(tmp.ValueType, 0);
            if (fixedSize && indicator != SQL_NULL_DATA) {
                if (fixedSize != value.Data.size() || fixedSize > sizeof(fixedData)) {
                    return AddError("HY010", 0, "Missing fixed-size data-at-execution parameter value");
                }
                std::memcpy(fixedData, value.Data.data(), fixedSize);
                tmp.ParameterValuePtr = fixedData;
            }
            if (convert(tmp) == SQL_ERROR) {
                return SQL_ERROR;
            }
        } else if (convert(param) == SQL_ERROR) {
            return SQL_ERROR;
        }
    }
    out = paramsBuilder.Build();
    return result;
}


SQLRETURN TStatement::NumParams(SQLSMALLINT* paramCount) {
    if (!paramCount) {
        throw TOdbcException("HY000", 0, "Invalid parameter");
    }
    if (!IsPrepared_) {
        throw TOdbcException("HY010", 0, "Function sequence error");
    }
    *paramCount = ParamCount_;
    return SQL_SUCCESS;
}

void TStatement::ResetForMetadata() {
    ClearErrors();
    RowCount_ = -1;
    PreparedQuery_.clear();
    IsPrepared_ = false;
    ParamCount_ = 0;
    PreparedColumnMeta_.reset();
    ClearResults();
    CheckCancellation();
}

SQLRETURN TStatement::DescribeParam(SQLUSMALLINT paramNumber, SQLSMALLINT* dataTypePtr, SQLULEN* paramSizePtr,
                                    SQLSMALLINT* decimalDigitsPtr, SQLSMALLINT* nullablePtr) {
    if (!IsPrepared_) {
        throw TOdbcException("HY010", 0, "Function sequence error");
    }
    if (paramNumber < 1 || paramNumber > ParamCount_) {
        throw TOdbcException("07009", 0, "Invalid descriptor index");
    }
    RefreshParamBindings();
    const TDescRecord* record = ImpParamBindings_.FindRecord(static_cast<SQLSMALLINT>(paramNumber));
    const bool temporal = record && !record->WideTemporalType
        && (record->Type == SQL_TYPE_DATE || record->Type == SQL_TYPE_TIMESTAMP);
    if (!record || (record->Type == SQL_UNKNOWN_TYPE && !record->Inferred) || temporal) {
        if (Declarations_[paramNumber].has_value()) {
            ImpParamDesc_.WithLock([&](TDescriptor& desc) {
                desc.Record(paramNumber).WideTemporalType = Declarations_.Temporal(paramNumber);
                desc.SnapshotUnlocked(ImpParamBindings_, ImpParamGeneration_);
            });
        } else if (const auto query = BuildParamMetadataQuery(
                PreparedQuery_, Attributes_.GetNoScanMode() != SQL_NOSCAN_ON, paramNumber, ParamCount_)) {
            auto columns = MakeColumnMeta(ReadQuerySchema(*query), true);
            // Column nullability constrains insert targets, not predicate parameters.
            if (!StartsWithSqlStatement(PreparedQuery_, {"INSERT", "UPSERT", "REPLACE"})) {
                for (auto& column : columns) {
                    column.Nullable = SQL_NULLABLE_UNKNOWN;
                }
            }
            ImpParamDesc_.WithLock([&](TDescriptor& desc) {
                for (size_t index = 0; index < columns.size(); ++index) {
                    const auto i = static_cast<SQLSMALLINT>(index + 1);
                    const auto& column = columns[index];
                    auto& parameter = desc.Record(i);
                    parameter.WideTemporalType = column.WideTemporal;
                    if (parameter.Type != SQL_UNKNOWN_TYPE) {
                        continue;
                    }
                    parameter.Type = column.SqlType;
                    parameter.Length = parameter.OctetLength = column.Size;
                    parameter.Precision = IsDateTimeType(column.SqlType) ? column.DecimalDigits : static_cast<SQLSMALLINT>(column.Size);
                    parameter.Scale = column.DecimalDigits;
                    parameter.Nullable = column.Nullable;
                    parameter.Unsigned = column.Unsigned;
                    parameter.Inferred = true;
                }
                desc.SnapshotUnlocked(ImpParamBindings_, ImpParamGeneration_);
            });
        } else if (temporal) {
            ImpParamDesc_.WithLock([&](TDescriptor& desc) {
                desc.Record(paramNumber).WideTemporalType = EWideTemporal::None;
                desc.SnapshotUnlocked(ImpParamBindings_, ImpParamGeneration_);
            });
        }
        record = ImpParamBindings_.FindRecord(static_cast<SQLSMALLINT>(paramNumber));
    }
    if (!record || record->Type == SQL_UNKNOWN_TYPE) {
        throw TOdbcException("HYC00", 0, "Parameter metadata is unavailable for this SQL expression");
    }
    if (dataTypePtr) {
        *dataTypePtr = record->Type;
    }
    if (paramSizePtr) {
        // A previous binding does not constrain the next value of an unbounded parameter.
        const auto* spec = FindSqlTypeSpec(record->Type);
        *paramSizePtr = spec && !spec->ColumnSize ? 0 : record->Length;
    }
    if (decimalDigitsPtr) {
        *decimalDigitsPtr = record->Scale;
    }
    if (nullablePtr) {
        *nullablePtr = record->Nullable;
    }
    return SQL_SUCCESS;
}

void TStatement::ResetAtExec(bool failed) noexcept {
    if (failed && InAtExec_) {
        if (auto* status = ImpParamBindings_.GetArrayStatusPtr()) *status = SQL_PARAM_ERROR;
    }
    InAtExec_ = false;
    NeedDataParam_ = 0;
    AtExecValues_.clear();
}

SQLRETURN TStatement::ParamData(SQLPOINTER* valuePtr) try {
    if (!valuePtr) {
        throw TOdbcException("HY009", 0, "Invalid use of null pointer");
    }
    if (!InAtExec_) {
        return SQL_NO_DATA;
    }
    RefreshParamBindings();
    if (NeedDataParam_ != 0) {
        if (AtExecValues_.size() <= NeedDataParam_ || !AtExecValues_[NeedDataParam_].HasChunk) {
            throw TOdbcException("HY010", 0, "SQLPutData required for the requested parameter");
        }
        AtExecValues_[NeedDataParam_].Complete = true;
        NeedDataParam_ = 0;
    }
    const SQLUSMALLINT next = FindNextNeedDataParam();
    if (next != 0) {
        NeedDataParam_ = next;
        *valuePtr = ParamBindings_.FindRecord(static_cast<SQLSMALLINT>(next))->DataPtr;
        return SQL_NEED_DATA;
    }
    const auto result = GetConnection().Execute(*this);
    ResetAtExec();
    return result;
} catch (...) {
    ResetAtExec(true);
    throw;
}

SQLRETURN TStatement::PutData(SQLPOINTER data, SQLLEN strLenOrInd) try {
    if (!InAtExec_ || NeedDataParam_ == 0) {
        throw TOdbcException("HY010", 0, "Function sequence error");
    }
    RefreshParamBindings();
    const TDescRecord* param = ParamBindings_.FindRecord(
        static_cast<SQLSMALLINT>(NeedDataParam_));
    const TDescRecord* imp = ImpParamBindings_.FindRecord(static_cast<SQLSMALLINT>(NeedDataParam_));
    if (!param || !imp) {
        throw TOdbcException("HY010", 0, "Function sequence error");
    }
    if (AtExecValues_.size() <= NeedDataParam_) {
        AtExecValues_.resize(NeedDataParam_ + 1);
    }
    TAtExecValue& value = AtExecValues_[NeedDataParam_];
    SQLLEN chunkLen = strLenOrInd;
    if (chunkLen == SQL_NULL_DATA) {
        if (value.HasChunk && value.Indicator != SQL_NULL_DATA) {
            throw TOdbcException("HY020", 0, "Cannot concatenate NULL with parameter data");
        }
        value.Indicator = SQL_NULL_DATA;
        value.HasChunk = true;
        return SQL_SUCCESS;
    }
    if (chunkLen == SQL_DEFAULT_PARAM) {
        throw TOdbcException("07S01", 0, "Default parameters are not supported");
    }
    if (value.Indicator == SQL_NULL_DATA) {
        throw TOdbcException("HY020", 0, "Cannot concatenate NULL with parameter data");
    }
    const auto cType = ResolveCType(param->Type, imp->Type, imp->Unsigned);
    if (const auto fixedSize = GetCTypeSize(cType, 0)) {
        if (!value.Data.empty()) {
            throw TOdbcException("HY019", 0, "Fixed-size data cannot be sent in pieces");
        }
        chunkLen = static_cast<SQLLEN>(fixedSize);
    } else if (chunkLen == SQL_NTS) {
        if (!data) {
            throw TOdbcException("HY009", 0, "Invalid use of null pointer");
        }
        if (cType == SQL_C_WCHAR) {
            const auto* text = static_cast<const SQLWCHAR*>(data);
            const auto* end = text;
            while (*end) {
                ++end;
            }
            chunkLen = (end - text) * sizeof(SQLWCHAR);
        } else {
            chunkLen = static_cast<SQLLEN>(std::strlen(static_cast<const char*>(data)));
        }
    }
    if (chunkLen < 0) {
        throw TOdbcException("HY090", 0, "Invalid string or buffer length");
    }
    if (chunkLen > 0) {
        if (!data) {
            throw TOdbcException("HY009", 0, "Invalid use of null pointer");
        }
        value.Data.append(static_cast<const char*>(data), static_cast<size_t>(chunkLen));
    }
    value.HasChunk = true;
    return SQL_SUCCESS;
} catch (...) {
    ResetAtExec(true);
    throw;
}

SQLRETURN TStatement::Cancel() {
    std::shared_lock<std::shared_mutex> lifecycle;
    std::unique_lock<std::mutex> operation;
    try {
        if (CancelExecuting()) {
            return SQL_SUCCESS;
        }
        lifecycle = GetConnection().LockShared(std::try_to_lock);
        if (!lifecycle.owns_lock()) {
            return CancelExecuting() ? SQL_SUCCESS : SQL_ERROR;
        }
        operation = std::unique_lock(OperationMutex_, std::try_to_lock);
        if (!operation.owns_lock()) {
            return CancelExecuting() ? SQL_SUCCESS : SQL_ERROR;
        }
        ClearErrors();
        if (Cursor_ || !RemainingResultSets_.empty() || InAtExec_) {
            ClearResults();
            ResetAtExec();
        }
        SetLastReturnCode(SQL_SUCCESS);
        return SQL_SUCCESS;
    } catch (...) {
        if (operation.owns_lock()) {
            return RecordCurrentException(*this);
        }
        // Cross-thread cancellation must not replace the executing call's diagnostics.
        return SQL_ERROR;
    }
}

void TStatement::StartExecution() {
    const auto seconds = Attributes_.GetQueryTimeoutSec();
    QueryDeadline_ = seconds ? TDeadline::AfterDuration(TDuration::Seconds(seconds)) : TDeadline::Max();
    ExecutionState_.store(EExecutionState::Executing, std::memory_order_relaxed);
}

void TStatement::CheckCancellation() const {
    if (IsCancelRequested()) {
        throw TOdbcException("HY008", 0, "Operation canceled");
    }
}

void TStatement::CheckExecutionStatus(const TStatus& status) {
    if (IsCancelRequested() && !status.IsSuccess()) {
        // A requested cancel must stop retries without hiding other errors,
        // particularly an unknown commit outcome.
        NStatusHelpers::ThrowOnError(status);
    }
}

bool TStatement::CancelExecuting() {
    auto expected = EExecutionState::Executing;
    return ExecutionState_.compare_exchange_strong(expected, EExecutionState::CancelRequested,
        std::memory_order_relaxed) || expected == EExecutionState::CancelRequested;
}

bool TStatement::FinishExecution(bool succeeded) noexcept {
    const bool requested = ExecutionState_.exchange(EExecutionState::Idle, std::memory_order_relaxed)
        == EExecutionState::CancelRequested;
    if (requested && !succeeded) {
        try {
            ClearResults();
        } catch (const std::bad_alloc&) {
            // Disposal already cleared the cursor; don't replace the original diagnostics.
            InvalidatePreparedColumnMeta();
        }
        ResetAtExec();
    }
    return requested;
}

SQLRETURN TStatement::SetCursorName(const std::string& name) {
    CursorName_ = name;
    return SQL_SUCCESS;
}

SQLRETURN TStatement::GetCursorName(SQLCHAR* name, SQLSMALLINT bufferLength, SQLSMALLINT* nameLengthPtr) {
    if (CursorName_.empty()) {
        static std::atomic<uint64_t> nextCursorId{0};
        char generated[18] = "SQL_CUR";
        const auto result = std::to_chars(generated + 7, generated + sizeof(generated),
            nextCursorId.fetch_add(1, std::memory_order_relaxed), 36);
        if (result.ec != std::errc{}) {
            throw TOdbcException("HY000", 0, "Cursor name sequence exhausted");
        }
        CursorName_.assign(generated, result.ptr);
    }
    return Diag::WriteOdbcString(*this, CursorName_, name, bufferLength, nameLengthPtr);
}


SQLRETURN TStatement::Close(bool force) {
    if (!force && !Cursor_ && RemainingResultSets_.empty()) {
        throw TOdbcException("24000", 0, "Invalid handle");
    }

    ClearResults();
    ClearErrors();
    return SQL_SUCCESS;
}

void TStatement::UnbindColumns() {
    GetAppRowDesc().Clear();
}

void TStatement::ResetParams() {
    RefreshParamBindings();
    // Resetting bindings keeps the result schema learned by execution.
    GetAppParamDesc().WithLock([&](TDescriptor& app) {
        app.ClearRecords();
        app.SnapshotUnlocked(ParamBindings_, ParamGeneration_);
    });
    AtExecValues_.clear();
}

SQLRETURN TStatement::RowCount(SQLLEN* rowCount) {
    if (!rowCount) {
        throw TOdbcException("HY000", 0, "Invalid parameter");
    }

    *rowCount = RowCount_;
    return SQL_SUCCESS;
}

SQLRETURN TStatement::NumResultCols(SQLSMALLINT* colCount) {
    if (!colCount) {
        throw TOdbcException("HY000", 0, "Invalid parameter");
    }
    const auto& columns = GetColumnMeta();
    *colCount = static_cast<SQLSMALLINT>(columns.size());
    return SQL_SUCCESS;
}

const std::vector<TColumnMeta>& TStatement::GetColumnMeta() {
    if (Cursor_) {
        return Cursor_->GetColumnMeta();
    }
    EnsurePreparedColumnMeta();
    return *PreparedColumnMeta_;
}

void TStatement::RefreshResultDescriptor() {
    if (IsPrepared_ && !Cursor_) {
        StartExecution();
        Y_DEFER { FinishExecution(true); };
        EnsurePreparedColumnMeta();
    }
}

void TStatement::EnsurePreparedColumnMeta() {
    RefreshParamBindings();
    if (PreparedColumnMeta_) {
        return;
    }
    if (!IsPrepared_) {
        throw TOdbcException("HY010", 0, "Function sequence error");
    }
    if (HasMultipleSqlStatements(PreparedQuery_)) {
        throw TOdbcException(
            "HYC00", 0,
            "Result metadata before execution is unavailable for multiple statements");
    }

    if (!StartsWithSqlStatement(PreparedQuery_, {"SELECT"})) {
        if (StartsWithSqlStatement(PreparedQuery_, {"INSERT", "UPDATE", "DELETE", "UPSERT", "REPLACE", "MERGE"})
            && HasReturningClause(PreparedQuery_)) {
            throw TOdbcException("HYC00", 0, "Result metadata for RETURNING requires execution");
        }
        if (StartsWithSqlStatement(
                PreparedQuery_,
                {"INSERT", "UPDATE", "DELETE", "UPSERT", "REPLACE", "MERGE",
                 "CREATE", "DROP", "ALTER", "GRANT", "REVOKE", "COMMIT", "ROLLBACK"})) {
            PreparedColumnMeta_.emplace();
            SetImpRowDesc(*PreparedColumnMeta_);
            return;
        }
        throw TOdbcException(
            "HYC00", 0,
            "Result metadata before execution is supported only for SELECT statements");
    }

    // Use descriptor types and typed NULLs, never application parameter values.
    std::vector<TBoundParam> activeParams;
    NYdb::TParamsBuilder builder;
    for (SQLUSMALLINT number = 1; number <= ParamCount_; ++number) {
        const auto* imp = ImpParamBindings_.FindRecord(number);
        const auto* app = ParamBindings_.FindRecord(number);
        if (!imp || imp->Type == SQL_UNKNOWN_TYPE
            || Declarations_[number] == false) {
            throw TOdbcException("HYC00", 0, "Result metadata requires known, nullable parameter types");
        }
        activeParams.push_back({static_cast<SQLUSMALLINT>(number),
            static_cast<SQLSMALLINT>(app ? app->Type : SQL_C_DEFAULT), imp->Type, ParameterSize(*imp),
            imp->Scale, nullptr, 0, nullptr, false, true,
            imp->WideTemporalType.value_or(EWideTemporal::None), imp->Unsigned});
        if (ConvertParam(activeParams.back(), builder.AddParam("$p" + std::to_string(number))) != SQL_SUCCESS) {
            throw TOdbcException("HYC00", 0, "Result metadata requires supported parameter types");
        }
    }

    const TParamRewriteResult rewritten = RewriteOdbcSql(
        BuildResultMetadataQuery(PreparedQuery_), activeParams,
        Attributes_.GetNoScanMode() != SQL_NOSCAN_ON, Declarations_);
    if (!rewritten.Success) {
        throw TOdbcException(rewritten.SqlState, 0, rewritten.Message);
    }
    const auto params = builder.Build();
    PreparedColumnMeta_ = MakeColumnMeta(ReadQuerySchema(rewritten.Sql, &params), false, AnsiQuery());
    SetImpRowDesc(*PreparedColumnMeta_);
}

std::string_view TStatement::AnsiQuery() const {
    return GetConnection().UsesAnsiSql() ? std::string_view(PreparedQuery_) : std::string_view{};
}

TResultSet TStatement::ReadQuerySchema(const std::string& sql, const NYdb::TParams* suppliedParams) {
    auto client = GetConnection().GetClient();
    if (!client) {
        throw TOdbcException("HY000", 0, "No client connection");
    }
    const NYdb::TParams params = suppliedParams ? *suppliedParams : NYdb::TParamsBuilder().Build();
    const std::string queryText = GetConnection().WrapQueryForCurrentCatalog(sql);

    auto retrySettings = MakeExecutionRetrySettings();
    retrySettings.Idempotent(true);

    std::optional<TResultSet> schema;
    const auto read = WithSession<NQuery::TQueryClient>(
        [this, &queryText, &params, &schema](NQuery::TSession session) -> NYdb::TStatus {
            NQuery::TExecuteQuerySettings execSettings;
            execSettings.SchemaInclusionMode(NQuery::ESchemaInclusionMode::Always);
            execSettings.Deadline(QueryDeadline_);
            NQuery::TExecuteQueryResult result = session.ExecuteQuery(
                queryText,
                NQuery::TTxControl::NoTx(),
                params,
                execSettings).ExtractValueSync();
            CheckExecutionStatus(result);
            if (!result.IsSuccess()) {
                return StatusFrom(result);
            }
            if (result.GetResultSets().size() != 1) {
                return NYdb::TStatus(
                    EStatus::BAD_REQUEST,
                    NYdb::NIssue::TIssues{NYdb::NIssue::TIssue(
                        "Result metadata query did not return exactly one result set")});
            }
            schema = result.GetResultSet(0);
            return NYdb::TStatus(EStatus::SUCCESS, NYdb::NIssue::TIssues());
        });
    NStatusHelpers::ThrowOnError(client->RetryQuerySync(read, retrySettings));
    if (!schema) {
        throw TOdbcException("HY000", 0, "Result metadata is unavailable");
    }
    return std::move(*schema);
}

void TStatement::InvalidateInferredParamMetadata() {
    // The caller holds the exclusive connection lifecycle gate.
    for (SQLSMALLINT i = ImpParamDesc_.GetRecordCount(); i > 0; --i) {
        ImpParamDesc_.RemoveInferredRecord(i);
        if (ImpParamDesc_.FindRecord(i)) {
            ImpParamDesc_.Record(i).WideTemporalType.reset();
        }
    }
}

void TStatement::InvalidatePreparedColumnMeta() {
    PreparedColumnMeta_.reset();
    if (!Cursor_) {
        ImpRowDesc_.Clear();
    }
}

void TStatement::SetCursor(std::unique_ptr<ICursor> cursor) {
    Cursor_ = std::move(cursor);
    GetDataColumn_ = 0;
    GetDataWide_.reset();
    static const std::vector<TColumnMeta> EmptyColumns;
    SetImpRowDesc(Cursor_ ? Cursor_->GetColumnMeta()
                         : PreparedColumnMeta_ ? *PreparedColumnMeta_ : EmptyColumns);
}

void TStatement::SetImpRowDesc(const std::vector<TColumnMeta>& columns) {
    ImpRowDesc_.WithLock([&](TDescriptor& desc) {
        desc.ClearRecords();
        SQLSMALLINT number = 0;
        for (const TColumnMeta& column : columns) {
            TDescRecord& record = desc.Record(++number);
            record.Name = column.Name;
            record.Type = column.SqlType;
            record.Length = static_cast<SQLLEN>(column.Size);
            record.OctetLength = static_cast<SQLLEN>(column.OctetLength());
            record.Precision = IsDateTimeType(column.SqlType) ? column.DecimalDigits : static_cast<SQLSMALLINT>(column.Size);
            record.Scale = column.DecimalDigits;
            record.Nullable = column.Nullable;
            record.Unsigned = column.Unsigned;
        }
    });
}

void TStatement::ClearResults() {
    RemainingResultSets_.clear();
    SetCursor(nullptr);
}

bool TStatement::SetResults(const NQuery::TExecuteQueryResult& result) {
    const auto& sets = result.GetResultSets();
    if (Cursor_) {
        RemainingResultSets_.insert(RemainingResultSets_.end(), sets.begin(), sets.end());
        return false;
    }
    auto cursor = sets.empty() ? nullptr : CreateExecCursor(sets.front(), AnsiQuery());
    if (IsPrepared_) {
        PreparedColumnMeta_ = cursor ? cursor->GetColumnMeta() : std::vector<TColumnMeta>{};
    }
    if (!sets.empty()) {
        RemainingResultSets_.assign(sets.begin() + 1, sets.end());
    }
    SetCursor(std::move(cursor));
    return !sets.empty() && sets.front().Truncated();
}

std::optional<TStatement::TDescriptorAttribute> TStatement::ResolveDescriptorAttribute(
    SQLINTEGER attr) {
    switch (attr) {
        case SQL_ATTR_PARAM_BIND_TYPE:
            return TDescriptorAttribute{GetAppParamDesc(), SQL_DESC_BIND_TYPE};
        case SQL_ATTR_PARAMSET_SIZE:
            return TDescriptorAttribute{GetAppParamDesc(), SQL_DESC_ARRAY_SIZE};
        case SQL_ATTR_PARAM_BIND_OFFSET_PTR:
            return TDescriptorAttribute{GetAppParamDesc(), SQL_DESC_BIND_OFFSET_PTR};
        case SQL_ATTR_PARAM_OPERATION_PTR:
            return TDescriptorAttribute{GetAppParamDesc(), SQL_DESC_ARRAY_STATUS_PTR};
        case SQL_ATTR_PARAM_STATUS_PTR:
            return TDescriptorAttribute{ImpParamDesc_, SQL_DESC_ARRAY_STATUS_PTR};
        case SQL_ATTR_PARAMS_PROCESSED_PTR:
            return TDescriptorAttribute{ImpParamDesc_, SQL_DESC_ROWS_PROCESSED_PTR};
        case SQL_ATTR_ROW_BIND_TYPE:
            return TDescriptorAttribute{GetAppRowDesc(), SQL_DESC_BIND_TYPE};
        case SQL_ATTR_ROW_ARRAY_SIZE:
            return TDescriptorAttribute{GetAppRowDesc(), SQL_DESC_ARRAY_SIZE};
        case SQL_ATTR_ROW_BIND_OFFSET_PTR:
            return TDescriptorAttribute{GetAppRowDesc(), SQL_DESC_BIND_OFFSET_PTR};
        case SQL_ATTR_ROW_STATUS_PTR:
            return TDescriptorAttribute{ImpRowDesc_, SQL_DESC_ARRAY_STATUS_PTR};
        case SQL_ATTR_ROWS_FETCHED_PTR:
            return TDescriptorAttribute{ImpRowDesc_, SQL_DESC_ROWS_PROCESSED_PTR};
        default:
            return std::nullopt;
    }
}

SQLRETURN TStatement::SetStmtAttr(
    SQLINTEGER attr,
    SQLPOINTER value,
    SQLINTEGER /*stringLength*/) {
    if (InAtExec_) {
        return AddError("HY010", 0, "Function sequence error");
    }
    if (attr == SQL_ATTR_APP_ROW_DESC || attr == SQL_ATTR_APP_PARAM_DESC) {
        auto* descriptor = CheckedHandle<TDescriptor>(value);
        if (value && !descriptor) {
            return AddError("HY024", 0, "Invalid descriptor handle");
        }
        auto& original = attr == SQL_ATTR_APP_ROW_DESC ? AppRowDesc_ : AppParamDesc_;
        if (descriptor == &original) {
            descriptor = nullptr;
        } else if (descriptor && descriptor->GetDescType() != EDescType::Explicit) {
            return AddError("HY017", 0, "Cannot assign an automatically allocated descriptor");
        }
        if (descriptor && &descriptor->GetConnection() != &GetConnection()) {
            return AddError("HY024", 0, "Descriptor belongs to another connection");
        }
        SetAppDescriptor(attr, descriptor);
        return SQL_SUCCESS;
    }
    if (attr == SQL_ATTR_IMP_ROW_DESC || attr == SQL_ATTR_IMP_PARAM_DESC) {
        return AddError("HY017", 0, "Cannot assign an implementation descriptor");
    }
    if ((attr == SQL_ATTR_PARAMSET_SIZE || attr == SQL_ATTR_ROW_ARRAY_SIZE)
        && ReadIntegerAttr<SQLULEN>(value) == 0) {
        return Diag::AddInvalidAttrValue(
            *this,
            attr == SQL_ATTR_PARAMSET_SIZE ? "SQL_ATTR_PARAMSET_SIZE" : "SQL_ATTR_ROW_ARRAY_SIZE");
    }
    if (auto descriptorAttr = ResolveDescriptorAttribute(attr)) {
        return descriptorAttr->Descriptor.WithLock([&](TDescriptor& desc) {
            return desc.SetDescField(0, descriptorAttr->Field, value, 0);
        });
    }
    const auto setCursorType = [&](SQLULEN cursorType, std::string_view name) -> SQLRETURN {
        if (Cursor_) {
            return AddError("24000", 0, std::string(name) + " cannot be changed while a cursor is open");
        }
        if (cursorType == SQL_CURSOR_FORWARD_ONLY || cursorType == SQL_CURSOR_STATIC) {
            Attributes_.CursorType = cursorType;
            return SQL_SUCCESS;
        }
        if (cursorType == SQL_CURSOR_KEYSET_DRIVEN || cursorType == SQL_CURSOR_DYNAMIC) {
            Attributes_.CursorType = SQL_CURSOR_STATIC;
            return AddError("01S02", 0, std::string(name) + " was changed to static",
                            SQL_SUCCESS_WITH_INFO);
        }
        return Diag::AddInvalidAttrValue(*this, name);
    };
    switch (attr) {
        case SQL_ROWSET_SIZE:
            return SetCheckedAttribute<SQLULEN>(
                value, Attributes_.RowsetSize, *this, "SQL_ROWSET_SIZE",
                [](SQLULEN input) { return input > 0; });
        case SQL_ATTR_QUERY_TIMEOUT:
            return SetCheckedAttribute<SQLULEN>(
                value, Attributes_.QueryTimeoutSec, *this, "SQL_ATTR_QUERY_TIMEOUT",
                [](SQLULEN input) { return input <= std::numeric_limits<SQLUINTEGER>::max(); });
        case SQL_ATTR_MAX_ROWS:
            if (HasPendingResults() && ReadIntegerAttr<SQLLEN>(value) >= 0
                && ReadIntegerAttr<SQLULEN>(value) != Attributes_.MaxRows) {
                return AddError("01S02", 0, "Row limit unchanged while a cursor is open", SQL_SUCCESS_WITH_INFO);
            }
            return SetCheckedAttribute<SQLLEN>(
                value, Attributes_.MaxRows, *this, "SQL_ATTR_MAX_ROWS",
                [](SQLLEN input) { return input >= 0; });
        case SQL_ATTR_NOSCAN: {
            const SQLULEN noScan = ReadIntegerAttr<SQLULEN>(value);
            if (noScan != SQL_NOSCAN_OFF && noScan != SQL_NOSCAN_ON) {
                return Diag::AddInvalidAttrValue(*this, "SQL_ATTR_NOSCAN");
            }
            if (noScan != Attributes_.NoScan) {
                if (IsPrepared_) {
                    ResetPreparedParamMetadata(CountOdbcParams(PreparedQuery_, noScan != SQL_NOSCAN_ON));
                }
                Attributes_.NoScan = noScan;
                InvalidatePreparedColumnMeta();
            }
            return SQL_SUCCESS;
        }
        case SQL_ATTR_METADATA_ID:
            return SetCheckedAttribute<SQLULEN>(
                value, Attributes_.MetadataId, *this, "SQL_ATTR_METADATA_ID",
                [](SQLULEN input) { return input == SQL_FALSE || input == SQL_TRUE; });
        case SQL_ATTR_CONCURRENCY: {
            if (Cursor_) {
                return AddError(
                    "24000", 0,
                    "SQL_ATTR_CONCURRENCY cannot be changed while a cursor is open");
            }
            const SQLULEN concurrency = ReadIntegerAttr<SQLULEN>(value);
            if (concurrency == SQL_CONCUR_READ_ONLY) {
                Attributes_.Concurrency = concurrency;
                return SQL_SUCCESS;
            }
            if (concurrency == SQL_CONCUR_LOCK
                || concurrency == SQL_CONCUR_ROWVER
                || concurrency == SQL_CONCUR_VALUES) {
                Attributes_.Concurrency = SQL_CONCUR_READ_ONLY;
                return AddError(
                    "01S02", 0,
                    "SQL_ATTR_CONCURRENCY was changed to read-only",
                    SQL_SUCCESS_WITH_INFO);
            }
            return Diag::AddInvalidAttrValue(*this, "SQL_ATTR_CONCURRENCY");
        }
        case SQL_ATTR_CURSOR_TYPE:
            return setCursorType(
                ReadIntegerAttr<SQLULEN>(value), "SQL_ATTR_CURSOR_TYPE");
        case SQL_ATTR_CURSOR_SCROLLABLE: {
            const SQLULEN scrollable = ReadIntegerAttr<SQLULEN>(value);
            if (scrollable != SQL_NONSCROLLABLE && scrollable != SQL_SCROLLABLE) {
                return Diag::AddInvalidAttrValue(*this, "SQL_ATTR_CURSOR_SCROLLABLE");
            }
            return setCursorType(
                scrollable == SQL_NONSCROLLABLE
                    ? SQL_CURSOR_FORWARD_ONLY
                    : SQL_CURSOR_STATIC,
                "SQL_ATTR_CURSOR_SCROLLABLE");
        }
        case SQL_ATTR_CURSOR_SENSITIVITY: {
            const SQLULEN sensitivity = ReadIntegerAttr<SQLULEN>(value);
            if (sensitivity == SQL_UNSPECIFIED) {
                return SQL_SUCCESS;
            }
            if (sensitivity == SQL_INSENSITIVE) {
                return setCursorType(SQL_CURSOR_STATIC, "SQL_ATTR_CURSOR_SENSITIVITY");
            }
            if (sensitivity == SQL_SENSITIVE) {
                const SQLRETURN result = setCursorType(
                    SQL_CURSOR_STATIC, "SQL_ATTR_CURSOR_SENSITIVITY");
                return result == SQL_SUCCESS
                    ? AddError("01S02", 0,
                               "SQL_ATTR_CURSOR_SENSITIVITY was changed to insensitive",
                               SQL_SUCCESS_WITH_INFO)
                    : result;
            }
            return Diag::AddInvalidAttrValue(*this, "SQL_ATTR_CURSOR_SENSITIVITY");
        }
        case SQL_ATTR_USE_BOOKMARKS: {
            const SQLULEN bookmarks = ReadIntegerAttr<SQLULEN>(value);
            if (bookmarks == SQL_UB_OFF) {
                return SQL_SUCCESS;
            }
            if (bookmarks == SQL_UB_ON || bookmarks == SQL_UB_VARIABLE) {
                return AddError("01S02", 0, "SQL_ATTR_USE_BOOKMARKS was changed to off",
                                SQL_SUCCESS_WITH_INFO);
            }
            return Diag::AddInvalidAttrValue(*this, "SQL_ATTR_USE_BOOKMARKS");
        }
        default:
            return Diag::AddNotImplemented(*this);
    }
}

SQLRETURN TStatement::GetStmtAttr(
    SQLINTEGER attr,
    SQLPOINTER value,
    SQLINTEGER /*bufferLength*/,
    SQLINTEGER* stringLengthPtr) {
    if (!value) {
        return AddError("HY009", 0, "Invalid use of null pointer");
    }
    switch (attr) {
        case SQL_ATTR_APP_ROW_DESC:
            *reinterpret_cast<SQLHDESC*>(value) = static_cast<THandle*>(&GetAppRowDesc());
            return SQL_SUCCESS;
        case SQL_ATTR_APP_PARAM_DESC:
            *reinterpret_cast<SQLHDESC*>(value) = static_cast<THandle*>(&GetAppParamDesc());
            return SQL_SUCCESS;
        case SQL_ATTR_IMP_ROW_DESC:
            *reinterpret_cast<SQLHDESC*>(value) = static_cast<THandle*>(&ImpRowDesc_);
            return SQL_SUCCESS;
        case SQL_ATTR_IMP_PARAM_DESC:
            *reinterpret_cast<SQLHDESC*>(value) = static_cast<THandle*>(&ImpParamDesc_);
            return SQL_SUCCESS;
        default:
            break;
    }
    if (auto descriptorAttr = ResolveDescriptorAttribute(attr)) {
        return descriptorAttr->Descriptor.WithLock([&](TDescriptor& desc) {
            if (descriptorAttr->Field == SQL_DESC_BIND_TYPE) {
                *static_cast<SQLULEN*>(value) = desc.GetBindType();
                return static_cast<SQLRETURN>(SQL_SUCCESS);
            }
            return desc.GetDescField(0, descriptorAttr->Field, value, 0, nullptr);
        });
    }
    if (stringLengthPtr) {
        *stringLengthPtr = 0;
    }
    if (attr == SQL_ATTR_ROW_NUMBER) {
        if (!Cursor_ || !Cursor_->GetRowNumber()) return AddError("24000", 0, "Cursor is not positioned on a row");
        *static_cast<SQLULEN*>(value) = Cursor_->GetRowNumber();
        return SQL_SUCCESS;
    }
    if (attr == SQL_ATTR_CURSOR_SCROLLABLE) {
        *static_cast<SQLULEN*>(value) = Attributes_.CursorType == SQL_CURSOR_FORWARD_ONLY
            ? SQL_NONSCROLLABLE
            : SQL_SCROLLABLE;
        return SQL_SUCCESS;
    }
    if (attr == SQL_ATTR_CURSOR_SENSITIVITY) {
        *static_cast<SQLULEN*>(value) = Attributes_.CursorType == SQL_CURSOR_FORWARD_ONLY
            ? SQL_UNSPECIFIED
            : SQL_INSENSITIVE;
        return SQL_SUCCESS;
    }
    if (attr == SQL_ATTR_USE_BOOKMARKS) {
        *static_cast<SQLULEN*>(value) = SQL_UB_OFF;
        return SQL_SUCCESS;
    }
    if (auto result = TDirectAttributes::Get(attr, Attributes_, value)) {
        return *result;
    }
    return Diag::AddNotImplemented(*this);
}

SQLRETURN TStatement::GetDiagField(
    SQLSMALLINT recNumber,
    SQLSMALLINT diagIdentifier,
    SQLPOINTER diagInfoPtr,
    SQLSMALLINT bufferLength,
    SQLSMALLINT* stringLengthPtr) {
    if (diagIdentifier == SQL_DIAG_ROW_COUNT) {
        return RowCount(static_cast<SQLLEN*>(diagInfoPtr));
    }
    return TErrorManager::GetDiagField(recNumber, diagIdentifier, diagInfoPtr, bufferLength, stringLengthPtr);
}

} // namespace NYdb::NOdbc
