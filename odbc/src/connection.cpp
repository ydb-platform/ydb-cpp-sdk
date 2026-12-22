#include "connection.h"
#include "statement.h"

#include "utils/escape.h"
#include "utils/util.h"

#include <ydb-cpp-sdk/client/result/result.h>
#include <ydb-cpp-sdk/client/types/status/status.h>

#include <string>
#include <cstring>

#include "odbc_compat.h"

namespace NYdb::NOdbc {

void TConnection::DestroyYdbState() {
    Tx_.reset();
    TxOutcomeUnknown_ = false;
    Ydb_.reset();
}

SQLRETURN TConnection::DriverConnect(std::string_view connectionString,
                                     SQLCHAR* outConnectionString,
                                     SQLSMALLINT bufferLength,
                                     SQLSMALLINT* stringLength2Ptr,
                                     SQLUSMALLINT completion) {
    if (completion == SQL_DRIVER_PROMPT) {
        return AddError("IM008", 0, "Interactive login is not supported");
    }
    if (completion != SQL_DRIVER_NOPROMPT && completion != SQL_DRIVER_COMPLETE && completion != SQL_DRIVER_COMPLETE_REQUIRED) {
        return AddError("HY110", 0, "Invalid driver completion");
    }
    if (bufferLength < 0) {
        return Diag::AddInvalidBufferLength(*this);
    }
    std::vector<std::string> ignoredAttributes;
    TConnectionParameters explicitParameters =
        ParseAndNormalizeConnectionString(connectionString, ignoredAttributes);
    const auto dsnIt = explicitParameters.find("DSN");
    TConnectionParameters parameters;
    if (dsnIt != explicitParameters.end() && !dsnIt->second.empty()) {
        parameters = ReadDsnParameters(dsnIt->second);
    }
    OverlayConnectionParameters(parameters, explicitParameters);
    std::string completed;
    if ((outConnectionString || stringLength2Ptr)
        && (explicitParameters.contains("Password") || explicitParameters.contains("Token"))) {
        // Driver managers can persist the completed string as a file DSN.
        for (const auto& [key, value] : explicitParameters) {
            if (key == "Password" || key == "Token") continue;
            completed += key + "=";
            if (value.find_first_of(";{} \t\n\r") == std::string::npos) {
                completed += value + ";";
                continue;
            }
            completed += '{';
            for (char c : value) {
                if (c == '}') completed += '}';
                completed += c;
            }
            completed += "};";
        }
        connectionString = completed;
    }
    ApplyResolvedSettings(ResolveConnectionSettings(std::move(parameters)));

    const SQLRETURN outputResult = Diag::WriteOptionalOdbcString(
        *this, connectionString, outConnectionString, bufferLength, stringLength2Ptr);
    if (!ignoredAttributes.empty()) {
        std::string message = ignoredAttributes.size() == 1
            ? "Invalid connection string attribute ignored: "
            : "Invalid connection string attributes ignored: ";
        for (size_t i = 0; i < ignoredAttributes.size(); ++i) {
            if (i != 0) {
                message += ", ";
            }
            message += ignoredAttributes[i];
        }
        return AddError("01S00", 0, message, SQL_SUCCESS_WITH_INFO);
    }

    return outputResult;
}

SQLRETURN TConnection::Connect(std::string_view serverName,
                               std::string_view userName,
                               std::string_view auth) {
    TConnectionParameters parameters = ReadDsnParameters(serverName);
    if (!userName.empty() || !auth.empty()) {
        for (const std::string_view key : {
                "Token", "MetadataHost", "MetadataPort", "ServiceAccountKeyFile",
                "OAuth2KeyFile", "IamEndpoint"}) {
            parameters.erase(std::string(key));
        }
        parameters["AuthMode"] = "Static";
    }
    if (!userName.empty()) {
        parameters["User"] = std::string(userName);
    }
    if (!auth.empty()) {
        parameters["Password"] = std::string(auth);
    }
    ApplyResolvedSettings(ResolveConnectionSettings(std::move(parameters), std::string(serverName)));

    return SQL_SUCCESS;
}

SQLRETURN TConnection::Disconnect() {
    if (!IsConnected()) {
        return AddError("08003", 0, "Connection not open");
    }
    for (auto* child : GetChildren()) {
        if (const auto* statement = dynamic_cast<TStatement*>(child); statement && statement->NeedsData()) {
            return AddError("HY010", 0, "Statement still needs parameter data");
        }
    }
    if (Tx_ && !TxOutcomeUnknown_) {
        return AddError("25000", 0, "Transaction must be committed or rolled back before disconnecting");
    }
    // The exclusive lifecycle gate has drained all child calls.
    for (auto* child : ReleaseChildren()) {
        delete child;
    }
    DestroyYdbState();
    DriverConfig_.reset();
    DbmsVersionCache_.reset();
    Database_.clear();
    ServerName_.clear();
    UserName_.clear();
    DataSourceName_.clear();
    return SQL_SUCCESS;
}

NQuery::TTransaction& TConnection::GetOrCreateTx(TStatement& statement) {
    if (TxOutcomeUnknown_) {
        throw TOdbcException("25S01", 0, "Transaction outcome unknown. Roll back or disconnect");
    }
    if (!Tx_) {
        // Retry only transaction creation; never replay statements in an existing transaction.
        auto begin = statement.WithSession<NQuery::TQueryClient>([&](NQuery::TSession session) {
            auto result = session.BeginTransaction(MakeTxSettings(),
                NQuery::TBeginTxSettings().Deadline(statement.QueryDeadline_)).ExtractValueSync();
            statement.CheckExecutionStatus(result);
            if (result.IsSuccess()) {
                Tx_.emplace(result.GetTransaction());
            }
            return TStatus(result);
        });
        NStatusHelpers::ThrowOnError(Ydb_->QueryClient.RetryQuerySync(begin, statement.MakeExecutionRetrySettings()));
    }
    return *Tx_;
}

std::optional<NQuery::TQueryClient> TConnection::GetClient() {
    if (!Ydb_) {
        return std::nullopt;
    }
    return Ydb_->QueryClient;
}

std::optional<NTable::TTableClient> TConnection::GetTableClient() {
    if (!Ydb_) {
        return std::nullopt;
    }
    return Ydb_->TableClient;
}

std::optional<NScheme::TSchemeClient> TConnection::GetSchemeClient() {
    if (!Ydb_) {
        return std::nullopt;
    }
    return Ydb_->SchemeClient;
}

SQLRETURN TConnection::Execute(TStatement& statement) {
    // The caller holds the statement operation lock and a shared lifecycle gate.
    if (GetAutocommit()) {
        return statement.ExecuteInternal();
    }
    std::unique_lock transaction(TransactionMutex_, std::defer_lock);
    if (!transaction.try_lock()) {
        const auto deadline = statement.QueryDeadline_.GetTimePoint();
        for (;;) {
            statement.CheckCancellation();
            const auto now = TDeadline::Clock::now();
            if (now >= deadline) {
                throw TOdbcException("HYT00", 0, "Query timeout expired");
            }
            if (transaction.try_lock_until(std::min(deadline, now + std::chrono::milliseconds(25)))) break;
        }
    }
    return statement.ExecuteInternal();
}

SQLRETURN TConnection::EndTranFromEnvironment(SQLSMALLINT completionType) {
    auto check = LockShared();
    if (GetAutocommit()) {
        return SQL_SUCCESS;
    }
    check.unlock();
    auto lifecycle = LockExclusive();
    auto operation = LockOperation();
    if (GetAutocommit()) {
        return SQL_SUCCESS;
    }
    ClearErrors();
    try {
        const auto result = EndTx(completionType == SQL_COMMIT);
        SetLastReturnCode(result);
        return result;
    } catch (...) {
        return RecordCurrentException(*this);
    }
}

void TConnection::CloseStatementCursors() {
    // The exclusive lifecycle gate has drained statement/descriptor calls.
    for (auto* child : GetChildren()) {
        if (auto* stmt = dynamic_cast<TStatement*>(child)) {
            stmt->Close(true);
        }
    }
}

void TConnection::InvalidatePreparedStatementMetadata() {
    for (auto* child : GetChildren()) {
        if (auto* stmt = dynamic_cast<TStatement*>(child)) {
            stmt->InvalidatePreparedColumnMeta();
            stmt->InvalidateInferredParamMetadata();
        }
    }
}

SQLRETURN TConnection::SetAutocommit(bool value) {
    if (value) {
        CommitTx();
    }
    return Attributes_.SetAutocommit(value);
}

bool TConnection::GetAutocommit() const {
    return Attributes_.GetAutocommit();
}

SQLRETURN TConnection::SetConnectAttr(SQLINTEGER attr, SQLPOINTER value, SQLINTEGER stringLength) {
    if (attr == SQL_ATTR_AUTOCOMMIT) {
        const intptr_t token = ReadIntegerAttr<intptr_t>(value);
        if (token != SQL_AUTOCOMMIT_ON && token != SQL_AUTOCOMMIT_OFF) {
            return Diag::AddInvalidAttrValue(*this, "SQL_ATTR_AUTOCOMMIT");
        }
        return SetAutocommit(token == SQL_AUTOCOMMIT_ON);
    }
    if (attr == SQL_ATTR_CURRENT_CATALOG) {
        auto attributes = Attributes_;
        std::optional<std::string> rebindDatabase;
        SQLRETURN rc = attributes.ApplyCatalogChange(value, stringLength, Database_, rebindDatabase, *this);
        if (rc != SQL_SUCCESS) {
            return rc;
        }
        if (!IsConnected()) {
            Attributes_ = std::move(attributes);
            CatalogSetByApplication_ = true;
            return SQL_SUCCESS;
        }
        if (rebindDatabase && Tx_) {
            return AddError("HY011", 0, "Cannot change the database during a transaction");
        }
        for (auto* child : GetChildren()) {
            if (const auto* statement = dynamic_cast<TStatement*>(child); statement && statement->HasPendingResults()) {
                return AddError("24000", 0, "Cannot change the catalog while a cursor is open");
            }
        }
        if (rebindDatabase) {
            RebindToDatabase(*rebindDatabase);
        }
        Attributes_ = std::move(attributes);
        CatalogSetByApplication_ = true;
        InvalidatePreparedStatementMetadata();
        return SQL_SUCCESS;
    }
    if (attr == SQL_ATTR_TXN_ISOLATION && Tx_) {
        return AddError("HY011", 0, "Cannot change isolation during a transaction");
    }
    return Attributes_.SetConnectAttr(attr, value, *this);
}

SQLRETURN TConnection::GetConnectAttr(SQLINTEGER attr, SQLPOINTER value, SQLINTEGER bufferLength,
                                      SQLINTEGER* stringLengthPtr) {
    if (attr == SQL_ATTR_CONNECTION_DEAD) {
        if (!value) return Diag::AddNullPointer(*this);
        if (stringLengthPtr) *stringLengthPtr = 0;
        *static_cast<SQLUINTEGER*>(value) = IsConnected() ? SQL_CD_FALSE : SQL_CD_TRUE;
        return SQL_SUCCESS;
    }
    return Attributes_.GetConnectAttr(attr, value, bufferLength, stringLengthPtr, *this);
}

NQuery::TTxSettings TConnection::MakeTxSettings() const {
    return Attributes_.MakeTxSettings();
}

const std::optional<NQuery::TTransaction>& TConnection::GetTx() {
    return Tx_;
}

SQLRETURN TConnection::EndTx(bool commit) {
    if (!Tx_) {
        return SQL_SUCCESS;
    }
    if (commit && TxOutcomeUnknown_) {
        throw TOdbcException("25S01", 0, "Transaction outcome unknown. Roll back or disconnect");
    }
    auto status = commit ? TStatus(Tx_->Commit().ExtractValueSync()) : Tx_->Rollback().ExtractValueSync();
    const bool missing = status.GetStatus() == EStatus::NOT_FOUND || status.GetStatus() == EStatus::BAD_SESSION
        || status.GetStatus() == EStatus::SESSION_EXPIRED;
    // Keep uncertain or still-active transactions available for rollback.
    if (status.IsSuccess() || missing || status.GetStatus() == EStatus::ABORTED) {
        Tx_.reset();
        TxOutcomeUnknown_ = false;
        CloseStatementCursors();
    }
    if (missing) {
        if (commit) {
            throw TOdbcException("25S01", static_cast<SQLINTEGER>(status.GetStatus()),
                                "Transaction no longer exists: " + status.GetIssues().ToString());
        }
        return SQL_SUCCESS;
    }
    const auto code = status.GetStatus();
    if (status.IsTransportError() || code == EStatus::UNDETERMINED) {
        TxOutcomeUnknown_ = true;
        throw TOdbcException(status.IsTransportError() ? "08007" : "25S01",
            static_cast<SQLINTEGER>(code), "Transaction outcome unknown: " + status.GetIssues().ToString());
    }
    NStatusHelpers::ThrowOnError(status);
    return SQL_SUCCESS;
}

const std::string& TConnection::GetDataSourceName() const {
    return DataSourceName_;
}

const std::string& TConnection::GetDatabaseName() const {
    return Attributes_.GetCurrentCatalog();
}

const std::string& TConnection::GetServerName() const {
    return ServerName_;
}

SQLUINTEGER TConnection::GetSupportedTxnIsolationOptions() const {
    return Attributes_.GetSupportedTxnIsolationOptions();
}

const std::string& TConnection::GetDbmsVersion() {
    if (DbmsVersionCache_) {
        return *DbmsVersionCache_;
    }

    auto client = GetClient();
    if (!client) {
        throw TOdbcException("08003", 0, "Connection is not established");
    }

    std::optional<std::string> fetched;
    const NYdb::TStatus status = client->RetryQuerySync(
        [&fetched](NQuery::TSession session) -> NYdb::TStatus {
            auto result = session.ExecuteQuery(
                "SELECT Version();",
                NQuery::TTxControl::NoTx(),
                NYdb::TParamsBuilder().Build()).ExtractValueSync();
            if (!result.IsSuccess()) {
                // Version() is unavailable on YDB 24.1 and 24.2. SQL_DBMS_VER is
                // mandatory metadata, so report an unknown version on those servers.
                const auto issues = result.GetIssues().ToOneLineString();
                if (issues.find("Unknown builtin: Version") != std::string::npos) {
                    fetched = "00.00.0000";
                    return NYdb::TStatus(EStatus::SUCCESS, NYdb::NIssue::TIssues());
                }
                return result;
            }
            if (result.GetResultSets().empty()) {
                return NYdb::TStatus(EStatus::SUCCESS, NYdb::NIssue::TIssues());
            }
            TResultSetParser parser(result.GetResultSetParser(0));
            if (parser.TryNextRow()) {
                fetched = FormatDbmsVersion(parser.ColumnParser(0).GetString());
            }
            return NYdb::TStatus(EStatus::SUCCESS, NYdb::NIssue::TIssues());
        });

    NStatusHelpers::ThrowOnError(status);
    if (!fetched || fetched->empty()) {
        throw TOdbcException("HY000", 0, "Failed to retrieve DBMS version");
    }

    DbmsVersionCache_ = std::move(*fetched);
    return *DbmsVersionCache_;
}

std::unique_ptr<TConnection::TYdbState> TConnection::OpenDatabase(const TDriverConfig& config) {
    auto state = std::make_unique<TYdbState>(config);
    NQuery::TCreateSessionSettings login;
    login.ClientTimeout(TDuration::Seconds(Attributes_.GetLoginTimeout()));
    // Discovery also consumes the login budget. The session RPC deadline alone
    // does not bound the wait for discovery to return an endpoint.
    auto session = state->QueryClient.GetSession(login);
    if (login.ClientTimeout_ && !session.Wait(login.ClientTimeout_)) {
        throw TOdbcException("HYT00", 0, "Login timeout expired");
    }
    const auto status = session.ExtractValueSync();
    if (!status.IsSuccess()) {
        const auto code = status.GetStatus();
        const char* state = code == EStatus::UNAUTHORIZED || code == EStatus::CLIENT_UNAUTHENTICATED
            ? "28000" : code == EStatus::TIMEOUT || code == EStatus::CLIENT_DEADLINE_EXCEEDED
            ? "HYT00" : "08001";
        throw TOdbcException(state, static_cast<SQLINTEGER>(code), status.GetIssues().ToString());
    }
    return state;
}

void TConnection::ApplyResolvedSettings(TResolvedConnectionSettings&& settings) {
    if (IsConnected()) {
        throw TOdbcException("08002", 0, "Connection already open");
    }
    TConnectionAttributes::NormalizeCatalogPath(settings.Database);
    if (CatalogSetByApplication_) {
        settings.Database = Attributes_.ResolveCatalogRoute(settings.Database).EffectiveDatabase;
    }
    settings.DriverConfig.SetDatabase(settings.Database).SetDiscoveryMode(EDiscoveryMode::Async);
    auto state = OpenDatabase(settings.DriverConfig);

    Database_ = std::move(settings.Database);
    ServerName_ = std::move(settings.Endpoint);
    UserName_ = std::move(settings.UserName);
    DataSourceName_ = std::move(settings.DataSourceName);
    AnsiSql_ = settings.AnsiSql;
    DriverConfig_.emplace(std::move(settings.DriverConfig));
    if (!CatalogSetByApplication_) {
        Attributes_.SetCurrentCatalog(Database_);
    }
    Ydb_ = std::move(state);
}

void TConnection::RebindToDatabase(std::string_view newDatabase) {
    if (!DriverConfig_) {
        throw TOdbcException("08003", 0, "Connection configuration is not available");
    }
    std::string db(newDatabase);
    TConnectionAttributes::NormalizeCatalogPath(db);
    auto config = *DriverConfig_;
    config.SetDatabase(db);
    auto state = OpenDatabase(config);
    CloseStatementCursors();
    Database_ = std::move(db);
    DriverConfig_ = std::move(config);
    DbmsVersionCache_.reset();
    Ydb_ = std::move(state);
}


std::string TConnection::WrapQueryForCurrentCatalog(const std::string& sql) const {
    std::optional<std::string> rel = Attributes_.ResolveCatalogRoute(Database_).TablePathPrefix;
    if (!rel) {
        return AddSqlPreamble(sql, "PRAGMA AnsiImplicitCrossJoin;\nPRAGMA OrderedColumns;\n");
    }
    std::string escapedPrefix;
    escapedPrefix.reserve(rel->size() + 8);
    for (const char ch : *rel) {
        if (ch == '\\' || ch == '"') {
            escapedPrefix.push_back('\\');
        }
        escapedPrefix.push_back(ch);
    }
    return AddSqlPreamble(sql, "PRAGMA AnsiImplicitCrossJoin;\nPRAGMA OrderedColumns;\nPRAGMA TablePathPrefix = \"" + escapedPrefix + "\";\n");
}

TConnectionAttributes::TCatalogBinding TConnection::GetCatalogBinding() const {
    return Attributes_.BuildCatalogBinding(Database_);
}

std::string TConnection::PrepareSql(std::string sql) const {
    constexpr std::string_view prefix = "--!ansi_lexer\nPRAGMA UnicodeLiterals;\n";
    if (AnsiSql_ && !sql.empty() && !sql.starts_with(prefix)) {
        sql.insert(0, prefix);
    }
    return sql;
}

SQLRETURN TConnection::NativeSql(const std::string& inSql, SQLCHAR* outSql, SQLINTEGER outMax, SQLINTEGER* outLen) {
    const std::string nativeSql = RewriteOdbcEscapes(PrepareSql(inSql));
    return Diag::WriteOptionalOdbcString(*this, nativeSql, outSql, outMax, outLen);
}

} // namespace NYdb::NOdbc
