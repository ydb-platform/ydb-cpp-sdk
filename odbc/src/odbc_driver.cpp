#include "environment.h"
#include "connection.h"
#include "statement.h"
#include "metadata.h"
#include "descriptor.h"

#include "utils/util.h"
#include "utils/error_manager.h"

#include "odbc_compat.h"

#include <util/charset/wide.h>

#include <algorithm>
#include <optional>
#include <memory>

namespace {
    namespace Odbc = NYdb::NOdbc;
    using Odbc::TConnection;
    using Odbc::TDescriptor;
    using Odbc::TEnvironment;
    using Odbc::TStatement;

    template<Odbc::ECallMode Mode = Odbc::ECallMode::Ordinary, class Handle, bool Exclusive = false, class Fn>
    SQLRETURN Call(SQLHANDLE handle, Fn&& fn) {
        return Odbc::CallOdbc<Mode, Handle, Exclusive>(handle, std::forward<Fn>(fn));
    }

    template<class Char, bool PreserveNull = false>
    struct TLazyText {
        Char* Value;
        SQLINTEGER Length;
        auto Resolve() const {
            if constexpr (PreserveNull) {
                return Value ? std::optional{Odbc::GetString(Value, Length)} : std::nullopt;
            } else {
                return Odbc::GetString(Value, Length);
            }
        }
    };

    template<class T>
    decltype(auto) Resolve(T& value) {
        if constexpr (requires { value.Resolve(); }) {
            return value.Resolve();
        } else {
            return (value);
        }
    }

    template<class Char>
    TLazyText<Char> Text(Char* value, SQLINTEGER length) {
        return {value, length};
    }

    template<class Char>
    TLazyText<Char, true> OptionalText(Char* value, SQLINTEGER length) {
        return {value, length};
    }

    template<class Handle, auto Method, bool Exclusive = false, class... Args>
    SQLRETURN Forward(SQLHANDLE handle, Args&&... args) {
        return Call<Odbc::ECallMode::Ordinary, Handle, Exclusive>(handle, [&](Handle* value) {
            return Odbc::InvokeOdbc(Method, value, Resolve(args)...);
        });
    }

    template<bool Execute, class Char>
    SQLRETURN Prepare(SQLHSTMT handle, Char* sql, SQLINTEGER length) {
        return Call<Odbc::ECallMode::Ordinary, TStatement>(handle, [&](auto* statement) {
            const SQLRETURN result = statement->Prepare(Odbc::GetString(sql, length));
            return Execute && result == SQL_SUCCESS ? statement->Execute() : result;
        });
    }

    template<class Handle>
    SQLRETURN Free(SQLHANDLE handle) {
        // Destruction must follow release of the handle's operation lock.
        std::unique_ptr<Handle> consumed;
        return Call<Odbc::ECallMode::Consuming, Handle,
                    std::is_same_v<Handle, TConnection> || std::is_same_v<Handle, TDescriptor>>(handle, [&](Handle* value) {
            if constexpr (std::is_same_v<Handle, TEnvironment>) {
                if (value->HasChildren()) {
                    return value->AddError("HY010", 0, "Connection handles are still allocated");
                }
            } else if constexpr (std::is_same_v<Handle, TConnection>) {
                if (value->IsConnected()) {
                    return value->AddError("HY010", 0, "Connection must be disconnected before freeing");
                }
                if (value->HasChildren()) {
                    return value->AddError("HY010", 0, "Statement or descriptor handles are still allocated");
                }
            } else if constexpr (std::is_same_v<Handle, TDescriptor>) {
                if (value->GetDescType() != Odbc::EDescType::Explicit) {
                    return value->AddError("HY017", 0, "Invalid use of an automatically allocated descriptor handle");
                }
                for (auto* child : value->GetConnection().GetChildren()) {
                    if (auto* statement = dynamic_cast<TStatement*>(child)) {
                        statement->ResetDescriptor(*value);
                    }
                }
            } else if constexpr (std::is_same_v<Handle, TStatement>) {
                if (value->NeedsData()) {
                    return value->AddError("HY010", 0, "Statement still needs parameter data");
                }
            }
            if (auto* parent = value->GetParent()) {
                parent->RemoveChild(value);
            }
            consumed.reset(value);
            return static_cast<SQLRETURN>(SQL_SUCCESS);
        });
    }

