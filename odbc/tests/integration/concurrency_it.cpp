#include <ydb-cpp-sdk/client/proto/accessor.h>

#include "connection.h"
#include "environment.h"
#include "descriptor.h"
#include "statement.h"

#include <gtest/gtest.h>

#ifdef __linux__
#include <odbcinst.h>
#include <util/folder/tempdir.h>
#include <util/system/env.h>
#include <fstream>
#endif

#include <util/generic/scope.h>
#include <util/network/init.h>
#include <util/network/sock.h>

#include <barrier>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <thread>
#include <tuple>

using namespace std::chrono_literals;
using namespace NYdb::NOdbc;

namespace {

class TConnectionHandles {
public:
    SQLHENV Env = SQL_NULL_HENV;
    SQLHDBC Dbc = SQL_NULL_HDBC;

    explicit TConnectionHandles(SQLINTEGER odbcVersion = SQL_OV_ODBC3,
                                const char* options = "Server=localhost:2136;Database=/local;") {
        EXPECT_EQ(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &Env), SQL_SUCCESS);
        EXPECT_EQ(SQLSetEnvAttr(Env, SQL_ATTR_ODBC_VERSION,
                               reinterpret_cast<SQLPOINTER>(static_cast<uintptr_t>(odbcVersion)), 0), SQL_SUCCESS);
        EXPECT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, Env, &Dbc), SQL_SUCCESS);
        EXPECT_EQ(SQLDriverConnect(Dbc, nullptr,
            reinterpret_cast<SQLCHAR*>(const_cast<char*>(options)),
            SQL_NTS, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT), SQL_SUCCESS);
    }

    ~TConnectionHandles() {
        SQLDisconnect(Dbc);
        SQLFreeHandle(SQL_HANDLE_DBC, Dbc);
        SQLFreeHandle(SQL_HANDLE_ENV, Env);
    }
};

class TStatementHandle {
public:
    SQLHSTMT Handle = SQL_NULL_HSTMT;

    explicit TStatementHandle(SQLHDBC dbc) {
        EXPECT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &Handle), SQL_SUCCESS);
        EXPECT_EQ(SQLSetStmtAttr(Handle, SQL_ATTR_QUERY_TIMEOUT,
                               reinterpret_cast<SQLPOINTER>(10), 0), SQL_SUCCESS);
    }

    explicit TStatementHandle(std::unique_ptr<TStatement> statement) {
        auto& connection = statement->GetConnection();
        {
            auto lifecycle = connection.LockShared();
            auto operation = connection.LockOperation();
            connection.AddChild(statement.get());
            Handle = static_cast<THandle*>(statement.release());
        }
        EXPECT_EQ(SQLSetStmtAttr(Handle, SQL_ATTR_QUERY_TIMEOUT,
                               reinterpret_cast<SQLPOINTER>(10), 0), SQL_SUCCESS);
    }

    ~TStatementHandle() {
        if (Handle) {
            SQLFreeHandle(SQL_HANDLE_STMT, Handle);
        }
    }
};

SQLRETURN Execute(SQLHSTMT stmt, const char* query = "SELECT 42 AS value") {
    return SQLExecDirect(stmt, reinterpret_cast<SQLCHAR*>(const_cast<char*>(query)), SQL_NTS);
}

std::string SqlState(SQLHANDLE handle, SQLSMALLINT type = SQL_HANDLE_STMT) {
    SQLCHAR state[6] = {};
    SQLGetDiagRec(type, handle, 1, state, nullptr, nullptr, 0, nullptr);
    return reinterpret_cast<char*>(state);
}

void CancelActiveExecution(SQLHSTMT stmt) {
    EXPECT_EQ(SQLCancel(stmt), SQL_SUCCESS);
    EXPECT_TRUE(CheckedHandle<TStatement>(stmt)->IsCancelRequested());
}

template<class Predicate>
bool WaitUntil(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    do {
        if (predicate()) {
            return true;
        }
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

template<class Call>
void CancelWhileWaitingForDescriptor(SQLHSTMT handle, SQLINTEGER attribute, Call call) {
    SQLHDESC descriptor = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(handle, attribute, &descriptor, sizeof(descriptor), nullptr), SQL_SUCCESS);
    auto* statement = CheckedHandle<TStatement>(handle);
    // Destroy the descriptor lock before the execution future on every exit path.
    std::future<SQLRETURN> execution;
    auto operation = CheckedHandle<TDescriptor>(descriptor)->LockOperation();
    execution = std::async(std::launch::async, call);
    while (!statement->IsExecuting()) {
        std::this_thread::yield();
    }
    CancelActiveExecution(handle);
    operation.unlock();
    EXPECT_EQ(execution.get(), SQL_ERROR);
    EXPECT_EQ(SqlState(handle), "HY008");
    EXPECT_EQ(SQLFetch(handle), SQL_NO_DATA);
}

class TPausedStatement : public TStatement {
public:
    using TStatement::TStatement;

    void PauseNextExecution() {
        State_ = EState::Armed;
    }

    void WaitUntilPaused() {
        State_.wait(EState::Armed);
    }

    void Release() {
        State_ = EState::Idle;
        State_.notify_one();
    }

protected:
    NYdb::NQuery::TExecuteQueryResult ExecuteQuery(
        NYdb::NQuery::TSession& session, const NYdb::TParams& params, SQLULEN paramSet,
        NYdb::TDeadline deadline) override
    {
        auto result = TStatement::ExecuteQuery(session, params, paramSet, deadline);
        auto expected = EState::Armed;
        if (State_.compare_exchange_strong(expected, EState::Paused)) {
            EXPECT_TRUE(result.IsSuccess()) << result.GetIssues().ToString();
            // Keep the ODBC call active before processing the real query result.
            State_.notify_one();
            State_.wait(EState::Paused);
        }
        return result;
    }

private:
    enum class EState { Idle, Armed, Paused };
    std::atomic<EState> State_ = EState::Idle;
};

void RunConcurrentQueries(SQLHDBC first, SQLHDBC second) {
    // Active statements include pending results; explicit transactions only
    // serialize execution and do not limit how many statements retain results.
    SQLUSMALLINT activeStatements = 1;
    EXPECT_EQ(SQLGetInfo(first, SQL_MAX_CONCURRENT_ACTIVITIES, &activeStatements, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(activeStatements, 0);
    TStatementHandle a(first), b(second);
    std::barrier start(2);
    const auto work = [&](SQLHSTMT stmt) {
        start.arrive_and_wait();
        for (int i = 0; i < 30; ++i) {
            EXPECT_EQ(Execute(stmt), SQL_SUCCESS) << SqlState(stmt);
            EXPECT_EQ(SQLFetch(stmt), SQL_SUCCESS);
            SQLINTEGER value = 0;
            EXPECT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &value, sizeof(value), nullptr), SQL_SUCCESS);
            EXPECT_EQ(value, 42);
        }
    };
    std::jthread worker(work, a.Handle);
    work(b.Handle);
}

TEST(Concurrency, IndependentConnections) {
    TConnectionHandles a, b;
    RunConcurrentQueries(a.Dbc, b.Dbc);
}

TEST(Concurrency, AutocommitStatementsDoNotUseTransactionLock) {
    TConnectionHandles connection;
    auto owner = CheckedHandle<TConnection>(connection.Dbc);
    auto transaction = owner->LockTransaction();
    auto queries = std::async(std::launch::async, [&] {
        RunConcurrentQueries(connection.Dbc, connection.Dbc);
    });
    EXPECT_EQ(queries.wait_for(2s), std::future_status::ready);
    transaction.unlock();
    queries.get();
}

TEST(Concurrency, ParameterArraysReleaseCompletedSessions) {
    TConnectionHandles connection;
    auto owner = CheckedHandle<TConnection>(connection.Dbc);
    const auto count = owner->GetClient()->GetActiveSessionsLimit();
    TStatementHandle setup(connection.Dbc);
    ASSERT_EQ(Execute(setup.Handle, "DROP TABLE IF EXISTS odbc_concurrency_params"), SQL_SUCCESS);
    ASSERT_EQ(Execute(setup.Handle,
        "CREATE TABLE odbc_concurrency_params (id Int32, PRIMARY KEY(id))"), SQL_SUCCESS);
    std::vector<std::unique_ptr<TStatementHandle>> statements;
    std::vector<std::array<SQLINTEGER, 2>> parameters(count, {1, 2});
    for (int i = 0; i < count; ++i) {
        auto stmt = std::make_unique<TStatementHandle>(connection.Dbc);
        parameters[i] = {2 * i, 2 * i + 1};
        ASSERT_EQ(SQLPrepare(stmt->Handle, reinterpret_cast<SQLCHAR*>(const_cast<char*>(
            "UPSERT INTO odbc_concurrency_params (id) VALUES (?)")),
                             SQL_NTS), SQL_SUCCESS);
        ASSERT_EQ(SQLSetStmtAttr(stmt->Handle, SQL_ATTR_PARAMSET_SIZE,
                                reinterpret_cast<SQLPOINTER>(2), 0), SQL_SUCCESS);
        ASSERT_EQ(SQLBindParameter(stmt->Handle, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                                  0, 0, parameters[i].data(), sizeof(SQLINTEGER), nullptr), SQL_SUCCESS);
        statements.push_back(std::move(stmt));
    }
    std::barrier start(count);
    {
        std::vector<std::jthread> workers;
        for (const auto& stmt : statements) {
            workers.emplace_back([&, handle = stmt->Handle] {
                start.arrive_and_wait();
                EXPECT_EQ(SQLExecute(handle), SQL_SUCCESS) << SqlState(handle);
            });
        }
    }
    EXPECT_TRUE(WaitUntil([&] { return owner->GetClient()->GetActiveSessionCount() == 0; }));
    EXPECT_EQ(Execute(setup.Handle, "DROP TABLE odbc_concurrency_params"), SQL_SUCCESS);
}

TEST(Concurrency, ExplicitTransactionStatements) {
    TConnectionHandles connection;
    TStatementHandle writer(connection.Dbc), reader(connection.Dbc);
    ASSERT_EQ(Execute(writer.Handle, "DROP TABLE IF EXISTS odbc_concurrency_tx"), SQL_SUCCESS);
    ASSERT_EQ(Execute(writer.Handle,
        "CREATE TABLE odbc_concurrency_tx (id Int32, PRIMARY KEY(id))"), SQL_SUCCESS);
    ASSERT_EQ(SQLSetConnectAttr(connection.Dbc, SQL_ATTR_AUTOCOMMIT,
                               reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_OFF), 0), SQL_SUCCESS);
    RunConcurrentQueries(connection.Dbc, connection.Dbc);
    EXPECT_EQ(SQLEndTran(SQL_HANDLE_DBC, connection.Dbc, SQL_COMMIT), SQL_SUCCESS);
    RunConcurrentQueries(connection.Dbc, connection.Dbc);
    ASSERT_EQ(Execute(writer.Handle, "UPSERT INTO odbc_concurrency_tx (id) VALUES (42)"), SQL_SUCCESS);
    auto read = std::async(std::launch::async, [&] {
        return Execute(reader.Handle, "SELECT id FROM odbc_concurrency_tx WHERE id = 42");
    });
    ASSERT_EQ(read.get(), SQL_SUCCESS);
    EXPECT_EQ(SQLFetch(reader.Handle), SQL_SUCCESS);
    EXPECT_EQ(SQLEndTran(SQL_HANDLE_ENV, connection.Env, SQL_ROLLBACK), SQL_SUCCESS);
    ASSERT_EQ(Execute(reader.Handle, "SELECT id FROM odbc_concurrency_tx WHERE id = 42"), SQL_SUCCESS);
    EXPECT_EQ(SQLFetch(reader.Handle), SQL_NO_DATA);
    EXPECT_EQ(SQLEndTran(SQL_HANDLE_DBC, connection.Dbc, SQL_COMMIT), SQL_SUCCESS);
    ASSERT_EQ(SQLSetConnectAttr(connection.Dbc, SQL_ATTR_AUTOCOMMIT,
                               reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_ON), 0), SQL_SUCCESS);
    auto owner = CheckedHandle<TConnection>(connection.Dbc);
    EXPECT_TRUE(WaitUntil([&] { return owner->GetClient()->GetActiveSessionCount() == 0; }));
    EXPECT_EQ(Execute(writer.Handle, "DROP TABLE odbc_concurrency_tx"), SQL_SUCCESS);
}

