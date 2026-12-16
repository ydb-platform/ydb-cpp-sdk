# YDB C++ SDK API reference

Configure a connection with NYdb::TDriverConfig. Create one NYdb::TDriver
and share it across clients.

## Choose a client

| Task | Client |
| --- | --- |
| Execute queries and scripts | NYdb::NQuery::TQueryClient |
| Create and manage tables | NYdb::NTable::TTableClient |
| Read and write topic messages | NYdb::NTopic::TTopicClient |

## Handle errors

Check NYdb::TStatus::IsSuccess() after an operation. If it fails, use
NYdb::TStatus::GetStatus() for the status code and NYdb::TStatus::GetIssues()
for diagnostic messages.

Browse the [SDK examples](https://github.com/ydb-platform/ydb-cpp-sdk/tree/main/examples)
for complete programs.