    template<class Handle>
    SQLRETURN Allocate(SQLHANDLE parentHandle, SQLHANDLE* output) {
        if constexpr (std::is_same_v<Handle, TEnvironment>) {
            if (!output) {
                return SQL_ERROR;
            }
            try {
                *output = static_cast<Odbc::THandle*>(new TEnvironment());
                return SQL_SUCCESS;
            } catch (...) {
                return SQL_ERROR;
            }
        } else {
            using Parent = std::conditional_t<std::is_same_v<Handle, TConnection>, TEnvironment, TConnection>;
            return Call<Odbc::ECallMode::Ordinary, Parent>(parentHandle, [&](Parent* parent) -> SQLRETURN {
                if (!output) {
                    return parent->AddError("HY009", 0, "Output handle pointer is null");
                }
                if constexpr (std::is_same_v<Parent, TConnection>) {
                    if (!parent->IsConnected()) {
                        return parent->AddError("08003", 0, "Connection not open");
                    }
                }
                auto value = std::make_unique<Handle>(parent);
                parent->AddChild(value.get());
                *output = static_cast<Odbc::THandle*>(value.release());
                return SQL_SUCCESS;
            });
        }
    }

    template<NYdb::NOdbc::ECallMode Mode, class Fn>
    SQLRETURN VisitHandle(SQLSMALLINT type, SQLHANDLE handle, Fn&& fn) {
        switch (type) {
            case SQL_HANDLE_ENV: return Call<Mode, TEnvironment>(handle, fn);
            case SQL_HANDLE_DBC: return Call<Mode, TConnection>(handle, fn);
            case SQL_HANDLE_STMT: return Call<Mode, TStatement>(handle, fn);
            case SQL_HANDLE_DESC: return Call<Mode, TDescriptor>(handle, fn);
            default: return SQL_ERROR;
        }
    }

    SQLRETURN WriteWideCatalog(TConnection& connection, SQLWCHAR* output,
                               SQLINTEGER bufferLength, SQLINTEGER* length) {
        constexpr SQLINTEGER unit = sizeof(SQLWCHAR);
        static_assert(unit == sizeof(wchar16) || unit == sizeof(wchar32));
        if (!output && !length) {
            return Odbc::Diag::AddNullPointer(connection);
        }
        if (bufferLength < 0 || bufferLength % unit != 0 || (output && bufferLength == 0)) {
            return Odbc::Diag::AddInvalidBufferLength(connection);
        }

        const auto catalog = [&] {
            if constexpr (unit == sizeof(wchar16)) {
                return UTF8ToWide<true>(connection.GetDatabaseName());
            } else {
                return UTF8ToUTF32<true>(connection.GetDatabaseName());
            }
        }();
        if (length) {
            *length = static_cast<SQLINTEGER>(catalog.size() * unit);
        }
        if (!output) {
            return SQL_SUCCESS;
        }

        size_t copied = std::min(catalog.size(), static_cast<size_t>(bufferLength / unit - 1));
        if constexpr (unit == sizeof(wchar16)) {
            if (copied && IsW16SurrogateLead(catalog[copied - 1])) {
                --copied;
            }
        }
        std::copy_n(catalog.data(), copied, output);
        output[copied] = 0;
        return copied == catalog.size() ? SQL_SUCCESS : Odbc::Diag::AddRightTruncated(connection);
    }

}

