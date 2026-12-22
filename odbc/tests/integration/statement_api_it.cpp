#include "test_utils.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <string_view>

#ifndef SQL_ATTR_METADATA_ID
#define SQL_ATTR_METADATA_ID 10029
#endif

namespace {
bool HasLegacyRowCounts(SQLHDBC dbc) {
    SQLCHAR version[64] = {};
    EXPECT_EQ(SQLGetInfo(dbc, SQL_DBMS_VER, version, sizeof(version), nullptr), SQL_SUCCESS)
        << GetOdbcError(dbc, SQL_HANDLE_DBC);
    // These release series predate logical affected-row statistics.
    const std::string_view serverVersion(reinterpret_cast<const char*>(version));
    return serverVersion.starts_with("25.") || serverVersion.starts_with("26.01.") ||
        serverVersion.starts_with("26.02.") || serverVersion.starts_with("26.03.");
}
}

TEST(StatementApi, AllocFreeStmtHandle) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    ASSERT_EQ(SQLFreeHandle(SQL_HANDLE_STMT, stmt), SQL_SUCCESS);
    
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, ParameterCountLimits) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    std::string query = "SELECT ?";
    for (int i = 1; i < std::numeric_limits<SQLSMALLINT>::max(); ++i) query += ",?";
    ASSERT_EQ(SQLPrepare(stmt, (SQLCHAR*)query.c_str(), SQL_NTS), SQL_SUCCESS);
    SQLSMALLINT count = 0;
    ASSERT_EQ(SQLNumParams(stmt, &count), SQL_SUCCESS);
    EXPECT_EQ(count, std::numeric_limits<SQLSMALLINT>::max());
    for (const auto& invalid : {query + ",?", std::string("SELECT $p32768"),
                               std::string("SELECT $p65536"), std::string("SELECT $p999999999999999999999")}) {
        EXPECT_EQ(SQLPrepare(stmt, (SQLCHAR*)invalid.c_str(), SQL_NTS), SQL_ERROR);
        EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HY000"));
        EXPECT_EQ(SQLNumParams(stmt, &count), SQL_ERROR);
        EXPECT_EQ(SQLExecute(stmt), SQL_ERROR);
        ASSERT_EQ(SQLPrepare(stmt, (SQLCHAR*)"SELECT ?", SQL_NTS), SQL_SUCCESS);
        ASSERT_EQ(SQLNumParams(stmt, &count), SQL_SUCCESS);
        EXPECT_EQ(count, 1);
    }
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, ExecDirectSimple) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1 AS value", SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, ExecDirectNestedQueryRepeated) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    const SQLULEN noScanModes[] = {SQL_NOSCAN_OFF, SQL_NOSCAN_ON};
    for (SQLULEN noScan : noScanModes) {
        CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN,
                                    reinterpret_cast<SQLPOINTER>(noScan), 0),
                      stmt, SQL_HANDLE_STMT);
        for (int pass = 0; pass < 3; ++pass) {
            CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"select * from (select 1);", SQL_NTS),
                          stmt, SQL_HANDLE_STMT);
            ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_NEXT, 1), SQL_SUCCESS);
            SQLINTEGER value = 0;
            CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_LONG, &value, sizeof(value), nullptr),
                          stmt, SQL_HANDLE_STMT);
            EXPECT_EQ(value, 1);
            EXPECT_EQ(SQLFetchScroll(stmt, SQL_FETCH_NEXT, 1), SQL_NO_DATA);
            CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
        }
    }

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, ExecDirectMultipleColumns) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    CHECK_ODBC_OK(SQLExecDirect(stmt, 
        (SQLCHAR*)"SELECT 1 AS int_col, 'hello'u AS str_col, CAST(3.14 AS Double) AS float_col",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, MultipleResults) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    SQLUSMALLINT supported = SQL_FALSE;
    CHECK_ODBC_OK(SQLGetFunctions(dbc, SQL_API_SQLMORERESULTS, &supported),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(supported, SQL_TRUE);
    SQLCHAR multipleResults[2] = {};
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_MULT_RESULT_SETS, multipleResults,
                             sizeof(multipleResults), nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_STREQ(reinterpret_cast<const char*>(multipleResults), "Y");
    SQLUINTEGER batchSupport = 0;
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_BATCH_SUPPORT, &batchSupport,
                             sizeof(batchSupport), nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_NE(batchSupport & SQL_BS_SELECT_EXPLICIT, 0U);

    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)
        "SELECT 1 AS value UNION ALL SELECT 2 AS value ORDER BY value; "
        "SELECT 42 AS value, 'second'u AS label; "
        "SELECT 99 AS value UNION ALL SELECT 100 AS value ORDER BY value",
        SQL_NTS), stmt, SQL_HANDLE_STMT);

    SQLSMALLINT columns = 0;
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columns), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columns, 1);
    SQLLEN rowCount = 0;
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, -1);
    SQLINTEGER value = 0;
    SQLLEN indicator = 0;
    CHECK_ODBC_OK(SQLBindCol(stmt, 1, SQL_C_LONG, &value, sizeof(value), &indicator),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLFetch(stmt), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, 1);

    CHECK_ODBC_OK(SQLMoreResults(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columns), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columns, 2);
    SQLCHAR columnName[32] = {};
    CHECK_ODBC_OK(SQLDescribeCol(stmt, 2, columnName, sizeof(columnName), nullptr,
                                 nullptr, nullptr, nullptr, nullptr),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(reinterpret_cast<const char*>(columnName), "label");
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, -1);
    CHECK_ODBC_OK(SQLFetch(stmt), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, 42); // The column binding survives the result transition.
    char label[16] = {};
    CHECK_ODBC_OK(SQLGetData(stmt, 2, SQL_C_CHAR, label, sizeof(label), &indicator),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(label, "second");
    CHECK_ODBC_OK(SQLBindCol(stmt, 2, SQL_C_CHAR, label, sizeof(label), &indicator),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLMoreResults(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columns), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columns, 1);
    EXPECT_EQ(SQLFetch(stmt), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "07009"));
    CHECK_ODBC_OK(SQLBindCol(stmt, 2, SQL_C_CHAR, nullptr, 0, nullptr),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLFetch(stmt), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, 100);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);

    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 7 AS value", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLFetch(stmt), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, 7);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);

    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 10; SELECT 20", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);

    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 30; SELECT 40", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLCancel(stmt), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);

    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 50; SELECT 60", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLExecDirect(stmt, (SQLCHAR*)"INVALID SYNTAX HERE", SQL_NTS), SQL_ERROR);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);

    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)
        "SELECT 1 AS first; SELECT 2 AS second, 3 AS third", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLMoreResults(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columns), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columns, 1); // Prepared metadata remains that of the first result.
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columns), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columns, 1);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_SUCCESS);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);

    CHECK_ODBC_OK(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                     (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0), dbc, SQL_HANDLE_DBC);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1; SELECT 2; SELECT 3", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLMoreResults(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                     (SQLPOINTER)SQL_AUTOCOMMIT_ON, 0), dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);

    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                                 (SQLPOINTER)SQL_CURSOR_STATIC, 0), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)
        "SELECT value FROM AS_TABLE(AsList(AsStruct(0 AS value))) WHERE value = 1; "
        "SELECT CAST(NULL AS Utf8) AS value; SELECT CAST(2 AS Int32) AS value",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    CHECK_ODBC_OK(SQLMoreResults(stmt), stmt, SQL_HANDLE_STMT);
    SQLSMALLINT sqlType = 0;
    SQLSMALLINT nullable = 0;
    CHECK_ODBC_OK(SQLDescribeCol(stmt, 1, columnName, sizeof(columnName), nullptr, &sqlType,
                                 nullptr, nullptr, &nullable), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(sqlType, SQL_VARCHAR);
    EXPECT_EQ(nullable, SQL_NULLABLE);
    CHECK_ODBC_OK(SQLFetch(stmt), stmt, SQL_HANDLE_STMT);
    char nullText[8] = {};
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_CHAR, nullText, sizeof(nullText), &indicator),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(indicator, SQL_NULL_DATA);
    CHECK_ODBC_OK(SQLMoreResults(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLFetch(stmt), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, 2);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);

    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT ?; SELECT 2", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    SQLINTEGER param = 1;
    SQLLEN paramLength = 0;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                                   0, 0, &param, 0, &paramLength), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    paramLength = SQL_DATA_AT_EXEC;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                                   0, 0, &param, 0, &paramLength), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLExecute(stmt), SQL_NEED_DATA);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HY010"));
    CHECK_ODBC_OK(SQLCancel(stmt), stmt, SQL_HANDLE_STMT);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, ExecDirectInvalidSyntax) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    ASSERT_EQ(SQLExecDirect(stmt, (SQLCHAR*)"INVALID SYNTAX HERE", SQL_NTS), SQL_ERROR);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, ExecDirectInvalidTable) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    ASSERT_EQ(SQLExecDirect(stmt, (SQLCHAR*)"SELECT * FROM nonexistent_table", SQL_NTS), SQL_ERROR);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, PrepareAndExecuteWithQuestionMarks) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT ? + ? AS result", SQL_NTS), stmt, SQL_HANDLE_STMT);

    SQLINTEGER p1 = 10, p2 = 20;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                                   0, 0, &p1, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 2, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                                   0, 0, &p2, 0, nullptr), stmt, SQL_HANDLE_STMT);

    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);

    SQLINTEGER result = 0;
    SQLLEN resultInd = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &result, 0, &resultInd), SQL_SUCCESS);
    ASSERT_EQ(result, 30);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, PrepareAndExecute) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT $p1 + $p2 AS result", SQL_NTS), stmt, SQL_HANDLE_STMT);
    
    SQLINTEGER p1 = 10, p2 = 20;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER, 
                                   0, 0, &p1, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 2, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                                   0, 0, &p2, 0, nullptr), stmt, SQL_HANDLE_STMT);
    
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, PrepareAndExecuteReused) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT $p1", SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLINTEGER param;
    SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER, 0, 0, &param, 0, nullptr);
    param = 100;
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLINTEGER result;
    SQLGetData(stmt, 1, SQL_C_LONG, &result, 0, nullptr);
    ASSERT_EQ(result, 100);
    SQLCloseCursor(stmt);
    param = 200;
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLGetData(stmt, 1, SQL_C_LONG, &result, 0, nullptr);
    ASSERT_EQ(result, 200);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, FetchSingleRow) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 42", SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    ASSERT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, FetchMultipleRows) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExecDirect(stmt, 
        (SQLCHAR*)"SELECT * FROM AS_TABLE(ListMap(ListFromRange(1, 4), ($x) -> (AsStruct($x AS a)))) ORDER BY a",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLINTEGER value;
    SQLLEN ind;
    SQLBindCol(stmt, 1, SQL_C_LONG, &value, 0, &ind);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    ASSERT_EQ(value, 1);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    ASSERT_EQ(value, 2);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    ASSERT_EQ(value, 3);
    ASSERT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, BindColMultipleTypes) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 42 AS col1, 'test'u AS col2", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    
    SQLINTEGER col1;
    char col2[64];
    SQLLEN col1Ind, col2Ind;
    
    SQLBindCol(stmt, 1, SQL_C_LONG, &col1, 0, &col1Ind);
    SQLBindCol(stmt, 2, SQL_C_CHAR, col2, sizeof(col2), &col2Ind);
    
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    ASSERT_EQ(col1, 42);
    ASSERT_STREQ(col2, "test");
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, BindColThenGetData) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 100", SQL_NTS), stmt, SQL_HANDLE_STMT);
    
    SQLINTEGER value;
    SQLLEN ind;
    SQLBindCol(stmt, 1, SQL_C_LONG, &value, 0, &ind);
    
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    ASSERT_EQ(value, 100);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, GetDataWithoutBindCol) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 100", SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    
    SQLINTEGER value;
    SQLLEN ind;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &value, 0, &ind), SQL_SUCCESS);
    ASSERT_EQ(value, 100);
    EXPECT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &value, 0, &ind), SQL_NO_DATA);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, GetDataMultipleColumns) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1, 'hello world'u", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    
    SQLINTEGER col1;
    SQLLEN col1Ind;
    SQLGetData(stmt, 1, SQL_C_LONG, &col1, 0, &col1Ind);
    ASSERT_EQ(col1, 1);
    
    char col2[64];
    SQLLEN col2Ind;
    SQLGetData(stmt, 2, SQL_C_CHAR, col2, sizeof(col2), &col2Ind);
    ASSERT_STREQ(col2, "hello world");

    // Switching columns restarts their streams; consecutive reads still advance.
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &col1, 0, &col1Ind), SQL_SUCCESS);
    char chunk[6];
    ASSERT_EQ(SQLGetData(stmt, 2, SQL_C_CHAR, chunk, sizeof(chunk), &col2Ind), SQL_SUCCESS_WITH_INFO);
    EXPECT_STREQ(chunk, "hello");
    EXPECT_EQ(col2Ind, 11);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "01004"));
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &col1, 0, &col1Ind), SQL_SUCCESS);
    ASSERT_EQ(SQLGetData(stmt, 2, SQL_C_CHAR, chunk, sizeof(chunk), &col2Ind), SQL_SUCCESS_WITH_INFO);
    EXPECT_STREQ(chunk, "hello");
    ASSERT_EQ(SQLGetData(stmt, 2, SQL_C_CHAR, col2, sizeof(col2), &col2Ind), SQL_SUCCESS);
    EXPECT_STREQ(col2, " world");
    EXPECT_EQ(col2Ind, 6);
    EXPECT_EQ(SQLGetData(stmt, 2, SQL_C_CHAR, col2, sizeof(col2), &col2Ind), SQL_NO_DATA);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, TemporalBindingsWithoutDescribeParam) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQL_DATE_STRUCT date{1960, 2, 29};
    SQL_TIMESTAMP_STRUCT timestamp{1960, 2, 29, 12, 0, 0, 123456000};
    SQLLEN dateLength = sizeof(date), timestampLength = sizeof(timestamp);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"DECLARE $p1 AS Date32; DECLARE $p2 AS Optional<Timestamp64>; SELECT $p1, $p2",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_TYPE_DATE, SQL_TYPE_DATE,
        10, 0, &date, sizeof(date), &dateLength), SQL_SUCCESS);
    ASSERT_EQ(SQLBindParameter(stmt, 2, SQL_PARAM_INPUT, SQL_C_TYPE_TIMESTAMP, SQL_TYPE_TIMESTAMP,
        26, 6, &timestamp, sizeof(timestamp), &timestampLength), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    SQLFreeStmt(stmt, SQL_RESET_PARAMS);
    for (const std::string timestampType : {"Timestamp64", "Datetime64", "Timestamp", "Datetime"}) {
        const bool wide = timestampType.ends_with("64");
        // YDB 26.2.1.14 caches stale metadata when one table is recreated with different types.
        const std::string table = "temporal_binding_" + timestampType + "_test";
        CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)
            ("DROP TABLE IF EXISTS " + table).c_str(), SQL_NTS), stmt, SQL_HANDLE_STMT);
        CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)("CREATE TABLE " + table
            + "(d " + (wide ? "Date32" : "Date") + ", ts " + timestampType + ", PRIMARY KEY(d))").c_str(), SQL_NTS),
            stmt, SQL_HANDLE_STMT);
        date.year = timestamp.year = wide ? 1960 : 2024;
        timestamp.fraction = timestampType.starts_with("Datetime") ? 0 : 123456000;
        const std::string insert = "PRAGMA OrderedColumns; INSERT INTO " + table + "(d,ts) VALUES("
            + (timestampType == "Timestamp64" ? "CAST(? AS Date32),CAST(? AS Timestamp64))" : "?,?)");
        CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)insert.c_str(), SQL_NTS), stmt, SQL_HANDLE_STMT);
        CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_TYPE_DATE, SQL_TYPE_DATE,
            10, 0, &date, sizeof(date), &dateLength), stmt, SQL_HANDLE_STMT);
        CHECK_ODBC_OK(SQLBindParameter(stmt, 2, SQL_PARAM_INPUT, SQL_C_TYPE_TIMESTAMP, SQL_TYPE_TIMESTAMP,
            26, 6, &timestamp, sizeof(timestamp), &timestampLength), stmt, SQL_HANDLE_STMT);
        CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
        CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)
            ("SELECT d,ts FROM " + table).c_str(), SQL_NTS), stmt, SQL_HANDLE_STMT);
        ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
        SQL_DATE_STRUCT actualDate{};
        SQL_TIMESTAMP_STRUCT actualTimestamp{};
        CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_TYPE_DATE, &actualDate, sizeof(actualDate), nullptr),
            stmt, SQL_HANDLE_STMT);
        CHECK_ODBC_OK(SQLGetData(stmt, 2, SQL_C_TYPE_TIMESTAMP, &actualTimestamp, sizeof(actualTimestamp), nullptr),
            stmt, SQL_HANDLE_STMT);
        EXPECT_EQ(actualDate.year, date.year);
        EXPECT_EQ(actualDate.month, date.month);
        EXPECT_EQ(actualDate.day, date.day);
        EXPECT_EQ(actualTimestamp.year, timestamp.year);
        EXPECT_EQ(actualTimestamp.fraction, timestamp.fraction);
        SQLHDESC ird = SQL_NULL_HDESC;
        ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_IMP_ROW_DESC, &ird, 0, nullptr), SQL_SUCCESS);
        SQLSMALLINT precision = -1;
        ASSERT_EQ(SQLGetDescField(ird, 2, SQL_DESC_PRECISION, &precision, 0, nullptr), SQL_SUCCESS);
        EXPECT_EQ(precision, timestampType.starts_with("Datetime") ? 0 : 6);
        SQLFreeStmt(stmt, SQL_CLOSE);
        CHECK_ODBC_OK(SQLFreeStmt(stmt, SQL_RESET_PARAMS), stmt, SQL_HANDLE_STMT);
        CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)insert.c_str(), SQL_NTS), stmt, SQL_HANDLE_STMT);
        SQLSMALLINT type = SQL_UNKNOWN_TYPE, scale = -1;
        CHECK_ODBC_OK(SQLDescribeParam(stmt, 2, &type, nullptr, &scale, nullptr), stmt, SQL_HANDLE_STMT);
        EXPECT_EQ(type, SQL_TYPE_TIMESTAMP);
        EXPECT_EQ(scale, timestampType.starts_with("Datetime") ? 0 : 6);
        CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)
            ("DROP TABLE " + table).c_str(), SQL_NTS), stmt, SQL_HANDLE_STMT);
    }
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, CloseCursor) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1", SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    
    CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, FreeStmtClose) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1", SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLFreeStmt(stmt, SQL_CLOSE), stmt, SQL_HANDLE_STMT);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, FreeStmtResetParams) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    SQLINTEGER param = 42;
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT ?", SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(BindIntParam(stmt, 1, &param), stmt, SQL_HANDLE_STMT);
    
    CHECK_ODBC_OK(SQLFreeStmt(stmt, SQL_RESET_PARAMS), stmt, SQL_HANDLE_STMT);
    for (SQLINTEGER attr : {SQL_ATTR_APP_PARAM_DESC, SQL_ATTR_IMP_PARAM_DESC}) {
        SQLHDESC desc = SQL_NULL_HDESC;
        CHECK_ODBC_OK(SQLGetStmtAttr(stmt, attr, &desc, sizeof(desc), nullptr), stmt, SQL_HANDLE_STMT);
        SQLSMALLINT count = -1;
        CHECK_ODBC_OK(SQLGetDescField(desc, 0, SQL_DESC_COUNT, &count, 0, nullptr), desc, SQL_HANDLE_DESC);
        EXPECT_EQ(count, attr == SQL_ATTR_APP_PARAM_DESC ? 0 : 1);
    }
    SQLHDESC apd = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_APP_PARAM_DESC, &apd, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLSetDescField(apd, 1, SQL_DESC_CONCISE_TYPE, (SQLPOINTER)SQL_C_LONG, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLSetDescField(apd, 1, SQL_DESC_DATA_PTR, &param, 0), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(FetchIntResult(stmt), param);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, NumResultCols) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1, 2, 3, 4, 5", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    SQLSMALLINT numCols;
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &numCols), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(numCols, 5);
    SQLFetch(stmt);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, PreparedResultMetadataBeforeExecute) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    SQLExecDirect(stmt,
        (SQLCHAR*)"DROP TABLE IF EXISTS result_metadata_before_execute_test", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"PRAGMA TablePathPrefix = \"/local\";\n"
                  "CREATE TABLE result_metadata_before_execute_test ("
                  "id Int64 NOT NULL, name Utf8, PRIMARY KEY (id))",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"INSERT INTO result_metadata_before_execute_test (id, name) "
                  "VALUES (7, 'expected')",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);

    // Inspecting a prepared data-modification statement must not execute it.
    CHECK_ODBC_OK(SQLPrepare(stmt,
        (SQLCHAR*)"UPSERT INTO result_metadata_before_execute_test (id, name) "
                  "VALUES (1, 'unexpected')",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLSMALLINT columnCount = -1;
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columnCount, 0);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"SELECT COUNT(*) FROM result_metadata_before_execute_test WHERE id = 1",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLBIGINT rowCount = -1;
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_SBIGINT, &rowCount, sizeof(rowCount), nullptr),
        stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, 0);
    SQLFreeStmt(stmt, SQL_CLOSE);

    // Metadata inspection must not run an earlier executable statement in a batch.
    CHECK_ODBC_OK(SQLPrepare(stmt,
        (SQLCHAR*)"DELETE FROM result_metadata_before_execute_test WHERE id = 7; "
                  "SELECT * FROM result_metadata_before_execute_test",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLNumResultCols(stmt, &columnCount), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HYC00"));
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"SELECT COUNT(*) FROM result_metadata_before_execute_test WHERE id = 7",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_SBIGINT, &rowCount, sizeof(rowCount), nullptr),
        stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, 1);
    SQLFreeStmt(stmt, SQL_CLOSE);

    // Applications commonly inspect a prepared zero-row query before execution.
    CHECK_ODBC_OK(SQLPrepare(stmt,
        (SQLCHAR*)"SELECT id AS z, name AS a FROM `result_metadata_before_execute_test` "
                  "WHERE ( 0 = 1 )",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(columnCount, 2);

    char columnName[32] = {};
    SQLSMALLINT nameLength = 0;
    SQLSMALLINT dataType = SQL_UNKNOWN_TYPE;
    SQLULEN columnSize = 0;
    SQLSMALLINT decimalDigits = 0;
    SQLSMALLINT nullable = SQL_NULLABLE_UNKNOWN;
    CHECK_ODBC_OK(SQLDescribeCol(
        stmt, 1, reinterpret_cast<SQLCHAR*>(columnName), sizeof(columnName), &nameLength,
        &dataType, &columnSize, &decimalDigits, &nullable), stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(columnName, "z");
    EXPECT_EQ(dataType, SQL_BIGINT);
    EXPECT_EQ(nullable, SQL_NO_NULLS);
    CHECK_ODBC_OK(SQLDescribeCol(
        stmt, 2, reinterpret_cast<SQLCHAR*>(columnName), sizeof(columnName), &nameLength,
        &dataType, &columnSize, &decimalDigits, &nullable), stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(columnName, "a");
    EXPECT_EQ(dataType, SQL_VARCHAR);
    EXPECT_EQ(nullable, SQL_NULLABLE);

    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    SQLFreeStmt(stmt, SQL_CLOSE);

    // The same pre-execution metadata path must lead to real rows when the
    // prepared physical-table query is executed.
    CHECK_ODBC_OK(SQLPrepare(stmt,
        (SQLCHAR*)"SELECT * FROM result_metadata_before_execute_test", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(columnCount, 2);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLBIGINT id = 0;
    char name[32] = {};
    SQLLEN indicator = 0;
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_SBIGINT, &id, sizeof(id), &indicator),
        stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLGetData(stmt, 2, SQL_C_CHAR, name, sizeof(name), &indicator),
        stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(id, 7);
    EXPECT_STREQ(name, "expected");
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    SQLFreeStmt(stmt, SQL_CLOSE);

    // A terminal semicolon must be removed only from the metadata wrapper;
    // the original nested SELECT is still executed unchanged afterwards.
    CHECK_ODBC_OK(SQLPrepare(stmt,
        (SQLCHAR*)"select * from (select 1 as value);", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLHDESC ird = SQL_NULL_HDESC;
    CHECK_ODBC_OK(SQLGetStmtAttr(stmt, SQL_ATTR_IMP_ROW_DESC, &ird, 0, nullptr),
        stmt, SQL_HANDLE_STMT);
    SQLSMALLINT descriptorCount = 0;
    CHECK_ODBC_OK(SQLGetDescField(
        ird, 0, SQL_DESC_COUNT, &descriptorCount, 0, nullptr), ird, SQL_HANDLE_DESC);
    EXPECT_EQ(descriptorCount, 1);
    SQLLEN transferLength = 0;
    CHECK_ODBC_OK(SQLGetDescField(ird, 1, SQL_DESC_OCTET_LENGTH, &transferLength, 0, nullptr), ird, SQL_HANDLE_DESC);
    EXPECT_EQ(transferLength, sizeof(SQLINTEGER));
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columnCount, 1);
    std::memset(columnName, 0, sizeof(columnName));
    CHECK_ODBC_OK(SQLDescribeCol(
        stmt, 1, reinterpret_cast<SQLCHAR*>(columnName), sizeof(columnName), &nameLength,
        &dataType, &columnSize, &decimalDigits, &nullable), stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(columnName, "value");
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLINTEGER value = 0;
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_LONG, &value, sizeof(value), nullptr),
        stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, 1);
    SQLFreeStmt(stmt, SQL_CLOSE);

    for (const char* query : {
            "SELECT 1 AS value; -- trailing line comment",
            "SELECT 1 AS value; /* trailing block comment */",
            "PRAGMA TablePathPrefix = \"/local\"; SELECT 1 AS value; -- prologue",
            "$rows = (SELECT 1 AS value); SELECT * FROM $rows;",
            "SELECT 'can\\'t; stop' AS value; -- escaped quote"}) {
        CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)query, SQL_NTS),
            stmt, SQL_HANDLE_STMT);
        CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
        EXPECT_EQ(columnCount, 1);
        CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
        EXPECT_EQ(SQLFetch(stmt), SQL_SUCCESS);
        SQLFreeStmt(stmt, SQL_CLOSE);
    }

    // Metadata fallback must not consume application parameter values before
    // execution. Parameterized SELECTs remain unsupported until YDB provides
    // a compile-only result-schema API.
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT ? AS value", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLNumResultCols(stmt, &columnCount), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HYC00"));
    SQLINTEGER parameter = 1;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
        0, 0, &parameter, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columnCount, 1);
    CHECK_ODBC_OK(SQLFreeStmt(stmt, SQL_RESET_PARAMS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columnCount, 1);
    EXPECT_EQ(SQLBindParameter(stmt, 1, SQL_PARAM_OUTPUT, SQL_C_LONG, SQL_INTEGER,
        0, 0, &parameter, 0, nullptr), SQL_ERROR);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columnCount, 1);
    SQLUSMALLINT paramStatus = SQL_PARAM_UNUSED;
    SQLULEN paramsProcessed = 0;
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_PARAM_STATUS_PTR, &paramStatus, 0),
        stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_PARAMS_PROCESSED_PTR, &paramsProcessed, 0),
        stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columnCount, 1);
    SQLHDESC apd = SQL_NULL_HDESC;
    CHECK_ODBC_OK(SQLGetStmtAttr(stmt, SQL_ATTR_APP_PARAM_DESC, &apd, 0, nullptr),
        stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetDescField(apd, 1, SQL_DESC_CONCISE_TYPE,
        (SQLPOINTER)SQL_C_ULONG, 0), apd, SQL_HANDLE_DESC);
    // The IPD survives SQL_RESET_PARAMS and the new APD type refreshes the result.
    SQLLEN isUnsigned = 0;
    CHECK_ODBC_OK(SQLColAttribute(stmt, 1, SQL_DESC_UNSIGNED, nullptr, 0, nullptr, &isUnsigned),
        stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(isUnsigned, SQL_TRUE);

    SQLUINTEGER unsignedParameter = 1;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_ULONG, SQL_INTEGER,
        0, 0, &unsignedParameter, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    SQLHDESC explicitApd = SQL_NULL_HDESC;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DESC, dbc, &explicitApd), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLCopyDesc(apd, explicitApd), apd, SQL_HANDLE_DESC);
    CHECK_ODBC_OK(SQLSetDescField(explicitApd, 1, SQL_DESC_CONCISE_TYPE,
        (SQLPOINTER)SQL_C_LONG, 0), explicitApd, SQL_HANDLE_DESC);
    CHECK_ODBC_OK(SQLSetDescField(explicitApd, 1, SQL_DESC_DATA_PTR,
        &parameter, 0), explicitApd, SQL_HANDLE_DESC);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_APP_PARAM_DESC, explicitApd, 0),
        stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFreeHandle(SQL_HANDLE_DESC, explicitApd), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columnCount, 1);

    // Executing a catalog function cancels an older prepared statement and
    // its cached schema instead of allowing stale SQLExecute state to survive.
    CHECK_ODBC_OK(SQLPrepare(stmt,
        (SQLCHAR*)"SELECT * FROM result_metadata_before_execute_test", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(columnCount, 2);
    CHECK_ODBC_OK(SQLTables(stmt, nullptr, 0, nullptr, 0,
        (SQLCHAR*)"result_metadata_before_execute_test", SQL_NTS,
        (SQLCHAR*)"TABLE", SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    EXPECT_EQ(SQLExecute(stmt), SQL_ERROR);
    const std::string executeError = GetOdbcError(stmt, SQL_HANDLE_STMT);
    EXPECT_TRUE(SqlStatePrefix(executeError, "HY007") || SqlStatePrefix(executeError, "HY010"))
        << executeError;

    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"DROP TABLE result_metadata_before_execute_test", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, PreparedResultMetadataTracksCurrentCatalog) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    SQLExecDirect(stmt,
        (SQLCHAR*)"DROP TABLE IF EXISTS `/local/cat_a/prepared_catalog_metadata`", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    SQLExecDirect(stmt,
        (SQLCHAR*)"DROP TABLE IF EXISTS `/local/cat_b/prepared_catalog_metadata`", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"CREATE TABLE `/local/cat_a/prepared_catalog_metadata` ("
                  "id Int32 NOT NULL, a_value Utf8, PRIMARY KEY (id))",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"CREATE TABLE `/local/cat_b/prepared_catalog_metadata` ("
                  "id Int32 NOT NULL, b_value Int64, extra Bool, PRIMARY KEY (id))",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLSetConnectAttr(
        dbc, SQL_ATTR_CURRENT_CATALOG, (SQLPOINTER)"/local/cat_a", SQL_NTS),
        dbc, SQL_HANDLE_DBC);
    CHECK_ODBC_OK(SQLPrepare(stmt,
        (SQLCHAR*)"--!ansi_lexer\nSELECT a.* FROM prepared_catalog_metadata AS a, "
                  "prepared_catalog_metadata AS b WHERE a.\"id\" = b.\"id\"", SQL_NTS),
        stmt, SQL_HANDLE_STMT);

    SQLSMALLINT columnCount = 0;
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(columnCount, 2);
    char columnName[32] = {};
    SQLSMALLINT nameLength = 0;
    SQLSMALLINT dataType = SQL_UNKNOWN_TYPE;
    SQLULEN columnSize = 0;
    SQLSMALLINT decimalDigits = 0;
    SQLSMALLINT nullable = SQL_NULLABLE_UNKNOWN;
    bool sawAValue = false;
    for (SQLUSMALLINT column = 1; column <= columnCount; ++column) {
        std::memset(columnName, 0, sizeof(columnName));
        CHECK_ODBC_OK(SQLDescribeCol(
            stmt, column, reinterpret_cast<SQLCHAR*>(columnName), sizeof(columnName), &nameLength,
            &dataType, &columnSize, &decimalDigits, &nullable), stmt, SQL_HANDLE_STMT);
        if (std::strcmp(columnName, "a_value") == 0) {
            sawAValue = true;
            EXPECT_EQ(dataType, SQL_VARCHAR);
        }
    }
    EXPECT_TRUE(sawAValue);

    CHECK_ODBC_OK(SQLSetConnectAttr(
        dbc, SQL_ATTR_CURRENT_CATALOG, (SQLPOINTER)"/local/cat_b", SQL_NTS),
        dbc, SQL_HANDLE_DBC);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(columnCount, 3);
    bool sawBValue = false;
    for (SQLUSMALLINT column = 1; column <= columnCount; ++column) {
        std::memset(columnName, 0, sizeof(columnName));
        CHECK_ODBC_OK(SQLDescribeCol(
            stmt, column, reinterpret_cast<SQLCHAR*>(columnName), sizeof(columnName), &nameLength,
            &dataType, &columnSize, &decimalDigits, &nullable), stmt, SQL_HANDLE_STMT);
        if (std::strcmp(columnName, "b_value") == 0) {
            sawBValue = true;
            EXPECT_EQ(dataType, SQL_BIGINT);
        }
    }
    EXPECT_TRUE(sawBValue);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLSetConnectAttr(
        dbc, SQL_ATTR_CURRENT_CATALOG, (SQLPOINTER)"/local", SQL_NTS),
        dbc, SQL_HANDLE_DBC);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"DROP TABLE `/local/cat_a/prepared_catalog_metadata`", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"DROP TABLE `/local/cat_b/prepared_catalog_metadata`", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, RowCount) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    const bool legacyCounts = HasLegacyRowCounts(dbc);
    
    SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE IF EXISTS row_count_test", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"CREATE TABLE row_count_test (id Int32, value Int32, "
                  "INDEX by_value GLOBAL ON (value), PRIMARY KEY (id))",
        SQL_NTS), stmt, SQL_HANDLE_STMT);

    SQLLEN rowCount = -2;
    SQLSMALLINT resultColumns = -1;
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &resultColumns), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(resultColumns, 0);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, -1);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"UPSERT INTO row_count_test (id, value) VALUES (1, 10), (2, 20), (3, 30)",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLLEN diagRowCount = -2;
    CHECK_ODBC_OK(SQLGetDiagField(SQL_HANDLE_STMT, stmt, 0, SQL_DIAG_ROW_COUNT,
        &diagRowCount, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &resultColumns), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(resultColumns, 0);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, legacyCounts ? -1 : 3);
    EXPECT_EQ(diagRowCount, rowCount);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"UPDATE row_count_test SET value = value + 1 WHERE id <= 2",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, legacyCounts ? -1 : 2);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"DELETE FROM row_count_test WHERE id = 3",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, legacyCounts ? -1 : 1);
    SQLFreeStmt(stmt, SQL_CLOSE);

    EXPECT_EQ(SQLExecDirect(stmt,
        (SQLCHAR*)"DELETE FROM row_count_test WHERE id = 100",
        SQL_NTS), legacyCounts ? SQL_SUCCESS : SQL_NO_DATA);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, legacyCounts ? -1 : 0);
    SQLFreeStmt(stmt, SQL_CLOSE);

    EXPECT_EQ(SQLExecDirect(stmt,
        (SQLCHAR*)"UPDATE row_count_test SET value = 0 WHERE id = 100",
        SQL_NTS), legacyCounts ? SQL_SUCCESS : SQL_NO_DATA);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, legacyCounts ? -1 : 0);
    SQLFreeStmt(stmt, SQL_CLOSE);

    for (const char* query : {
            "UPDATE row_count_test SET value = 0 WHERE NOT(1 = 1)",
            "DELETE FROM row_count_test WHERE NOT(1 = 1)"}) {
        EXPECT_EQ(SQLExecDirect(stmt, (SQLCHAR*)query, SQL_NTS), SQL_NO_DATA);
        CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
        EXPECT_EQ(rowCount, 0);
        SQLFreeStmt(stmt, SQL_CLOSE);
    }

    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"PRAGMA TablePathPrefix = \"/local\";\n"
                  "UPDATE row_count_test SET value = value + 1 WHERE id = 1",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, legacyCounts ? -1 : 1);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLPrepare(stmt,
        (SQLCHAR*)"DECLARE $p1 AS Int32? /* nullable */;\n"
                  "UPDATE row_count_test SET value = value + 1 WHERE id = $p1",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLINTEGER nativeId = 2;
    SQLLEN nativeIdLength = 0;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
        0, 0, &nativeId, 0, &nativeIdLength), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, legacyCounts ? -1 : 1);
    SQLFreeStmt(stmt, SQL_RESET_PARAMS);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)
        "SELECT 11 AS first; "
        "UPDATE row_count_test SET value = value + 1 WHERE id = 1; "
        "SELECT 22 AS second, 23 AS third", SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &resultColumns), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(resultColumns, 1);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, -1); // Query-wide DML statistics do not describe this SELECT.
    CHECK_ODBC_OK(SQLMoreResults(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &resultColumns), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(resultColumns, 2); // The SDK supplies only SELECT results.
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, -1);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLINTEGER value = 0;
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_LONG, &value, sizeof(value), nullptr),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, 22);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);

    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)
        "UPDATE row_count_test SET value = value + 1 WHERE id = 1; "
        "UPDATE row_count_test SET value = value + 1 WHERE id = 1", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &resultColumns), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(resultColumns, 0);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, -1); // No per-statement counts are available for this batch.
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);

    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)
        "SELECT value FROM row_count_test WHERE id = 1", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_LONG, &value, sizeof(value), nullptr),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, 15); // All three batched updates executed exactly once.
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"SELECT * FROM row_count_test",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, -1);

    SQLFreeStmt(stmt, SQL_CLOSE);
    SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE row_count_test", SQL_NTS);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, ParameterArrays) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    const bool legacyCounts = HasLegacyRowCounts(dbc);

    SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE IF EXISTS row_count_param_test", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"CREATE TABLE row_count_param_test (id Int32, value Int32, PRIMARY KEY (id))",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLPrepare(stmt,
        (SQLCHAR*)"declare /* key */ $p1 as Int32;\n"
                  "DECLARE  $p2 AS Int32;\n"
                  "UPSERT INTO row_count_param_test (id, value) VALUES ($p1, $p2)",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLINTEGER ids[] = {1, 2, 3};
    SQLINTEGER values[] = {10, 20, 30};
    SQLLEN idLengths[] = {0, 0, 0};
    SQLLEN valueLengths[] = {0, 0, 0};
    SQLUSMALLINT operations[] = {SQL_ROW_SUCCESS_WITH_INFO, SQL_ROW_ERROR, SQL_ROW_ADDED};
    SQLUSMALLINT statuses[] = {SQL_PARAM_UNUSED, SQL_PARAM_UNUSED, SQL_PARAM_UNUSED};
    SQLULEN processed = 0;

    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_PARAMSET_SIZE,
        reinterpret_cast<SQLPOINTER>(3), 0), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_PARAM_OPERATION_PTR,
        operations, 0), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_PARAM_STATUS_PTR,
        statuses, 0), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_PARAMS_PROCESSED_PTR,
        &processed, 0), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
        0, 0, ids, 0, idLengths), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 2, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
        0, 0, values, 0, valueLengths), stmt, SQL_HANDLE_STMT);

    idLengths[2] = SQL_DATA_AT_EXEC;
    EXPECT_EQ(SQLExecute(stmt), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HYC00"));
    EXPECT_EQ(processed, 0);
    idLengths[2] = 0;
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    SQLLEN rowCount = -1;
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, legacyCounts ? -1 : 2);
    EXPECT_EQ(processed, 3);
    EXPECT_EQ(statuses[0], SQL_PARAM_SUCCESS);
    EXPECT_EQ(statuses[1], SQL_PARAM_UNUSED);
    EXPECT_EQ(statuses[2], SQL_PARAM_SUCCESS);

    SQLFreeStmt(stmt, SQL_CLOSE);
    SQLFreeStmt(stmt, SQL_RESET_PARAMS);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"DELETE FROM row_count_param_test WHERE id = ?", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    ids[2] = 100;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
        0, 0, ids, 0, idLengths), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, legacyCounts ? -1 : 1);
    EXPECT_EQ(processed, 3);
    EXPECT_EQ(statuses[0], SQL_PARAM_SUCCESS);
    EXPECT_EQ(statuses[1], SQL_PARAM_UNUSED);
    EXPECT_EQ(statuses[2], SQL_PARAM_SUCCESS);

    SQLFreeStmt(stmt, SQL_CLOSE);
    SQLFreeStmt(stmt, SQL_RESET_PARAMS);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)
        "SELECT CASE WHEN (? = 1) THEN 1.5 ELSE 2.5 END AS value", SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLSMALLINT type = SQL_UNKNOWN_TYPE;
    CHECK_ODBC_OK(SQLDescribeParam(stmt, 1, &type, nullptr, nullptr, nullptr), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(type, SQL_INTEGER);
    idLengths[2] = SQL_NULL_DATA;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, type,
        0, 0, ids, 0, idLengths), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLRowCount(stmt, &rowCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rowCount, -1);
    EXPECT_EQ(processed, 3);
    EXPECT_EQ(statuses[0], SQL_PARAM_SUCCESS);
    EXPECT_EQ(statuses[1], SQL_PARAM_UNUSED);
    EXPECT_EQ(statuses[2], SQL_PARAM_SUCCESS);
    SQLUINTEGER arraySelects = 0;
    ExpectInfo<SQLUINTEGER>(dbc, SQL_PARAM_ARRAY_ROW_COUNTS, SQL_PARC_NO_BATCH);
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_PARAM_ARRAY_SELECTS, &arraySelects, 0, nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(arraySelects, SQL_PAS_BATCH);
    for (double expected : {1.5, 2.5}) {
        ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
        double value = 0;
        CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_DOUBLE, &value, sizeof(value), nullptr), stmt, SQL_HANDLE_STMT);
        EXPECT_EQ(value, expected);
        EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
        EXPECT_EQ(SQLMoreResults(stmt), expected == 1.5 ? SQL_SUCCESS : SQL_NO_DATA);
    }

    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT ? + 0", SQL_NTS), stmt, SQL_HANDLE_STMT);
    operations[0] = SQL_PARAM_IGNORE;
    operations[1] = SQL_PARAM_PROCEED;
    char numbers[][8] = {"ignored", "1", "bad"};
    SQLLEN lengths[] = {SQL_DATA_AT_EXEC, SQL_NTS, SQL_NTS};
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_INTEGER,
        10, 0, numbers, sizeof(numbers[0]), lengths), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLExecute(stmt), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "22018"));
    EXPECT_EQ(statuses[0], SQL_PARAM_UNUSED);
    EXPECT_EQ(statuses[1], SQL_PARAM_SUCCESS);
    EXPECT_EQ(statuses[2], SQL_PARAM_ERROR);
    EXPECT_EQ(processed, 3);
    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_PARAM_OPERATION_PTR, nullptr, 0), stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_RESET_PARAMS);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE row_count_param_test", SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, PreparedInsertUsesPerSetParameterNullability) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    SQLExecDirect(stmt,
        (SQLCHAR*)"DROP TABLE IF EXISTS prepared_insert_nullability_test", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"CREATE TABLE prepared_insert_nullability_test ("
                  "id Int64 NOT NULL, name Utf8, uid Uuid, u Uint64, dt Datetime, j Json, PRIMARY KEY (id))",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);

    SQLHDESC app;
    SQLINTEGER placeholder = 0;
    CHECK_ODBC_OK(SQLGetStmtAttr(stmt, SQL_ATTR_APP_PARAM_DESC, &app, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetDescRec(app, 1, SQL_C_LONG, 0, 0, 0, 0, &placeholder, nullptr, nullptr), app, SQL_HANDLE_DESC);
    CHECK_ODBC_OK(SQLPrepare(stmt,
        (SQLCHAR*)"INSERT INTO prepared_insert_nullability_test (id, name) VALUES (?, ?)",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLSMALLINT idType = SQL_UNKNOWN_TYPE, nameType = SQL_UNKNOWN_TYPE, nullable = SQL_NULLABLE_UNKNOWN;
    CHECK_ODBC_OK(SQLDescribeParam(stmt, 1, &idType, nullptr, nullptr, &nullable), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(idType, SQL_BIGINT);
    EXPECT_EQ(nullable, SQL_NO_NULLS);
    CHECK_ODBC_OK(SQLDescribeParam(stmt, 2, &nameType, nullptr, nullptr, &nullable), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(nameType, SQL_VARCHAR);
    EXPECT_EQ(nullable, SQL_NULLABLE);
    SQLHDESC imp;
    CHECK_ODBC_OK(SQLGetStmtAttr(stmt, SQL_ATTR_IMP_PARAM_DESC, &imp, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetDescField(imp, 1, SQL_DESC_NAME, (SQLPOINTER)"id", SQL_NTS), imp, SQL_HANDLE_DESC);
    CHECK_ODBC_OK(SQLCopyDesc(imp, imp), imp, SQL_HANDLE_DESC);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)
        "INSERT INTO prepared_insert_nullability_test (name, id) VALUES (?, ?)", SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLDescribeParam(stmt, 1, &nameType, nullptr, nullptr, nullptr), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(nameType, SQL_VARCHAR);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)
        "INSERT INTO prepared_insert_nullability_test (id, uid, u, dt, j) VALUES (1, ?, ?, ?, ?)",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLSMALLINT inferredType = 0;
    ASSERT_EQ(SQLDescribeParam(stmt, 2, &inferredType, nullptr, nullptr, nullptr), SQL_SUCCESS);
    EXPECT_EQ(inferredType, SQL_BIGINT);
    ASSERT_EQ(SQLDescribeParam(stmt, 1, &inferredType, nullptr, nullptr, nullptr), SQL_SUCCESS);
    EXPECT_EQ(inferredType, SQL_GUID);
    ASSERT_EQ(SQLDescribeParam(stmt, 3, &inferredType, nullptr, nullptr, nullptr), SQL_SUCCESS);
    EXPECT_EQ(inferredType, SQL_TYPE_TIMESTAMP);
    EXPECT_EQ(SQLDescribeParam(stmt, 4, &inferredType, nullptr, nullptr, nullptr), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HYC00"));
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)
        "UPSERT INTO prepared_insert_nullability_test (id, u) VALUES (10, ?)", SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLDescribeParam(stmt, 1, &inferredType, nullptr, nullptr, nullptr), SQL_SUCCESS);
    char maximum[] = "18446744073709551615";
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, inferredType, 20, 0,
                                  maximum, sizeof(maximum), nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLFreeStmt(stmt, SQL_RESET_PARAMS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)
        "SELECT $p1 AS value FROM prepared_insert_nullability_test WHERE u = $p1", SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLDescribeParam(stmt, 1, &inferredType, nullptr, nullptr, nullptr), stmt, SQL_HANDLE_STMT);
    SQLLEN unsignedResult = 0;
    CHECK_ODBC_OK(SQLColAttribute(stmt, 1, SQL_DESC_UNSIGNED, nullptr, 0, nullptr, &unsignedResult),
        stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(unsignedResult, SQL_TRUE);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)
        "INSERT INTO prepared_insert_nullability_test (id, name) VALUES (?, ?)", SQL_NTS), stmt, SQL_HANDLE_STMT);
    char ids[][2] = {"1", "2"};
    char names[][16] = {"alpha", "ignored"};
    SQLLEN idLengths[] = {1, 1};
    SQLLEN nameLengths[] = {5, SQL_NULL_DATA};
    SQLUSMALLINT statuses[] = {SQL_PARAM_UNUSED, SQL_PARAM_UNUSED};
    SQLULEN processed = 0;

    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_PARAMSET_SIZE,
        reinterpret_cast<SQLPOINTER>(2), 0), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_PARAM_STATUS_PTR,
        statuses, 0), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_PARAMS_PROCESSED_PTR,
        &processed, 0), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT,
        SQL_C_CHAR, idType, 19, 0, ids, sizeof(ids[0]), idLengths),
        stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 2, SQL_PARAM_INPUT,
        SQL_C_CHAR, nameType, 16, 0, names, sizeof(names[0]), nameLengths),
        stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(processed, 2);
    EXPECT_EQ(statuses[0], SQL_PARAM_SUCCESS);
    EXPECT_EQ(statuses[1], SQL_PARAM_SUCCESS);
    SQLFreeStmt(stmt, SQL_RESET_PARAMS);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"SELECT id, name, u FROM prepared_insert_nullability_test ORDER BY id",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLBIGINT id = 0;
    char name[16] = {};
    SQLLEN indicator = 0;
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_SBIGINT, &id, sizeof(id), &indicator),
        stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(id, 1);
    CHECK_ODBC_OK(SQLGetData(stmt, 2, SQL_C_CHAR, name, sizeof(name), &indicator),
        stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(name, "alpha");

    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_SBIGINT, &id, sizeof(id), &indicator),
        stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(id, 2);
    CHECK_ODBC_OK(SQLGetData(stmt, 2, SQL_C_CHAR, name, sizeof(name), &indicator),
        stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(indicator, SQL_NULL_DATA);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    char actual[sizeof(maximum)]{};
    ASSERT_EQ(SQLGetData(stmt, 3, SQL_C_CHAR, actual, sizeof(actual), &indicator), SQL_SUCCESS);
    EXPECT_STREQ(actual, maximum);
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"DROP TABLE prepared_insert_nullability_test", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, AttrQueryTimeout) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    
    SQLUINTEGER timeoutSec = 1;
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_QUERY_TIMEOUT, (SQLPOINTER)(uintptr_t)timeoutSec, 0),
                  stmt, SQL_HANDLE_STMT);
    
    SQLCHAR longQuery[] =
        "SELECT COUNT(*) FROM AS_TABLE(ListMap(ListFromRange(1u, 100000000u), ($x)->(AsStruct($x AS v))))";
    ASSERT_EQ(SQLExecDirect(stmt, longQuery, SQL_NTS), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HYT00"));
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, AttrMaxRows) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE IF EXISTS test_max_rows", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"CREATE TABLE test_max_rows (id Int32, PRIMARY KEY (id))", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"UPSERT INTO test_max_rows (id) VALUES (1), (2)", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    const SQLULEN maxRows = 1;
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_MAX_ROWS, (SQLPOINTER)(uintptr_t)maxRows, 0),
                  stmt, SQL_HANDLE_STMT);
    SQLULEN maxRowsOut;
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_MAX_ROWS, &maxRowsOut, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(maxRowsOut, maxRows);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)
        "SELECT id FROM test_max_rows ORDER BY id DESC; SELECT id FROM test_max_rows ORDER BY id", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    for (SQLINTEGER expected : {2, 1}) {
        ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
        SQLINTEGER id = 0;
        ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_SLONG, &id, sizeof(id), nullptr), SQL_SUCCESS);
        EXPECT_EQ(id, expected);
        ASSERT_EQ(SQLFetch(stmt), SQL_NO_DATA);
        EXPECT_EQ(SQLMoreResults(stmt), expected == 2 ? SQL_SUCCESS : SQL_NO_DATA);
    }
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, AttrNoScan) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQLCHAR selectEscapeFnQuery[] = "SELECT {fn ABS(-12)} AS value";
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_OFF, 0),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLPrepare(stmt, selectEscapeFnQuery, SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLSMALLINT columnCount = 0;
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columnCount, 1);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_ON, 0),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLNumResultCols(stmt, &columnCount), SQL_ERROR);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_OFF, 0),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(columnCount, 1);
    CHECK_ODBC_OK(SQLExecDirect(stmt, selectEscapeFnQuery, SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLINTEGER valueInt = 0;
    SQLLEN valueInd = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &valueInt, 0, &valueInd), SQL_SUCCESS);
    ASSERT_EQ(valueInt, 12);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_ON, 0),
                  stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLExecDirect(stmt, selectEscapeFnQuery, SQL_NTS), SQL_ERROR);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, AttrNoScanParameterCount) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQLCHAR query[] = "SELECT {fn CONVERT(?, SQL_INTEGER)} + ? AS value";
    const auto setNoScan = [&](SQLULEN mode) {
        return SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN, reinterpret_cast<SQLPOINTER>(mode), 0);
    };
    SQLSMALLINT count = 0;
    CHECK_ODBC_OK(setNoScan(SQL_NOSCAN_ON), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLPrepare(stmt, query, SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumParams(stmt, &count), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(count, 1);

    CHECK_ODBC_OK(setNoScan(SQL_NOSCAN_OFF), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumParams(stmt, &count), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(count, 2);
    SQLINTEGER values[] = {7, 5};
    for (SQLUSMALLINT number = 1; number <= 2; ++number) {
        CHECK_ODBC_OK(SQLBindParameter(stmt, number, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                                       0, 0, &values[number - 1], 0, nullptr), stmt, SQL_HANDLE_STMT);
    }

    CHECK_ODBC_OK(setNoScan(SQL_NOSCAN_ON), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumParams(stmt, &count), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(count, 1);
    SQLSMALLINT nullable = SQL_NULLABLE_UNKNOWN;
    CHECK_ODBC_OK(SQLDescribeParam(stmt, 1, nullptr, nullptr, nullptr, &nullable), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(nullable, SQL_NULLABLE);
    CHECK_ODBC_OK(setNoScan(SQL_NOSCAN_OFF), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLNumParams(stmt, &count), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(count, 2);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLINTEGER result = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &result, sizeof(result), nullptr), SQL_SUCCESS);
    EXPECT_EQ(result, 12);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, EscapeSequenceConvert) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_OFF, 0),
                  stmt, SQL_HANDLE_STMT);
    
    SQLCHAR convertQuery[] = "SELECT {fn CONVERT(42, SQL_SMALLINT)} AS value";
    CHECK_ODBC_OK(SQLExecDirect(stmt, convertQuery, SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLSMALLINT valueSmall = 0;
    SQLLEN valueInd = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_SSHORT, &valueSmall, 0, &valueInd), SQL_SUCCESS);
    ASSERT_EQ(valueSmall, 42);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, EscapeSequenceDouble) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_OFF, 0),
                  stmt, SQL_HANDLE_STMT);
    
    SQLCHAR convertDoubleQuery[] = "SELECT {fn CONVERT(2.5, SQL_DOUBLE)} AS value";
    CHECK_ODBC_OK(SQLExecDirect(stmt, convertDoubleQuery, SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    double valueDouble = 0;
    SQLLEN valueInd = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_DOUBLE, &valueDouble, 0, &valueInd), SQL_SUCCESS);
    ASSERT_LT(std::fabs(valueDouble - 2.5), 1e-9);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, EscapeSequenceNested) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_OFF, 0),
                  stmt, SQL_HANDLE_STMT);
    
    SQLCHAR nestedFnQuery[] = "SELECT {fn {fn ABS(-10)}} AS value";
    CHECK_ODBC_OK(SQLExecDirect(stmt, nestedFnQuery, SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLINTEGER valueInt = 0;
    SQLLEN valueInd = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &valueInt, 0, &valueInd), SQL_SUCCESS);
    ASSERT_EQ(valueInt, 10);
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, EscapeSequenceString) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_OFF, 0),
                  stmt, SQL_HANDLE_STMT);
    
    SQLCHAR asciiLowerQuery[] = "SELECT {fn String::AsciiToLower('AbC'u)} AS value";
    CHECK_ODBC_OK(SQLExecDirect(stmt, asciiLowerQuery, SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    char buf[32] = {};
    SQLLEN valueInd = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_CHAR, buf, sizeof(buf), &valueInd), SQL_SUCCESS);
    ASSERT_STREQ(buf, "616263");
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, EscapeSequenceDate) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_OFF, 0),
                  stmt, SQL_HANDLE_STMT);
    
    SQLCHAR dateQuery[] = "SELECT {d '2024-06-15'} AS value, {d '1969-12-31'} AS historical";
    CHECK_ODBC_OK(SQLExecDirect(stmt, dateQuery, SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    char buf[32] = {};
    SQLLEN valueInd = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_CHAR, buf, sizeof(buf), &valueInd), SQL_SUCCESS);
    ASSERT_STREQ(buf, "2024-06-15");
    ASSERT_EQ(SQLGetData(stmt, 2, SQL_C_CHAR, buf, sizeof(buf), &valueInd), SQL_SUCCESS);
    ASSERT_STREQ(buf, "1969-12-31");
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, EscapeSequenceTimestamp) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_NOSCAN, (SQLPOINTER)SQL_NOSCAN_OFF, 0),
                  stmt, SQL_HANDLE_STMT);
    
    SQLCHAR tsQuery[] = "SELECT {ts '2024-06-15 14:30:00'} AS value";
    CHECK_ODBC_OK(SQLExecDirect(stmt, tsQuery, SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    char buf[64] = {};
    SQLLEN valueInd = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_CHAR, buf, sizeof(buf), &valueInd), SQL_SUCCESS);
    ASSERT_STREQ(buf, "2024-06-15 14:30:00");
    
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, CurrentUtcTimestampConversion) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    SQLExecDirect(stmt,
        (SQLCHAR*)"DROP TABLE IF EXISTS test_current_timestamp_conversion", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"CREATE TABLE test_current_timestamp_conversion ("
                  "id Int32, value Timestamp, PRIMARY KEY (id))", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"INSERT INTO test_current_timestamp_conversion (id, value) "
                  "VALUES (1, CurrentUtcTimestamp())", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"SELECT id, value FROM test_current_timestamp_conversion WHERE id = 1", SQL_NTS),
        stmt, SQL_HANDLE_STMT);

    SQLCHAR columnName[32] = {};
    SQLSMALLINT nameLength = 0;
    SQLSMALLINT dataType = 0;
    SQLULEN columnSize = 0;
    SQLSMALLINT decimalDigits = 0;
    SQLSMALLINT nullable = 0;
    CHECK_ODBC_OK(SQLDescribeCol(stmt, 2, columnName, sizeof(columnName), &nameLength,
                                &dataType, &columnSize, &decimalDigits, &nullable),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(dataType, SQL_TYPE_TIMESTAMP);

    SQL_TIMESTAMP_STRUCT value{};
    SQLLEN indicator = 0;
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLGetData(stmt, 2, SQL_C_TIMESTAMP, &value, 0, &indicator),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(indicator, static_cast<SQLLEN>(sizeof(value)));
    EXPECT_GE(value.year, 2026);
    EXPECT_GE(value.month, 1);
    EXPECT_LE(value.month, 12);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, NumericOutOfRange) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"SELECT CAST(3000000000 AS Uint64) AS v", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLINTEGER value = 0;
    SQLLEN indicator = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &value, sizeof(value), &indicator), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "22003"));
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, UpsertAutocommitPersist) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE IF EXISTS test_upsert_persist", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"CREATE TABLE test_upsert_persist (id Int32, val Int32, PRIMARY KEY (id))", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"UPSERT INTO test_upsert_persist (id, val) VALUES (1, 42)", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"SELECT val FROM test_upsert_persist WHERE id = 1", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLINTEGER val = 0;
    SQLLEN ind = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &val, sizeof(val), &ind), SQL_SUCCESS);
    ASSERT_EQ(val, 42);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, SqlCBit) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT true AS b", SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    char bitVal = 0;
    SQLLEN ind = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_BIT, &bitVal, sizeof(bitVal), &ind), SQL_SUCCESS);
    ASSERT_EQ(bitVal, 1);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT false AS b", SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_BIT, &bitVal, sizeof(bitVal), &ind), SQL_SUCCESS);
    ASSERT_EQ(bitVal, 0);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, CoreBoundTypeConversions) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