TEST(Concurrency, AutocommitProgressAndActiveCancel) {
    TConnectionHandles connection;
    auto owned = std::make_unique<TPausedStatement>(CheckedHandle<TConnection>(connection.Dbc));
    auto* paused = owned.get();
    TStatementHandle slow(std::move(owned)), fast(connection.Dbc);
    ASSERT_EQ(SQLPrepare(slow.Handle,
        reinterpret_cast<SQLCHAR*>(const_cast<char*>("SELECT 42 AS value")), SQL_NTS), SQL_SUCCESS);
    SQLSMALLINT count = 0;
    ASSERT_EQ(SQLNumResultCols(slow.Handle, &count), SQL_SUCCESS);
    ASSERT_EQ(count, 1);
    SQLHDESC descriptor = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(slow.Handle, SQL_ATTR_IMP_ROW_DESC,
                            &descriptor, sizeof(descriptor), nullptr), SQL_SUCCESS);
    paused->PauseNextExecution();
    auto execution = std::async(std::launch::async, [&] { return SQLExecute(slow.Handle); });
    Y_DEFER { paused->Release(); };
    paused->WaitUntilPaused();
    EXPECT_EQ(SQLSetDescField(descriptor, 0, SQL_DESC_COUNT, nullptr, 0), SQL_ERROR);
    EXPECT_EQ(SqlState(descriptor, SQL_HANDLE_DESC), "HY016");
    EXPECT_EQ(SQLSetDescField(descriptor, 0, SQL_DESC_ARRAY_STATUS_PTR, nullptr, 0), SQL_SUCCESS);
    EXPECT_EQ(Execute(fast.Handle), SQL_SUCCESS);
    EXPECT_EQ(SQLEndTran(SQL_HANDLE_DBC, connection.Dbc, SQL_COMMIT), SQL_SUCCESS);
    CancelActiveExecution(slow.Handle);
    paused->Release();
    EXPECT_EQ(execution.get(), SQL_SUCCESS) << SqlState(slow.Handle);
    ASSERT_EQ(SQLFetch(slow.Handle), SQL_SUCCESS);
    SQLINTEGER value = 0;
    EXPECT_EQ(SQLGetData(slow.Handle, 1, SQL_C_DEFAULT, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value, 42);
    EXPECT_EQ(SQLGetDescField(descriptor, 0, SQL_DESC_COUNT, &count, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(count, 1);
    EXPECT_EQ(SQLFetch(fast.Handle), SQL_SUCCESS);
    for (int i = 0; i < 20; ++i) {
        EXPECT_EQ(SQLCancel(slow.Handle), SQL_SUCCESS);
        EXPECT_EQ(Execute(fast.Handle), SQL_SUCCESS);
        EXPECT_EQ(Execute(slow.Handle), SQL_SUCCESS);
    }
}

TEST(DirectApi, RefusedConnectionDoesNotOpenHandle) {
    InitNetworkSubSystem();
    TSockAddrInet address("127.0.0.1", 0);
    TInetStreamSocket listener;
    ASSERT_EQ(listener.Bind(&address), 0);
    ASSERT_NE(address.GetPort(), 0);

    SQLHENV env = SQL_NULL_HENV;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env), SQL_SUCCESS);
    Y_DEFER { SQLFreeHandle(SQL_HANDLE_ENV, env); };
    ASSERT_EQ(SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, reinterpret_cast<SQLPOINTER>(SQL_OV_ODBC3), 0), SQL_SUCCESS);
    SQLHDBC dbc = SQL_NULL_HDBC;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc), SQL_SUCCESS);
    Y_DEFER { SQLFreeHandle(SQL_HANDLE_DBC, dbc); };
    ASSERT_EQ(SQLSetConnectAttr(dbc, SQL_ATTR_LOGIN_TIMEOUT, reinterpret_cast<SQLPOINTER>(1), 0), SQL_SUCCESS);
    std::string connection = "Server=127.0.0.1:" + std::to_string(address.GetPort()) + ";Database=/local;";
    EXPECT_EQ(SQLDriverConnect(dbc, nullptr, reinterpret_cast<SQLCHAR*>(connection.data()),
                               SQL_NTS, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT), SQL_ERROR);
    EXPECT_FALSE(CheckedHandle<TConnection>(dbc)->IsConnected());
}

#ifdef __linux__
TEST(DirectApi, DsnLookupIgnoresStaleInstallerMode) {
    TTempDir dir;
    std::ofstream((dir.Name() + "/odbc.ini").c_str()) << "[system_only]\nDatabase=/system\n";
    const auto system = GetEnv("ODBCSYSINI");
    const auto user = GetEnv("ODBCINI");
    const auto search = GetEnv("ODBCSEARCH");
    SQLUSMALLINT original;
    ASSERT_TRUE(SQLGetConfigMode(&original));
    Y_DEFER {
        SQLSetConfigMode(original);
        SetEnv("ODBCSYSINI", system);
        SetEnv("ODBCINI", user);
        if (!search.empty()) SetEnv("ODBCSEARCH", search);
    };
    UnsetEnv("ODBCSEARCH");
    SetEnv("ODBCSYSINI", dir.Name());
    SetEnv("ODBCINI", dir.Name() + "/user.ini");
    ASSERT_TRUE(SQLSetConfigMode(ODBC_USER_DSN));
    EXPECT_EQ(ReadDsnParameters("system_only").at("Database"), "/system");
    SQLUSMALLINT mode;
    ASSERT_TRUE(SQLGetConfigMode(&mode));
    EXPECT_EQ(mode, ODBC_USER_DSN);
}
#endif

TEST(DirectApi, DriverConnectKeepsTheFirstDuplicateAttribute) {
    SQLHENV env = SQL_NULL_HENV;
    SQLHDBC dbc = SQL_NULL_HDBC;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env), SQL_SUCCESS);
    Y_DEFER { SQLFreeHandle(SQL_HANDLE_ENV, env); };
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc), SQL_SUCCESS);
    Y_DEFER { SQLDisconnect(dbc); SQLFreeHandle(SQL_HANDLE_DBC, dbc); };
    SQLCHAR input[] = "Endpoint=grpc://localhost:2136;Server=localhost:1;Database=/local;"
                      "AccessToken=root@builtin;tOkEn={ignored;value};Description={a;b}}c}";
    SQLCHAR output[256]{};
    ASSERT_EQ(SQLDriverConnect(dbc, nullptr, input, SQL_NTS, output, sizeof(output), nullptr, SQL_DRIVER_NOPROMPT),
              SQL_SUCCESS) << SqlState(dbc, SQL_HANDLE_DBC);
    EXPECT_STREQ(reinterpret_cast<char*>(output), "Database=/local;Description={a;b}}c};Endpoint=grpc://localhost:2136;");
}

