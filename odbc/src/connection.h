#pragma once

#include "connection_attr.h"
#include "connection_config.h"
#include "environment.h"

#include <ydb-cpp-sdk/client/driver/driver.h>
#include <ydb-cpp-sdk/client/query/client.h>
#include <ydb-cpp-sdk/client/scheme/scheme.h>
#include <ydb-cpp-sdk/client/table/table.h>

#include "odbc_compat.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace NYdb::NOdbc {

class TStatement;

class TConnection : public THandle {
private:
    std::shared_mutex Lifecycle_; // Shared by calls; exclusive for connection-state changes and child invalidation.
    std::timed_mutex TransactionMutex_; // Tx_; also protected by exclusive Lifecycle_.
    struct TYdbState {
        // Declared first: constructed before clients, destroyed after them.
        TDriver Driver;
        NQuery::TQueryClient QueryClient;
        NScheme::TSchemeClient SchemeClient;
        NTable::TTableClient TableClient;

        explicit TYdbState(const TDriverConfig& config)
            : Driver(config)
            , QueryClient(Driver)
            , SchemeClient(Driver)
            , TableClient(Driver)
        {}

        ~TYdbState() {
            Driver.Stop(true);
        }
    };

    std::unique_ptr<TYdbState> Ydb_;
    std::optional<TDriverConfig> DriverConfig_;
    std::optional<NQuery::TTransaction> Tx_;
    bool TxOutcomeUnknown_ = false;

    std::string Database_;
    std::string ServerName_;
    std::string UserName_;
    std::string DataSourceName_;
    bool AnsiSql_ = false;
    bool CatalogSetByApplication_ = false;
    const bool Odbc2_;

    TConnectionAttributes Attributes_;
    mutable std::optional<std::string> DbmsVersionCache_;

    void DestroyYdbState();
    void ApplyResolvedSettings(TResolvedConnectionSettings&& settings);
    std::unique_ptr<TYdbState> OpenDatabase(const TDriverConfig& config);
    void RebindToDatabase(std::string_view newDatabase);
    void InvalidatePreparedStatementMetadata();
    SQLRETURN EndTx(bool commit);
public:
    explicit TConnection(TEnvironment* parent = nullptr)
        : THandle(parent)
        , Odbc2_(parent && parent->GetOdbcVersion() == SQL_OV_ODBC2)
    {}
    bool UsesOdbc2() const noexcept { return Odbc2_; }
    TConnection& GetConnection() noexcept { return *this; }
    template<class... Args>
    auto LockShared(Args... args) { return std::shared_lock(Lifecycle_, args...); }
    template<class... Args>
    auto LockExclusive(Args... args) { return std::unique_lock(Lifecycle_, args...); }

    SQLRETURN Connect(std::string_view serverName,
                      std::string_view userName,
                      std::string_view auth);

    SQLRETURN DriverConnect(std::string_view connectionString, SQLCHAR* outConnectionString,
                            SQLSMALLINT bufferLength, SQLSMALLINT* stringLength2Ptr, SQLUSMALLINT completion);
    SQLRETURN Disconnect();
    bool IsConnected() const { return static_cast<bool>(Ydb_); }

    void CloseStatementCursors();
    // Test seam for holding transaction ordering without a server-side operation.
    auto LockTransaction() { return std::unique_lock(TransactionMutex_); }
    SQLRETURN Execute(TStatement& statement);
    SQLRETURN EndTranFromEnvironment(SQLSMALLINT completionType);

    std::optional<NQuery::TQueryClient> GetClient();
    NQuery::TTransaction& GetOrCreateTx(TStatement& statement);
    std::optional<NTable::TTableClient> GetTableClient();
    std::optional<NScheme::TSchemeClient> GetSchemeClient();

    SQLRETURN SetAutocommit(bool value);
    bool GetAutocommit() const;
    SQLUINTEGER GetMetadataId() const { return Attributes_.GetMetadataId(); }

    SQLRETURN SetConnectAttr(SQLINTEGER attr, SQLPOINTER value, SQLINTEGER stringLength);
    SQLRETURN GetConnectAttr(SQLINTEGER attr, SQLPOINTER value, SQLINTEGER bufferLength, SQLINTEGER* stringLengthPtr);
    NQuery::TTxSettings MakeTxSettings() const;

    std::string WrapQueryForCurrentCatalog(const std::string& sql) const;
    bool UsesAnsiSql() const { return AnsiSql_; }
    std::string PrepareSql(std::string sql) const;
    TConnectionAttributes::TCatalogBinding GetCatalogBinding() const;
    const std::string& GetDbmsVersion();
    const std::string& GetDatabaseName() const;
    const std::string& GetServerName() const;
    const std::string& GetUserName() const { return UserName_; }
    const std::string& GetDataSourceName() const;
    SQLUINTEGER GetSupportedTxnIsolationOptions() const;

    const std::optional<NQuery::TTransaction>& GetTx();

    SQLRETURN CommitTx() { return EndTx(true); }
    SQLRETURN RollbackTx() { return EndTx(false); }

    SQLRETURN NativeSql(const std::string& inSql, SQLCHAR* outSql, SQLINTEGER outMax, SQLINTEGER* outLen);
};

} // namespace NYdb::NOdbc
