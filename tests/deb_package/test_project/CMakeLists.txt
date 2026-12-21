cmake_minimum_required(VERSION 3.22)
project(test_ydb_cpp_sdk)

set(CMAKE_CXX_STANDARD 20)

option(YDB_TEST_GRPC_PKGCONFIG_FALLBACK
  "Disable gRPC config discovery and require the SDK pkg-config fallback"
  OFF
)
if (YDB_TEST_GRPC_PKGCONFIG_FALLBACK)
  set(CMAKE_DISABLE_FIND_PACKAGE_gRPC TRUE)
endif()

option(YDB_TEST_BUNDLED_OTEL "Require the SDK to ignore a foreign OpenTelemetry config" OFF)
if (YDB_TEST_BUNDLED_OTEL)
  set(opentelemetry-cpp_DIR "${CMAKE_CURRENT_BINARY_DIR}/foreign-otel" CACHE PATH "" FORCE)
  file(MAKE_DIRECTORY "${opentelemetry-cpp_DIR}")
  file(WRITE "${opentelemetry-cpp_DIR}/opentelemetry-cpp-config.cmake"
    "message(FATAL_ERROR \"The SDK loaded the foreign OpenTelemetry config.\")\n")
endif()

find_package(
    ydb-cpp-sdk REQUIRED CONFIG
    COMPONENTS Driver Iam OpenTelemetryMetrics OpenTelemetryTrace Resources Topic
)

foreach(target IN ITEMS gRPC::grpc++ absl::flat_hash_map)
  if (NOT TARGET ${target})
    message(FATAL_ERROR "Required dependency target is missing: ${target}")
  endif()
endforeach()

add_executable(test_app main.cpp)

if (YDB_TEST_BUNDLED_OTEL)
  target_compile_definitions(test_app PRIVATE YDB_TEST_BUNDLED_OTEL)
endif()

target_link_libraries(test_app
    PRIVATE
    YDB-CPP-SDK::Driver
    YDB-CPP-SDK::Iam
    YDB-CPP-SDK::OpenTelemetryMetrics
    YDB-CPP-SDK::OpenTelemetryTrace
    YDB-CPP-SDK::Resources
    YDB-CPP-SDK::Topic
)

if (WIN32)
    find_package(CURL CONFIG REQUIRED)
    target_link_libraries(test_app PRIVATE CURL::libcurl)
endif()