TEST(DirectApi, MetadataIdIsInheritedByNewStatements) {
    TConnectionHandles connection;
    TStatementHandle first(connection.Dbc);
    ASSERT_EQ(SQLSetConnectAttr(connection.Dbc, SQL_ATTR_METADATA_ID, (SQLPOINTER)SQL_TRUE, 0), SQL_SUCCESS);
    TStatementHandle second(connection.Dbc);
    SQLUINTEGER mode = 0;
    ASSERT_EQ(SQLGetConnectAttr(connection.Dbc, SQL_ATTR_METADATA_ID, &mode, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(mode, SQL_TRUE);
    SQLULEN value = 0;
    ASSERT_EQ(SQLGetStmtAttr(first.Handle, SQL_ATTR_METADATA_ID, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value, SQL_FALSE);
    ASSERT_EQ(SQLGetStmtAttr(second.Handle, SQL_ATTR_METADATA_ID, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value, SQL_TRUE);
}

TEST(DirectApi, DataAtExecutionUsesTheBoundCType) {
    TConnectionHandles connection;
    char needsLength[2]{};
    ASSERT_EQ(SQLGetInfo(connection.Dbc, SQL_NEED_LONG_DATA_LEN, needsLength, sizeof(needsLength), nullptr), SQL_SUCCESS);
    EXPECT_STREQ(needsLength, "N");
    TStatementHandle statement(connection.Dbc);
    SQLCHAR query[] = "SELECT ?";
    ASSERT_EQ(SQLPrepare(statement.Handle, query, SQL_NTS), SQL_SUCCESS);
    SQLINTEGER number = 42;
    SQLWCHAR text[] = {'A', 'B', 0};
    for (const auto& [cType, sqlType, data, size] : {
            std::tuple<SQLSMALLINT, SQLSMALLINT, SQLPOINTER, SQLLEN>{SQL_C_DEFAULT, SQL_INTEGER, &number, 0},
            {SQL_C_WCHAR, SQL_VARCHAR, text, SQL_NTS}}) {
        SQLLEN indicator = SQL_DATA_AT_EXEC;
        ASSERT_EQ(SQLBindParameter(statement.Handle, 1, SQL_PARAM_INPUT, cType, sqlType,
                                   8, 0, data, 0, &indicator), SQL_SUCCESS);
        ASSERT_EQ(SQLExecute(statement.Handle), SQL_NEED_DATA);
        SQLPOINTER token = nullptr;
        ASSERT_EQ(SQLParamData(statement.Handle, &token), SQL_NEED_DATA);
        ASSERT_EQ(SQLPutData(statement.Handle, data, size), SQL_SUCCESS);
        ASSERT_EQ(SQLParamData(statement.Handle, &token), SQL_SUCCESS) << SqlState(statement.Handle);
        ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
        char output[8] = {};
        ASSERT_EQ(SQLGetData(statement.Handle, 1, SQL_C_CHAR, output, sizeof(output), nullptr), SQL_SUCCESS);
        EXPECT_STREQ(output, sqlType == SQL_INTEGER ? "42" : "AB");
        ASSERT_EQ(SQLFreeStmt(statement.Handle, SQL_CLOSE), SQL_SUCCESS);
    }
}

TEST(DirectApi, CopyPreparedResultDescriptor) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    SQLCHAR query[] = "SELECT 42 AS answer";
    ASSERT_EQ(SQLPrepare(statement.Handle, query, SQL_NTS), SQL_SUCCESS);
    SQLHDESC source = SQL_NULL_HDESC, target = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(statement.Handle, SQL_ATTR_IMP_ROW_DESC, &source, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DESC, connection.Dbc, &target), SQL_SUCCESS);
    Y_DEFER { SQLFreeHandle(SQL_HANDLE_DESC, target); };
    ASSERT_EQ(SQLCopyDesc(source, target), SQL_SUCCESS);
    SQLSMALLINT count = 0;
    ASSERT_EQ(SQLGetDescField(target, 0, SQL_DESC_COUNT, &count, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(count, 1);

    SQLHDESC ard = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(statement.Handle, SQL_ATTR_APP_ROW_DESC, &ard, 0, nullptr), SQL_SUCCESS);
    SQLINTEGER value = 0;
    ASSERT_EQ(SQLSetDescField(ard, 1, SQL_DESC_DATA_PTR, &value, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLExecute(statement.Handle), SQL_SUCCESS);
    ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(value, 42);
    SQLINTEGER sensitive = -1;
    ASSERT_EQ(SQLGetDescField(source, 1, SQL_DESC_CASE_SENSITIVE, &sensitive, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(sensitive, SQL_FALSE);
    SQLLEN length = 0, octets = 0;
    ASSERT_EQ(SQLGetDescRec(source, 1, nullptr, 0, nullptr, nullptr, nullptr, &length,
                            nullptr, nullptr, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLGetDescField(source, 1, SQL_DESC_OCTET_LENGTH, &octets, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(length, octets);
    EXPECT_EQ(octets, sizeof(value));
}

TEST(DirectApi, GuidAndDecimalParameters) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    SQLCHAR query[] = "SELECT ? AS uid, ? AS amount";
    ASSERT_EQ(SQLPrepare(statement.Handle, query, SQL_NTS), SQL_SUCCESS);
    SQLGUID guid{0x12345678, 0x9abc, 0xdef0, {0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0}};
    SQL_NUMERIC_STRUCT amount{4, 3, 1, {0xd7, 0x04}}; // 1.239
    ASSERT_EQ(SQLBindParameter(statement.Handle, 1, SQL_PARAM_INPUT, SQL_C_DEFAULT, SQL_GUID,
                               36, 0, &guid, sizeof(guid), nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLBindParameter(statement.Handle, 2, SQL_PARAM_INPUT, SQL_C_NUMERIC, SQL_DECIMAL,
                               5, 2, &amount, sizeof(amount), nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLExecute(statement.Handle), SQL_SUCCESS_WITH_INFO) << SqlState(statement.Handle);
    EXPECT_EQ(SqlState(statement.Handle), "01S07");
    ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    char text[40]{};
    ASSERT_EQ(SQLGetData(statement.Handle, 1, SQL_C_CHAR, text, sizeof(text), nullptr), SQL_SUCCESS);
    EXPECT_STREQ(text, "12345678-9abc-def0-1234-56789abcdef0");
    ASSERT_EQ(SQLGetData(statement.Handle, 2, SQL_C_CHAR, text, sizeof(text), nullptr), SQL_SUCCESS);
    EXPECT_STREQ(text, "1.23");
}

TEST(DirectApi, OptionalParameterDeclarations) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    for (const char* type : {"Optional<Int32>", "Int32?"}) {
        std::string query = std::string("DECLARE $p1 AS ") + type + "; SELECT $p1";
        ASSERT_EQ(SQLPrepare(statement.Handle, reinterpret_cast<SQLCHAR*>(query.data()), SQL_NTS), SQL_SUCCESS);
        SQLINTEGER input = 42;
        SQLLEN indicator = 0;
        ASSERT_EQ(SQLBindParameter(statement.Handle, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                                   0, 0, &input, 0, &indicator), SQL_SUCCESS);
        for (const SQLLEN length : {SQLLEN{0}, SQLLEN{SQL_NULL_DATA}}) {
            indicator = length;
            ASSERT_EQ(SQLExecute(statement.Handle), SQL_SUCCESS) << SqlState(statement.Handle);
            ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
            SQLINTEGER result = 0;
            SQLLEN returnedLength = 0;
            ASSERT_EQ(SQLGetData(statement.Handle, 1, SQL_C_LONG, &result, 0, &returnedLength), SQL_SUCCESS);
            EXPECT_EQ(returnedLength, length == SQL_NULL_DATA ? SQL_NULL_DATA : static_cast<SQLLEN>(sizeof(result)));
            if (length != SQL_NULL_DATA) {
                EXPECT_EQ(result, 42);
            }
            ASSERT_EQ(SQLFreeStmt(statement.Handle, SQL_CLOSE), SQL_SUCCESS);
        }
    }
}

TEST(DirectApi, PreservesBindingsAcrossParameterlessStatements) {
    TConnectionHandles connection;
    TStatementHandle setup(connection.Dbc), statement(connection.Dbc);
    ASSERT_EQ(Execute(setup.Handle, "DROP TABLE IF EXISTS odbc_kept_bindings"), SQL_SUCCESS);
    ASSERT_EQ(Execute(setup.Handle, "CREATE TABLE odbc_kept_bindings (id Int32, PRIMARY KEY (id))"), SQL_SUCCESS);
    Y_DEFER { Execute(setup.Handle, "DROP TABLE odbc_kept_bindings"); };
    ASSERT_EQ(Execute(setup.Handle, "UPSERT INTO odbc_kept_bindings (id) VALUES (1)"), SQL_SUCCESS);
    SQLCHAR query[] = "SELECT ?";
    SQLINTEGER value = 42;
    SQLUSMALLINT operation = SQL_PARAM_IGNORE, status = 99;
    SQLULEN processed = 99;
    ASSERT_EQ(SQLPrepare(statement.Handle, query, SQL_NTS), SQL_SUCCESS);
    ASSERT_EQ(SQLBindParameter(statement.Handle, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                               0, 0, &value, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(statement.Handle, SQL_ATTR_PARAM_OPERATION_PTR, &operation, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(statement.Handle, SQL_ATTR_PARAM_STATUS_PTR, &status, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(statement.Handle, SQL_ATTR_PARAMS_PROCESSED_PTR, &processed, 0), SQL_SUCCESS);
    ASSERT_EQ(Execute(statement.Handle, "DELETE FROM odbc_kept_bindings"), SQL_SUCCESS);
    EXPECT_EQ(status, 99);
    EXPECT_EQ(processed, 99);
    ASSERT_EQ(Execute(setup.Handle, "SELECT id FROM odbc_kept_bindings"), SQL_SUCCESS);
    EXPECT_EQ(SQLFetch(setup.Handle), SQL_NO_DATA);
    operation = SQL_PARAM_PROCEED;
    ASSERT_EQ(SQLPrepare(statement.Handle, query, SQL_NTS), SQL_SUCCESS);
    ASSERT_EQ(SQLExecute(statement.Handle), SQL_SUCCESS) << SqlState(statement.Handle);
    ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    SQLINTEGER fetched = 0;
    ASSERT_EQ(SQLGetData(statement.Handle, 1, SQL_C_LONG, &fetched, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(fetched, value);
}

TEST(DirectApi, DescribeParamDoesNotReusePreviousStringLength) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    SQLCHAR sql[] = "SELECT CAST(? AS Utf8)";
    ASSERT_EQ(SQLPrepare(statement.Handle, sql, SQL_NTS), SQL_SUCCESS);
    char text[] = "batch two";
    ASSERT_EQ(SQLBindParameter(statement.Handle, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_WCHAR,
        9, 0, text, sizeof(text), nullptr), SQL_SUCCESS);
    SQLULEN size = 9;
    ASSERT_EQ(SQLDescribeParam(statement.Handle, 1, nullptr, &size, nullptr, nullptr), SQL_SUCCESS);
    EXPECT_EQ(size, 0u);
}

TEST(DirectApi, AnsiJoinLabelsPreserveQuotedAliases) {
    TConnectionHandles connection(SQL_OV_ODBC3, "Server=localhost:2136;Database=/local;AnsiSQL=1;");
    TStatementHandle statement(connection.Dbc);
    SQLCHAR sql[] = "PRAGMA AllowDotInAlias; SELECT x.`id`, y.value, 2 AS `x.total` FROM (SELECT 1 AS id) AS x "
                    "INNER JOIN (SELECT 1 AS value) AS y ON x.id=y.value";
    ASSERT_EQ(SQLPrepare(statement.Handle, sql, SQL_NTS), SQL_SUCCESS);
    for (bool execute : {false, true}) {
        if (execute) {
            ASSERT_EQ(SQLExecute(statement.Handle), SQL_SUCCESS);
        }
        SQLUSMALLINT index = 0;
        for (const char* expected : {"id", "value", "x.total"}) {
            SQLCHAR name[32]{};
            ASSERT_EQ(SQLDescribeCol(statement.Handle, ++index, name, sizeof(name), nullptr,
                nullptr, nullptr, nullptr, nullptr), SQL_SUCCESS);
            EXPECT_STREQ(reinterpret_cast<char*>(name), expected);
        }
    }
}

TEST(DirectApi, ResultLabelIsNotBaseColumnName) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    ASSERT_EQ(Execute(statement.Handle, "PRAGMA AllowDotInAlias; SELECT 1 AS `metric.total`"), SQL_SUCCESS);
    SQLHDESC ird = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(statement.Handle, SQL_ATTR_IMP_ROW_DESC, &ird, 0, nullptr), SQL_SUCCESS);
    char text[32]{};
    ASSERT_EQ(SQLGetDescField(ird, 1, SQL_DESC_NAME, text, sizeof(text), nullptr), SQL_SUCCESS);
    EXPECT_STREQ(text, "metric.total");
    ASSERT_EQ(SQLGetDescField(ird, 1, SQL_DESC_BASE_COLUMN_NAME, text, sizeof(text), nullptr), SQL_SUCCESS);
    EXPECT_STREQ(text, "");
}

TEST(DirectApi, TruncationIsReportedOnTheAffectedResult) {
    struct TTruncated : TStatement {
        using TStatement::TStatement;
        NYdb::NQuery::TExecuteQueryResult ExecuteQuery(NYdb::NQuery::TSession& session,
            const NYdb::TParams& params, SQLULEN paramSet, NYdb::TDeadline deadline) override {
            auto result = TStatement::ExecuteQuery(session, params, paramSet, deadline);
            if (!result.IsSuccess()) return result;
            auto proto = NYdb::TProtoAccessor::GetProto(result.GetResultSet(0));
            proto.set_truncated(true);
            return {NYdb::TStatus(NYdb::EStatus::SUCCESS, {}),
                    {NYdb::TResultSet(proto), result.GetResultSet(0), NYdb::TResultSet(proto)}, {}, {}};
        }
    };
    TConnectionHandles connection;
    TStatementHandle statement(std::make_unique<TTruncated>(CheckedHandle<TConnection>(connection.Dbc)));
    EXPECT_EQ(Execute(statement.Handle), SQL_SUCCESS_WITH_INFO);
    EXPECT_EQ(SqlState(statement.Handle), "01000");
    EXPECT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(SQLMoreResults(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(SQLMoreResults(statement.Handle), SQL_SUCCESS_WITH_INFO);
    EXPECT_EQ(SqlState(statement.Handle), "01000");
    EXPECT_EQ(SQLMoreResults(statement.Handle), SQL_NO_DATA);
}

TEST(DirectApi, RejectUnsupportedParameterInputs) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    const auto stmt = statement.Handle;
    SQLCHAR sql[] = "SELECT ? AS value";
    ASSERT_EQ(SQLPrepare(stmt, sql, SQL_NTS), SQL_SUCCESS);
    char value[] = "42.75";
    SQLLEN indicator = SQL_DEFAULT_PARAM;
    ASSERT_EQ(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_INTEGER, 0, 0,
                               value, sizeof(value), &indicator), SQL_SUCCESS);
    EXPECT_EQ(SQLExecute(stmt), SQL_ERROR);
    EXPECT_EQ(SqlState(stmt), "07S01");
    indicator = SQL_NTS;
    EXPECT_EQ(SQLExecute(stmt), SQL_ERROR);
    EXPECT_EQ(SqlState(stmt), "22001");
    SQLHDESC ipd = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_IMP_PARAM_DESC, &ipd, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLSetDescField(ipd, 1, SQL_DESC_PARAMETER_TYPE, (SQLPOINTER)SQL_PARAM_OUTPUT, 0), SQL_SUCCESS);
    EXPECT_EQ(SQLExecute(stmt), SQL_ERROR);
    EXPECT_EQ(SqlState(stmt), "HYC00");
}

TEST(DirectApi, BlockFetchHasNoCurrentRowForGetData) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    const auto stmt = statement.Handle;
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_ARRAY_SIZE, (SQLPOINTER)2, 0), SQL_SUCCESS);
    ASSERT_EQ(Execute(stmt, "SELECT 1 AS id UNION ALL SELECT 2 AS id"), SQL_SUCCESS);
    SQLULEN row = 0;
    EXPECT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_ROW_NUMBER, &row, 0, nullptr), SQL_ERROR);
    EXPECT_EQ(SqlState(stmt), "24000");
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_ARRAY_SIZE, (SQLPOINTER)1, 0), SQL_SUCCESS);
    SQLINTEGER value = 0;
    EXPECT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &value, 0, nullptr), SQL_ERROR);
    EXPECT_EQ(SqlState(stmt), "HY109");
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    EXPECT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_ROW_NUMBER, &row, 0, nullptr), SQL_ERROR);
    EXPECT_EQ(SqlState(stmt), "24000");
}

