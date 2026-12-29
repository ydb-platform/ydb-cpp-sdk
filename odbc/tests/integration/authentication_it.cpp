#include "test_utils.h"

#include <ydb-cpp-sdk/client/scheme/scheme.h>

#include <tests/common/iam_mocks/iam_grpc_mock_server.h>
#include <tests/common/iam_mocks/iam_http_assertions.h>
#include <tests/common/iam_mocks/iam_http_mock_server.h>
#include <tests/common/iam_mocks/iam_jwt_assertions.h>
#include <tests/common/iam_mocks/iam_test_keys.h>
#include <tests/unit/client/oauth2_token_exchange/helpers/test_token_exchange_server.h>

#include <util/folder/tempdir.h>
#include <util/generic/scope.h>
#include <util/stream/file.h>

#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

using namespace NYdb::NTest;

namespace {

constexpr std::string_view RootToken = "root@builtin";

class TScopedEnvironmentVariable {
public:
    TScopedEnvironmentVariable(std::string_view name, std::string_view value)
        : Name_(name)
    {
        if (const char* oldValue = std::getenv(Name_.c_str())) {
            OldValue_ = oldValue;
        }
        SetTestEnv(Name_.c_str(), std::string(value).c_str());
    }

    ~TScopedEnvironmentVariable() {
        SetTestEnv(Name_.c_str(), OldValue_ ? OldValue_->c_str() : nullptr);
    }

private:
    std::string Name_;
    std::optional<std::string> OldValue_;
};

class OdbcAuthentication : public ::testing::Test {
protected:
    void SetUp() override {
        const char* endpoint = std::getenv("YDB_ENDPOINT");
        const char* database = std::getenv("YDB_DATABASE");
        if (!endpoint || !database) {
            GTEST_SKIP() << "Authentication integration tests require the IAM-enabled YDB fixture";
        }
        Endpoint_ = endpoint;
        Database_ = database;
        AllocEnv(&Env_);
    }

    void TearDown() override {
        Disconnect();
        if (Env_ != SQL_NULL_HENV) {
            SQLFreeHandle(SQL_HANDLE_ENV, Env_);
        }
    }

    void Connect(std::string_view authenticationAttributes, bool expectAuthFailure = false) {
        Disconnect();
        ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, Env_, &Dbc_), SQL_SUCCESS);
        const auto endpoint = Endpoint_.find("://") != std::string::npos ? Endpoint_ : "grpc://" + Endpoint_;
        std::string connectionString = "Driver=" ODBC_DRIVER_PATH ";Endpoint=" + endpoint +
            ";Database=" + Database_ + ";" + std::string(authenticationAttributes);
        SQLCHAR completed[1024]{};
        const SQLRETURN rc = SQLDriverConnect(
            Dbc_, nullptr, reinterpret_cast<SQLCHAR*>(connectionString.data()), SQL_NTS,
            completed, sizeof(completed), nullptr, SQL_DRIVER_NOPROMPT);
        if (SQL_SUCCEEDED(rc)) {
            const std::string_view output(reinterpret_cast<char*>(completed));
            EXPECT_EQ(output.find("Password="), std::string_view::npos);
            EXPECT_EQ(output.find("PWD="), std::string_view::npos);
            EXPECT_EQ(output.find("Token="), std::string_view::npos);
        }
        if (expectAuthFailure && rc == SQL_ERROR) {
            const std::string error = GetOdbcError(Dbc_, SQL_HANDLE_DBC);
            EXPECT_TRUE(SqlStatePrefix(error, "28000")) << error;
            return;
        }
        CHECK_ODBC_OK(rc, Dbc_, SQL_HANDLE_DBC);
        if (expectAuthFailure) {
            ExpectSelectOneAuthFailure();
        }
    }

    void Disconnect() {
        if (Dbc_ != SQL_NULL_HDBC) {
            SQLDisconnect(Dbc_);
            SQLFreeHandle(SQL_HANDLE_DBC, Dbc_);
            Dbc_ = SQL_NULL_HDBC;
        }
    }

    void Execute(std::string_view query) {
        SQLHSTMT statement = SQL_NULL_HSTMT;
        ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, Dbc_, &statement), SQL_SUCCESS);
        std::string queryString(query);
        const SQLRETURN rc = SQLExecDirect(
            statement, reinterpret_cast<SQLCHAR*>(queryString.data()), SQL_NTS);
        CHECK_ODBC_OK(rc, statement, SQL_HANDLE_STMT);
        SQLFreeHandle(SQL_HANDLE_STMT, statement);
    }

    void SelectOne() {
        Execute("SELECT 1");
    }

    void ExpectSelectOneAuthFailure() {
        SQLHSTMT statement = SQL_NULL_HSTMT;
        ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, Dbc_, &statement), SQL_SUCCESS);
        SQLCHAR query[] = "SELECT 1";
        const SQLRETURN rc = SQLExecDirect(statement, query, SQL_NTS);
        EXPECT_EQ(rc, SQL_ERROR);
        if (rc == SQL_ERROR) {
            const std::string error = GetOdbcError(statement, SQL_HANDLE_STMT);
            EXPECT_TRUE(SqlStatePrefix(error, "28000")) << error;
        }
        EXPECT_EQ(SQLFreeHandle(SQL_HANDLE_STMT, statement), SQL_SUCCESS);
    }

    SQLHENV Env_ = SQL_NULL_HENV;
    SQLHDBC Dbc_ = SQL_NULL_HDBC;
    std::string Endpoint_;
    std::string Database_;
};

} // namespace

