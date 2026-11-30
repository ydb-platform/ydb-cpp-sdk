_ydb_sdk_add_library(client-resources)
target_link_libraries(client-resources PUBLIC
  yutil
  resource
)
target_sources(client-resources PRIVATE
  ydb_resources.cpp
)

set(ca_resource "${CMAKE_CURRENT_BINARY_DIR}/6ed212bf45019efe2a5e72b6d5ed50fb.cpp")
resources(client-resources "${ca_resource}"
  INPUTS
  ${YDB_SDK_SOURCE_DIR}/src/client/resources/ydb_root_ca.pem
  KEYS
  ydb_root_ca_v3.pem
)

if(YDB_SDK_INSTALL)
  # Keep registration in the same archive object as the certificate lookup.
  target_joined_source(client-resources ydb_ca_with_resource.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/ydb_ca.cpp"
    "${ca_resource}"
  )
  _ydb_sdk_make_client_component(Resources client-resources)
else()
  target_sources(client-resources PRIVATE ydb_ca.cpp)
  add_global_library_for(client-resources.global client-resources)
  target_link_libraries(client-resources.global PUBLIC yutil resource)
  target_sources(client-resources.global PRIVATE "${ca_resource}")
  _ydb_sdk_make_client_component(Resources client-resources client-resources.global)
endif()
