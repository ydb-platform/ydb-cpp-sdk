add_subdirectory(decimal)
add_subdirectory(grpc_client)
add_subdirectory(issue)
add_subdirectory(kafka)
add_subdirectory(operation_id)
add_subdirectory(time)

add_ydb_test(NAME monlib-varint_ut
  SOURCES ${YDB_SDK_SOURCE_DIR}/library/cpp/monlib/encode/varint_ut.cpp
  LINK_LIBRARIES monlib-encode
  LABELS unit
)