#if defined(__linux__) && !defined(ODBC_TEST_IODBC)
TEST_F(OdbcAuthentication, FileDsnOmitsAccessToken) {
    TTempDir directory;
    const TString path = directory.Path() / "connection.dsn";
    ASSERT_NO_FATAL_FAILURE(Connect("AccessToken=root@builtin;SAVEFILE=" + std::string(path) + ";"));
    const auto saved = TFileInput(path).ReadAll();
    EXPECT_NE(saved.find("Database=/local"), TString::npos);
    EXPECT_EQ(saved.find("root@builtin"), TString::npos);
}
#endif

TEST_F(OdbcAuthentication, TokenAndAccessTokenAlias) {
    ASSERT_NO_FATAL_FAILURE(Connect("AuthMode=Token;Token=root@builtin;"));
    ASSERT_NO_FATAL_FAILURE(SelectOne());

    ASSERT_NO_FATAL_FAILURE(Connect("AccessToken=root@builtin;"));
    ASSERT_NO_FATAL_FAILURE(SelectOne());
}

TEST_F(OdbcAuthentication, Anonymous) {
    ASSERT_NO_FATAL_FAILURE(Connect("AuthMode=Anonymous;", true));
}

TEST_F(OdbcAuthentication, StaticUserAndPasswordAliases) {
    const char* user = std::getenv("YDB_ODBC_STATIC_USER");
    const char* password = std::getenv("YDB_ODBC_STATIC_PASSWORD");
    if (!user || !password) {
        GTEST_SKIP() << "Static authentication requires credentials provisioned by the IAM fixture";
    }

    ASSERT_NO_FATAL_FAILURE(Connect(
        "AuthMode=Static;UID=" + std::string(user) + ";PWD=" + std::string(password) + ";"));
    ASSERT_NO_FATAL_FAILURE(SelectOne());
    char name[256]{};
    ASSERT_EQ(SQLGetInfo(Dbc_, SQL_USER_NAME, name, sizeof(name), nullptr), SQL_SUCCESS);
    EXPECT_STREQ(name, user);
}