TEST(DirectApi, CancelDuringSessionAcquisition) {
    struct TClient {
        using TCreateSessionSettings = NYdb::NQuery::TCreateSessionSettings;
        TStatement& Statement;
        auto GetSession(const TCreateSessionSettings&) {
            struct TFailure : NYdb::TStatus {
                TFailure() : TStatus(NYdb::EStatus::OVERLOADED, {}) {}
                int GetSession() const { return 0; }
            };
            EXPECT_EQ(Statement.Cancel(), SQL_SUCCESS);
            return NThreading::MakeFuture(TFailure{});
        }
    };
    struct TCancelStatement : TStatement {
        using TStatement::TStatement;
        NYdb::NQuery::TExecuteQueryResult ExecuteQuery(NYdb::NQuery::TSession&, const NYdb::TParams&,
                                                       SQLULEN, NYdb::TDeadline) override {
            TClient client{*this};
            auto attempt = WithSession<TClient>([](int) { return NYdb::TStatus(NYdb::EStatus::SUCCESS, {}); });
            return NYdb::NQuery::TExecuteQueryResult(attempt(client));
        }
    };
    TConnectionHandles connection;
    TStatementHandle statement(std::make_unique<TCancelStatement>(CheckedHandle<TConnection>(connection.Dbc)));
    EXPECT_EQ(Execute(statement.Handle), SQL_ERROR);
    EXPECT_EQ(SqlState(statement.Handle), "HY008");
}

TEST(DirectApi, FiniteDeadlineAvoidsUnboundedSdkBackoff) {
    struct TOverloadedStatement : TStatement {
        using TStatement::TStatement;
        int Attempts = 0;
        NYdb::NQuery::TExecuteQueryResult ExecuteQuery(NYdb::NQuery::TSession& session,
            const NYdb::TParams& params, SQLULEN paramSet, NYdb::TDeadline deadline) override {
            if (++Attempts == 1) {
                return NYdb::NQuery::TExecuteQueryResult(NYdb::TStatus(NYdb::EStatus::OVERLOADED, {}));
            }
            return TStatement::ExecuteQuery(session, params, paramSet, deadline);
        }
    };
    TConnectionHandles connection;
    auto owned = std::make_unique<TOverloadedStatement>(CheckedHandle<TConnection>(connection.Dbc));
    auto* observed = owned.get();
    TStatementHandle statement(std::move(owned));
    EXPECT_EQ(Execute(statement.Handle), SQL_ERROR);
    EXPECT_EQ(observed->Attempts, 1);
    EXPECT_EQ(SqlState(statement.Handle), "HY000");
}