extern "C" {

#define ODBC_FORWARD(NAME, HANDLE, METHOD, SIGNATURE, ARGUMENTS) \
    SQLRETURN SQL_API NAME SIGNATURE {                           \
        return Forward<HANDLE, &METHOD> ARGUMENTS;               \
    }

#define ODBC_EXCLUSIVE(NAME, HANDLE, METHOD, SIGNATURE, ARGUMENTS) \
    SQLRETURN SQL_API NAME SIGNATURE {                           \
        return Forward<HANDLE, &METHOD, true> ARGUMENTS;           \
    }

#define ODBC_PREPARE(NAME, CHAR, EXECUTE)                                      \
    SQLRETURN SQL_API NAME(                                                    \
        SQLHSTMT statementHandle, CHAR* statementText, SQLINTEGER textLength) { \
        return Prepare<EXECUTE>(statementHandle, statementText, textLength);    \
    }

SQLRETURN SQL_API SQLAllocHandle(SQLSMALLINT handleType, 
                                 SQLHANDLE inputHandle,
                                 SQLHANDLE* outputHandle) {
    if (outputHandle) {
        *outputHandle = SQL_NULL_HANDLE;
    }

    switch (handleType) {
        case SQL_HANDLE_ENV: return Allocate<TEnvironment>(inputHandle, outputHandle);
        case SQL_HANDLE_DBC: return Allocate<TConnection>(inputHandle, outputHandle);
        case SQL_HANDLE_STMT: return Allocate<TStatement>(inputHandle, outputHandle);
        case SQL_HANDLE_DESC: return Allocate<TDescriptor>(inputHandle, outputHandle);
        default: return SQL_ERROR;
    }
}

SQLRETURN SQL_API SQLAllocStmt(SQLHDBC connectionHandle, SQLHSTMT* statementHandle) {
    if (statementHandle) {
        *statementHandle = SQL_NULL_HSTMT;
    }
    return Allocate<TStatement>(connectionHandle, statementHandle);
}

SQLRETURN SQL_API SQLFreeHandle(SQLSMALLINT handleType, SQLHANDLE handle) {
    switch (handleType) {
        case SQL_HANDLE_ENV: return Free<TEnvironment>(handle);
        case SQL_HANDLE_DBC: return Free<TConnection>(handle);
        case SQL_HANDLE_STMT: return Free<TStatement>(handle);
        case SQL_HANDLE_DESC: return Free<TDescriptor>(handle);
        default: return SQL_INVALID_HANDLE;
    }
}

SQLRETURN SQL_API SQLSetEnvAttr(SQLHENV environmentHandle,
                                SQLINTEGER attribute,
                                SQLPOINTER value,
                                SQLINTEGER stringLength) {
    return Call<Odbc::ECallMode::Ordinary, TEnvironment>(environmentHandle, [&](auto* env) {
        return env->SetAttribute(attribute, value, stringLength);
    });
}

SQLRETURN SQL_API SQLGetEnvAttr(SQLHENV environmentHandle,
                                SQLINTEGER attribute,
                                SQLPOINTER value,
                                SQLINTEGER bufferLength,
                                SQLINTEGER* stringLengthPtr) {
    return Call<Odbc::ECallMode::Ordinary, TEnvironment>(environmentHandle, [&](auto* env) {
        return env->GetAttribute(
            attribute, value, bufferLength, stringLengthPtr);
    });
}

ODBC_EXCLUSIVE(SQLDriverConnect, TConnection, TConnection::DriverConnect,
    (SQLHDBC connectionHandle, SQLHWND, SQLCHAR* inConnectionString,
     SQLSMALLINT stringLength1, SQLCHAR* outConnectionString, SQLSMALLINT bufferLength,
     SQLSMALLINT* stringLength2Ptr, SQLUSMALLINT completion),
    (connectionHandle, Text(inConnectionString, stringLength1), outConnectionString,
     bufferLength, stringLength2Ptr, completion))

ODBC_EXCLUSIVE(SQLConnect, TConnection, TConnection::Connect,
    (SQLHDBC connectionHandle, SQLCHAR* serverName, SQLSMALLINT nameLength1,
     SQLCHAR* userName, SQLSMALLINT nameLength2,
     SQLCHAR* authentication, SQLSMALLINT nameLength3),
    (connectionHandle, Text(serverName, nameLength1), Text(userName, nameLength2),
     Text(authentication, nameLength3)))

ODBC_EXCLUSIVE(SQLDisconnect, TConnection, TConnection::Disconnect,
    (SQLHDBC connectionHandle), (connectionHandle))

ODBC_PREPARE(SQLExecDirect, SQLCHAR, true)
ODBC_PREPARE(SQLExecDirectW, SQLWCHAR, true)
ODBC_PREPARE(SQLPrepare, SQLCHAR, false)
ODBC_PREPARE(SQLPrepareW, SQLWCHAR, false)

ODBC_FORWARD(SQLExecute, TStatement, TStatement::Execute,
    (SQLHSTMT statementHandle), (statementHandle))
ODBC_FORWARD(SQLFetch, TStatement, TStatement::Fetch,
    (SQLHSTMT statementHandle), (statementHandle))

ODBC_FORWARD(SQLGetData, TStatement, TStatement::GetData,
    (SQLHSTMT statementHandle, SQLUSMALLINT columnNumber, SQLSMALLINT targetType,
     SQLPOINTER targetValue, SQLLEN bufferLength, SQLLEN* strLenOrInd),
    (statementHandle, columnNumber, targetType, targetValue, bufferLength, strLenOrInd))

ODBC_FORWARD(SQLBindCol, TStatement, TStatement::BindCol,
    (SQLHSTMT statementHandle, SQLUSMALLINT columnNumber, SQLSMALLINT targetType,
     SQLPOINTER targetValue, SQLLEN bufferLength, SQLLEN* strLenOrInd),
    (statementHandle, columnNumber, targetType, targetValue, bufferLength, strLenOrInd))

SQLRETURN SQL_API SQLGetDiagRec(SQLSMALLINT handleType,
                                SQLHANDLE handle,
                                SQLSMALLINT recNumber,
                                SQLCHAR* sqlState,
                                SQLINTEGER* nativeError,
                                SQLCHAR* messageText,
                                SQLSMALLINT bufferLength,
                                SQLSMALLINT* textLength) {
    return VisitHandle<NYdb::NOdbc::ECallMode::Diagnostic>(handleType, handle, [&](auto* typed) {
        return typed->GetDiagRec(
            recNumber, sqlState, nativeError, messageText, bufferLength, textLength);
    });
}

SQLRETURN SQL_API SQLGetDiagField(SQLSMALLINT handleType,
                                  SQLHANDLE handle,
                                  SQLSMALLINT recNumber,
                                  SQLSMALLINT diagIdentifier,
                                  SQLPOINTER diagInfoPtr,
                                  SQLSMALLINT bufferLength,
                                  SQLSMALLINT* stringLengthPtr) {
    return VisitHandle<NYdb::NOdbc::ECallMode::Diagnostic>(handleType, handle, [&](auto* typed) {
        return typed->GetDiagField(
            recNumber, diagIdentifier, diagInfoPtr, bufferLength, stringLengthPtr);
    });
}

ODBC_FORWARD(SQLBindParameter, TStatement, TStatement::BindParameter,
    (SQLHSTMT statementHandle, SQLUSMALLINT paramNumber, SQLSMALLINT inputOutputType,
     SQLSMALLINT valueType, SQLSMALLINT parameterType, SQLULEN columnSize,
     SQLSMALLINT decimalDigits, SQLPOINTER parameterValuePtr, SQLLEN bufferLength,
     SQLLEN* strLenOrIndPtr),
    (statementHandle, paramNumber, inputOutputType, valueType, parameterType, columnSize,
     decimalDigits, parameterValuePtr, bufferLength, strLenOrIndPtr))

SQLRETURN SQL_API SQLEndTran(SQLSMALLINT handleType, SQLHANDLE handle, SQLSMALLINT completionType) {
    if (handleType == SQL_HANDLE_ENV) {
        return Forward<TEnvironment, &TEnvironment::EndTran>(handle, completionType);
    }
    if (handleType == SQL_HANDLE_DBC) {
        const auto preflight = Call<Odbc::ECallMode::Ordinary, TConnection>(handle, [&](auto* connection) {
            if (completionType != SQL_COMMIT && completionType != SQL_ROLLBACK) {
                throw Odbc::TOdbcException("HY012", 0, "Invalid transaction operation code");
            }
            return connection->GetAutocommit() ? SQL_SUCCESS : SQL_NO_DATA;
        });
        if (preflight != SQL_NO_DATA) {
            return preflight;
        }
        return Call<Odbc::ECallMode::Ordinary, TConnection, true>(handle, [&](auto* connection) {
            if (completionType == SQL_COMMIT) {
                return connection->CommitTx();
            }
            return connection->RollbackTx();
        });
    }
    return SQL_INVALID_HANDLE;
}

ODBC_EXCLUSIVE(SQLSetConnectAttr, TConnection, TConnection::SetConnectAttr,
    (SQLHDBC connectionHandle, SQLINTEGER attribute, SQLPOINTER value,
     SQLINTEGER stringLength),
    (connectionHandle, attribute, value, stringLength))

SQLRETURN SQL_API SQLSetConnectAttrW(SQLHDBC connectionHandle, SQLINTEGER attribute,
                                    SQLPOINTER value, SQLINTEGER stringLength) {
    return Call<Odbc::ECallMode::Ordinary, TConnection, true>(connectionHandle, [&](auto* connection) {
        if (attribute != SQL_ATTR_CURRENT_CATALOG || !value) {
            return connection->SetConnectAttr(attribute, value, stringLength);
        }
        constexpr SQLINTEGER unit = sizeof(SQLWCHAR);
        if (stringLength != SQL_NTS && (stringLength < 0 || stringLength % unit != 0)) {
            return Odbc::Diag::AddInvalidBufferLength(*connection);
        }
        std::string catalog = Odbc::GetString(static_cast<SQLWCHAR*>(value),
            stringLength == SQL_NTS ? SQL_NTS : stringLength / unit);
        return connection->SetConnectAttr(attribute, catalog.data(), static_cast<SQLINTEGER>(catalog.size()));
    });
}

ODBC_FORWARD(SQLGetConnectAttr, TConnection, TConnection::GetConnectAttr,
    (SQLHDBC connectionHandle, SQLINTEGER attribute, SQLPOINTER value,
     SQLINTEGER bufferLength, SQLINTEGER* stringLengthPtr),
    (connectionHandle, attribute, value, bufferLength, stringLengthPtr))

SQLRETURN SQL_API SQLGetConnectAttrW(SQLHDBC connectionHandle, SQLINTEGER attribute,
                                    SQLPOINTER value, SQLINTEGER bufferLength, SQLINTEGER* stringLengthPtr) {
    return Call<Odbc::ECallMode::Ordinary, TConnection>(connectionHandle, [&](auto* connection) -> SQLRETURN {
        if (attribute == SQL_ATTR_CURRENT_CATALOG) {
            return WriteWideCatalog(*connection, static_cast<SQLWCHAR*>(value), bufferLength, stringLengthPtr);
        }
        return connection->GetConnectAttr(attribute, value, bufferLength, stringLengthPtr);
    });
}

ODBC_FORWARD(SQLColumns, TStatement, TStatement::Columns,
    (SQLHSTMT statementHandle, SQLCHAR* catalogName, SQLSMALLINT nameLength1,
     SQLCHAR* schemaName, SQLSMALLINT nameLength2, SQLCHAR* tableName,
     SQLSMALLINT nameLength3, SQLCHAR* columnName, SQLSMALLINT nameLength4),
    (statementHandle, OptionalText(catalogName, nameLength1), OptionalText(schemaName, nameLength2),
     OptionalText(tableName, nameLength3), OptionalText(columnName, nameLength4)))

ODBC_FORWARD(SQLTables, TStatement, TStatement::Tables,
    (SQLHSTMT statementHandle, SQLCHAR* catalogName, SQLSMALLINT nameLength1,
     SQLCHAR* schemaName, SQLSMALLINT nameLength2, SQLCHAR* tableName,
     SQLSMALLINT nameLength3, SQLCHAR* tableType, SQLSMALLINT nameLength4),
    (statementHandle, OptionalText(catalogName, nameLength1), OptionalText(schemaName, nameLength2),
     OptionalText(tableName, nameLength3), OptionalText(tableType, nameLength4)))

ODBC_FORWARD(SQLCloseCursor, TStatement, TStatement::Close,
    (SQLHSTMT statementHandle), (statementHandle, false))

SQLRETURN SQL_API SQLFreeStmt(SQLHSTMT statementHandle, SQLUSMALLINT option) {
    if (option == SQL_DROP) {
        return SQLFreeHandle(SQL_HANDLE_STMT, statementHandle);
    }
    return Call<Odbc::ECallMode::Ordinary, TStatement>(statementHandle, [&](auto* stmt) -> SQLRETURN {
        switch (option) {
            case SQL_CLOSE:
                return stmt->Close(true);
            case SQL_UNBIND:
                stmt->UnbindColumns();
                return SQL_SUCCESS;
            case SQL_RESET_PARAMS:
                stmt->ResetParams();
                return SQL_SUCCESS;
            default:
                throw NYdb::NOdbc::TOdbcException("HY000", 0, "Invalid option");
        }
    });
}

SQLRETURN SQL_API SQLFetchScroll(SQLHSTMT statementHandle, SQLSMALLINT fetchOrientation, SQLLEN fetchOffset) {
    return Forward<TStatement, &TStatement::FetchScroll>(
        statementHandle, fetchOrientation, fetchOffset);
}

ODBC_FORWARD(SQLExtendedFetch, TStatement, TStatement::ExtendedFetch,
    (SQLHSTMT statementHandle, SQLUSMALLINT fetchOrientation, SQLLEN fetchOffset,
     SQLULEN* rowCount, SQLUSMALLINT* rowStatus),
    (statementHandle, fetchOrientation, fetchOffset, rowCount, rowStatus))

ODBC_FORWARD(SQLRowCount, TStatement, TStatement::RowCount,
    (SQLHSTMT statementHandle, SQLLEN* rowCount), (statementHandle, rowCount))

ODBC_FORWARD(SQLNumResultCols, TStatement, TStatement::NumResultCols,
    (SQLHSTMT statementHandle, SQLSMALLINT* colCount), (statementHandle, colCount))

ODBC_FORWARD(SQLDescribeCol, TStatement, Odbc::NMetadata::DescribeCol,
    (SQLHSTMT statementHandle, SQLUSMALLINT columnNumber, SQLCHAR* columnName,
     SQLSMALLINT bufferLength, SQLSMALLINT* nameLengthPtr, SQLSMALLINT* dataTypePtr,
     SQLULEN* columnSizePtr, SQLSMALLINT* decimalDigitsPtr, SQLSMALLINT* nullablePtr),
    (statementHandle, columnNumber, columnName, bufferLength, nameLengthPtr, dataTypePtr,
     columnSizePtr, decimalDigitsPtr, nullablePtr))

ODBC_FORWARD(SQLMoreResults, TStatement, TStatement::MoreResults,
    (SQLHSTMT statementHandle), (statementHandle))

SQLRETURN SQL_API SQLGetFunctions(SQLHDBC connectionHandle, SQLUSMALLINT functionId, SQLUSMALLINT* supportedPtr) {
    return Call<Odbc::ECallMode::Ordinary, TConnection>(connectionHandle, [&](auto*) {
        return NYdb::NOdbc::NMetadata::GetFunctions(functionId, supportedPtr);
    });
}

ODBC_FORWARD(SQLSetStmtAttr, TStatement, TStatement::SetStmtAttr,
    (SQLHSTMT statementHandle, SQLINTEGER attribute, SQLPOINTER value,
     SQLINTEGER stringLength),
    (statementHandle, attribute, value, stringLength))

ODBC_FORWARD(SQLGetStmtAttr, TStatement, TStatement::GetStmtAttr,
    (SQLHSTMT statementHandle, SQLINTEGER attribute, SQLPOINTER value,
     SQLINTEGER bufferLength, SQLINTEGER* stringLengthPtr),
    (statementHandle, attribute, value, bufferLength, stringLengthPtr))

ODBC_FORWARD(SQLGetInfo, TConnection, Odbc::NMetadata::GetInfo,
    (SQLHDBC connectionHandle, SQLUSMALLINT infoType, SQLPOINTER infoValuePtr,
     SQLSMALLINT bufferLength, SQLSMALLINT* stringLengthPtr),
    (connectionHandle, infoType, infoValuePtr, bufferLength, stringLengthPtr))

ODBC_FORWARD(SQLGetTypeInfo, TStatement, TStatement::GetTypeInfo,
    (SQLHSTMT statementHandle, SQLSMALLINT dataType), (statementHandle, dataType))

ODBC_FORWARD(SQLStatistics, TStatement, TStatement::Statistics,
    (SQLHSTMT statementHandle, SQLCHAR* catalogName, SQLSMALLINT nameLength1,
     SQLCHAR* schemaName, SQLSMALLINT nameLength2, SQLCHAR* tableName,
     SQLSMALLINT nameLength3, SQLUSMALLINT unique, SQLUSMALLINT reserved),
    (statementHandle, OptionalText(catalogName, nameLength1), OptionalText(schemaName, nameLength2),
     OptionalText(tableName, nameLength3), unique, reserved))

ODBC_FORWARD(SQLSpecialColumns, TStatement, TStatement::SpecialColumns,
    (SQLHSTMT statementHandle, SQLUSMALLINT identifierType, SQLCHAR* catalogName,
     SQLSMALLINT nameLength1, SQLCHAR* schemaName, SQLSMALLINT nameLength2,
     SQLCHAR* tableName, SQLSMALLINT nameLength3, SQLUSMALLINT scope, SQLUSMALLINT nullable),
    (statementHandle, OptionalText(catalogName, nameLength1), OptionalText(schemaName, nameLength2),
     OptionalText(tableName, nameLength3), identifierType, scope, nullable))

ODBC_FORWARD(SQLColAttribute, TStatement, Odbc::NMetadata::ColAttribute,
    (SQLHSTMT statementHandle, SQLUSMALLINT columnNumber, SQLUSMALLINT fieldIdentifier,
     SQLPOINTER characterAttributePtr, SQLSMALLINT bufferLength,
     SQLSMALLINT* stringLengthAttributePtr, SQLLEN* numericAttributePtr),
    (statementHandle, columnNumber, fieldIdentifier, characterAttributePtr, bufferLength,
     stringLengthAttributePtr, numericAttributePtr))

ODBC_FORWARD(SQLNumParams, TStatement, TStatement::NumParams,
    (SQLHSTMT statementHandle, SQLSMALLINT* paramCountPtr),
    (statementHandle, paramCountPtr))

ODBC_FORWARD(SQLDescribeParam, TStatement, TStatement::DescribeParam,
    (SQLHSTMT statementHandle, SQLUSMALLINT paramNumber, SQLSMALLINT* dataTypePtr,
     SQLULEN* paramSizePtr, SQLSMALLINT* decimalDigitsPtr, SQLSMALLINT* nullablePtr),
    (statementHandle, paramNumber, dataTypePtr, paramSizePtr, decimalDigitsPtr, nullablePtr))

ODBC_FORWARD(SQLParamData, TStatement, TStatement::ParamData,
    (SQLHSTMT statementHandle, SQLPOINTER* valuePtr), (statementHandle, valuePtr))
ODBC_FORWARD(SQLPutData, TStatement, TStatement::PutData,
    (SQLHSTMT statementHandle, SQLPOINTER data, SQLLEN strLenOrInd),
    (statementHandle, data, strLenOrInd))
SQLRETURN SQL_API SQLCancel(SQLHSTMT statementHandle) {
    auto* stmt = Odbc::CheckedHandle<TStatement>(statementHandle);
    return stmt ? stmt->Cancel() : SQL_INVALID_HANDLE;
}

ODBC_FORWARD(SQLNativeSql, TConnection, TConnection::NativeSql,
    (SQLHDBC connectionHandle, SQLCHAR* inNativeSql, SQLINTEGER textLength1,
     SQLCHAR* outNativeSql, SQLINTEGER bufferLength, SQLINTEGER* outLengthPtr),
    (connectionHandle, Text(inNativeSql, textLength1),
     outNativeSql, bufferLength, outLengthPtr))

ODBC_FORWARD(SQLSetCursorName, TStatement, TStatement::SetCursorName,
    (SQLHSTMT statementHandle, SQLCHAR* cursorName, SQLSMALLINT nameLength),
    (statementHandle, Text(cursorName, nameLength)))

ODBC_FORWARD(SQLGetCursorName, TStatement, TStatement::GetCursorName,
    (SQLHSTMT statementHandle, SQLCHAR* cursorName, SQLSMALLINT bufferLength,
     SQLSMALLINT* nameLengthPtr),
    (statementHandle, cursorName, bufferLength, nameLengthPtr))

ODBC_FORWARD(SQLPrimaryKeys, TStatement, TStatement::PrimaryKeys,
    (SQLHSTMT statementHandle, SQLCHAR* catalogName, SQLSMALLINT nameLength1,
     SQLCHAR* schemaName, SQLSMALLINT nameLength2,
     SQLCHAR* tableName, SQLSMALLINT nameLength3),
    (statementHandle, OptionalText(catalogName, nameLength1), OptionalText(schemaName, nameLength2),
     OptionalText(tableName, nameLength3)))

ODBC_FORWARD(SQLForeignKeys, TStatement, TStatement::ForeignKeys,
    (SQLHSTMT statementHandle, SQLCHAR* pkCatalogName, SQLSMALLINT nameLength1,
     SQLCHAR* pkSchemaName, SQLSMALLINT nameLength2,
     SQLCHAR* pkTableName, SQLSMALLINT nameLength3,
     SQLCHAR* fkCatalogName, SQLSMALLINT nameLength4,
     SQLCHAR* fkSchemaName, SQLSMALLINT nameLength5,
     SQLCHAR* fkTableName, SQLSMALLINT nameLength6),
    (statementHandle, Text(pkCatalogName, nameLength1), Text(pkSchemaName, nameLength2),
     Text(pkTableName, nameLength3), Text(fkCatalogName, nameLength4),
     Text(fkSchemaName, nameLength5), Text(fkTableName, nameLength6)))

ODBC_FORWARD(SQLColumnPrivileges, TStatement, TStatement::ColumnPrivileges,
    (SQLHSTMT statementHandle, SQLCHAR* catalogName, SQLSMALLINT nameLength1,
     SQLCHAR* schemaName, SQLSMALLINT nameLength2,
     SQLCHAR* tableName, SQLSMALLINT nameLength3,
     SQLCHAR* columnName, SQLSMALLINT nameLength4),
    (statementHandle, Text(catalogName, nameLength1), Text(schemaName, nameLength2),
     Text(tableName, nameLength3), Text(columnName, nameLength4)))

SQLRETURN SQL_API SQLGetDescField(SQLHDESC descriptorHandle, SQLSMALLINT recNumber,
     SQLSMALLINT fieldIdentifier, SQLPOINTER value, SQLINTEGER bufferLength, SQLINTEGER* stringLengthPtr) {
    const bool resultMetadata = fieldIdentifier == SQL_DESC_COUNT || (recNumber > 0
        && fieldIdentifier != SQL_DESC_ALLOC_TYPE && fieldIdentifier != SQL_DESC_ARRAY_SIZE
        && fieldIdentifier != SQL_DESC_BIND_TYPE && fieldIdentifier != SQL_DESC_BIND_OFFSET_PTR
        && fieldIdentifier != SQL_DESC_ARRAY_STATUS_PTR && fieldIdentifier != SQL_DESC_ROWS_PROCESSED_PTR);
    return Odbc::CallOdbc<Odbc::ECallMode::Ordinary, TDescriptor>(descriptorHandle,
        [&](TDescriptor* descriptor) {
            return descriptor->GetDescField(recNumber, fieldIdentifier, value, bufferLength, stringLengthPtr);
        }, resultMetadata);
}

SQLRETURN SQL_API SQLGetDescRec(SQLHDESC descriptorHandle, SQLSMALLINT recNumber, SQLCHAR* name,
     SQLSMALLINT bufferLength, SQLSMALLINT* stringLengthPtr, SQLSMALLINT* typePtr,
     SQLSMALLINT* subTypePtr, SQLLEN* lengthPtr, SQLSMALLINT* precisionPtr,
     SQLSMALLINT* scalePtr, SQLSMALLINT* nullablePtr) {
    return Odbc::CallOdbc<Odbc::ECallMode::Ordinary, TDescriptor>(descriptorHandle,
        [&](TDescriptor* descriptor) {
            return descriptor->GetDescRec(recNumber, name, bufferLength, stringLengthPtr, typePtr,
                subTypePtr, lengthPtr, precisionPtr, scalePtr, nullablePtr);
        }, recNumber > 0);
}

ODBC_FORWARD(SQLSetDescField, TDescriptor, TDescriptor::SetDescField,
    (SQLHDESC descriptorHandle, SQLSMALLINT recNumber, SQLSMALLINT fieldIdentifier,
     SQLPOINTER value, SQLINTEGER bufferLength),
    (descriptorHandle, recNumber, fieldIdentifier, value, bufferLength))

ODBC_FORWARD(SQLSetDescRec, TDescriptor, TDescriptor::SetDescRec,
    (SQLHDESC descriptorHandle, SQLSMALLINT recNumber, SQLSMALLINT type,
     SQLSMALLINT subType, SQLLEN length, SQLSMALLINT precision, SQLSMALLINT scale,
     SQLPOINTER dataPtr, SQLLEN* stringLengthPtr, SQLLEN* indicatorPtr),
    (descriptorHandle, recNumber, type, subType, length, precision, scale, dataPtr,
     stringLengthPtr, indicatorPtr))

SQLRETURN SQL_API SQLCopyDesc(SQLHDESC sourceDesc, SQLHDESC targetDesc) {
    return TDescriptor::Copy(sourceDesc, targetDesc);
}

#undef ODBC_PREPARE
#undef ODBC_FORWARD
#undef ODBC_EXCLUSIVE

}