TEST_F(OdbcAuthentication, TemporalBindingsWithWriteOnlyPermissions) {
    ASSERT_NO_FATAL_FAILURE(Connect("AuthMode=Token;Token=root@builtin;"));
    ASSERT_NO_FATAL_FAILURE(Execute("DROP TABLE IF EXISTS odbc_temporal_write_only"));
    ASSERT_NO_FATAL_FAILURE(Execute(
        "CREATE TABLE odbc_temporal_write_only (id Int32 NOT NULL, d Date, ts Timestamp, wd Date32, wts Timestamp64, PRIMARY KEY (id))"));
    Y_DEFER {
        ASSERT_NO_FATAL_FAILURE(Connect("AuthMode=Token;Token=root@builtin;"));
        ASSERT_NO_FATAL_FAILURE(Execute("DROP TABLE odbc_temporal_write_only"));
        ASSERT_NO_FATAL_FAILURE(Execute(
            "REVOKE CONNECT ON `" + Database_ + "` FROM `odbc_temporal_writer@builtin`"));
    };
    ASSERT_NO_FATAL_FAILURE(Execute(
        "GRANT CONNECT ON `" + Database_ + "` TO `odbc_temporal_writer@builtin`"));
    ASSERT_NO_FATAL_FAILURE(Execute(
        "GRANT DESCRIBE SCHEMA, UPDATE ROW ON `" + Database_ +
        "/odbc_temporal_write_only` TO `odbc_temporal_writer@builtin`"));
    ASSERT_NO_FATAL_FAILURE(Connect("AuthMode=Token;Token=odbc_temporal_writer@builtin;"));
    ASSERT_NO_FATAL_FAILURE(Execute(
        "INSERT INTO odbc_temporal_write_only (id, d, ts) VALUES "
        "(1, Date(\"2024-06-15\"), Timestamp(\"2024-06-15T14:30:20.123456Z\"))"));

    SQLHSTMT statement = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, Dbc_, &statement), SQL_SUCCESS);
    Y_DEFER {
        EXPECT_EQ(SQLFreeHandle(SQL_HANDLE_STMT, statement), SQL_SUCCESS);
    };
    SQLCHAR select[] = "SELECT d, ts FROM odbc_temporal_write_only";
    ASSERT_EQ(SQLExecDirect(statement, select, SQL_NTS), SQL_ERROR);
    const std::string error = GetOdbcError(statement, SQL_HANDLE_STMT);
    EXPECT_TRUE(SqlStatePrefix(error, "28000") || error.find("AccessDenied") != std::string::npos) << error;

    SQLCHAR describe[] = "UPSERT INTO `odbc_temporal_write_only` (`wts`, id, `wd`) VALUES (?, 4, ?)";
    CHECK_ODBC_OK(SQLPrepare(statement, describe, SQL_NTS), statement, SQL_HANDLE_STMT);
    SQLSMALLINT type = SQL_UNKNOWN_TYPE, scale = -1;
    CHECK_ODBC_OK(SQLDescribeParam(statement, 1, &type, nullptr, &scale, nullptr), statement, SQL_HANDLE_STMT);
    EXPECT_EQ(type, SQL_TYPE_TIMESTAMP);
    EXPECT_EQ(scale, 6);
    CHECK_ODBC_OK(SQLDescribeParam(statement, 2, &type, nullptr, nullptr, nullptr), statement, SQL_HANDLE_STMT);
    EXPECT_EQ(type, SQL_TYPE_DATE);

    SQLCHAR insert[] = "INSERT INTO odbc_temporal_write_only (id, d, ts) VALUES (2, ?, ?)";
    CHECK_ODBC_OK(SQLPrepare(statement, insert, SQL_NTS), statement, SQL_HANDLE_STMT);
    SQL_DATE_STRUCT date{2024, 6, 15};
    SQL_TIMESTAMP_STRUCT timestamp{2024, 6, 15, 14, 30, 20, 123456000};
    SQLLEN dateLength = sizeof(date), timestampLength = sizeof(timestamp);
    CHECK_ODBC_OK(SQLBindParameter(statement, 1, SQL_PARAM_INPUT, SQL_C_TYPE_DATE, SQL_TYPE_DATE,
        10, 0, &date, sizeof(date), &dateLength), statement, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(statement, 2, SQL_PARAM_INPUT, SQL_C_TYPE_TIMESTAMP, SQL_TYPE_TIMESTAMP,
        26, 6, &timestamp, sizeof(timestamp), &timestampLength), statement, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(statement), statement, SQL_HANDLE_STMT);
    SQLCHAR wide[] = "INSERT INTO odbc_temporal_write_only (id, wd, wts) VALUES (3, ?, ?)";
    ASSERT_EQ(SQLPrepare(statement, wide, SQL_NTS), SQL_SUCCESS);
    date.year = timestamp.year = 1960;
    CHECK_ODBC_OK(SQLExecute(statement), statement, SQL_HANDLE_STMT);
}

