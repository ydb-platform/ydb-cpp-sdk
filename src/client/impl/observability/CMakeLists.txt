add_subdirectory(error_category)

_ydb_sdk_add_library(impl-observability-metric_exporter)
target_link_libraries(impl-observability-metric_exporter PUBLIC yutil)
target_sources(impl-observability-metric_exporter PRIVATE metric_exporter.cpp)
_ydb_sdk_install_targets(TARGETS impl-observability-metric_exporter)

_ydb_sdk_add_library(impl-observability)

target_link_libraries(impl-observability PUBLIC
  yutil
  client-metrics
  client-trace
  client-impl-ydb_stats
  impl-observability-error_category
  impl-internal-db_driver_state
)

target_sources(impl-observability PRIVATE
  metrics.cpp
  metric_buffer.cpp
  observation.cpp
  span.cpp
)

_ydb_sdk_install_targets(TARGETS impl-observability)