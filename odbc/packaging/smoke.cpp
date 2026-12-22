#ifdef _WIN32
#include <windows.h>
#endif
#include <sql.h>
#include <sqlext.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

void Check(SQLRETURN result, SQLSMALLINT type, SQLHANDLE handle, const char* operation) {
    if (SQL_SUCCEEDED(result)) {
        return;
    }

    SQLCHAR state[6]{};
    SQLCHAR message[512]{};
    if (handle && SQL_SUCCEEDED(SQLGetDiagRec(
            type, handle, 1, state, nullptr, message, sizeof(message), nullptr))) {
        std::fprintf(stderr, "%s failed [%s]: %s\n", operation,
                     reinterpret_cast<const char*>(state), reinterpret_cast<const char*>(message));
    } else {
        std::fprintf(stderr, "%s failed with ODBC return code %d\n", operation, result);
    }
    std::exit(EXIT_FAILURE);
}

} // namespace

int main(int argc, char** argv) {
    const bool loadOnly = argc == 3 && std::strcmp(argv[2], "--load-only") == 0;
    const bool checkDsn = argc == 3 && std::strcmp(argv[2], "--check-dsn") == 0;
    if (argc != 2 && !loadOnly && !checkDsn) {
        std::fprintf(stderr, "Usage: %s CONNECTION_STRING [--load-only]\n", argv[0]);
        return EXIT_FAILURE;
    }

    SQLHENV env = SQL_NULL_HENV;
    SQLHDBC dbc = SQL_NULL_HDBC;
    SQLHSTMT stmt = SQL_NULL_HSTMT;
    Check(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env), SQL_HANDLE_ENV, env, "SQLAllocHandle(ENV)");
    Check(SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, reinterpret_cast<SQLPOINTER>(SQL_OV_ODBC3), 0),
          SQL_HANDLE_ENV, env, "SQLSetEnvAttr");
    Check(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc), SQL_HANDLE_ENV, env, "SQLAllocHandle(DBC)");
    if (loadOnly || checkDsn) {
        // Verify that the driver manager loaded our driver without contacting YDB.
        std::string connection = checkDsn ? argv[1] : std::string("AuthMode=odbc-smoke-invalid;") + argv[1];
        const char* expected = checkDsn ? "Static authentication requires Password"
                                       : "Unknown authentication mode: odbc-smoke-invalid";
        const auto result = SQLDriverConnect(dbc, nullptr, reinterpret_cast<SQLCHAR*>(&connection.front()),
                                              SQL_NTS, nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT);
        SQLCHAR state[6]{};
        SQLCHAR message[512]{};
        Check(SQLGetDiagRec(SQL_HANDLE_DBC, dbc, 1, state, nullptr, message, sizeof(message), nullptr),
              SQL_HANDLE_DBC, dbc, "Read driver load diagnostic");
        if (result != SQL_ERROR || std::strcmp(reinterpret_cast<const char*>(state), "28000") != 0
            || !std::strstr(reinterpret_cast<const char*>(message), expected)) {
            std::fprintf(stderr, "Unexpected driver load diagnostic [%s]: %s\n",
                         reinterpret_cast<const char*>(state), reinterpret_cast<const char*>(message));
            return EXIT_FAILURE;
        }
        Check(SQLFreeHandle(SQL_HANDLE_DBC, dbc), SQL_HANDLE_DBC, dbc, "SQLFreeHandle(DBC)");
        Check(SQLFreeHandle(SQL_HANDLE_ENV, env), SQL_HANDLE_ENV, env, "SQLFreeHandle(ENV)");
        return EXIT_SUCCESS;
    }
    Check(SQLDriverConnect(dbc, nullptr, reinterpret_cast<SQLCHAR*>(argv[1]), SQL_NTS,
                           nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT),
          SQL_HANDLE_DBC, dbc, "SQLDriverConnect");

    char dbmsName[16]{};
    Check(SQLGetInfo(dbc, SQL_DBMS_NAME, dbmsName, sizeof(dbmsName), nullptr),
          SQL_HANDLE_DBC, dbc, "SQLGetInfo");
    Check(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_HANDLE_DBC, dbc, "SQLAllocHandle(STMT)");
    Check(SQLGetTypeInfo(stmt, SQL_INTEGER), SQL_HANDLE_STMT, stmt, "SQLGetTypeInfo");
    Check(SQLFetch(stmt), SQL_HANDLE_STMT, stmt, "SQLFetch");

    char typeName[16]{};
    SQLLEN typeNameLength = 0;
    Check(SQLGetData(stmt, 1, SQL_C_CHAR, typeName, sizeof(typeName), &typeNameLength),
          SQL_HANDLE_STMT, stmt, "SQLGetData");
    if (std::strcmp(dbmsName, "YDB") != 0 || std::strcmp(typeName, "Int32") != 0) {
        std::fprintf(stderr, "Unexpected ODBC metadata: DBMS %s, integer type %s\n", dbmsName, typeName);
        return EXIT_FAILURE;
    }

    Check(SQLFreeHandle(SQL_HANDLE_STMT, stmt), SQL_HANDLE_STMT, stmt, "SQLFreeHandle(STMT)");
    Check(SQLDisconnect(dbc), SQL_HANDLE_DBC, dbc, "SQLDisconnect");
    Check(SQLFreeHandle(SQL_HANDLE_DBC, dbc), SQL_HANDLE_DBC, dbc, "SQLFreeHandle(DBC)");
    Check(SQLFreeHandle(SQL_HANDLE_ENV, env), SQL_HANDLE_ENV, env, "SQLFreeHandle(ENV)");
    std::puts("YDB ODBC driver and Int32 metadata verified");
}