TEST_F(OdbcAuthentication, CatalogListingSkipsInaccessibleSubdirectories) {
    NYdb::TDriver driver(NYdb::TDriverConfig().SetEndpoint(Endpoint_).SetDatabase(Database_).SetAuthToken("root@builtin"));
    NYdb::NScheme::TSchemeClient scheme(driver);
    const auto hidden = Database_ + "/odbchidden";
    ASSERT_TRUE(scheme.MakeDirectory(hidden).GetValueSync().IsSuccess());
    Y_DEFER { EXPECT_TRUE(scheme.RemoveDirectory(hidden).GetValueSync().IsSuccess()); };
    ASSERT_TRUE(scheme.ModifyPermissions(hidden, NYdb::NScheme::TModifyPermissionsSettings()
        .AddInterruptInheritance(true)).GetValueSync().IsSuccess());
    ASSERT_NO_FATAL_FAILURE(Connect("Token=root@builtin;"));
    ASSERT_NO_FATAL_FAILURE(Execute("CREATE TABLE odbcvisible (id Int32, PRIMARY KEY (id))"));
    Y_DEFER {
        ASSERT_NO_FATAL_FAILURE(Connect("Token=root@builtin;"));
        ASSERT_NO_FATAL_FAILURE(Execute("DROP VIEW IF EXISTS odbcview"));
        ASSERT_NO_FATAL_FAILURE(Execute("DROP TABLE IF EXISTS `odbchidden/data`"));
        ASSERT_NO_FATAL_FAILURE(Execute("DROP TABLE IF EXISTS odbcviopaque"));
        ASSERT_NO_FATAL_FAILURE(Execute("DROP TABLE odbcvisible"));
        ASSERT_NO_FATAL_FAILURE(Execute("REVOKE CONNECT, DESCRIBE SCHEMA ON `" + Database_ + "` FROM `odbclist@builtin`"));
    };
    ASSERT_NO_FATAL_FAILURE(Execute("CREATE TABLE odbcviopaque (id Int32, PRIMARY KEY (id))"));
    ASSERT_TRUE(scheme.ModifyPermissions(Database_ + "/odbcviopaque", NYdb::NScheme::TModifyPermissionsSettings()
        .AddInterruptInheritance(true)).GetValueSync().IsSuccess());
    ASSERT_NO_FATAL_FAILURE(Execute("CREATE TABLE `odbchidden/data` (id Int32, PRIMARY KEY (id))"));
    ASSERT_NO_FATAL_FAILURE(Execute("CREATE VIEW odbcview WITH (security_invoker = TRUE) AS SELECT * FROM `odbchidden/data`"));
    ASSERT_NO_FATAL_FAILURE(Execute("GRANT CONNECT, DESCRIBE SCHEMA ON `" + Database_ + "` TO `odbclist@builtin`"));
    ASSERT_NO_FATAL_FAILURE(Connect("Token=odbclist@builtin;"));
    SQLHSTMT stmt = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, Dbc_, &stmt), SQL_SUCCESS);
    Y_DEFER { SQLFreeHandle(SQL_HANDLE_STMT, stmt); };
    SQLCHAR pattern[] = "odbc%";
    ASSERT_EQ(SQLTables(stmt, nullptr, 0, nullptr, 0, pattern, SQL_NTS, nullptr, 0), SQL_SUCCESS)
        << GetOdbcError(stmt, SQL_HANDLE_STMT);
    bool found = false;
    while (SQLFetch(stmt) == SQL_SUCCESS) {
        char name[128]{};
        ASSERT_EQ(SQLGetData(stmt, 3, SQL_C_CHAR, name, sizeof(name), nullptr), SQL_SUCCESS);
        found |= std::string_view(name) == "odbcvisible";
    }
    EXPECT_TRUE(found);
    ASSERT_EQ(SQLFreeStmt(stmt, SQL_CLOSE), SQL_SUCCESS);
    SQLCHAR opaque[] = "odbcviopaque";
    EXPECT_EQ(SQLColumns(stmt, nullptr, 0, nullptr, 0, opaque, SQL_NTS, nullptr, 0), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "28000"));
    SQLCHAR columns[] = "odbcvi%";
    ASSERT_EQ(SQLColumns(stmt, nullptr, 0, nullptr, 0, columns, SQL_NTS, nullptr, 0), SQL_SUCCESS)
        << GetOdbcError(stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    char table[32]{};
    ASSERT_EQ(SQLGetData(stmt, 3, SQL_C_CHAR, table, sizeof(table), nullptr), SQL_SUCCESS);
    EXPECT_STREQ(table, "odbcvisible");
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    ASSERT_EQ(SQLFreeStmt(stmt, SQL_CLOSE), SQL_SUCCESS);
    SQLCHAR view[] = "odbcview";
    EXPECT_EQ(SQLColumns(stmt, nullptr, 0, nullptr, 0, view, SQL_NTS, nullptr, 0), SQL_ERROR);
    const auto error = GetOdbcError(stmt, SQL_HANDLE_STMT);
    EXPECT_TRUE(SqlStatePrefix(error, "42S02") || SqlStatePrefix(error, "28000")) << error;
    SQLCHAR exact[] = "odbchidden/probe";
    EXPECT_EQ(SQLTables(stmt, nullptr, 0, nullptr, 0, exact, SQL_NTS, nullptr, 0), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "28000"));
}

