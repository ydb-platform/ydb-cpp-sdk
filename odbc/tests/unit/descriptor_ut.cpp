#include "connection.h"
#include "descriptor.h"
#include "statement.h"

#include <gtest/gtest.h>
#include <future>

namespace NYdb::NOdbc {
namespace {

class TOdbcDescriptor : public ::testing::Test {
protected:
    TConnection Connection_;
    TDescriptor Descriptor_{&Connection_};
    std::unique_lock<std::mutex> Lock_ = Descriptor_.LockOperation();
};

TEST(OdbcConnection, EffectiveLoginTimeoutAndIsolation) {
    TConnection connection;
    SQLUINTEGER timeout = 0;
    ASSERT_EQ(connection.GetConnectAttr(SQL_ATTR_LOGIN_TIMEOUT, &timeout, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(timeout, NQuery::TCreateSessionSettings{}.ClientTimeout_.Seconds());
    ASSERT_EQ(connection.SetConnectAttr(SQL_ATTR_LOGIN_TIMEOUT, nullptr, 0), SQL_SUCCESS);
    ASSERT_EQ(connection.GetConnectAttr(SQL_ATTR_LOGIN_TIMEOUT, &timeout, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(timeout, 0);
    ASSERT_EQ(connection.SetConnectAttr(SQL_ATTR_ACCESS_MODE, (SQLPOINTER)SQL_MODE_READ_ONLY, 0), SQL_SUCCESS);
    EXPECT_EQ(connection.MakeTxSettings().GetMode(), NQuery::TTxSettings::TS_SERIALIZABLE_RW);
    ASSERT_EQ(connection.SetConnectAttr(SQL_ATTR_TXN_ISOLATION, (SQLPOINTER)SQL_TXN_REPEATABLE_READ, 0), SQL_SUCCESS);
    EXPECT_EQ(connection.MakeTxSettings().GetMode(), NQuery::TTxSettings::TS_SNAPSHOT_RO);
}

TEST_F(TOdbcDescriptor, BindTypeUsesDescriptorFieldWidth) {
    alignas(SQLULEN) SQLUINTEGER fields[] = {99, 123};
    ASSERT_EQ(Descriptor_.SetDescField(0, SQL_DESC_BIND_TYPE, reinterpret_cast<SQLPOINTER>(64), 0), SQL_SUCCESS);
    ASSERT_EQ(Descriptor_.GetDescField(0, SQL_DESC_BIND_TYPE, fields, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(fields[0], 64);
    EXPECT_EQ(fields[1], 123);
}

TEST_F(TOdbcDescriptor, TypeUpdateUnbindsDataAndPreservesOtherFields) {
    std::string name(256, 'x');
    ASSERT_EQ(Descriptor_.SetDescField(1, SQL_DESC_NAME, name.data(), SQL_NTS), SQL_SUCCESS);
    SQLINTEGER value = 42;
    SQLLEN indicator = 0;
    ASSERT_EQ(Descriptor_.SetDescField(1, SQL_DESC_DATA_PTR, &value, 0), SQL_SUCCESS);
    ASSERT_EQ(Descriptor_.SetDescField(1, SQL_DESC_INDICATOR_PTR, &indicator, 0), SQL_SUCCESS);
    ASSERT_EQ(Descriptor_.SetDescField(1, SQL_DESC_CONCISE_TYPE,
        reinterpret_cast<SQLPOINTER>(SQL_C_LONG), 0), SQL_SUCCESS);

    char output[257] = {};
    ASSERT_EQ(Descriptor_.GetDescField(1, SQL_DESC_NAME, output, sizeof(output), nullptr), SQL_SUCCESS);
    EXPECT_EQ(output, name);
    SQLPOINTER pointer = &value;
    ASSERT_EQ(Descriptor_.GetDescField(1, SQL_DESC_DATA_PTR, &pointer, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(pointer, nullptr);
    ASSERT_EQ(Descriptor_.GetDescField(1, SQL_DESC_INDICATOR_PTR, &pointer, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(pointer, &indicator);
    SQLSMALLINT type = 0;
    ASSERT_EQ(Descriptor_.GetDescField(1, SQL_DESC_CONCISE_TYPE, &type, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(type, SQL_C_LONG);
}

TEST_F(TOdbcDescriptor, RejectedFieldsLeaveDescriptorUnchanged) {
    char name[] = "original";
    ASSERT_EQ(Descriptor_.SetDescField(1, SQL_DESC_NAME, name, SQL_NTS), SQL_SUCCESS);
    const auto generation = Descriptor_.GetGeneration();

    EXPECT_EQ(Descriptor_.SetDescField(2, SQL_DESC_NAME, name, -7), SQL_ERROR);
    SQLCHAR state[6] = {};
    ASSERT_EQ(Descriptor_.GetDiagRec(1, state, nullptr, nullptr, 0, nullptr), SQL_SUCCESS);
    EXPECT_STREQ(reinterpret_cast<char*>(state), "HY090");
    EXPECT_EQ(Descriptor_.SetDescField(2, SQL_DESC_NAME, nullptr, SQL_NTS), SQL_ERROR);
    EXPECT_EQ(Descriptor_.SetDescField(2, 32767, nullptr, 0), SQL_ERROR);
    EXPECT_THROW(Descriptor_.SetDescField(0, SQL_DESC_CONCISE_TYPE,
        reinterpret_cast<SQLPOINTER>(SQL_C_LONG), 0), TOdbcException);
    EXPECT_EQ(Descriptor_.GetGeneration(), generation);

    SQLSMALLINT count = 0;
    ASSERT_EQ(Descriptor_.GetDescField(0, SQL_DESC_COUNT, &count, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(count, 1);
    char output[16] = {};
    ASSERT_EQ(Descriptor_.GetDescField(1, SQL_DESC_NAME, output, sizeof(output), nullptr), SQL_SUCCESS);
    EXPECT_STREQ(output, name);
}

TEST_F(TOdbcDescriptor, FetchUsesLatestColumnBinding) {
    TStatement statement(&Connection_);
    ASSERT_EQ(statement.GetTypeInfo(SQL_INTEGER), SQL_SUCCESS);
    SQLINTEGER first = 111, second = 222;
    ASSERT_EQ(statement.BindCol(2, SQL_C_LONG, &first, sizeof(first), nullptr), SQL_SUCCESS);
    ASSERT_EQ(statement.BindCol(2, SQL_C_LONG, &second, sizeof(second), nullptr), SQL_SUCCESS);
    ASSERT_EQ(statement.Fetch(), SQL_SUCCESS);
    EXPECT_EQ(first, 111);
    EXPECT_EQ(second, SQL_INTEGER);
}

TEST(OdbcStatement, FetchWithMaximumDescriptorCount) {
    TConnection connection;
    TStatement statement(&connection);
    ASSERT_EQ(statement.GetTypeInfo(SQL_INTEGER), SQL_SUCCESS);
    SQLHDESC ard = SQL_NULL_HDESC;
    ASSERT_EQ(statement.GetStmtAttr(SQL_ATTR_APP_ROW_DESC, &ard, 0, nullptr), SQL_SUCCESS);
    auto* descriptor = CheckedHandle<TDescriptor>(ard);
    ASSERT_EQ(descriptor->SetDescField(0, SQL_DESC_COUNT, reinterpret_cast<SQLPOINTER>(32767), 0), SQL_SUCCESS);
    EXPECT_EQ(statement.Fetch(), SQL_SUCCESS);
}

TEST_F(TOdbcDescriptor, DescriptorRecordsUseFixedSizeBindings) {
    SQL_TIMESTAMP_STRUCT timestamps[2] = {};
    SQL_NUMERIC_STRUCT amounts[2] = {};
    ASSERT_EQ(Descriptor_.SetDescRec(1, SQL_DATETIME, SQL_CODE_TIMESTAMP, 0, 0, 0,
        timestamps, nullptr, nullptr), SQL_SUCCESS);
    ASSERT_EQ(Descriptor_.SetDescRec(2, SQL_C_NUMERIC, 0, 0, 0, 0,
        amounts, nullptr, nullptr), SQL_SUCCESS);
    TDescriptorState snapshot;
    uint64_t generation = 0;
    Lock_.unlock();
    Descriptor_.Snapshot(snapshot, generation);
    ASSERT_TRUE(snapshot.FindRecord(1));
    ASSERT_TRUE(snapshot.FindRecord(2));
    EXPECT_EQ(snapshot.FindRecord(1)->Type, SQL_C_TYPE_TIMESTAMP);
    EXPECT_EQ(snapshot.ResolveBinding(*snapshot.FindRecord(1), 1).Data, &timestamps[1]);
    EXPECT_EQ(snapshot.ResolveBinding(*snapshot.FindRecord(2), 1).Data, &amounts[1]);
}

TEST(OdbcDescriptor, CopyErrorBelongsToTarget) {
    TConnection connection;
    TDescriptor source(&connection);
    TDescriptor target(&connection, EDescType::ImpRow);
    source.AddError("HY000", 0, "Previous source error");
    EXPECT_EQ(TDescriptor::Copy(&source, &target), SQL_ERROR);
    SQLCHAR state[6] = {};
    ASSERT_EQ(target.GetDiagRec(1, state, nullptr, nullptr, 0, nullptr), SQL_SUCCESS);
    EXPECT_STREQ(reinterpret_cast<char*>(state), "HY016");
    ASSERT_EQ(source.GetDiagRec(1, state, nullptr, nullptr, 0, nullptr), SQL_SUCCESS);
    EXPECT_STREQ(reinterpret_cast<char*>(state), "HY000");
}

TEST(OdbcStatement, NoOpUnbindPreservesDescriptorGenerations) {
    TConnection connection;
    TStatement statement(&connection);
    SQLINTEGER value = 0;
    ASSERT_EQ(statement.BindCol(1, SQL_C_LONG, &value, sizeof(value), nullptr), SQL_SUCCESS);
    SQLHDESC handle = SQL_NULL_HDESC;
    ASSERT_EQ(statement.GetStmtAttr(SQL_ATTR_APP_ROW_DESC, &handle, 0, nullptr), SQL_SUCCESS);
    auto& descriptor = *CheckedHandle<TDescriptor>(handle);
    TDescriptorState before, after;
    uint64_t generation = 0, nextGeneration = 0;
    descriptor.Snapshot(before, generation);

    ASSERT_EQ(statement.BindCol(2, SQL_C_LONG, nullptr, 0, nullptr), SQL_SUCCESS);
    descriptor.Snapshot(after, nextGeneration);
    EXPECT_EQ(nextGeneration, generation);
    EXPECT_EQ(after.GetSchemaGeneration(), before.GetSchemaGeneration());
    EXPECT_EQ(after.GetRecordCount(), 1);

    ASSERT_EQ(statement.BindCol(1, SQL_C_LONG, nullptr, 0, nullptr), SQL_SUCCESS);
    descriptor.Snapshot(after, nextGeneration);
    EXPECT_NE(nextGeneration, generation);
    EXPECT_NE(after.GetSchemaGeneration(), before.GetSchemaGeneration());
    EXPECT_EQ(after.GetRecordCount(), 0);
}

TEST(OdbcStatement, TimeoutAndSkippedExecutionDiscardStreamedData) {
    struct TExpiredStatement : TStatement {
        explicit TExpiredStatement(TConnection* connection) : TStatement(connection) {
            QueryDeadline_ = TDeadline::Now();
        }
    };
    TConnection connection;
    TExpiredStatement statement(&connection);
    ASSERT_EQ(statement.Prepare("SELECT ?"), SQL_SUCCESS);
    SQLUSMALLINT operation = SQL_PARAM_PROCEED;
    ASSERT_EQ(statement.SetStmtAttr(SQL_ATTR_PARAM_OPERATION_PTR, &operation, 0), SQL_SUCCESS);
    char data[] = "old";
    SQLLEN indicator = SQL_DATA_AT_EXEC;
    ASSERT_EQ(statement.BindParameter(1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
        16, 0, data, 0, &indicator), SQL_SUCCESS);
    ASSERT_EQ(statement.Execute(), SQL_NEED_DATA);
    SQLPOINTER token = nullptr;
    ASSERT_EQ(statement.ParamData(&token), SQL_NEED_DATA);
    ASSERT_EQ(statement.PutData(data, SQL_NTS), SQL_SUCCESS);
    ASSERT_EQ(connection.SetAutocommit(false), SQL_SUCCESS);
    auto lock = connection.LockTransaction();
    auto outcome = std::async(std::launch::async, [&] {
        try {
            statement.ParamData(&token);
            return std::string{};
        } catch (const TOdbcException& error) {
            return error.GetSqlState();
        }
    });
    EXPECT_EQ(outcome.get(), "HYT00");
    lock.unlock();

    ASSERT_EQ(statement.Execute(), SQL_NEED_DATA);
    ASSERT_EQ(statement.ParamData(&token), SQL_NEED_DATA);
    ASSERT_EQ(statement.PutData(data, SQL_NTS), SQL_SUCCESS);
    operation = SQL_ROW_UPDATED;
    ASSERT_EQ(statement.ParamData(&token), SQL_SUCCESS);
    operation = SQL_ROW_SUCCESS_WITH_INFO;
    EXPECT_EQ(statement.Execute(), SQL_NEED_DATA);
}

TEST(OdbcStatement, CancelClearsNeedDataAndAllowsReuse) {
    TConnection connection;
    TStatement statement(&connection);
    ASSERT_EQ(statement.Prepare("SELECT ?"), SQL_SUCCESS);
    char token = 0;
    SQLLEN indicator = SQL_DATA_AT_EXEC;
    ASSERT_EQ(statement.BindParameter(1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
        16, 0, &token, 0, &indicator), SQL_SUCCESS);
    ASSERT_EQ(statement.Execute(), SQL_NEED_DATA);
    EXPECT_TRUE(statement.NeedsData());
    char data[] = "cancelled";
    EXPECT_THROW(statement.PutData(data, SQL_NTS), TOdbcException);
    ASSERT_EQ(statement.Cancel(), SQL_SUCCESS);
    EXPECT_FALSE(statement.NeedsData());
    ASSERT_EQ(statement.Execute(), SQL_NEED_DATA);
    SQLPOINTER value = nullptr;
    ASSERT_EQ(statement.ParamData(&value), SQL_NEED_DATA);
    EXPECT_EQ(value, &token);
    ASSERT_EQ(statement.PutData(data, SQL_NTS), SQL_SUCCESS);

    ASSERT_EQ(statement.Cancel(), SQL_SUCCESS);
    EXPECT_FALSE(statement.NeedsData());
    EXPECT_EQ(statement.ParamData(&value), SQL_NO_DATA);
    SQLRETURN result = SQL_ERROR;
    ASSERT_EQ(statement.GetDiagField(0, SQL_DIAG_RETURNCODE, &result, 0, nullptr), SQL_SUCCESS);
    EXPECT_EQ(result, SQL_SUCCESS);

    ASSERT_EQ(statement.Execute(), SQL_NEED_DATA);
    EXPECT_TRUE(statement.NeedsData());
    ASSERT_EQ(statement.ParamData(&value), SQL_NEED_DATA);
    EXPECT_EQ(value, &token);
    EXPECT_EQ(statement.Cancel(), SQL_SUCCESS);
}

TEST_F(TOdbcDescriptor, ExecuteUsesLatestParameterBinding) {
    TStatement statement(&Connection_);
    ASSERT_EQ(statement.Prepare("SELECT ?"), SQL_SUCCESS);
    char first = 0, second = 0;
    SQLLEN indicator = 0;
    ASSERT_EQ(statement.BindParameter(1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
        16, 0, &first, 0, &indicator), SQL_SUCCESS);
    ASSERT_EQ(statement.BindParameter(1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
        16, 0, &second, 0, &indicator), SQL_SUCCESS);
    indicator = SQL_DATA_AT_EXEC;
    ASSERT_EQ(statement.Execute(), SQL_NEED_DATA);
    SQLPOINTER token = nullptr;
    ASSERT_EQ(statement.ParamData(&token), SQL_NEED_DATA);
    EXPECT_EQ(token, &second);
    char data[] = "value";
    EXPECT_EQ(statement.PutData(data, SQL_NTS), SQL_SUCCESS);
    SQLSMALLINT type = 0;
    ASSERT_EQ(statement.DescribeParam(1, &type, nullptr, nullptr, nullptr), SQL_SUCCESS);
    EXPECT_EQ(type, SQL_VARCHAR);
}

} // namespace
} // namespace NYdb::NOdbc
