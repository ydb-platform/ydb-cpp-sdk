#include "test_utils.h"

#include <array>
#include <cstdio>
#include <cstring>

#ifndef SQL_ODBC_INTERFACE_CONFORMANCE
#define SQL_ODBC_INTERFACE_CONFORMANCE 169
#endif

#ifndef ODBC_TEST_IODBC
// unixODBC's cursor library allocates its SQLGetData requery through SQLAllocStmt.
TEST(CoreApi, CursorLibraryFetchesUnboundColumn) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnv(&env);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc), SQL_SUCCESS);
    ASSERT_EQ(SQLSetConnectAttr(dbc, SQL_ATTR_ODBC_CURSORS,
                               (SQLPOINTER)SQL_CUR_USE_ODBC, 0), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLDriverConnect(dbc, nullptr, (SQLCHAR*)kConnStr, SQL_NTS,
                                  nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT), dbc, SQL_HANDLE_DBC);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                            (SQLPOINTER)SQL_CURSOR_STATIC, 0), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE IF EXISTS odbc_cursor_library", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"CREATE TABLE odbc_cursor_library "
                               "(id Int32, payload Utf8, PRIMARY KEY (id))", SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"INSERT INTO odbc_cursor_library "
                               "(id, payload) VALUES (1, 'unbound value')", SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT id, payload FROM odbc_cursor_library", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    SQLINTEGER id = 0;
    SQLLEN length = 0;
    SQLULEN rows = 0;
    SQLUSMALLINT status = SQL_ROW_NOROW;
    ASSERT_EQ(SQLBindCol(stmt, 1, SQL_C_LONG, &id, sizeof(id), &length), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExtendedFetch(stmt, SQL_FETCH_NEXT, 0, &rows, &status), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(rows, 1u);
    EXPECT_EQ(id, 1);
    char payload[32] = {};
    CHECK_ODBC_OK(SQLGetData(stmt, 2, SQL_C_CHAR, payload, sizeof(payload), &length), stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(payload, "unbound value");
    SQLFreeStmt(stmt, SQL_CLOSE);
    SQLFreeStmt(stmt, SQL_UNBIND);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE odbc_cursor_library", SQL_NTS), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLFreeHandle(SQL_HANDLE_STMT, stmt), SQL_SUCCESS);
    EXPECT_EQ(SQLDisconnect(dbc), SQL_SUCCESS);
    EXPECT_EQ(SQLFreeHandle(SQL_HANDLE_DBC, dbc), SQL_SUCCESS);
    EXPECT_EQ(SQLFreeHandle(SQL_HANDLE_ENV, env), SQL_SUCCESS);
}
#endif

TEST(CoreApi, SQLGetTypeInfoAll) {
    struct TExpectedType {
        SQLSMALLINT DataType;
        const char* TypeName;
    };
    constexpr std::array<TExpectedType, 15> expected{{
        {SQL_GUID, "Uuid"},
        {SQL_BIT, "Bool"},
        {SQL_TINYINT, "Int8"},
        {SQL_BIGINT, "Int64"},
        {SQL_VARBINARY, "String"},
        {SQL_CHAR, "Utf8"},
        {SQL_DECIMAL, "Decimal"},
        {SQL_INTEGER, "Int32"},
        {SQL_SMALLINT, "Int16"},
        {SQL_REAL, "Float"},
        {SQL_DOUBLE, "Double"},
        {SQL_VARCHAR, "Utf8"},
        {SQL_TYPE_DATE, "Date"},
        {SQL_TYPE_TIME, "Datetime"},
        {SQL_TYPE_TIMESTAMP, "Timestamp"},
    }};

    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLGetTypeInfo(stmt, SQL_ALL_TYPES), stmt, SQL_HANDLE_STMT);

    char typeName[64] = {};
    SQLSMALLINT dataType = 0;
    SQLLEN typeNameIndicator = 0;
    SQLLEN dataTypeIndicator = 0;
    CHECK_ODBC_OK(SQLBindCol(stmt, 1, SQL_C_CHAR, typeName, sizeof(typeName),
                            &typeNameIndicator),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindCol(stmt, 2, SQL_C_SSHORT, &dataType, 0, &dataTypeIndicator),
                  stmt, SQL_HANDLE_STMT);

    std::array<bool, expected.size()> seen{};
    size_t rowCount = 0;
    SQLSMALLINT previousDataType = expected.front().DataType;
    SQLRETURN fetchResult;
    while ((fetchResult = SQLFetch(stmt)) == SQL_SUCCESS) {
        ++rowCount;
        EXPECT_GE(dataType, previousDataType);
        previousDataType = dataType;
        bool matched = false;
        for (size_t index = 0; index < expected.size(); ++index) {
            if (dataType == expected[index].DataType
                && std::strcmp(typeName, expected[index].TypeName) == 0) {
                EXPECT_FALSE(seen[index]) << "duplicate type row " << typeName;
                seen[index] = true;
                matched = true;
                break;
            }
        }
        EXPECT_TRUE(matched) << "unexpected advertised type " << typeName
                             << " (" << dataType << ")";
    }
    EXPECT_EQ(fetchResult, SQL_NO_DATA);
    EXPECT_EQ(rowCount, expected.size());
    for (size_t index = 0; index < expected.size(); ++index) {
        EXPECT_TRUE(seen[index]) << "missing " << expected[index].TypeName
                                 << " for SQL type " << expected[index].DataType;
    }

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLGetTypeInfoSchema) {
    struct TExpectedColumn {
        const char* Name;
        SQLSMALLINT Type;
        SQLSMALLINT Nullable;
    };
    constexpr std::array<TExpectedColumn, 19> expected{{
        {"TYPE_NAME", SQL_VARCHAR, SQL_NO_NULLS},
        {"DATA_TYPE", SQL_SMALLINT, SQL_NO_NULLS},
        {"COLUMN_SIZE", SQL_INTEGER, SQL_NULLABLE},
        {"LITERAL_PREFIX", SQL_VARCHAR, SQL_NULLABLE},
        {"LITERAL_SUFFIX", SQL_VARCHAR, SQL_NULLABLE},
        {"CREATE_PARAMS", SQL_VARCHAR, SQL_NULLABLE},
        {"NULLABLE", SQL_SMALLINT, SQL_NO_NULLS},
        {"CASE_SENSITIVE", SQL_SMALLINT, SQL_NO_NULLS},
        {"SEARCHABLE", SQL_SMALLINT, SQL_NO_NULLS},
        {"UNSIGNED_ATTRIBUTE", SQL_SMALLINT, SQL_NULLABLE},
        {"FIXED_PREC_SCALE", SQL_SMALLINT, SQL_NO_NULLS},
        {"AUTO_UNIQUE_VALUE", SQL_SMALLINT, SQL_NULLABLE},
        {"LOCAL_TYPE_NAME", SQL_VARCHAR, SQL_NULLABLE},
        {"MINIMUM_SCALE", SQL_SMALLINT, SQL_NULLABLE},
        {"MAXIMUM_SCALE", SQL_SMALLINT, SQL_NULLABLE},
        {"SQL_DATA_TYPE", SQL_SMALLINT, SQL_NO_NULLS},
        {"SQL_DATETIME_SUB", SQL_SMALLINT, SQL_NULLABLE},
        {"NUM_PREC_RADIX", SQL_INTEGER, SQL_NULLABLE},
        {"INTERVAL_PRECISION", SQL_SMALLINT, SQL_NULLABLE},
    }};

    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLGetTypeInfo(stmt, SQL_ALL_TYPES), stmt, SQL_HANDLE_STMT);

    SQLSMALLINT columnCount = 0;
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(columnCount, static_cast<SQLSMALLINT>(expected.size()));
    for (size_t index = 0; index < expected.size(); ++index) {
        const SQLUSMALLINT column = static_cast<SQLUSMALLINT>(index + 1);
        SCOPED_TRACE(column);
        char name[64] = {};
        SQLSMALLINT nameLength = 0;
        SQLSMALLINT type = 0;
        SQLULEN size = 0;
        SQLSMALLINT scale = 0;
        SQLSMALLINT nullable = 0;
        CHECK_ODBC_OK(SQLDescribeCol(
                          stmt, column, reinterpret_cast<SQLCHAR*>(name), sizeof(name),
                          &nameLength, &type, &size, &scale, &nullable),
                      stmt, SQL_HANDLE_STMT);
        EXPECT_STREQ(name, expected[index].Name);
        EXPECT_EQ(nameLength, static_cast<SQLSMALLINT>(std::strlen(expected[index].Name)));
        EXPECT_EQ(type, expected[index].Type);
        EXPECT_EQ(nullable, expected[index].Nullable);
        if (type == SQL_SMALLINT || type == SQL_INTEGER) {
            EXPECT_EQ(size, type == SQL_SMALLINT ? 5 : 10);
        }
    }

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLGetTypeInfoFilter) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLGetTypeInfo(stmt, SQL_INTEGER), stmt, SQL_HANDLE_STMT);
    std::array<std::string, 2> values;
    std::array<SQLLEN, 2> indicators{};
    for (SQLUSMALLINT index = 0; index < values.size(); ++index) {
        SQLLEN displaySize = 0;
        CHECK_ODBC_OK(SQLColAttribute(stmt, index + 2, SQL_DESC_DISPLAY_SIZE,
                                      nullptr, 0, nullptr, &displaySize), stmt, SQL_HANDLE_STMT);
        values[index].resize(displaySize + 1);
        CHECK_ODBC_OK(SQLBindCol(stmt, index + 2, SQL_C_CHAR, values[index].data(),
                                 values[index].size(), &indicators[index]), stmt, SQL_HANDLE_STMT);
    }
    int rowCount = 0;
    while (SQLFetch(stmt) == SQL_SUCCESS) {
        EXPECT_STREQ(values[0].c_str(), "4");
        EXPECT_STREQ(values[1].c_str(), "10");
        EXPECT_EQ(indicators[0], 1);
        EXPECT_EQ(indicators[1], 2);
        ++rowCount;
    }
    ASSERT_GT(rowCount, 0);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLGetTypeInfoTimestampAlias) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLGetTypeInfo(stmt, SQL_TIMESTAMP), stmt, SQL_HANDLE_STMT);
    SQLINTEGER columnSize = 0;
    SQLLEN indicator = 0;
    SQLBindCol(stmt, 3, SQL_C_LONG, &columnSize, 0, &indicator);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    EXPECT_EQ(columnSize, 26);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLNumParamsQuestionMarks) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT ? + ?", SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLSMALLINT paramCount = 0;
    CHECK_ODBC_OK(SQLNumParams(stmt, &paramCount), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(paramCount, 2);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLNumParamsDollarParams) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT $p1", SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLSMALLINT paramCount = 0;
    CHECK_ODBC_OK(SQLNumParams(stmt, &paramCount), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(paramCount, 1);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLColAttributeName) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1 AS col", SQL_NTS), stmt, SQL_HANDLE_STMT);
    char name[64] = {};
    SQLSMALLINT nameLen = 0;
    CHECK_ODBC_OK(SQLColAttribute(stmt, 1, SQL_DESC_NAME, name, sizeof(name), &nameLen, nullptr),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(name, "col");
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLColAttributeType) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1 AS col, CurrentUtcTimestamp() AS ts", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    SQLLEN dataType = 0;
    CHECK_ODBC_OK(SQLColAttribute(stmt, 1, SQL_DESC_TYPE, nullptr, 0, nullptr, &dataType),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(dataType, SQL_INTEGER);
    ASSERT_EQ(SQLColAttribute(stmt, 2, SQL_DESC_TYPE, nullptr, 0, nullptr, &dataType), SQL_SUCCESS);
    EXPECT_EQ(dataType, SQL_DATETIME);
    ASSERT_EQ(SQLColAttribute(stmt, 2, SQL_DESC_CONCISE_TYPE, nullptr, 0, nullptr, &dataType), SQL_SUCCESS);
    EXPECT_EQ(dataType, SQL_TYPE_TIMESTAMP);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLNativeSqlPassthrough) {
    SQLHENV env;
    SQLHDBC dbc;
    AllocEnvAndConnect(&env, &dbc);
    char out[64] = {};
    SQLINTEGER outLen = 0;
    CHECK_ODBC_OK(SQLNativeSql(dbc, (SQLCHAR*)"SELECT 1", SQL_NTS, (SQLCHAR*)out, sizeof(out), &outLen),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_STREQ(out, "SELECT 1");
    EXPECT_EQ(outLen, 8);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLNativeSqlTranslatesOdbcSyntax) {
    SQLHENV env;
    SQLHDBC dbc;
    AllocEnvAndConnect(&env, &dbc);
    std::string input =
        "SELECT {fn CONVERT(?, SQL_SMALLINT)} AS \"value{fn ABS(1)}\", "
        "'{fn ABS(2)}' /* {fn ABS(3)} */, {d '2024-01-02'}, {t '10:11:12'}, "
        "{ts '2024-01-02 13:14:15.123456'}";
    const std::string expected =
        "SELECT CAST(? AS Int16) AS \"value{fn ABS(1)}\", "
        "'{fn ABS(2)}' /* {fn ABS(3)} */, CAST('2024-01-02's AS Date), "
        "CAST('1970-01-01T10:11:12Z's AS Datetime), "
        "CAST('2024-01-02T13:14:15.123456Z's AS Timestamp)";
    char out[512] = {};
    SQLINTEGER outLen = 0;
    CHECK_ODBC_OK(SQLNativeSql(
        dbc, reinterpret_cast<SQLCHAR*>(input.data()), SQL_NTS,
        reinterpret_cast<SQLCHAR*>(out), sizeof(out), &outLen),
        dbc, SQL_HANDLE_DBC);
    EXPECT_STREQ(out, expected.c_str());
    EXPECT_EQ(outLen, static_cast<SQLINTEGER>(expected.size()));
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLNativeSqlPreservesLargeExplicitLength) {
    SQLHENV env;
    SQLHDBC dbc;
    AllocEnvAndConnect(&env, &dbc);
    std::string input(40000, 'x');
    std::string output(input.size() + 1, '\0');
    SQLINTEGER outLen = -1;
    CHECK_ODBC_OK(SQLNativeSql(
        dbc, reinterpret_cast<SQLCHAR*>(input.data()), static_cast<SQLINTEGER>(input.size()),
        reinterpret_cast<SQLCHAR*>(output.data()), static_cast<SQLINTEGER>(output.size()), &outLen),
        dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(outLen, static_cast<SQLINTEGER>(input.size()));
    output.resize(static_cast<size_t>(outLen));
    EXPECT_EQ(output, input);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLSetGetCursorName) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt, other;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    SQLCHAR generated[19] = {}, otherName[19] = {};
    SQLSMALLINT generatedLength = 0;
    CHECK_ODBC_OK(SQLGetCursorName(stmt, generated, sizeof(generated), &generatedLength), stmt, SQL_HANDLE_STMT);
    EXPECT_LE(generatedLength, 18);
    EXPECT_EQ(std::strncmp(reinterpret_cast<const char*>(generated), "SQL_CUR", 7), 0);
    CHECK_ODBC_OK(SQLGetCursorName(other, otherName, sizeof(otherName), nullptr), other, SQL_HANDLE_STMT);
    EXPECT_STRNE(reinterpret_cast<const char*>(generated), reinterpret_cast<const char*>(otherName));
    SQLCHAR name[64] = {};
    SQLSMALLINT nameLen = 0;
    CHECK_ODBC_OK(SQLGetCursorName(stmt, name, sizeof(name), &nameLen), stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(reinterpret_cast<const char*>(name), reinterpret_cast<const char*>(generated));
    CHECK_ODBC_OK(SQLSetCursorName(stmt, (SQLCHAR*)"mycursor", SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLGetCursorName(stmt, name, sizeof(name), &nameLen), stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(reinterpret_cast<const char*>(name), "mycursor");
    SQLFreeHandle(SQL_HANDLE_STMT, other);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLStatisticsSchemaForMissingTable) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLStatistics(stmt, nullptr, 0, nullptr, 0,
                                (SQLCHAR*)"missing_statistics_table", SQL_NTS,
                                SQL_INDEX_ALL, SQL_QUICK),
                  stmt, SQL_HANDLE_STMT);
    SQLCHAR columnName[32] = {};
    SQLSMALLINT nameLength = 0;
    SQLSMALLINT dataType = 0;
    SQLULEN columnSize = 0;
    SQLSMALLINT decimalDigits = 0;
    SQLSMALLINT nullable = 0;
    CHECK_ODBC_OK(SQLDescribeCol(stmt, 4, columnName, sizeof(columnName), &nameLength,
                                &dataType, &columnSize, &decimalDigits, &nullable),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(reinterpret_cast<char*>(columnName), "NON_UNIQUE");
    EXPECT_EQ(dataType, SQL_SMALLINT);
    EXPECT_EQ(nullable, SQL_NULLABLE);
    ASSERT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLSpecialColumnsPrimaryKey) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE IF EXISTS test_special_columns_pk", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"CREATE TABLE test_special_columns_pk (id Int32, PRIMARY KEY (id))", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    const char* table = "/local/test_special_columns_pk";
    CHECK_ODBC_OK(SQLSpecialColumns(stmt, SQL_BEST_ROWID, nullptr, 0, nullptr, 0,
                                    (SQLCHAR*)table, SQL_NTS, SQL_SCOPE_SESSION, SQL_NULLABLE),
                  stmt, SQL_HANDLE_STMT);
    char columnName[64] = {};
    SQLLEN indicator = 0;
    SQLBindCol(stmt, 2, SQL_C_CHAR, columnName, sizeof(columnName), &indicator);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    EXPECT_STREQ(columnName, "id");
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLGetInfoInterfaceConformance) {
    SQLHENV env;
    SQLHDBC dbc;
    AllocEnvAndConnect(&env, &dbc);
    SQLUINTEGER conformance = 0;
    SQLSMALLINT outLen = 0;
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_ODBC_INTERFACE_CONFORMANCE, &conformance, 0, &outLen),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(conformance, SQL_OIC_CORE);
    SQLUINTEGER dead = SQL_CD_TRUE;
    CHECK_ODBC_OK(SQLGetConnectAttr(dbc, SQL_ATTR_CONNECTION_DEAD, &dead, sizeof(dead), nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(dead, SQL_CD_FALSE);
    char userName[8] = {'x'};
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_USER_NAME, userName, sizeof(userName), &outLen),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_STREQ(userName, "");
    EXPECT_EQ(outLen, 0);
    char databaseName[64] = {};
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_DATABASE_NAME, databaseName, sizeof(databaseName), &outLen),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_STREQ(databaseName, "/local");
    EXPECT_EQ(outLen, 6);
    char serverName[64] = {};
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_SERVER_NAME, serverName, sizeof(serverName), &outLen),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_STREQ(serverName, "localhost:2136");
    EXPECT_EQ(outLen, 14);
    char dbmsVersion[64] = {};
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_DBMS_VER, dbmsVersion, sizeof(dbmsVersion), &outLen),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_GT(outLen, 0);
    EXPECT_NE(dbmsVersion[0], '\0');
    char driverVersion[64] = {};
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_DRIVER_VER, driverVersion, sizeof(driverVersion), &outLen),
                  dbc, SQL_HANDLE_DBC);
    unsigned major = 0, minor = 0, patch = 0;
    ASSERT_EQ(std::sscanf(ODBC_DRIVER_VERSION, "%u.%u.%u", &major, &minor, &patch), 3);
    char expected[32];
    std::snprintf(expected, sizeof(expected), "%02u.%02u.%04u", major, minor, patch);
    EXPECT_STREQ(driverVersion, expected);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLGetInfoScalarWidths) {
    struct TU16Info {
        SQLUSMALLINT InfoType;
        SQLUSMALLINT Expected;
    };
    struct TU32Info {
        SQLUSMALLINT InfoType;
        SQLUINTEGER Expected;
    };
    constexpr std::array<TU16Info, 11> u16Info{{
        {SQL_MAX_DRIVER_CONNECTIONS, 0},
        {SQL_MAX_CONCURRENT_ACTIVITIES, 0},
        {SQL_MAX_COLUMNS_IN_GROUP_BY, 0},
        {SQL_MAX_COLUMNS_IN_ORDER_BY, 0},
        {SQL_MAX_COLUMNS_IN_INDEX, 20},
        {SQL_MAX_COLUMNS_IN_SELECT, 0},
        {SQL_MAX_COLUMNS_IN_TABLE, 200},
        {SQL_MAX_TABLES_IN_SELECT, 0},
        {SQL_CATALOG_LOCATION, SQL_CL_START},
        {SQL_GROUP_BY, SQL_GB_GROUP_BY_CONTAINS_SELECT},
        {SQL_NON_NULLABLE_COLUMNS, SQL_NNC_NON_NULL},
    }};
    constexpr std::array<TU32Info, 4> u32Info{{
        {SQL_ALTER_TABLE, 0},
        {SQL_CATALOG_USAGE, 0},
        {SQL_DYNAMIC_CURSOR_ATTRIBUTES1, 0},
        {SQL_FORWARD_ONLY_CURSOR_ATTRIBUTES2, SQL_CA2_READ_ONLY_CONCURRENCY},
    }};
    constexpr SQLUSMALLINT u16Canary = 0xA55A;
    constexpr SQLUINTEGER u32Canary = 0xA55AA55A;

    SQLHENV env;
    SQLHDBC dbc;
    AllocEnvAndConnect(&env, &dbc);

    for (const auto& info : u16Info) {
        SCOPED_TRACE(info.InfoType);
        std::array<SQLUSMALLINT, 2> guarded{0xFFFF, u16Canary};
        SQLSMALLINT outLength = -1;
        CHECK_ODBC_OK(SQLGetInfo(dbc, info.InfoType, guarded.data(), sizeof(guarded[0]), &outLength),
                      dbc, SQL_HANDLE_DBC);
        EXPECT_EQ(guarded[0], info.Expected);
        EXPECT_EQ(guarded[1], u16Canary);
        EXPECT_EQ(outLength, static_cast<SQLSMALLINT>(sizeof(SQLUSMALLINT)));
    }

    for (const auto& info : u32Info) {
        SCOPED_TRACE(info.InfoType);
        std::array<SQLUINTEGER, 2> guarded{0xFFFFFFFF, u32Canary};
        SQLSMALLINT outLength = -1;
        CHECK_ODBC_OK(SQLGetInfo(dbc, info.InfoType, guarded.data(), sizeof(guarded[0]), &outLength),
                      dbc, SQL_HANDLE_DBC);
        EXPECT_EQ(guarded[0], info.Expected);
        EXPECT_EQ(guarded[1], u32Canary);
        EXPECT_EQ(outLength, static_cast<SQLSMALLINT>(sizeof(SQLUINTEGER)));
    }

    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLGetFunctionsCapabilities) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    std::array<SQLUSMALLINT, 100> legacy{};
    std::array<SQLUSMALLINT, SQL_API_ODBC3_ALL_FUNCTIONS_SIZE> odbc3{};
    CHECK_ODBC_OK(SQLGetFunctions(dbc, SQL_API_ALL_FUNCTIONS, legacy.data()), dbc, SQL_HANDLE_DBC);
    CHECK_ODBC_OK(SQLGetFunctions(dbc, SQL_API_ODBC3_ALL_FUNCTIONS, odbc3.data()), dbc, SQL_HANDLE_DBC);
    for (const SQLUSMALLINT id : {SQL_API_SQLALLOCSTMT, SQL_API_SQLBINDCOL, SQL_API_SQLCANCEL,
            SQL_API_SQLCOLATTRIBUTE, SQL_API_SQLCONNECT, SQL_API_SQLDESCRIBECOL, SQL_API_SQLDISCONNECT,
            SQL_API_SQLEXECDIRECT, SQL_API_SQLEXECUTE, SQL_API_SQLFETCH, SQL_API_SQLFREESTMT,
            SQL_API_SQLGETCURSORNAME, SQL_API_SQLNUMRESULTCOLS, SQL_API_SQLPREPARE, SQL_API_SQLROWCOUNT,
            SQL_API_SQLSETCURSORNAME, SQL_API_SQLCOLUMNS, SQL_API_SQLDRIVERCONNECT, SQL_API_SQLGETDATA,
            SQL_API_SQLGETFUNCTIONS, SQL_API_SQLGETINFO, SQL_API_SQLGETTYPEINFO, SQL_API_SQLPARAMDATA,
            SQL_API_SQLPUTDATA, SQL_API_SQLSPECIALCOLUMNS, SQL_API_SQLSTATISTICS, SQL_API_SQLTABLES,
            SQL_API_SQLCOLUMNPRIVILEGES, SQL_API_SQLDESCRIBEPARAM, SQL_API_SQLEXTENDEDFETCH,
            SQL_API_SQLFOREIGNKEYS, SQL_API_SQLMORERESULTS, SQL_API_SQLNATIVESQL, SQL_API_SQLNUMPARAMS,
            SQL_API_SQLPRIMARYKEYS, SQL_API_SQLBINDPARAMETER, SQL_API_SQLALLOCHANDLE, SQL_API_SQLCLOSECURSOR,
            SQL_API_SQLCOPYDESC, SQL_API_SQLENDTRAN, SQL_API_SQLFREEHANDLE, SQL_API_SQLGETCONNECTATTR,
            SQL_API_SQLGETDESCFIELD, SQL_API_SQLGETDESCREC, SQL_API_SQLGETDIAGFIELD, SQL_API_SQLGETDIAGREC,
            SQL_API_SQLGETENVATTR, SQL_API_SQLGETSTMTATTR, SQL_API_SQLSETCONNECTATTR, SQL_API_SQLSETDESCFIELD,
            SQL_API_SQLSETDESCREC, SQL_API_SQLSETENVATTR, SQL_API_SQLSETSTMTATTR, SQL_API_SQLFETCHSCROLL}) {
        SCOPED_TRACE(id);
        SQLUSMALLINT supported = SQL_FALSE;
        CHECK_ODBC_OK(SQLGetFunctions(dbc, id, &supported), dbc, SQL_HANDLE_DBC);
        EXPECT_EQ(supported, SQL_TRUE);
        EXPECT_TRUE(SQL_FUNC_EXISTS(odbc3.data(), id));
        if (id < legacy.size()) {
            EXPECT_EQ(supported, legacy[id]);
        }
    }
    for (const SQLUSMALLINT id : {SQL_API_SQLBULKOPERATIONS, SQL_API_SQLBROWSECONNECT,
            SQL_API_SQLPROCEDURES, SQL_API_SQLPROCEDURECOLUMNS, SQL_API_SQLTABLEPRIVILEGES,
            SQL_API_SQLSETPOS}) {
        SQLUSMALLINT supported = SQL_TRUE;
        CHECK_ODBC_OK(SQLGetFunctions(dbc, id, &supported), dbc, SQL_HANDLE_DBC);
        EXPECT_EQ(supported, SQL_FALSE) << id;
        EXPECT_EQ(legacy[id], SQL_FALSE) << id;
        EXPECT_FALSE(SQL_FUNC_EXISTS(odbc3.data(), id)) << id;
    }

    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1", SQL_NTS), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    EXPECT_EQ(SQLSetPos(stmt, 1, SQL_POSITION, SQL_LOCK_NO_CHANGE), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "IM001"));
    EXPECT_EQ(SQLBulkOperations(stmt, SQL_ADD), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "IM001"));

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLGroupByCapabilities) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    ExpectInfo<SQLUSMALLINT>(dbc, SQL_GROUP_BY, SQL_GB_GROUP_BY_CONTAINS_SELECT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE IF EXISTS odbc_group_by", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"CREATE TABLE odbc_group_by "
        "(id Int32, category Int32, bucket Int32, PRIMARY KEY (id))", SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"UPSERT INTO odbc_group_by (id, category, bucket) "
        "VALUES (1, 1, 10), (2, 1, 10), (3, 2, 20)", SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)
        "SELECT category, COUNT(*) AS count FROM odbc_group_by GROUP BY category, bucket ORDER BY category",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    for (SQLINTEGER expected : {1, 2}) {
        ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
        SQLINTEGER category = 0, count = 0;
        CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_LONG, &category, sizeof(category), nullptr), stmt, SQL_HANDLE_STMT);
        CHECK_ODBC_OK(SQLGetData(stmt, 2, SQL_C_LONG, &count, sizeof(count), nullptr), stmt, SQL_HANDLE_STMT);
        EXPECT_EQ(category, expected);
        EXPECT_EQ(count, expected == 1 ? 2 : 1);
    }
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE odbc_group_by", SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLNullCollation) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQLUSMALLINT collation = 0;
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_NULL_COLLATION, &collation, 0, nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(collation, SQL_NC_LOW);
    ExpectInfo<SQLUSMALLINT>(dbc, SQL_CONCAT_NULL_BEHAVIOR, SQL_CB_NULL);
    for (const std::string direction : {"ASC", "DESC"}) {
        SCOPED_TRACE(direction);
        const std::string query =
            "SELECT value, 'prefix'u || CAST(NULL AS Utf8) AS null_right, "
            "CAST(NULL AS Utf8) || 'suffix'u AS null_left "
            "FROM AS_TABLE(AsList(AsStruct(CAST(NULL AS Int32) AS value), "
            "AsStruct(CAST(1 AS Int32) AS value))) ORDER BY value " + direction;
        CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)query.c_str(), SQL_NTS), stmt, SQL_HANDLE_STMT);
        for (int row = 0; row < 2; ++row) {
            ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
            SQLINTEGER value = 0;
            SQLLEN length = 0;
            CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_LONG, &value, sizeof(value), &length), stmt, SQL_HANDLE_STMT);
            if ((direction == "ASC") == (row == 0)) {
                EXPECT_EQ(length, SQL_NULL_DATA);
            } else {
                EXPECT_EQ(value, 1);
                EXPECT_EQ(length, static_cast<SQLLEN>(sizeof(value)));
            }
            for (SQLUSMALLINT column : {2, 3}) {
                char text[8] = {};
                CHECK_ODBC_OK(SQLGetData(stmt, column, SQL_C_CHAR, text, sizeof(text), &length), stmt, SQL_HANDLE_STMT);
                EXPECT_EQ(length, SQL_NULL_DATA);
            }
        }
        EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
        CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    }
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLGetDataCapabilities) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQLUINTEGER extensions = 0;
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_GETDATA_EXTENSIONS, &extensions, 0, nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(extensions, SQL_GD_ANY_COLUMN | SQL_GD_ANY_ORDER | SQL_GD_BOUND);
    ExpectInfo<SQLUSMALLINT>(dbc, SQL_IDENTIFIER_CASE, SQL_IC_SENSITIVE);
    ExpectInfo<SQLUSMALLINT>(dbc, SQL_QUOTED_IDENTIFIER_CASE, SQL_IC_SENSITIVE);
    char quote[2] = {};
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_IDENTIFIER_QUOTE_CHAR, quote, sizeof(quote), nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_STREQ(quote, "`");
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)
        "SELECT value, VALUE, `Quoted`, `QUOTED` FROM "
        "(SELECT 11 AS value, 22 AS VALUE, 33 AS `Quoted`, 44 AS `QUOTED`)", SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLINTEGER bound = 0;
    CHECK_ODBC_OK(SQLBindCol(stmt, 2, SQL_C_LONG, &bound, sizeof(bound), nullptr), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    EXPECT_EQ(bound, 22);
    for (const SQLUSMALLINT column : {4, 3, 1, 2, 1}) {
        SQLINTEGER value = 0;
        CHECK_ODBC_OK(SQLGetData(stmt, column, SQL_C_LONG, &value, sizeof(value), nullptr),
                      stmt, SQL_HANDLE_STMT);
        EXPECT_EQ(value, 11 * column);
    }
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLConvertCapabilities) {
    struct TStringType {
        SQLUSMALLINT InfoType;
        SQLSMALLINT SqlType;
        const char* Token;
    };
    constexpr std::array<TStringType, 6> types{{
        {SQL_CONVERT_CHAR, SQL_CHAR, "SQL_CHAR"},
        {SQL_CONVERT_VARCHAR, SQL_VARCHAR, "SQL_VARCHAR"},
        {SQL_CONVERT_LONGVARCHAR, SQL_LONGVARCHAR, "SQL_LONGVARCHAR"},
        {SQL_CONVERT_WCHAR, SQL_WCHAR, "SQL_WCHAR"},
        {SQL_CONVERT_WVARCHAR, SQL_WVARCHAR, "SQL_WVARCHAR"},
        {SQL_CONVERT_WLONGVARCHAR, SQL_WLONGVARCHAR, "SQL_WLONGVARCHAR"},
    }};
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQLUINTEGER functions = 0;
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_CONVERT_FUNCTIONS, &functions, 0, nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(functions, SQL_FN_CVT_CONVERT);
    for (const auto& source : types) {
        SCOPED_TRACE(source.Token);
        SQLUINTEGER conversions = 0;
        CHECK_ODBC_OK(SQLGetInfo(dbc, source.InfoType, &conversions, 0, nullptr), dbc, SQL_HANDLE_DBC);
        EXPECT_EQ(conversions, SQL_CVT_CHAR | SQL_CVT_VARCHAR | SQL_CVT_LONGVARCHAR
            | SQL_CVT_WCHAR | SQL_CVT_WVARCHAR | SQL_CVT_WLONGVARCHAR);
        for (const auto& target : types) {
            SCOPED_TRACE(target.Token);
            const std::string query = "SELECT {fn CONVERT(?, " + std::string(target.Token) + ")}";
            CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)query.c_str(), SQL_NTS), stmt, SQL_HANDLE_STMT);
            char input[] = "conversion";
            SQLLEN length = SQL_NTS;
            CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, source.SqlType,
                sizeof(input) - 1, 0, input, sizeof(input), &length), stmt, SQL_HANDLE_STMT);
            CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
            ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
            char output[32] = {};
            CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_CHAR, output, sizeof(output), &length), stmt, SQL_HANDLE_STMT);
            EXPECT_STREQ(output, input);
            CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
        }
    }
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLOuterJoinCapabilities) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    char outerJoins[2] = {};
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_OUTER_JOINS, outerJoins, sizeof(outerJoins), nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_STREQ(outerJoins, "Y");
    SQLUINTEGER capabilities = 0;
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_OJ_CAPABILITIES, &capabilities, 0, nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(capabilities, SQL_OJ_LEFT | SQL_OJ_RIGHT | SQL_OJ_FULL);
    char orderByInSelect[2] = {};
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_ORDER_BY_COLUMNS_IN_SELECT, orderByInSelect,
        sizeof(orderByInSelect), nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_STREQ(orderByInSelect, "N");
    for (const std::string join : {"LEFT", "RIGHT", "FULL"}) {
        SCOPED_TRACE(join);
        const std::string query =
            "SELECT l.id AS lhs, r.id AS rhs FROM {oj "
            "AS_TABLE(AsList(AsStruct(1 AS id), AsStruct(2 AS id))) AS l " + join +
            " OUTER JOIN AS_TABLE(AsList(AsStruct(2 AS id), AsStruct(3 AS id))) AS r "
            "ON l.id = r.id} ORDER BY COALESCE(l.id, r.id)";
        CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)query.c_str(), SQL_NTS), stmt, SQL_HANDLE_STMT);
        for (int id = 1; id <= 3; ++id) {
            if ((join == "LEFT" && id == 3) || (join == "RIGHT" && id == 1)) {
                continue;
            }
            ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
            for (SQLUSMALLINT column : {1, 2}) {
                SQLINTEGER value = 0;
                SQLLEN length = 0;
                CHECK_ODBC_OK(SQLGetData(stmt, column, SQL_C_LONG, &value, sizeof(value), &length), stmt, SQL_HANDLE_STMT);
                if ((column == 1 && id == 3) || (column == 2 && id == 1)) {
                    EXPECT_EQ(length, SQL_NULL_DATA);
                } else {
                    EXPECT_EQ(value, id);
                }
            }
        }
        EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
        CHECK_ODBC_OK(SQLCloseCursor(stmt), stmt, SQL_HANDLE_STMT);
    }
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLSetGetStmtAttrCursorCapabilities) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    ExpectInfo<SQLUINTEGER>(dbc, SQL_CURSOR_SENSITIVITY, SQL_INSENSITIVE);

    for (const SQLUSMALLINT infoType : {SQL_DYNAMIC_CURSOR_ATTRIBUTES1, SQL_DYNAMIC_CURSOR_ATTRIBUTES2,
            SQL_KEYSET_CURSOR_ATTRIBUTES1, SQL_KEYSET_CURSOR_ATTRIBUTES2,
            SQL_STATIC_SENSITIVITY, SQL_POSITIONED_STATEMENTS, SQL_POS_OPERATIONS,
            SQL_LOCK_TYPES, SQL_BOOKMARK_PERSISTENCE, SQL_CONVERT_GUID,
            SQL_CONVERT_INTERVAL_DAY_TIME, SQL_CONVERT_INTERVAL_YEAR_MONTH}) {
        SQLUINTEGER supported = ~SQLUINTEGER{0};
        CHECK_ODBC_OK(SQLGetInfo(dbc, infoType, &supported, 0, nullptr), dbc, SQL_HANDLE_DBC);
        EXPECT_EQ(supported, 0u) << infoType;
    }
    char rowUpdates[2] = {};
    CHECK_ODBC_OK(SQLGetInfo(dbc, SQL_ROW_UPDATES, rowUpdates, sizeof(rowUpdates), nullptr), dbc, SQL_HANDLE_DBC);
    EXPECT_STREQ(rowUpdates, "N");

    SQLULEN value = static_cast<SQLULEN>(-1);
    CHECK_ODBC_OK(SQLGetStmtAttr(
                      stmt, SQL_ATTR_CURSOR_SENSITIVITY, &value, sizeof(value), nullptr),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, SQL_UNSPECIFIED);
    CHECK_ODBC_OK(SQLGetStmtAttr(
                      stmt, SQL_ATTR_USE_BOOKMARKS, &value, sizeof(value), nullptr),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, SQL_UB_OFF);

    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_SENSITIVITY,
                                (SQLPOINTER)SQL_INSENSITIVE, 0),
                  stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLGetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE, &value, sizeof(value), nullptr),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, SQL_CURSOR_STATIC);
    CHECK_ODBC_OK(SQLGetStmtAttr(
                      stmt, SQL_ATTR_CURSOR_SENSITIVITY, &value, sizeof(value), nullptr),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, SQL_INSENSITIVE);

    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                                (SQLPOINTER)SQL_CURSOR_FORWARD_ONLY, 0),
                  stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_SENSITIVITY,
                             (SQLPOINTER)SQL_SENSITIVE, 0),
              SQL_SUCCESS_WITH_INFO);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "01S02"));
    CHECK_ODBC_OK(SQLGetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE, &value, sizeof(value), nullptr),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, SQL_CURSOR_STATIC);
    CHECK_ODBC_OK(SQLGetStmtAttr(
                      stmt, SQL_ATTR_CURSOR_SENSITIVITY, &value, sizeof(value), nullptr),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, SQL_INSENSITIVE);

    CHECK_ODBC_OK(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                                (SQLPOINTER)SQL_CURSOR_FORWARD_ONLY, 0),
                  stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLSetStmtAttr(stmt, SQL_ATTR_USE_BOOKMARKS, (SQLPOINTER)SQL_UB_ON, 0),
              SQL_SUCCESS_WITH_INFO);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "01S02"));
    CHECK_ODBC_OK(SQLGetStmtAttr(
                      stmt, SQL_ATTR_USE_BOOKMARKS, &value, sizeof(value), nullptr),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(value, SQL_UB_OFF);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLForeignKeysEmpty) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLForeignKeys(stmt, nullptr, 0, nullptr, 0, (SQLCHAR*)"%", SQL_NTS,
                                 nullptr, 0, nullptr, 0, (SQLCHAR*)"%", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    SQLSMALLINT colCount = 0;
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &colCount), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(colCount, 14);
    ASSERT_EQ(SQLFetch(stmt), SQL_NO_DATA);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLColumnPrivilegesEmpty) {
    struct TExpectedColumn {
        const char* Name;
        SQLSMALLINT Type;
        SQLSMALLINT Nullable;
    };
    constexpr std::array<TExpectedColumn, 8> expected{{
        {"TABLE_CAT", SQL_VARCHAR, SQL_NULLABLE},
        {"TABLE_SCHEM", SQL_VARCHAR, SQL_NULLABLE},
        {"TABLE_NAME", SQL_VARCHAR, SQL_NO_NULLS},
        {"COLUMN_NAME", SQL_VARCHAR, SQL_NO_NULLS},
        {"GRANTOR", SQL_VARCHAR, SQL_NULLABLE},
        {"GRANTEE", SQL_VARCHAR, SQL_NO_NULLS},
        {"PRIVILEGE", SQL_VARCHAR, SQL_NO_NULLS},
        {"IS_GRANTABLE", SQL_VARCHAR, SQL_NULLABLE},
    }};

    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);

    SQLUSMALLINT supported = SQL_FALSE;
    CHECK_ODBC_OK(SQLGetFunctions(dbc, SQL_API_SQLCOLUMNPRIVILEGES, &supported),
                  dbc, SQL_HANDLE_DBC);
    EXPECT_EQ(supported, SQL_TRUE);

    CHECK_ODBC_OK(SQLColumnPrivileges(stmt, nullptr, 0, nullptr, 0,
                                      (SQLCHAR*)"does_not_exist", SQL_NTS,
                                      (SQLCHAR*)"%", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    SQLSMALLINT columnCount = 0;
    CHECK_ODBC_OK(SQLNumResultCols(stmt, &columnCount), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(columnCount, static_cast<SQLSMALLINT>(expected.size()));
    for (size_t index = 0; index < expected.size(); ++index) {
        char name[32] = {};
        SQLSMALLINT nameLength = 0;
        SQLSMALLINT type = 0;
        SQLULEN size = 0;
        SQLSMALLINT scale = 0;
        SQLSMALLINT nullable = 0;
        CHECK_ODBC_OK(SQLDescribeCol(
                          stmt, static_cast<SQLUSMALLINT>(index + 1),
                          reinterpret_cast<SQLCHAR*>(name), sizeof(name), &nameLength,
                          &type, &size, &scale, &nullable),
                      stmt, SQL_HANDLE_STMT);
        EXPECT_STREQ(name, expected[index].Name);
        EXPECT_EQ(type, expected[index].Type);
        EXPECT_EQ(nullable, expected[index].Nullable);
    }
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);

    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLPrimaryKeys) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE IF EXISTS test_primary_keys", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"CREATE TABLE test_primary_keys (id Int32, PRIMARY KEY (id))", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    const char* table = "/local/test_primary_keys";
    CHECK_ODBC_OK(SQLPrimaryKeys(stmt, nullptr, 0, nullptr, 0, (SQLCHAR*)table, SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    char columnName[64] = {};
    SQLLEN indicator = 0;
    SQLBindCol(stmt, 4, SQL_C_CHAR, columnName, sizeof(columnName), &indicator);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    EXPECT_STREQ(columnName, "id");
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLDescribeParamUnknown) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT ?", SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLSMALLINT dataType = -1, decimalDigits = -1, nullable = -1;
    SQLULEN paramSize = 123;
    EXPECT_EQ(SQLDescribeParam(stmt, 1, &dataType, &paramSize, &decimalDigits, &nullable), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HYC00"));
    EXPECT_EQ(dataType, -1);
    EXPECT_EQ(paramSize, 123);
    EXPECT_EQ(decimalDigits, -1);
    EXPECT_EQ(nullable, -1);
    SQLINTEGER value = 42;
    EXPECT_EQ(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_UNKNOWN_TYPE,
        0, 0, &value, 0, nullptr), SQL_ERROR);
    EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "HY004"));
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER,
        0, 0, &value, 0, nullptr), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecute(stmt), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLINTEGER actual = 0;
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_LONG, &actual, sizeof(actual), nullptr), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(actual, value);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLDescribeParamBound) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT ?", SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLINTEGER value = 42;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_LONG, SQL_INTEGER, 0, 0, &value, 0, nullptr),
                  stmt, SQL_HANDLE_STMT);
    SQLSMALLINT dataType = 0;
    SQLULEN paramSize = 0;
    SQLSMALLINT decimalDigits = 0;
    SQLSMALLINT nullable = 0;
    CHECK_ODBC_OK(SQLDescribeParam(stmt, 1, &dataType, &paramSize, &decimalDigits, &nullable),
                  stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(dataType, SQL_INTEGER);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLParamDataPutData) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    SQLExecDirect(stmt, (SQLCHAR*)"DROP TABLE IF EXISTS test_at_exec", SQL_NTS);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"CREATE TABLE test_at_exec (id Int32, val Text, PRIMARY KEY (id))", SQL_NTS),
        stmt, SQL_HANDLE_STMT);
    SQLFreeStmt(stmt, SQL_CLOSE);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"UPSERT INTO test_at_exec (id, val) VALUES (1, ? || ?)", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    SQLLEN atExec = SQL_DATA_AT_EXEC;
    SQLPOINTER parameterToken = &atExec;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 32, 0,
                                   parameterToken, 0, &atExec), stmt, SQL_HANDLE_STMT);
    SQLINTEGER secondToken = 0;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 32, 0,
                                   &secondToken, 0, &atExec), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLExecute(stmt), SQL_NEED_DATA);
    SQLPOINTER token = nullptr;
    ASSERT_EQ(SQLParamData(stmt, &token), SQL_NEED_DATA);
    EXPECT_EQ(token, parameterToken);
    const char part1[] = "hel";
    CHECK_ODBC_OK(SQLPutData(stmt, (SQLPOINTER)part1, sizeof(part1) - 1), stmt, SQL_HANDLE_STMT);
    const char part2[] = "lo";
    CHECK_ODBC_OK(SQLPutData(stmt, (SQLPOINTER)part2, sizeof(part2) - 1), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLPutData(stmt, (SQLPOINTER)"", 0), stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLParamData(stmt, &token), SQL_NEED_DATA);
    EXPECT_EQ(token, &secondToken);
    CHECK_ODBC_OK(SQLPutData(stmt, (SQLPOINTER)" wor", 4), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLPutData(stmt, (SQLPOINTER)"ld", 2), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLParamData(stmt, &token), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(SQLExecute(stmt), SQL_NEED_DATA);
    CHECK_ODBC_OK(SQLCancel(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLFreeStmt(stmt, SQL_RESET_PARAMS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT val FROM test_at_exec WHERE id = 1", SQL_NTS),
                  stmt, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    char actual[16] = {};
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_CHAR, actual, sizeof(actual), nullptr), stmt, SQL_HANDLE_STMT);
    EXPECT_STREQ(actual, "hello world");
    CHECK_ODBC_OK(SQLFreeStmt(stmt, SQL_CLOSE), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLPrepare(stmt, (SQLCHAR*)"SELECT ?", SQL_NTS), stmt, SQL_HANDLE_STMT);
    atExec = 0;
    CHECK_ODBC_OK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_INTEGER,
        10, 0, parameterToken, 0, &atExec), stmt, SQL_HANDLE_STMT);
    atExec = SQL_DATA_AT_EXEC;
    for (const auto& text : {std::string("bad"), std::string("4\0x", 3), std::string("42")}) {
        ASSERT_EQ(SQLExecute(stmt), SQL_NEED_DATA);
        ASSERT_EQ(SQLParamData(stmt, &token), SQL_NEED_DATA);
        CHECK_ODBC_OK(SQLPutData(stmt, (SQLPOINTER)text.data(), text.size()), stmt, SQL_HANDLE_STMT);
        const auto rc = SQLParamData(stmt, &token);
        EXPECT_EQ(rc, text == "42" ? SQL_SUCCESS : SQL_ERROR);
        if (rc == SQL_ERROR) EXPECT_TRUE(SqlStatePrefix(GetOdbcError(stmt, SQL_HANDLE_STMT), "22018"));
    }
    ASSERT_EQ(SQLFetch(stmt), SQL_SUCCESS);
    SQLINTEGER number = 0;
    CHECK_ODBC_OK(SQLGetData(stmt, 1, SQL_C_LONG, &number, sizeof(number), nullptr), stmt, SQL_HANDLE_STMT);
    EXPECT_EQ(number, 42);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLCancel) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLExecDirect(stmt,
        (SQLCHAR*)"SELECT * FROM AS_TABLE(ListMap(ListFromRange(1u, 1000000u), ($x)->(AsStruct($x AS v))))",
        SQL_NTS), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLCancel(stmt), stmt, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLExecDirect(stmt, (SQLCHAR*)"SELECT 1", SQL_NTS), stmt, SQL_HANDLE_STMT);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLFreeStmtDrop) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    ASSERT_EQ(SQLFreeStmt(stmt, SQL_DROP), SQL_SUCCESS);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLParamDataPutDataNts) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT first;
    SQLHSTMT second;
    SQLHDESC sharedApd;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &first), SQL_SUCCESS);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &second), SQL_SUCCESS);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DESC, dbc, &sharedApd), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLPrepare(first, (SQLCHAR*)"SELECT ?", SQL_NTS), first, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLPrepare(second, (SQLCHAR*)"SELECT ?", SQL_NTS), second, SQL_HANDLE_STMT);
    SQLLEN atExec = SQL_DATA_AT_EXEC;
    SQLINTEGER tokenMarker = 0;
    CHECK_ODBC_OK(SQLBindParameter(second, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 32, 0,
                                   &tokenMarker, 0, &atExec), second, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(first, SQL_ATTR_APP_PARAM_DESC, sharedApd, 0), first, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLBindParameter(first, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 32, 0,
                                   &tokenMarker, 0, &atExec), first, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetStmtAttr(second, SQL_ATTR_APP_PARAM_DESC, sharedApd, 0), second, SQL_HANDLE_STMT);

    SQLPOINTER token = nullptr;
    ASSERT_EQ(SQLExecute(first), SQL_NEED_DATA);
    ASSERT_EQ(SQLParamData(first, &token), SQL_NEED_DATA);
    CHECK_ODBC_OK(SQLPutData(first, (SQLPOINTER)"first", SQL_NTS), first, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLExecute(second), SQL_NEED_DATA);
    ASSERT_EQ(SQLParamData(second, &token), SQL_NEED_DATA);
    ASSERT_EQ(SQLPutData(second, (SQLPOINTER)"", 0), SQL_SUCCESS);
    const SQLRETURN secondRc = SQLParamData(second, &token);
    CHECK_ODBC_OK(secondRc, second, SQL_HANDLE_STMT);
    const SQLRETURN firstRc = SQLParamData(first, &token);
    CHECK_ODBC_OK(firstRc, first, SQL_HANDLE_STMT);

    SQLHSTMT statements[] = {first, second};
    const char* expected[] = {"first", ""};
    for (size_t i = 0; i < 2; ++i) {
        ASSERT_EQ(SQLFetch(statements[i]), SQL_SUCCESS);
        char actual[8] = {};
        CHECK_ODBC_OK(SQLGetData(statements[i], 1, SQL_C_CHAR, actual, sizeof(actual), nullptr),
                      statements[i], SQL_HANDLE_STMT);
        EXPECT_STREQ(actual, expected[i]);
    }
    SQLLEN nullInput = SQL_NULL_DATA;
    CHECK_ODBC_OK(SQLFreeStmt(first, SQL_CLOSE), first, SQL_HANDLE_STMT);
    CHECK_ODBC_OK(SQLSetDescField(sharedApd, 1, SQL_DESC_INDICATOR_PTR, &nullInput, 0), sharedApd, SQL_HANDLE_DESC);
    CHECK_ODBC_OK(SQLExecute(first), first, SQL_HANDLE_STMT);
    ASSERT_EQ(SQLFetch(first), SQL_SUCCESS);
    char value = 0;
    SQLLEN length = 0;
    CHECK_ODBC_OK(SQLGetData(first, 1, SQL_C_CHAR, &value, sizeof(value), &length), first, SQL_HANDLE_STMT);
    EXPECT_EQ(length, SQL_NULL_DATA);
    for (auto statement : statements) SQLFreeHandle(SQL_HANDLE_STMT, statement);
    SQLFreeHandle(SQL_HANDLE_DESC, sharedApd);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

TEST(CoreApi, SQLCancelIdle) {
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    AllocEnvAndConnect(&env, &dbc);
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    CHECK_ODBC_OK(SQLCancel(stmt), stmt, SQL_HANDLE_STMT);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}