TEST(DirectApi, QueryTimeoutUsesOneDeadlineAcrossParameterSets) {
    struct TObservedStatement : TStatement {
        using TStatement::TStatement;
        std::vector<NYdb::TDeadline> Deadlines;

        NYdb::NQuery::TExecuteQueryResult ExecuteQuery(NYdb::NQuery::TSession& session,
            const NYdb::TParams& params, SQLULEN paramSet, NYdb::TDeadline deadline) override {
            Deadlines.push_back(deadline);
            return TStatement::ExecuteQuery(session, params, paramSet, deadline);
        }
    };
    TConnectionHandles connection;
    auto owned = std::make_unique<TObservedStatement>(CheckedHandle<TConnection>(connection.Dbc));
    auto* observed = owned.get();
    TStatementHandle statement(std::move(owned));
    SQLULEN timeout = std::numeric_limits<SQLULEN>::max();
    ASSERT_EQ(SQLGetStmtAttr(statement.Handle, SQL_ATTR_QUERY_TIMEOUT, &timeout, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(timeout, 10);
    SQLCHAR query[] = "SELECT ?";
    SQLINTEGER values[] = {41, 42};
    ASSERT_EQ(SQLPrepare(statement.Handle, query, SQL_NTS), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(statement.Handle, SQL_ATTR_PARAMSET_SIZE, reinterpret_cast<SQLPOINTER>(2), 0), SQL_SUCCESS);
    ASSERT_EQ(SQLBindParameter(statement.Handle, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                               0, 0, values, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLExecute(statement.Handle), SQL_SUCCESS) << SqlState(statement.Handle);
    ASSERT_EQ(observed->Deadlines.size(), 2);
    EXPECT_NE(observed->Deadlines[0], NYdb::TDeadline::Max());
    EXPECT_EQ(observed->Deadlines[0], observed->Deadlines[1]);
}

TEST(DirectApi, ManualTransactionDoesNotInheritStatementDeadline) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    auto* internal = CheckedHandle<TConnection>(connection.Dbc);
    ASSERT_EQ(SQLSetConnectAttr(connection.Dbc, SQL_ATTR_AUTOCOMMIT,
        reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_OFF), 0), SQL_SUCCESS);
    for (const SQLSMALLINT action : {SQL_COMMIT, SQL_ROLLBACK}) {
        ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS) << SqlState(statement.Handle);
        ASSERT_TRUE(internal->GetTx());
        const auto deadline = internal->GetTx()->GetSession().GetPropagatedDeadline();
        EXPECT_FALSE(deadline && *deadline != NYdb::TDeadline::Max());
        ASSERT_EQ(SQLEndTran(SQL_HANDLE_DBC, connection.Dbc, action), SQL_SUCCESS);
    }
}

TEST(DirectApi, LargeDiagnosticCountAndMissingYdbResourceAreReported) {
    TErrorManager errors;
    EXPECT_EQ(errors.AddError(NYdb::TStatus(NYdb::EStatus::NOT_FOUND, {})), SQL_ERROR);
    for (int i = 1; i < 40000; ++i) {
        errors.AddError("01004", 0, "Truncated", SQL_SUCCESS_WITH_INFO);
    }
    SQLINTEGER count = 0;
    EXPECT_EQ(errors.GetDiagField(0, SQL_DIAG_NUMBER, &count, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(count, 40000);
    SQLCHAR state[6]{};
    EXPECT_EQ(errors.GetDiagRec(1, state, nullptr, nullptr, 0, nullptr), SQL_SUCCESS);
    EXPECT_STREQ(reinterpret_cast<char*>(state), "HY000");
}

TEST(DirectApi, FailedCatalogChangePreservesCursor) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS);
    SQLCHAR nested[] = "/local/another_prefix";
    EXPECT_EQ(SQLSetConnectAttr(connection.Dbc, SQL_ATTR_CURRENT_CATALOG, nested, SQL_NTS), SQL_ERROR);
    EXPECT_EQ(SqlState(connection.Dbc, SQL_HANDLE_DBC), "24000");
    SQLCHAR missing[] = "/missing_odbc_catalog_db";
    EXPECT_EQ(SQLSetConnectAttr(connection.Dbc, SQL_ATTR_CURRENT_CATALOG, missing, SQL_NTS), SQL_ERROR);
    EXPECT_EQ(SqlState(connection.Dbc, SQL_HANDLE_DBC), "24000");
    SQLCHAR catalog[64]{};
    ASSERT_EQ(SQLGetConnectAttr(connection.Dbc, SQL_ATTR_CURRENT_CATALOG, catalog, sizeof(catalog), nullptr), SQL_SUCCESS);
    EXPECT_STREQ(reinterpret_cast<char*>(catalog), "/local");
    EXPECT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(Execute(statement.Handle), SQL_SUCCESS) << SqlState(statement.Handle);
}

TEST(DirectApi, InvalidConnectionOptionsDoNotOpenConnection) {
    SQLHENV env = SQL_NULL_HENV;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env), SQL_SUCCESS);
    Y_DEFER { SQLFreeHandle(SQL_HANDLE_ENV, env); };
    EXPECT_EQ(SQLSetEnvAttr(env, SQL_ATTR_OUTPUT_NTS, nullptr, 0), SQL_ERROR);
    EXPECT_EQ(SqlState(env, SQL_HANDLE_ENV), "HYC00");
    ASSERT_EQ(SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, reinterpret_cast<SQLPOINTER>(SQL_OV_ODBC3), 0), SQL_SUCCESS);
    SQLHDBC dbc = SQL_NULL_HDBC;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc), SQL_SUCCESS);
    Y_DEFER { SQLDisconnect(dbc); SQLFreeHandle(SQL_HANDLE_DBC, dbc); };
    char catalog[] = "/local/before_connect";
    ASSERT_EQ(SQLSetConnectAttr(dbc, SQL_ATTR_CURRENT_CATALOG, catalog, SQL_NTS), SQL_SUCCESS);
    SQLCHAR connectionString[] = "Server=localhost:2136;Database=/local;";
    ASSERT_EQ(SQLDriverConnect(dbc, nullptr, connectionString, SQL_NTS,
        nullptr, 0, nullptr, SQL_DRIVER_PROMPT), SQL_ERROR);
    EXPECT_EQ(SqlState(dbc, SQL_HANDLE_DBC), "IM008");
    ASSERT_EQ(SQLDriverConnect(dbc, nullptr, connectionString, SQL_NTS,
        nullptr, -1, nullptr, SQL_DRIVER_NOPROMPT), SQL_ERROR);
    EXPECT_EQ(SqlState(dbc, SQL_HANDLE_DBC), "HY090");
    ASSERT_EQ(SQLDriverConnect(dbc, nullptr, connectionString, SQL_NTS,
        nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT), SQL_SUCCESS);
    char actual[64] = {};
    ASSERT_EQ(SQLGetConnectAttr(dbc, SQL_ATTR_CURRENT_CATALOG, actual, sizeof(actual), nullptr), SQL_SUCCESS);
    EXPECT_STREQ(actual, catalog);
}

TEST(DirectApi, ZeroRowDmlUsesApplicationOdbcVersion) {
    TConnectionHandles legacy(SQL_OV_ODBC2), modern;
    TStatementHandle legacyStatement(legacy.Dbc), modernStatement(modern.Dbc);
    ASSERT_EQ(Execute(modernStatement.Handle, "DROP TABLE IF EXISTS odbc_zero_row_version"), SQL_SUCCESS);
    ASSERT_EQ(Execute(modernStatement.Handle,
        "CREATE TABLE odbc_zero_row_version (id Int32, PRIMARY KEY (id))"), SQL_SUCCESS);
    Y_DEFER { EXPECT_EQ(Execute(modernStatement.Handle, "DROP TABLE odbc_zero_row_version"), SQL_SUCCESS); };
    const char* sql = "DELETE FROM odbc_zero_row_version WHERE NOT (1 = 1)";
    EXPECT_EQ(Execute(legacyStatement.Handle, sql), SQL_SUCCESS);
    EXPECT_EQ(Execute(modernStatement.Handle, sql), SQL_NO_DATA);
    for (SQLHSTMT statement : {legacyStatement.Handle, modernStatement.Handle}) {
        SQLLEN rows = -1;
        EXPECT_EQ(SQLRowCount(statement, &rows), SQL_SUCCESS);
        EXPECT_EQ(rows, 0);
    }
}

TEST(DirectApi, DecimalBindingUsesImplementationDescriptorPrecision) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    SQLCHAR sql[] = "SELECT ? AS amount";
    ASSERT_EQ(SQLPrepare(statement.Handle, sql, SQL_NTS), SQL_SUCCESS);
    char text[] = "12345.67";
    SQLLEN length = SQL_NTS;
    ASSERT_EQ(SQLBindParameter(statement.Handle, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_DECIMAL,
        5, 2, text, sizeof(text), &length), SQL_SUCCESS);
    SQLHDESC ipd = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(statement.Handle, SQL_ATTR_IMP_PARAM_DESC, &ipd, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLSetDescField(ipd, 1, SQL_DESC_PRECISION, reinterpret_cast<SQLPOINTER>(8), 0), SQL_SUCCESS);
    ASSERT_EQ(SQLExecute(statement.Handle), SQL_SUCCESS) << SqlState(statement.Handle);
    ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    char actual[16] = {};
    ASSERT_EQ(SQLGetData(statement.Handle, 1, SQL_C_CHAR, actual, sizeof(actual), nullptr), SQL_SUCCESS);
    EXPECT_STREQ(actual, text);
}

