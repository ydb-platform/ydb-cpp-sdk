_ydb_sdk_add_library(client-ydb_topic-codecs)

target_link_libraries(client-ydb_topic-codecs PUBLIC
  yutil
  streams-zstd
  library-kafka
  api-grpc-draft
  api-grpc
  api-protos
)

# codecs.cpp registers the built-in codecs at startup, even when no codec class is referenced.
add_global_library_for(client-ydb_topic-codecs.global client-ydb_topic-codecs)
target_link_libraries(client-ydb_topic-codecs.global PRIVATE
  yutil
  streams-zstd
  library-kafka
  api-protos
)
target_sources(client-ydb_topic-codecs.global PRIVATE codecs.cpp)

generate_enum_serilization(client-ydb_topic-codecs
  ${YDB_SDK_SOURCE_DIR}/include/ydb-cpp-sdk/client/topic/codecs.h
  INCLUDE_HEADERS
  include/ydb-cpp-sdk/client/topic/codecs.h
)

_ydb_sdk_install_targets(TARGETS client-ydb_topic-codecs client-ydb_topic-codecs.global)