TEST_F(OdbcAuthentication, MetadataService) {
    TMetadataServer server;
    server.SetResponse(HTTP_OK, MakeTokenResponse(std::string(RootToken), 3600));

    ASSERT_NO_FATAL_FAILURE(Connect("AuthMode=Metadata;MetadataHost=127.0.0.1;MetadataPort=" +
        std::to_string(server.Port) + ";"));
    ASSERT_NO_FATAL_FAILURE(SelectOne());

    EXPECT_GE(server.GetRequestCount(), 1);
    AssertMetadataRequestShape(server);
}

TEST_F(OdbcAuthentication, ServiceAccountFileAndAlias) {
    TIamTokenServiceStub stub;
    stub.SetResponseToken(std::string(RootToken));
    TIamGrpcServer server(&stub);
    ASSERT_TRUE(server.Start());

    TTempDir tempDirectory;
    const TString keyPath = tempDirectory.Path() / "service-account.json";
    TFileOutput(keyPath).Write(MakeJwtKeyFileContent());

    ASSERT_NO_FATAL_FAILURE(Connect("AuthMode=ServiceAccount;SaFile=" + std::string(keyPath) +
        ";IamEndpoint=grpc://" + server.Endpoint() + ";"));
    ASSERT_NO_FATAL_FAILURE(SelectOne());

    EXPECT_GE(stub.GetRequestCount(), 1);
    ASSERT_TRUE(stub.HasLastRequest());
    AssertIamJwt(stub.GetLastRequest().jwt());
}

TEST_F(OdbcAuthentication, OAuth2TokenExchangeFile) {
    TTestTokenExchangeServer server;
    server.Check.ExpectedInputParams.emplace("grant_type", "urn:ietf:params:oauth:grant-type:token-exchange");
    server.Check.ExpectedInputParams.emplace("requested_token_type", "urn:ietf:params:oauth:token-type:access_token");
    server.Check.ExpectedInputParams.emplace("subject_token", "odbc-subject-token");
    server.Check.ExpectedInputParams.emplace("subject_token_type", "urn:ietf:params:oauth:token-type:access_token");
    server.Check.Response =
        R"({"access_token":"root@builtin","token_type":"bearer","expires_in":3600})";

    TTempDir tempDirectory;
    const TString configPath = tempDirectory.Path() / "oauth2.json";
    TFileOutput(configPath).Write(
        R"({"subject-credentials":{"type":"Fixed","token":"odbc-subject-token","token-type":"urn:ietf:params:oauth:token-type:access_token"}})");

    // The local IAM fixture accepts builtin tokens, not OAuth "Bearer" credentials.
    ASSERT_NO_FATAL_FAILURE(Connect("AuthMode=OAuth2;OAuth2KeyFile=" + std::string(configPath) +
        ";IamEndpoint=" + server.GetEndpoint() + ";", true));
    server.CheckExpectations();
}

TEST_F(OdbcAuthentication, EnvironmentAccessToken) {
    TScopedEnvironmentVariable serviceAccount("YDB_SERVICE_ACCOUNT_KEY_FILE_CREDENTIALS", "");
    TScopedEnvironmentVariable anonymous("YDB_ANONYMOUS_CREDENTIALS", "0");
    TScopedEnvironmentVariable metadata("YDB_METADATA_CREDENTIALS", "0");
    TScopedEnvironmentVariable oauth2("YDB_OAUTH2_KEY_FILE", "");
    TScopedEnvironmentVariable token("YDB_ACCESS_TOKEN_CREDENTIALS", RootToken);
    ASSERT_NO_FATAL_FAILURE(Connect("AuthMode=Environment;"));
    ASSERT_NO_FATAL_FAILURE(SelectOne());
}