TEST(DirectApi, FetchConversionDiagnosticsAndNullLength) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS);
    ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    SQLGUID guid{};
    EXPECT_EQ(SQLGetData(statement.Handle, 1, SQL_C_GUID, &guid, sizeof(guid), nullptr), SQL_ERROR);
    EXPECT_EQ(SqlState(statement.Handle), "07006");
    ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS);
    ASSERT_EQ(SQLBindCol(statement.Handle, 1, SQL_C_GUID, &guid, sizeof(guid), nullptr), SQL_SUCCESS);
    EXPECT_EQ(SQLFetch(statement.Handle), SQL_ERROR);
    EXPECT_EQ(SqlState(statement.Handle), "07006");

    ASSERT_EQ(Execute(statement.Handle, "SELECT CAST(NULL AS Int32) AS value"), SQL_SUCCESS);
    SQLINTEGER value = 42;
    SQLLEN indicator = 0, length = 123;
    ASSERT_EQ(SQLBindCol(statement.Handle, 1, SQL_C_SLONG, &value, sizeof(value), &indicator), SQL_SUCCESS);
    SQLHDESC ard = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(statement.Handle, SQL_ATTR_APP_ROW_DESC, &ard, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLSetDescField(ard, 1, SQL_DESC_OCTET_LENGTH_PTR, &length, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(indicator, SQL_NULL_DATA);
    EXPECT_EQ(length, 123);
    EXPECT_EQ(value, 42);
}

TEST(DirectApi, MetadataOutputsAndNumericDescriptor) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    ASSERT_EQ(Execute(statement.Handle, "SELECT CAST('12.75' AS Decimal(5,2)) AS amount, "
                                       "CAST('12.75' AS Decimal(5,2)) AS rounded"), SQL_SUCCESS);
    SQLSMALLINT length = -1;
    EXPECT_EQ(SQLGetInfo(connection.Dbc, SQL_DBMS_NAME, nullptr, 0, &length), SQL_SUCCESS);
    EXPECT_EQ(length, 3);
    SQLSMALLINT type = 0, scale = -1;
    SQLULEN size = 0;
    EXPECT_EQ(SQLDescribeCol(statement.Handle, 1, nullptr, 0, &length, &type, &size, &scale, nullptr), SQL_SUCCESS);
    EXPECT_EQ(length, 6);
    EXPECT_EQ(type, SQL_DECIMAL);
    SQLCHAR name[2]{};
    type = 0;
    EXPECT_EQ(SQLDescribeCol(statement.Handle, 1, name, sizeof(name), &length, &type, &size, &scale, nullptr),
              SQL_SUCCESS_WITH_INFO);
    EXPECT_EQ(type, SQL_DECIMAL);
    EXPECT_EQ(size, 5);
    EXPECT_EQ(scale, 2);
    SQLLEN columns = -1;
    EXPECT_EQ(SQLColAttribute(statement.Handle, 0, SQL_DESC_COUNT, nullptr, 0, nullptr, &columns), SQL_SUCCESS);
    EXPECT_EQ(columns, 2);

    SQLHDESC ard = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(statement.Handle, SQL_ATTR_APP_ROW_DESC, &ard, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLSetDescRec(ard, 2, SQL_C_NUMERIC, 0, 0, 4, 1, nullptr, nullptr, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    SQL_NUMERIC_STRUCT value{};
    EXPECT_EQ(SQLGetData(statement.Handle, 1, SQL_C_NUMERIC, &value, 0, nullptr), SQL_SUCCESS_WITH_INFO);
    EXPECT_EQ(SqlState(statement.Handle), "01S07");
    EXPECT_EQ(value.scale, 0);
    EXPECT_EQ(value.val[0], 12);
    EXPECT_EQ(SQLGetData(statement.Handle, 2, SQL_ARD_TYPE, &value, 0, nullptr), SQL_SUCCESS_WITH_INFO);
    EXPECT_EQ(SqlState(statement.Handle), "01S07");
    EXPECT_EQ(value.precision, 4);
    EXPECT_EQ(value.scale, 1);
    EXPECT_EQ(value.val[0], 127);
}

TEST(DirectApi, DescriptorTypeChangeUnbindsDataBeforeFetch) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    SQLHDESC ard = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(statement.Handle, SQL_ATTR_APP_ROW_DESC, &ard, 0, nullptr), SQL_SUCCESS);
    alignas(SQLBIGINT) std::array<SQLINTEGER, 2> guarded{11, 27};
    SQLLEN length = -1;
    ASSERT_EQ(SQLBindCol(statement.Handle, 1, SQL_C_SLONG, &guarded[0], 0, &length), SQL_SUCCESS);
    ASSERT_EQ(SQLSetDescField(ard, 1, SQL_DESC_CONCISE_TYPE,
                              reinterpret_cast<SQLPOINTER>(SQL_C_SBIGINT), 0), SQL_SUCCESS);
    ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS);
    ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(guarded, (std::array<SQLINTEGER, 2>{11, 27}));
    EXPECT_EQ(length, -1);
    ASSERT_EQ(SQLCloseCursor(statement.Handle), SQL_SUCCESS);

    ASSERT_EQ(SQLSetDescField(ard, 1, SQL_DESC_TYPE, reinterpret_cast<SQLPOINTER>(SQL_DATETIME), 0), SQL_SUCCESS);
    ASSERT_EQ(SQLSetDescField(ard, 1, SQL_DESC_DATETIME_INTERVAL_CODE,
        reinterpret_cast<SQLPOINTER>(SQL_CODE_TIMESTAMP), 0), SQL_SUCCESS);
    SQL_TIMESTAMP_STRUCT output{};
    ASSERT_EQ(SQLSetDescField(ard, 1, SQL_DESC_DATA_PTR, &output, 0), SQL_SUCCESS);
    ASSERT_EQ(Execute(statement.Handle, "SELECT Timestamp('2025-01-02T03:04:05.123456Z')"), SQL_SUCCESS);
    ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(output.year, 2025);
    EXPECT_EQ(output.fraction, 123456000u);
}

TEST(DirectApi, BoundNumericFetchUsesDescriptorFormat) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    SQLHDESC ard = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(statement.Handle, SQL_ATTR_APP_ROW_DESC, &ard, 0, nullptr), SQL_SUCCESS);
    SQL_NUMERIC_STRUCT value{};
    ASSERT_EQ(SQLSetDescRec(ard, 1, SQL_C_NUMERIC, 0, sizeof(value), 4, 1, &value, nullptr, nullptr), SQL_SUCCESS);
    ASSERT_EQ(Execute(statement.Handle, "SELECT CAST('12.75' AS Decimal(5,2))"), SQL_SUCCESS);
    ASSERT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS_WITH_INFO);
    EXPECT_EQ(SqlState(statement.Handle), "01S07");
    EXPECT_EQ(value.precision, 4);
    EXPECT_EQ(value.scale, 1);
    EXPECT_EQ(value.val[0], 127);
}

TEST(DirectApi, ReturningMetadataDoesNotReportAnEmptyResult) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    SQLCHAR query[] = "INSERT INTO unavailable_table (id) VALUES (1) RETURNING id";
    ASSERT_EQ(SQLPrepare(statement.Handle, query, SQL_NTS), SQL_SUCCESS);
    SQLSMALLINT columns = -1;
    EXPECT_EQ(SQLNumResultCols(statement.Handle, &columns), SQL_ERROR);
    EXPECT_EQ(SqlState(statement.Handle), "HYC00");
    EXPECT_EQ(columns, -1);
    SQLCHAR withoutReturning[] = "INSERT INTO returning SELECT 1 AS returning";
    ASSERT_EQ(SQLPrepare(statement.Handle, withoutReturning, SQL_NTS), SQL_SUCCESS);
    EXPECT_EQ(SQLNumResultCols(statement.Handle, &columns), SQL_SUCCESS);
    EXPECT_EQ(columns, 0);
}

TEST(DirectApi, PutDataRejectsCombiningNullWithOtherChunks) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    SQLCHAR query[] = "SELECT ?, ?";
    ASSERT_EQ(SQLPrepare(statement.Handle, query, SQL_NTS), SQL_SUCCESS);
    char data[] = "value", second[] = "other";
    SQLLEN indicator = SQL_DATA_AT_EXEC;
    ASSERT_EQ(SQLBindParameter(statement.Handle, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
                               8, 0, data, sizeof(data), &indicator), SQL_SUCCESS);
    ASSERT_EQ(SQLBindParameter(statement.Handle, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
                               8, 0, second, sizeof(second), &indicator), SQL_SUCCESS);
    ASSERT_EQ(SQLExecute(statement.Handle), SQL_NEED_DATA);
    SQLPOINTER requested = nullptr;
    ASSERT_EQ(SQLParamData(statement.Handle, &requested), SQL_NEED_DATA);
    EXPECT_EQ(SQLParamData(statement.Handle, &requested), SQL_ERROR);
    EXPECT_EQ(SqlState(statement.Handle), "HY010");
    SQLULEN processed = 0;
    SQLUSMALLINT status = SQL_PARAM_UNUSED;
    ASSERT_EQ(SQLSetStmtAttr(statement.Handle, SQL_ATTR_PARAMS_PROCESSED_PTR, &processed, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(statement.Handle, SQL_ATTR_PARAM_STATUS_PTR, &status, 0), SQL_SUCCESS);
    for (const SQLLEN first : {SQLLEN{0}, SQLLEN{SQL_NULL_DATA}}) {
        ASSERT_EQ(SQLExecute(statement.Handle), SQL_NEED_DATA);
        SQLPOINTER token = nullptr;
        ASSERT_EQ(SQLParamData(statement.Handle, &token), SQL_NEED_DATA);
        EXPECT_EQ(processed, 1u);
        EXPECT_EQ(token, static_cast<void*>(data));
        ASSERT_EQ(SQLPutData(statement.Handle, data, SQL_NTS), SQL_SUCCESS);
        ASSERT_EQ(SQLParamData(statement.Handle, &token), SQL_NEED_DATA);
        EXPECT_EQ(token, static_cast<void*>(second));
        ASSERT_EQ(SQLPutData(statement.Handle, data, first), SQL_SUCCESS);
        EXPECT_EQ(SQLPutData(statement.Handle, data, first == SQL_NULL_DATA ? SQL_NTS : SQL_NULL_DATA), SQL_ERROR);
        EXPECT_EQ(SqlState(statement.Handle), "HY020");
        EXPECT_EQ(status, SQL_PARAM_ERROR);
        ASSERT_EQ(SQLSetStmtAttr(statement.Handle, SQL_ATTR_QUERY_TIMEOUT, nullptr, 0), SQL_SUCCESS);
    }
}

