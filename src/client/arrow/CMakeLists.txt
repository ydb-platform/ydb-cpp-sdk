_ydb_sdk_add_library(client-ydb_arrow)

target_link_libraries(client-ydb_arrow PUBLIC
  client-ydb_result
)

target_sources(client-ydb_arrow PRIVATE
  accessor.cpp
)

_ydb_sdk_make_client_component(Arrow client-ydb_arrow)
