#pragma once

#include <gtest/gtest.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <sql.h>
#include <sqlext.h>
#ifdef ODBC_TEST_IODBC
#include <iodbcext.h>
#endif

#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

inline std::string GetOdbcError(SQLHANDLE handle, SQLSMALLINT type) {
    SQLCHAR sqlState[6] = {0};
    SQLCHAR message[1024] = {0};
    SQLINTEGER nativeError = 0;
    SQLSMALLINT textLength = 0;
    SQLRETURN rc = SQLGetDiagRec(type, handle, 1, sqlState, &nativeError, message, sizeof(message), &textLength);
    if (rc == SQL_SUCCESS || rc == SQL_SUCCESS_WITH_INFO) {
        return std::string((char*)sqlState) + ": " + (char*)message;
    }
    return "Unknown ODBC error";
}

#define CHECK_ODBC_OK(rc, handle, type) \
    ASSERT_TRUE(SQL_SUCCEEDED(rc)) << GetOdbcError(handle, type)

inline const char* kConnStr = "Driver=" ODBC_DRIVER_PATH ";Server=localhost:2136;Database=/local;";

#ifdef ODBC_TEST_IODBC
// Test-harness workaround for iODBC 3.52, not the driver's SQLWCHAR ABI.
// iODBC classifies this driver as ANSI because it does not export SQLConnectW.
// It then binds SQL_C_WCHAR as SQL_C_CHAR, but skips the required UCS-4-to-ANSI
// rebind when both code-page hints are UCS-4. A distinct driver hint forces
// that conversion; the driver receives SQL_C_CHAR, never UTF-16 code units.
inline const char* kIodbcWideInteropConnStr = "Driver=" ODBC_DRIVER_PATH
    ";DriverUnicodeType=utf16;Server=localhost:2136;Database=/local;";
#endif

inline bool SqlStatePrefix(std::string_view diag, std::string_view state) {
    return diag.starts_with(state);
}

template<class T>
inline void ExpectInfo(SQLHDBC dbc, SQLUSMALLINT type, T expected) {
    T actual{};
    CHECK_ODBC_OK(SQLGetInfo(dbc, type, &actual, 0, nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(actual, expected) << type;
}

inline void SetTestEnv(const char* key, const char* value) {
#ifdef _WIN32
    _putenv_s(key, value ? value : "");
#else
    if (value) setenv(key, value, 1);
    else unsetenv(key);
#endif
}

inline void AllocEnv(SQLHENV* env) {
    static bool configured = false;
    if (!configured) {
        SetTestEnv("ODBCINI", ODBC_TEST_ODBCINI);
        SetTestEnv("ODBCSYSINI", ODBC_TEST_ODBCSYSINI);
        configured = true;
    }
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, env), SQL_SUCCESS);
    ASSERT_EQ(SQLSetEnvAttr(*env, SQL_ATTR_ODBC_VERSION, (void*)SQL_OV_ODBC3, 0), SQL_SUCCESS);
#ifdef ODBC_TEST_IODBC
    // iODBC permits the application Unicode code page to come from external
    // configuration. Declare the integration binary's wchar_t (UCS-4) ABI
    // explicitly before allocating a DBC, as iODBC's Unicode sample does.
    ASSERT_EQ(SQLSetEnvAttr(*env, SQL_ATTR_APP_UNICODE_TYPE,
                            (SQLPOINTER)SQL_DM_CP_DEF, 0), SQL_SUCCESS);
#endif
}

inline void AllocEnvAndConnect(SQLHENV* env, SQLHDBC* dbc) {
    AllocEnv(env);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, *env, dbc), SQL_SUCCESS);
    SQLRETURN rc = SQLDriverConnect(
        *dbc, nullptr, (SQLCHAR*)kConnStr, SQL_NTS, nullptr, 0, nullptr, SQL_DRIVER_COMPLETE);
    CHECK_ODBC_OK(rc, *dbc, SQL_HANDLE_DBC);
}

// ============================================================================
// Type and Parameter Utilities
// ============================================================================

// Bind integer parameter and return result
inline SQLRETURN BindIntParam(SQLHSTMT stmt, SQLUSMALLINT paramNum, SQLINTEGER* value) {
    return SQLBindParameter(stmt, paramNum, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER, 0, 0, value, 0, nullptr);
}

inline SQLRETURN BindInt64Param(SQLHSTMT stmt, SQLUSMALLINT paramNum, SQLBIGINT* value) {
    return SQLBindParameter(stmt, paramNum, SQL_PARAM_INPUT, SQL_C_SBIGINT, SQL_BIGINT, 0, 0, value, 0, nullptr);
}

inline SQLRETURN BindStringParam(SQLHSTMT stmt, SQLUSMALLINT paramNum, char* value, SQLLEN len) {
    SQLLEN indicator = (len >= 0) ? len : SQL_NTS;
    return SQLBindParameter(stmt, paramNum, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 
                            0, 0, value, (indicator == SQL_NTS) ? 0 : indicator, &indicator);
}

inline SQLRETURN BindDoubleParam(SQLHSTMT stmt, SQLUSMALLINT paramNum, double* value) {
    return SQLBindParameter(stmt, paramNum, SQL_PARAM_INPUT, SQL_C_DOUBLE, SQL_DOUBLE, 0, 0, value, 0, nullptr);
}

inline SQLRETURN BindNullParam(SQLHSTMT stmt, SQLUSMALLINT paramNum, SQLINTEGER* placeholder) {
    static SQLLEN nullIndicator = SQL_NULL_DATA;
    return SQLBindParameter(stmt, paramNum, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER, 
                            0, 0, placeholder, 0, &nullIndicator);
}

// Fetch and verify integer result
inline SQLINTEGER FetchIntResult(SQLHSTMT stmt, SQLUSMALLINT colNum = 1) {
    SQLINTEGER result = 0;
    SQLLEN indicator = 0;
    SQLBindCol(stmt, colNum, SQL_C_LONG, &result, 0, &indicator);
    SQLFetch(stmt);
    return result;
}

inline SQLBIGINT FetchInt64Result(SQLHSTMT stmt, SQLUSMALLINT colNum = 1) {
    SQLBIGINT result = 0;
    SQLLEN indicator = 0;
    SQLBindCol(stmt, colNum, SQL_C_SBIGINT, &result, 0, &indicator);
    SQLFetch(stmt);
    return result;
}

inline double FetchDoubleResult(SQLHSTMT stmt, SQLUSMALLINT colNum = 1) {
    double result = 0.0;
    SQLLEN indicator = 0;
    SQLBindCol(stmt, colNum, SQL_C_DOUBLE, &result, 0, &indicator);
    SQLFetch(stmt);
    return result;
}

inline std::string FetchStringResult(SQLHSTMT stmt, SQLUSMALLINT colNum = 1, size_t maxLen = 256) {
    std::string result(maxLen, '\0');
    SQLLEN indicator = 0;
    SQLBindCol(stmt, colNum, SQL_C_CHAR, &result[0], maxLen, &indicator);
    SQLFetch(stmt);
    if (indicator > 0 && indicator != SQL_NULL_DATA) {
        result.resize(indicator);
    }
    return result;
}

inline bool IsNullResult(SQLHSTMT stmt, SQLUSMALLINT colNum = 1) {
    SQLINTEGER dummy;
    SQLLEN indicator = 0;
    SQLBindCol(stmt, colNum, SQL_C_LONG, &dummy, 0, &indicator);
    SQLFetch(stmt);
    return indicator == SQL_NULL_DATA;
}