TEST(Concurrency, CancelWhileSnapshottingParameters) {
    TConnectionHandles connection;
    for (bool atExec : {false, true}) {
        SCOPED_TRACE(atExec ? "data at execution" : "query execution");
        TStatementHandle statement(connection.Dbc);
        ASSERT_EQ(SQLPrepare(statement.Handle,
            reinterpret_cast<SQLCHAR*>(const_cast<char*>(atExec ? "SELECT ?" : "SELECT 42 AS value")), SQL_NTS), SQL_SUCCESS);
        SQLINTEGER token = 0;
        SQLLEN indicator = SQL_DATA_AT_EXEC;
        if (atExec) {
            ASSERT_EQ(SQLBindParameter(statement.Handle, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                0, 0, &token, sizeof(token), &indicator), SQL_SUCCESS);
        }
        CancelWhileWaitingForDescriptor(statement.Handle, SQL_ATTR_APP_PARAM_DESC, [&] {
            return SQLExecute(statement.Handle);
        });
        EXPECT_FALSE(CheckedHandle<TStatement>(statement.Handle)->NeedsData());
        EXPECT_EQ(SQLExecute(statement.Handle), atExec ? SQL_NEED_DATA : SQL_SUCCESS);
        EXPECT_EQ(SQLCancel(statement.Handle), SQL_SUCCESS);
    }
}

TEST(Concurrency, CancelWhileResettingMetadata) {
    TConnectionHandles connection;
    TStatementHandle setup(connection.Dbc), statement(connection.Dbc);
    ASSERT_EQ(Execute(setup.Handle, "DROP TABLE IF EXISTS odbc_concurrency_cancel_metadata"), SQL_SUCCESS);
    ASSERT_EQ(Execute(setup.Handle,
        "CREATE TABLE odbc_concurrency_cancel_metadata (id Int32, PRIMARY KEY(id))"), SQL_SUCCESS);
    for (auto metadata : {SQLTables, SQLColumns}) {
        SCOPED_TRACE(metadata == SQLTables ? "SQLTables" : "SQLColumns");
        CancelWhileWaitingForDescriptor(statement.Handle, SQL_ATTR_IMP_ROW_DESC, [&] {
            return metadata(statement.Handle, nullptr, 0, nullptr, 0,
                reinterpret_cast<SQLCHAR*>(const_cast<char*>("odbc_concurrency_cancel_metadata")),
                SQL_NTS, nullptr, 0);
        });
    }
    EXPECT_EQ(Execute(setup.Handle, "DROP TABLE odbc_concurrency_cancel_metadata"), SQL_SUCCESS);
}

TEST(Concurrency, LocalCancelPreservesTransactionSession) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc), other(connection.Dbc);
    ASSERT_EQ(SQLSetConnectAttr(connection.Dbc, SQL_ATTR_AUTOCOMMIT,
                               reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_OFF), 0), SQL_SUCCESS);
    ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS);
    auto owner = CheckedHandle<TConnection>(connection.Dbc);
    const auto sessionId = owner->GetTx()->GetSession().GetId();
    const auto transactionId = owner->GetTx()->GetId();
    EXPECT_EQ(SQLCancel(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(owner->GetTx()->GetSession().GetId(), sessionId);
    ASSERT_TRUE(owner->GetTx().has_value());
    EXPECT_EQ(owner->GetTx()->GetId(), transactionId);
    EXPECT_EQ(Execute(other.Handle), SQL_SUCCESS);
    EXPECT_EQ(Execute(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(SQLEndTran(SQL_HANDLE_DBC, connection.Dbc, SQL_COMMIT), SQL_SUCCESS);
}

TEST(Concurrency, FailedTransactionCompletionReleasesSession) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    auto* owner = CheckedHandle<TConnection>(connection.Dbc);
    ASSERT_EQ(SQLSetConnectAttr(connection.Dbc, SQL_ATTR_AUTOCOMMIT,
                               reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_OFF), 0), SQL_SUCCESS);
    for (bool deleteSession : {false, true}) {
        for (auto completion : {SQL_COMMIT, SQL_ROLLBACK}) {
            SCOPED_TRACE(::testing::Message() << "deleteSession=" << deleteSession << " completion=" << completion);
            ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS);
            const auto sessionId = owner->GetTx()->GetSession().GetId();
            if (deleteSession) {
                ASSERT_TRUE(owner->GetClient()->DeleteSession(sessionId).ExtractValueSync().IsSuccess());
                if (completion == SQL_COMMIT) {
                    ASSERT_EQ(Execute(statement.Handle), SQL_ERROR);
                    EXPECT_EQ(SqlState(statement.Handle), "08003");
                }
            } else {
                auto tx = *owner->GetTx();
                ASSERT_TRUE(tx.Rollback().ExtractValueSync().IsSuccess());
            }
            EXPECT_EQ(SQLEndTran(SQL_HANDLE_DBC, connection.Dbc, completion),
                      completion == SQL_COMMIT ? SQL_ERROR : SQL_SUCCESS);
            if (completion == SQL_COMMIT) {
                EXPECT_EQ(SqlState(connection.Dbc, SQL_HANDLE_DBC), "25S01");
            }
            ASSERT_FALSE(owner->GetTx());
            EXPECT_TRUE(WaitUntil([&] { return owner->GetClient()->GetActiveSessionCount() == 0; }));
            EXPECT_EQ(SQLFetch(statement.Handle), SQL_NO_DATA);
            ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS) << SqlState(statement.Handle);
            EXPECT_EQ(SQLEndTran(SQL_HANDLE_DBC, connection.Dbc, SQL_ROLLBACK), SQL_SUCCESS);
        }
    }
    for (const auto& [status, expected] : {std::pair{NYdb::EStatus::OVERLOADED, "HY000"},
                                          {NYdb::EStatus::UNDETERMINED, "25S01"},
                                          {NYdb::EStatus::CLIENT_DEADLINE_EXCEEDED, "08007"},
                                          {NYdb::EStatus::TRANSPORT_UNAVAILABLE, "08007"}}) {
        ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS);
        auto tx = *owner->GetTx();
        tx.AddPrecommitCallback([status] {
            return NThreading::MakeFuture(NYdb::TStatus(status, NYdb::NIssue::TIssues()));
        });
        const bool environment = status == NYdb::EStatus::UNDETERMINED;
        EXPECT_EQ(SQLEndTran(environment ? SQL_HANDLE_ENV : SQL_HANDLE_DBC,
                             environment ? connection.Env : connection.Dbc, SQL_COMMIT), SQL_ERROR);
        EXPECT_EQ(SqlState(connection.Dbc, SQL_HANDLE_DBC), expected);
        SQLINTEGER native = 0;
        ASSERT_EQ(SQLGetDiagField(SQL_HANDLE_DBC, connection.Dbc, 1, SQL_DIAG_NATIVE, &native, 0, nullptr), SQL_SUCCESS);
        EXPECT_EQ(native, static_cast<SQLINTEGER>(status));
        ASSERT_TRUE(owner->GetTx());
        EXPECT_EQ(owner->GetTx()->GetId(), tx.GetId());
        EXPECT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
        EXPECT_EQ(SQLEndTran(SQL_HANDLE_DBC, connection.Dbc, SQL_ROLLBACK), SQL_SUCCESS);
    }
}

TEST(Concurrency, DisconnectInvalidatesPendingChildCalls) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    const auto pending = CheckedHandle<TStatement>(statement.Handle)->GetParentRef();
    ASSERT_TRUE(pending.IsCurrent());
    ASSERT_EQ(SQLDisconnect(connection.Dbc), SQL_SUCCESS);
    statement.Handle = SQL_NULL_HSTMT;
    EXPECT_FALSE(pending.IsCurrent());
}

TEST(Concurrency, DisconnectAfterUnknownCommit) {
    TConnectionHandles connection;
    auto* owner = CheckedHandle<TConnection>(connection.Dbc);
    ASSERT_EQ(SQLSetConnectAttr(connection.Dbc, SQL_ATTR_AUTOCOMMIT, nullptr, 0), SQL_SUCCESS);
    {
        TStatementHandle statement(connection.Dbc);
        ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS);
        EXPECT_EQ(SQLDisconnect(connection.Dbc), SQL_ERROR);
        EXPECT_EQ(SqlState(connection.Dbc, SQL_HANDLE_DBC), "25000");
        auto tx = *owner->GetTx();
        tx.AddPrecommitCallback([] {
            return NThreading::MakeFuture(NYdb::TStatus(NYdb::EStatus::TRANSPORT_UNAVAILABLE, {}));
        });
        ASSERT_EQ(SQLEndTran(SQL_HANDLE_DBC, connection.Dbc, SQL_COMMIT), SQL_ERROR);
        EXPECT_EQ(SqlState(connection.Dbc, SQL_HANDLE_DBC), "08007");
        EXPECT_EQ(Execute(statement.Handle), SQL_ERROR);
        EXPECT_EQ(SqlState(statement.Handle), "25S01");
    }
    EXPECT_EQ(SQLDisconnect(connection.Dbc), SQL_SUCCESS);
    EXPECT_FALSE(owner->GetTx());
}

