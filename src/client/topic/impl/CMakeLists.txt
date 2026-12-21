_ydb_sdk_add_library(client-ydb_topic-impl)

target_link_libraries(client-ydb_topic-impl PUBLIC
  yutil
  grpc-client
  monlib-dynamic_counters
  monlib-metrics
  string_utils-url
  persqueue-obfuscate
  api-grpc-draft
  api-grpc
  threading-future-subscription
  yt-threading
  impl-internal-make_request
  impl-observability-error_category
  impl-observability-metric_exporter
  client-ydb_common_client-impl
  client-ydb_driver
  client-ydb_topic-common
  client-ydb_proto
  client-ydb_topic-codecs
  client-ydb_topic-include
  proto_output
)

target_compile_options(client-ydb_topic-impl
  PRIVATE
    -Wno-deprecated
)

target_sources(client-ydb_topic-impl
  PRIVATE
    common.cpp
    deferred_commit.cpp
    deferred_publication_ack_tracker.cpp
    deferred_publications.cpp
    direct_reader.cpp
    event_handlers.cpp
    offsets_collector.cpp
    proto_accessor.cpp
    read_session_event.cpp
    reader_metrics.cpp
    read_session.cpp
    topic_impl.cpp
    producer.cpp
    topic.cpp
    transaction.cpp
    write_session_impl.cpp
    write_session.cpp
)

# These sources arrive in separate commits during the SDK import.
foreach(source IN ITEMS reader_buffer_metrics.cpp topic_metrics_source.cpp writer_metrics.cpp)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${source}")
    target_sources(client-ydb_topic-impl PRIVATE ${source})
  endif()
endforeach()

_ydb_sdk_install_targets(TARGETS client-ydb_topic-impl)