#ifdef ODBC_TEST_IODBC
    AllocEnv(&env);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc), SQL_SUCCESS);
    const SQLRETURN connectRc = SQLDriverConnect(
        dbc, nullptr,
        reinterpret_cast<SQLCHAR*>(const_cast<char*>(kIodbcWideInteropConnStr)), SQL_NTS,
        nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT);
    CHECK_ODBC_OK(connectRc, dbc, SQL_HANDLE_DBC);
#else
    AllocEnvAndConnect(&env, &dbc);
#endif
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                                (SQLPOINTER)SQL_CURSOR_STATIC, 0),
                  stmt, SQL_HANDLE_STMT);
    SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE IF EXISTS test_bound_types", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    // Keep this server-backed test on YDB's default decimal shape, which does
    // not require support for non-default parameterized decimals.
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"CREATE TABLE test_bound_types ("
                  "id Int32, u64 Uint64, text Utf8, bytes String, d Date, "
                  "tm Datetime, ts Timestamp, dec Decimal(22, 9), PRIMARY KEY (id))",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLPrepare(stmt,
        (SQLCHAR*)"INSERT INTO test_bound_types "
                  "(id, u64, text, bytes, d, tm, ts, dec) VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
        SQL_NTS), stmt, SQL_HANDLE_STMT);

    SQLINTEGER id = 1;
    SQLUBIGINT u64 = std::numeric_limits<SQLUBIGINT>::max();
    SQLWCHAR text[] = {'Y', 'D', 'B', 0};
    char bytes[] = {'a', '\0', 'b', 'c'};
    SQL_DATE_STRUCT date{2024, 6, 15};
    SQL_TIME_STRUCT time{14, 30, 20};
    SQL_TIMESTAMP_STRUCT timestamp{2024, 6, 15, 14, 30, 20, 123456000};
    SQLDOUBLE decimal = 123.456;
    SQLLEN textLength = SQL_NTS;
    SQLLEN bytesLength = sizeof(bytes);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
                                   0, 0, &id, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 2, SQL_PARAM_INPUT, SQL_C_UBIGINT, SQL_BIGINT,
                                   0, 0, &u64, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 3, SQL_PARAM_INPUT, SQL_C_WCHAR, SQL_WVARCHAR,
                                   3, 0, text, sizeof(text), &textLength), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 4, SQL_PARAM_INPUT, SQL_C_BINARY, SQL_VARBINARY,
                                   sizeof(bytes), 0, bytes, sizeof(bytes), &bytesLength), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 5, SQL_PARAM_INPUT, SQL_C_TYPE_DATE, SQL_TYPE_DATE,
                                   0, 0, &date, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 6, SQL_PARAM_INPUT, SQL_C_TYPE_TIME, SQL_TYPE_TIME,
                                   0, 0, &time, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 7, SQL_PARAM_INPUT, SQL_C_TYPE_TIMESTAMP, SQL_TYPE_TIMESTAMP,
                                   0, 0, &timestamp, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 8, SQL_PARAM_INPUT, SQL_C_DOUBLE, SQL_DECIMAL,
                                   0, 0, &decimal, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_RESET_PARAMS);
    SQLFreeStmt(stmt, SQL_CLOSE);

    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"SELECT u64, text, bytes, d, tm, ts, dec, dec AS dec_text "
                  "FROM test_bound_types WHERE id = 1",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLCHAR columnName[32] = {};
    SQLSMALLINT nameLength = 0;
    SQLSMALLINT describedType = 0;
    SQLULEN columnSize = 0;
    SQLSMALLINT decimalDigits = 0;
    SQLSMALLINT nullable = 0;
    CHECK_ODBC_OK(SQLDescribeCol(stmt, 5, columnName, sizeof(columnName), &nameLength,
                                &describedType, &columnSize, &decimalDigits, &nullable),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(describedType, SQL_TYPE_TIMESTAMP);
    EXPECT_EQ(columnSize, 19);
    EXPECT_EQ(decimalDigits, 0);
    CHECK_ODBC_OK(SQLDescribeCol(stmt, 6, columnName, sizeof(columnName), &nameLength,
                                &describedType, &columnSize, &decimalDigits, &nullable),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(describedType, SQL_TYPE_TIMESTAMP);
    EXPECT_EQ(decimalDigits, 6);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLUBIGINT fetchedU64 = 0;
    SQLWCHAR fetchedText[4] = {};
    char fetchedBytes[4] = {};
    SQL_DATE_STRUCT fetchedDate{};
    SQL_TIME_STRUCT fetchedTime{};
    SQL_TIMESTAMP_STRUCT fetchedTimestamp{};
    SQLDOUBLE fetchedDecimal = 0;
    char fetchedDecimalText[32] = {};
    SQLLEN indicator = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_UBIGINT, &fetchedU64, sizeof(fetchedU64), &indicator), SQL_SUCCESS);
    ASSERT_EQ(SQLGetData(stmt, 2, SQL_C_WCHAR, fetchedText, sizeof(fetchedText), &indicator), SQL_SUCCESS);
    ASSERT_EQ(SQLGetData(stmt, 3, SQL_C_BINARY, fetchedBytes, sizeof(fetchedBytes), &indicator), SQL_SUCCESS);
    EXPECT_EQ(indicator, static_cast<SQLLEN>(sizeof(bytes)));
    ASSERT_EQ(SQLGetData(stmt, 4, SQL_C_TYPE_DATE, &fetchedDate, sizeof(fetchedDate), &indicator), SQL_SUCCESS);
    ASSERT_EQ(SQLGetData(stmt, 5, SQL_C_TYPE_TIME, &fetchedTime, sizeof(fetchedTime), &indicator), SQL_SUCCESS);
    ASSERT_EQ(SQLGetData(stmt, 6, SQL_C_TYPE_TIMESTAMP, &fetchedTimestamp, sizeof(fetchedTimestamp), &indicator), SQL_SUCCESS);
    ASSERT_EQ(SQLGetData(stmt, 7, SQL_C_DOUBLE, &fetchedDecimal, sizeof(fetchedDecimal), &indicator), SQL_SUCCESS);
    ASSERT_EQ(SQLGetData(stmt, 8, SQL_C_CHAR, fetchedDecimalText, sizeof(fetchedDecimalText), &indicator), SQL_SUCCESS);

    EXPECT_EQ(fetchedU64, u64);
    EXPECT_EQ(fetchedText[0], 'Y');
    EXPECT_EQ(fetchedText[1], 'D');
    EXPECT_EQ(fetchedText[2], 'B');
    EXPECT_EQ(std::memcmp(fetchedBytes, bytes, sizeof(bytes)), 0);
    EXPECT_EQ(fetchedDate.year, date.year);
    EXPECT_EQ(fetchedDate.month, date.month);
    EXPECT_EQ(fetchedDate.day, date.day);
    EXPECT_EQ(fetchedTime.hour, time.hour);
    EXPECT_EQ(fetchedTime.minute, time.minute);
    EXPECT_EQ(fetchedTime.second, time.second);
    EXPECT_EQ(fetchedTimestamp.fraction, timestamp.fraction);
    EXPECT_NEAR(fetchedDecimal, decimal, 1e-9);
    EXPECT_STREQ(fetchedDecimalText, "123.456000000");

    ExpectInfo<SQLUINTEGER>(dbc, SQL_CURSOR_SENSITIVITY, SQL_INSENSITIVE);
    SQLHSTMT writer;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &writer), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExecDirect(writer, (SQLCHAR*)
        "UPDATE test_bound_types SET dec = CAST(999 AS Decimal(22, 9)) WHERE id = 1", SQL_NTS),
        writer, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(writer, (SQLCHAR*)"SELECT dec FROM test_bound_types WHERE id = 1", SQL_NTS),
        writer, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(writer), SQL_SUCCESS);
    SQLDOUBLE updatedDecimal = 0;
    CHECK_ODBC_OK(SQLGetData(writer, 1, SQL_C_DOUBLE, &updatedDecimal, sizeof(updatedDecimal), nullptr),
        writer, SQL_HANDLE_STMT);
    EXPECT_EQ(updatedDecimal, 999);
    SQLFreeHandle(SQL_HANDLE_STMT, writer);

    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_FIRST, 0), SQL_SUCCESS);
    std::memset(fetchedBytes, 0, sizeof(fetchedBytes));
    fetchedDecimal = 0;
    ASSERT_EQ(SQLGetData(stmt, 3, SQL_C_BINARY, fetchedBytes, sizeof(fetchedBytes), &indicator), SQL_SUCCESS);
    ASSERT_EQ(SQLGetData(stmt, 7, SQL_C_DOUBLE, &fetchedDecimal, sizeof(fetchedDecimal), &indicator), SQL_SUCCESS);
    EXPECT_EQ(std::memcmp(fetchedBytes, bytes, sizeof(bytes)), 0);
    EXPECT_NEAR(fetchedDecimal, decimal, 1e-9);
    SQLINTEGER integral = 0;
    EXPECT_EQ(SQLGetData(stmt, 8, SQL_C_LONG, &integral, sizeof(integral), &indicator), SQL_SUCCESS_WITH_INFO);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "01S07"));
    EXPECT_EQ(integral, 123);

    CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    SQLCHAR parameterQuery[] = "SELECT id FROM test_bound_types WHERE u64 = ?";
    CHECK_ODBC_OK(SQLPrepare(stmt, parameterQuery, SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLSMALLINT parameterType = 0;
    SQLULEN parameterSize = 0;
    CHECK_ODBC_OK(SQLDescribeParam(stmt, 1, &parameterType, &parameterSize, nullptr, nullptr), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(parameterType, SQL_BIGINT);
    EXPECT_EQ(parameterSize, 20);
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_DEFAULT, SQL_BIGINT,
                                  parameterSize, 0, &u64, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, CursorAttributesAndCapabilities) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    ExpectInfo<SQLUINTEGER>(dbc, SQL_FORWARD_ONLY_CURSOR_ATTRIBUTES1, SQL_CA1_NEXT);
    ExpectInfo<SQLUINTEGER>(dbc, SQL_FORWARD_ONLY_CURSOR_ATTRIBUTES2, SQL_CA2_READ_ONLY_CONCURRENCY);

    SQLULEN value = 0;
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value, SQL_CURSOR_FORWARD_ONLY);
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_CURSOR_SCROLLABLE, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value, SQL_NONSCROLLABLE);
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_CONCURRENCY, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value, SQL_CONCUR_READ_ONLY);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_CONCURRENCY,
                                (SQLPOINTER)SQL_CONCUR_READ_ONLY, 0),
                  stmt, SQL_HANDLE_STMT);

    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLFetchScroll(stmt, SQL_FETCH_PRIOR, 0), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HY106"));
    CHECK_ODBC_OK(SQLFreeStmt(stmt, SQL_CLOSE), stmt, SQL_HANDLE_STMT);

    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_SCROLLABLE,
                                (SQLPOINTER)SQL_SCROLLABLE, 0),
                  stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_CURSOR_SCROLLABLE, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value, SQL_SCROLLABLE);
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value, SQL_CURSOR_STATIC);

    EXPECT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_CONCURRENCY,
                             (SQLPOINTER)SQL_CONCUR_VALUES, 0),
              SQL_SUCCESS_WITH_INFO);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "01S02"));
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_CONCURRENCY, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value, SQL_CONCUR_READ_ONLY);

    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                                (SQLPOINTER)SQL_CURSOR_FORWARD_ONLY, 0),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                             (SQLPOINTER)SQL_CURSOR_KEYSET_DRIVEN, 0),
              SQL_SUCCESS_WITH_INFO);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "01S02"));
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE, &value, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(value, SQL_CURSOR_STATIC);

    SQLUINTEGER info = 0;
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_STATIC_CURSOR_ATTRIBUTES1, &info, 0, nullptr),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(info & (SQL_CA1_NEXT | SQL_CA1_ABSOLUTE | SQL_CA1_RELATIVE),
              SQL_CA1_NEXT | SQL_CA1_ABSOLUTE | SQL_CA1_RELATIVE);
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_SCROLL_OPTIONS, &info, 0, nullptr),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(info & (SQL_SO_FORWARD_ONLY | SQL_SO_STATIC),
              SQL_SO_FORWARD_ONLY | SQL_SO_STATIC);
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_SCROLL_CONCURRENCY, &info, 0, nullptr),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(info & SQL_SCCO_READ_ONLY, SQL_SCCO_READ_ONLY);
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_STATIC_CURSOR_ATTRIBUTES2, &info, 0, nullptr),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(info, SQL_CA2_READ_ONLY_CONCURRENCY | SQL_CA2_MAX_ROWS_SELECT | SQL_CA2_MAX_ROWS_CATALOG);

    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                             (SQLPOINTER)SQL_CURSOR_FORWARD_ONLY, 0),
              SQL_ERROR);
    const std::string cursorTypeError = GetOdbcError(stmt, SQL_HANDLE_STMT);
    EXPECT_TRUE(SqlStatePrefix(cursorTypeError, "24000")) << cursorTypeError;
    EXPECT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_CONCURRENCY,
                             (SQLPOINTER)SQL_CONCUR_READ_ONLY, 0),
              SQL_ERROR);
    const std::string concurrencyError = GetOdbcError(stmt, SQL_HANDLE_STMT);
    EXPECT_TRUE(SqlStatePrefix(concurrencyError, "24000")) << concurrencyError;
    CHECK_ODBC_OK(SQLFreeStmt(stmt, SQL_CLOSE), stmt, SQL_HANDLE_STMT);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, ForwardCursorCapsRowsetReservationToAvailableRows) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    const SQLULEN rowArraySize = std::numeric_limits<SQLULEN>::max() / 2;
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_ARRAY_SIZE,
                                (SQLPOINTER)(uintptr_t)rowArraySize, 0),
                  stmt, SQL_HANDLE_STMT);

    SQLINTEGER value = 0;
    SQLLEN indicator = 0;
    SQLULEN fetched = 0;
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_ROWS_FETCHED_PTR, &fetched, 0),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindCol(stmt, 1, SQL_C_LONG, &value, 0, &indicator),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);

    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    EXPECT_EQ(fetched, 1);
    EXPECT_EQ(value, 1);
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, ExtendedFetchKeepsLegacyRowsetsSeparate) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    SQLUSMALLINT supported = SQL_FALSE;
    ASSERT_EQ(SQLGetFunctions(dbc, SQL_API_SQLEXTENDEDFETCH, &supported), SQL_SUCCESS);
    EXPECT_EQ(supported, SQL_TRUE);
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                            (SQLPOINTER)SQL_CURSOR_STATIC, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_ARRAY_SIZE, (SQLPOINTER)3, 0), SQL_SUCCESS);
    SQLULEN modernFetched = 99;
    SQLUSMALLINT modernStatuses[3] = {99, 99, 99};
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_ROWS_FETCHED_PTR, &modernFetched, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_STATUS_PTR, modernStatuses, 0), SQL_SUCCESS);
    constexpr size_t valueOffset = sizeof(SQLLEN) / sizeof(SQLINTEGER);
    SQLINTEGER values[3 + valueOffset] = {};
    SQLLEN indicators[4] = {};
    SQLULEN bindOffset = sizeof(SQLLEN);
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_BIND_OFFSET_PTR, &bindOffset, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLBindCol(stmt, 1, SQL_C_LONG, values, 0, indicators), SQL_SUCCESS);
    const auto query = (SQLCHAR*)"SELECT * FROM AS_TABLE(ListMap(ListFromRange(1, 4), "
                                 "($x) -> (AsStruct($x AS value)))) ORDER BY value";
    ASSERT_EQ(SQLExecDirect(stmt, query, SQL_NTS), SQL_SUCCESS);

    SQLULEN fetched = 99;
    SQLUSMALLINT statuses[2] = {99, 99};
    ASSERT_EQ(SQLExtendedFetch(stmt, SQL_FETCH_NEXT, 0, &fetched, statuses), SQL_SUCCESS);
    EXPECT_EQ(fetched, 1); // SQL_ROWSET_SIZE defaults to one, independently of the ARD.
    EXPECT_EQ(values[0], 1);
    EXPECT_EQ(values[valueOffset], 0);
    EXPECT_EQ(indicators[0], sizeof(SQLINTEGER));
    EXPECT_EQ(indicators[1], 0);
    EXPECT_EQ(statuses[0], SQL_ROW_SUCCESS);
    EXPECT_EQ(statuses[1], 99);
    EXPECT_EQ(modernFetched, 99);
    EXPECT_EQ(modernStatuses[0], 99);

    ASSERT_EQ(SQLSetStmtOption(stmt, SQL_ROWSET_SIZE, 2), SQL_SUCCESS);
    EXPECT_EQ(SQLSetStmtOption(stmt, SQL_ROWSET_SIZE, 0), SQL_ERROR);
    SQLULEN size = 0;
    ASSERT_EQ(SQLGetStmtOption(stmt, SQL_ROWSET_SIZE, &size), SQL_SUCCESS);
    EXPECT_EQ(size, 2);
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_ROW_ARRAY_SIZE, &size, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(size, 3);
    SQLHDESC ard = SQL_NULL_HDESC;
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_APP_ROW_DESC, &ard, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLSetDescField(ard, 0, SQL_DESC_BIND_OFFSET_PTR, &bindOffset, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLExtendedFetch(stmt, SQL_FETCH_ABSOLUTE, 2, &fetched, statuses), SQL_SUCCESS);
    EXPECT_EQ(fetched, 2);
    EXPECT_EQ(values[0], 2);
    EXPECT_EQ(values[1], 3);
    EXPECT_EQ(indicators[1], sizeof(SQLINTEGER));
    EXPECT_EQ(indicators[2], 0);
    EXPECT_EQ(statuses[1], SQL_ROW_SUCCESS);
    SQLINTEGER unsupported = 0;
    EXPECT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &unsupported, 0, nullptr), SQL_ERROR);
    EXPECT_EQ(SQLExtendedFetch(stmt, SQL_FETCH_NEXT, 0, &fetched, statuses), SQL_NO_DATA);
    EXPECT_EQ(fetched, 0);
    EXPECT_EQ(statuses[0], SQL_ROW_NOROW);
    EXPECT_EQ(statuses[1], SQL_ROW_NOROW);
    EXPECT_EQ(modernFetched, 99);
    EXPECT_EQ(modernStatuses[1], 99);

    ASSERT_EQ(SQLFreeStmt(stmt, SQL_CLOSE), SQL_SUCCESS);
    ASSERT_EQ(SQLExecDirect(stmt, query, SQL_NTS), SQL_SUCCESS);
    values[0] = 99;
    indicators[0] = 99;
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    EXPECT_EQ(modernFetched, 3);
    EXPECT_EQ(modernStatuses[2], SQL_ROW_SUCCESS);
    EXPECT_EQ(values[0], 99);
    EXPECT_EQ(indicators[0], 99);
    EXPECT_EQ(values[valueOffset], 1);
    EXPECT_EQ(values[valueOffset + 1], 2);
    EXPECT_EQ(values[valueOffset + 2], 3);
    EXPECT_EQ(indicators[3], sizeof(SQLINTEGER));

    ASSERT_EQ(SQLFreeStmt(stmt, SQL_CLOSE), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_BIND_OFFSET_PTR, nullptr, 0), SQL_SUCCESS);
    SQLSCHAR smallValues[2] = {};
    ASSERT_EQ(SQLBindCol(stmt, 1, SQL_C_STINYINT, smallValues, 0, indicators), SQL_SUCCESS);
    ASSERT_EQ(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 128", SQL_NTS), SQL_SUCCESS);
    EXPECT_EQ(SQLExtendedFetch(stmt, SQL_FETCH_NEXT, 0, &fetched, statuses), SQL_SUCCESS_WITH_INFO);
    EXPECT_EQ(fetched, 1);
    EXPECT_EQ(statuses[0], SQL_ROW_ERROR);
    EXPECT_EQ(statuses[1], SQL_ROW_NOROW);
    bool rowError = false;
    SQLCHAR state[6] = {};
    for (SQLSMALLINT record = 1; SQL_SUCCEEDED(SQLGetDiagRec(
            SQL_HANDLE_STMT, stmt, record, state, nullptr, nullptr, 0, nullptr)); ++record) {
        rowError |= std::strcmp((char*)state, "01S01") == 0;
    }
    EXPECT_TRUE(rowError);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, MixedRowsetPreservesResultsAndIndicators) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQLINTEGER values[2] = {};
    SQLLEN lengths[] = {-99, -99};
    SQLSCHAR small[2] = {};
    SQLUSMALLINT statuses[2] = {};
    SQLULEN fetched = 0;
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_ARRAY_SIZE, (SQLPOINTER)2, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_STATUS_PTR, statuses, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_ROWS_FETCHED_PTR, &fetched, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLBindCol(stmt, 1, SQL_C_DEFAULT, values, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLBindCol(stmt, 2, SQL_C_CHAR, nullptr, 0, lengths), SQL_SUCCESS);
    ASSERT_EQ(SQLBindCol(stmt, 3, SQL_C_STINYINT, small, 0, nullptr), SQL_SUCCESS);
    SQLCHAR query[] = "SELECT n, IF(n = 1, CAST('ok' AS Utf8), NULL) AS text, n AS again "
                      "FROM AS_TABLE([<|n:1|>, <|n:128|>]) ORDER BY n";
    ASSERT_EQ(SQLExecDirect(stmt, query, SQL_NTS), SQL_SUCCESS) << GetOdbcError(stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS_WITH_INFO) << GetOdbcError(stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(fetched, 2);
    EXPECT_EQ(values[0], 1);
    EXPECT_EQ(values[1], 128);
    EXPECT_EQ(lengths[0], 2);
    EXPECT_EQ(lengths[1], SQL_NULL_DATA);
    EXPECT_EQ(small[0], 1);
    EXPECT_EQ(statuses[0], SQL_ROW_SUCCESS);
    EXPECT_EQ(statuses[1], SQL_ROW_ERROR);
    SQLLEN row = 0;
    SQLINTEGER column = 0;
    ASSERT_EQ(SQLGetDiagField(SQL_HANDLE_STMT, stmt, 1, SQL_DIAG_ROW_NUMBER, &row, 0, nullptr), SQL_SUCCESS);
    ASSERT_EQ(SQLGetDiagField(SQL_HANDLE_STMT, stmt, 1, SQL_DIAG_COLUMN_NUMBER, &column, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(row, 2);
    EXPECT_EQ(column, 3);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "22003"));
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, StaticCursorScrollsRowsets) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    ExpectInfo<SQLUINTEGER>(dbc, SQL_FETCH_DIRECTION,
        SQL_FD_FETCH_NEXT | SQL_FD_FETCH_FIRST | SQL_FD_FETCH_LAST | SQL_FD_FETCH_PRIOR
        | SQL_FD_FETCH_ABSOLUTE | SQL_FD_FETCH_RELATIVE);

    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                                (SQLPOINTER)SQL_CURSOR_STATIC, 0),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_ARRAY_SIZE,
                                (SQLPOINTER)(uintptr_t)3, 0),
                  stmt, SQL_HANDLE_STMT);

    SQLINTEGER values[3] = {};
    SQLLEN indicators[3] = {};
    SQLUSMALLINT statuses[3] = {};
    SQLULEN fetched = 0;
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_STATUS_PTR, statuses, 0),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_ROWS_FETCHED_PTR, &fetched, 0),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindCol(stmt, 1, SQL_C_LONG, values, 0, indicators),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"SELECT * FROM AS_TABLE(ListMap(ListFromRange(1, 8), "
                  "($x) -> (AsStruct($x AS value)))) ORDER BY value",
        SQL_NTS), stmt, SQL_HANDLE_STMT);

    SQLULEN rowNumber = 0;
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_NEXT, 0), SQL_SUCCESS);
    EXPECT_EQ(fetched, 3);
    EXPECT_EQ(values[0], 1);
    EXPECT_EQ(values[1], 2);
    EXPECT_EQ(values[2], 3);
    EXPECT_EQ(statuses[0], SQL_ROW_SUCCESS);
    EXPECT_EQ(statuses[1], SQL_ROW_SUCCESS);
    EXPECT_EQ(statuses[2], SQL_ROW_SUCCESS);
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_ROW_NUMBER, &rowNumber, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(rowNumber, 1);
    SQLINTEGER current = 0;
    SQLLEN currentIndicator = 0;
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &current, 0, &currentIndicator), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HYC00"));

    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_ARRAY_SIZE,
                                (SQLPOINTER)(uintptr_t)2, 0),
                  stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_NEXT, 0), SQL_SUCCESS);
    EXPECT_EQ(fetched, 2);
    EXPECT_EQ(values[0], 4);
    EXPECT_EQ(values[1], 5);
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_ROW_NUMBER, &rowNumber, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(rowNumber, 4);

    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_PRIOR, 0), SQL_SUCCESS);
    EXPECT_EQ(values[0], 2);
    EXPECT_EQ(values[1], 3);

    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_FIRST, 0), SQL_SUCCESS);
    EXPECT_EQ(values[0], 1);
    EXPECT_EQ(values[1], 2);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_RELATIVE, 3), SQL_SUCCESS);
    EXPECT_EQ(values[0], 4);
    EXPECT_EQ(values[1], 5);

    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_LAST, 0), SQL_SUCCESS);
    EXPECT_EQ(values[0], 6);
    EXPECT_EQ(values[1], 7);
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_ROW_NUMBER, &rowNumber, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(rowNumber, 6);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_ABSOLUTE, -3), SQL_SUCCESS);
    EXPECT_EQ(values[0], 5);
    EXPECT_EQ(values[1], 6);

    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_ABSOLUTE, 0), SQL_NO_DATA);
    EXPECT_EQ(fetched, 0);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_NEXT, 0), SQL_SUCCESS);
    EXPECT_EQ(values[0], 1);
    EXPECT_EQ(values[1], 2);

    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_ABSOLUTE, 100), SQL_NO_DATA);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_PRIOR, 0), SQL_SUCCESS);
    EXPECT_EQ(values[0], 6);
    EXPECT_EQ(values[1], 7);

    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_ABSOLUTE, 2), SQL_SUCCESS);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_PRIOR, 0), SQL_SUCCESS_WITH_INFO);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "01S06"));
    EXPECT_EQ(values[0], 1);
    EXPECT_EQ(values[1], 2);

    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_ABSOLUTE, 6), SQL_SUCCESS);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_RELATIVE, -6), SQL_NO_DATA);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_ABSOLUTE, 2), SQL_SUCCESS);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_RELATIVE, -2), SQL_SUCCESS_WITH_INFO);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "01S06"));
    EXPECT_EQ(values[0], 1);
    EXPECT_EQ(values[1], 2);

    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_ABSOLUTE, -1), SQL_SUCCESS);
    EXPECT_EQ(fetched, 1);
    EXPECT_EQ(values[0], 7);
    EXPECT_EQ(statuses[0], SQL_ROW_SUCCESS);
    EXPECT_EQ(statuses[1], SQL_ROW_NOROW);
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_ROW_NUMBER, &rowNumber, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(rowNumber, 7);
    ASSERT_EQ(SQLGetData(stmt, 1, SQL_C_LONG, &current, 0, &currentIndicator), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HYC00"));

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(StatementApi, StaticCursorHonorsMaxRows) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                                (SQLPOINTER)SQL_CURSOR_STATIC, 0),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_MAX_ROWS,
                                (SQLPOINTER)(uintptr_t)5, 0),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_ROW_ARRAY_SIZE,
                                (SQLPOINTER)(uintptr_t)3, 0),
                  stmt, SQL_HANDLE_STMT);

    SQLINTEGER values[3] = {};
    SQLLEN indicators[3] = {};
    SQLULEN fetched = 0;
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_ROWS_FETCHED_PTR, &fetched, 0),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindCol(stmt, 1, SQL_C_LONG, values, 0, indicators),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"SELECT * FROM AS_TABLE(ListMap(ListFromRange(1, 9), "
                  "($x) -> (AsStruct($x AS value)))) ORDER BY value",
        SQL_NTS), stmt, SQL_HANDLE_STMT);

    EXPECT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_MAX_ROWS, nullptr, 0), SQL_SUCCESS_WITH_INFO);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "01S02"));
    SQLULEN limit = 0;
    ASSERT_EQ(SQLGetStmtAttr(stmt, SQL_ATTR_MAX_ROWS, &limit, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(limit, 5);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_LAST, 0), SQL_SUCCESS);
    EXPECT_EQ(fetched, 3);
    EXPECT_EQ(values[0], 3);
    EXPECT_EQ(values[1], 4);
    EXPECT_EQ(values[2], 5);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_ABSOLUTE, 6), SQL_NO_DATA);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_FIRST, 0), SQL_SUCCESS);
    ASSERT_EQ(SQLFetchScroll(stmt, SQL_FETCH_NEXT, 0), SQL_SUCCESS);
    EXPECT_EQ(fetched, 2);
    EXPECT_EQ(values[0], 4);
    EXPECT_EQ(values[1], 5);

    CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLFreeStmt(stmt, SQL_UNBIND), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_MAX_ROWS, (SQLPOINTER)(uintptr_t)3, 0), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLTables(stmt, (SQLCHAR*)"", 0, (SQLCHAR*)"", 0, (SQLCHAR*)"", 0,
        (SQLCHAR*)SQL_ALL_TABLE_TYPES, SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    EXPECT_EQ(fetched, 3);
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_MAX_ROWS, nullptr, 0), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLTables(stmt, (SQLCHAR*)"", 0, (SQLCHAR*)"", 0, (SQLCHAR*)"", 0,
        (SQLCHAR*)SQL_ALL_TABLE_TYPES, SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    EXPECT_EQ(fetched, 3);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    EXPECT_EQ(fetched, 2);
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}