TEST(Concurrency, ActiveLocalCancelPreservesTransactionSession) {
    TConnectionHandles connection;
    auto owner = CheckedHandle<TConnection>(connection.Dbc);
    auto owned = std::make_unique<TPausedStatement>(owner);
    auto* paused = owned.get();
    TStatementHandle statement(std::move(owned));
    ASSERT_EQ(SQLSetConnectAttr(connection.Dbc, SQL_ATTR_AUTOCOMMIT,
                               reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_OFF), 0), SQL_SUCCESS);
    ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS);
    const auto sessionId = owner->GetTx()->GetSession().GetId();
    const auto transactionId = owner->GetTx()->GetId();
    paused->PauseNextExecution();
    auto execution = std::async(std::launch::async, [&] {
        return Execute(statement.Handle);
    });
    Y_DEFER { paused->Release(); };
    paused->WaitUntilPaused();
    CancelActiveExecution(statement.Handle);
    paused->Release();
    EXPECT_EQ(execution.get(), SQL_SUCCESS) << SqlState(statement.Handle);
    EXPECT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(owner->GetTx()->GetSession().GetId(), sessionId);
    ASSERT_TRUE(owner->GetTx().has_value());
    EXPECT_EQ(owner->GetTx()->GetId(), transactionId);
    EXPECT_EQ(Execute(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(SQLEndTran(SQL_HANDLE_DBC, connection.Dbc, SQL_ROLLBACK), SQL_SUCCESS);
}

TEST(Concurrency, SameHandleAndCrossThreadHandoff) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    std::barrier start(2);
    const auto work = [&] {
        start.arrive_and_wait();
        for (int i = 0; i < 30; ++i) {
            EXPECT_EQ(Execute(statement.Handle), SQL_SUCCESS);
            SQLULEN value = 0;
            EXPECT_EQ(SQLGetStmtAttr(statement.Handle, SQL_ATTR_CURSOR_TYPE,
                                    &value, sizeof(value), nullptr), SQL_SUCCESS);
        }
    };
    {
        std::jthread worker(work);
        work();
    }
    EXPECT_EQ(SQLFetch(statement.Handle), SQL_SUCCESS);
    {
        std::jthread nextOwner([&] {
            SQLINTEGER value = 0;
            EXPECT_EQ(SQLGetData(statement.Handle, 1, SQL_C_LONG,
                                 &value, sizeof(value), nullptr), SQL_SUCCESS);
            EXPECT_EQ(value, 42);
        });
    }
    auto owner = CheckedHandle<TStatement>(statement.Handle);
    auto operation = owner->LockOperation();
    owner->AddError("HYT00", 0, "Execution timed out");
    auto cancel = std::async(std::launch::async, [&] { return SQLCancel(statement.Handle); });
    const auto ready = cancel.wait_for(1s);
    operation.unlock();
    EXPECT_EQ(ready, std::future_status::ready);
    EXPECT_EQ(cancel.get(), SQL_ERROR);
    EXPECT_EQ(SqlState(statement.Handle), "HYT00");
}

TEST(Concurrency, LocalCancelDoesNotRetainAutocommitSessions) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    auto owner = CheckedHandle<TConnection>(connection.Dbc);
    for (int i = 0; i < 60; ++i) {
        ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS);
        EXPECT_EQ(SQLCancel(statement.Handle), SQL_SUCCESS);
        EXPECT_TRUE(WaitUntil([&] { return owner->GetClient()->GetActiveSessionCount() == 0; }));
    }
}

TEST(Concurrency, ParentFreeWaitsForChildPublication) {
    SQLHENV env = SQL_NULL_HENV;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env), SQL_SUCCESS);
    auto* parent = CheckedHandle<TEnvironment>(env);
    auto connection = std::make_unique<TConnection>(parent);
    auto* child = connection.get();
    auto publication = parent->LockOperation();
    EXPECT_TRUE(parent->GetChildren().empty());
    auto freeing = std::async(std::launch::async, [&] { return SQLFreeHandle(SQL_HANDLE_ENV, env); });
    const auto ready = freeing.wait_for(50ms);
    parent->AddChild(child);
    SQLHDBC dbc = static_cast<THandle*>(connection.release());
    publication.unlock();
    EXPECT_EQ(ready, std::future_status::timeout);
    EXPECT_EQ(freeing.get(), SQL_ERROR);
    EXPECT_EQ(SqlState(env, SQL_HANDLE_ENV), "HY010");
    EXPECT_EQ(SQLFreeHandle(SQL_HANDLE_DBC, dbc), SQL_SUCCESS);
    {
        auto operation = parent->LockOperation();
        EXPECT_TRUE(parent->GetChildren().empty());
    }
    EXPECT_EQ(SQLFreeHandle(SQL_HANDLE_ENV, env), SQL_SUCCESS);
}

TEST(Concurrency, CancelQueuedTransactionDoesNotWaitOrAbortOtherStatements) {
    TConnectionHandles connection;
    TStatementHandle statement(connection.Dbc);
    ASSERT_EQ(SQLSetConnectAttr(connection.Dbc, SQL_ATTR_AUTOCOMMIT,
                               reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_OFF), 0), SQL_SUCCESS);
    auto owner = CheckedHandle<TConnection>(connection.Dbc);
    ASSERT_EQ(Execute(statement.Handle), SQL_SUCCESS);
    const auto sessionId = owner->GetTx()->GetSession().GetId();
    const auto transactionId = owner->GetTx()->GetId();
    ASSERT_EQ(SQLSetStmtAttr(statement.Handle, SQL_ATTR_QUERY_TIMEOUT, nullptr, 0), SQL_SUCCESS);
    auto stmt = CheckedHandle<TStatement>(statement.Handle);
    auto transaction = owner->LockTransaction();
    auto execution = std::async(std::launch::async, [&] { return Execute(statement.Handle); });
    while (!stmt->IsExecuting()) {
        std::this_thread::yield();
    }
    EXPECT_EQ(SQLCancel(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(execution.get(), SQL_ERROR);
    transaction.unlock();
    EXPECT_EQ(SqlState(statement.Handle), "HY008");
    EXPECT_EQ(owner->GetTx()->GetSession().GetId(), sessionId);
    ASSERT_TRUE(owner->GetTx().has_value());
    EXPECT_EQ(owner->GetTx()->GetId(), transactionId);
    TStatementHandle other(connection.Dbc);
    EXPECT_EQ(Execute(other.Handle), SQL_SUCCESS);
    EXPECT_EQ(Execute(statement.Handle), SQL_SUCCESS);
    EXPECT_EQ(SQLEndTran(SQL_HANDLE_DBC, connection.Dbc, SQL_ROLLBACK), SQL_SUCCESS);
}

TEST(Concurrency, DescriptorCopyMutationAndFree) {
    TConnectionHandles connection, otherConnection;
    TStatementHandle a(connection.Dbc), b(connection.Dbc);
    SQLHDESC first = SQL_NULL_HDESC, second = SQL_NULL_HDESC;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DESC, connection.Dbc, &first), SQL_SUCCESS);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DESC, otherConnection.Dbc, &second), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(a.Handle, SQL_ATTR_APP_ROW_DESC, first, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(b.Handle, SQL_ATTR_APP_ROW_DESC, first, 0), SQL_SUCCESS);
    SQLINTEGER firstValue = 0, secondValue = 0;
    ASSERT_EQ(SQLBindCol(a.Handle, 1, SQL_C_LONG, &firstValue, sizeof(firstValue), nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLCopyDesc(first, first), SQL_SUCCESS);
    SQLSMALLINT count = 0;
    ASSERT_EQ(SQLGetDescField(first, 0, SQL_DESC_COUNT, &count, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(count, 1);
    SQLPOINTER data = nullptr;
    ASSERT_EQ(SQLGetDescField(first, 1, SQL_DESC_DATA_PTR, &data, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(data, &firstValue);
    ASSERT_EQ(SQLCopyDesc(first, second), SQL_SUCCESS);
    ASSERT_EQ(SQLSetDescField(second, 1, SQL_DESC_DATA_PTR, &secondValue, 0), SQL_SUCCESS);
    ASSERT_EQ(Execute(a.Handle), SQL_SUCCESS);
    ASSERT_EQ(Execute(b.Handle), SQL_SUCCESS);
    std::barrier start(5);
    {
        auto attributes = [&](SQLHDBC dbc) {
            start.arrive_and_wait();
            for (int i = 0; i < 100; ++i) {
                EXPECT_EQ(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                    reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_ON), 0), SQL_SUCCESS);
            }
        };
        std::jthread firstAttributes(attributes, connection.Dbc);
        std::jthread secondAttributes(attributes, otherConnection.Dbc);
        const auto copy = [&](SQLHDESC source, SQLHDESC target) {
            start.arrive_and_wait();
            for (int i = 0; i < 100; ++i) {
                EXPECT_EQ(SQLCopyDesc(source, target), SQL_SUCCESS);
            }
        };
        std::jthread forward(copy, first, second);
        std::jthread reverse(copy, second, first);
        start.arrive_and_wait();
        EXPECT_EQ(SQLFetch(a.Handle), SQL_SUCCESS);
    }
    EXPECT_TRUE(firstValue == 42 || secondValue == 42);
    firstValue = secondValue = 0;
    EXPECT_EQ(SQLFetch(b.Handle), SQL_SUCCESS);
    EXPECT_TRUE(firstValue == 42 || secondValue == 42);
    ASSERT_EQ(Execute(a.Handle), SQL_SUCCESS);
    std::barrier freeing(2);
    auto fetch = std::async(std::launch::async, [&] {
        freeing.arrive_and_wait();
        return SQLFetch(a.Handle);
    });
    freeing.arrive_and_wait();
    EXPECT_EQ(SQLFreeHandle(SQL_HANDLE_DESC, first), SQL_SUCCESS);
    EXPECT_EQ(fetch.get(), SQL_SUCCESS);
    SQLHDESC restored = SQL_NULL_HDESC;
    EXPECT_EQ(SQLGetStmtAttr(a.Handle, SQL_ATTR_APP_ROW_DESC,
                            &restored, sizeof(restored), nullptr), SQL_SUCCESS);
    EXPECT_NE(restored, first);
    EXPECT_EQ(SQLGetStmtAttr(b.Handle, SQL_ATTR_APP_ROW_DESC,
                            &restored, sizeof(restored), nullptr), SQL_SUCCESS);
    EXPECT_NE(restored, first);
    EXPECT_EQ(SQLFreeHandle(SQL_HANDLE_DESC, second), SQL_SUCCESS);
}

} // namespace
