set(CPACK_PACKAGE_VENDOR "ydb.tech")

set(CPACK_PACKAGE_DESCRIPTION
    "YDB C++ SDK\
    YDB is an open source Distributed SQL Database that \
    combines high availability and scalability \
    with strict consistency and ACID transactions."
)

set(CPACK_PACKAGE_NAME "ydb-cpp-sdk")
set(CPACK_PACKAGE_VERSION "${YDB_SDK_VERSION}")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://ydb.tech")
set(CPACK_PACKAGE_CONTACT "YDB Team <info@ydb.tech>")
set(CPACK_RESOURCE_FILE_LICENSE "${YDB_SDK_SOURCE_DIR}/LICENSE")

install(FILES "${base64_SOURCE_DIR}/LICENSE"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/base64"
  COMPONENT libydb-cpp)
install(FILES "${YDB_SDK_SOURCE_DIR}/third_party/nayuki_md5/LICENSE"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/nayuki-md5"
  COMPONENT libydb-cpp)

# OpenTelemetry's OTLP HTTP exporter compiles the JSON headers into its library.
include(FetchContent)
FetchContent_GetProperties(nlohmann_json SOURCE_DIR _ydb_sdk_nlohmann_json_source_dir)
if(_ydb_sdk_nlohmann_json_source_dir)
  install(FILES "${_ydb_sdk_nlohmann_json_source_dir}/LICENSE.MIT"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/nlohmann-json"
    COMPONENT libydb-cpp-otel-metrics)
endif()

if (WIN32 OR APPLE)
  set(CPACK_MONOLITHIC_INSTALL ON)
  set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY OFF)
  install(FILES "${YDB_SDK_SOURCE_DIR}/LICENSE"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/ydb-cpp-sdk")

  function(_ydb_sdk_install_dependency_notices dependency source_dir)
    if(NOT source_dir)
      return()
    endif()
    set(notices "")
    foreach(notice IN LISTS ARGN)
      list(APPEND notices "${source_dir}/${notice}")
    endforeach()
    install(FILES ${notices}
      DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/${dependency}"
      COMPONENT libydb-cpp)
  endfunction()

  # Dependency install rules do not consistently include redistribution notices.
  if(YDB_SDK_DEPENDENCY_MODE STREQUAL "CPM")
    _ydb_sdk_install_dependency_notices(zlib "${ZLIB_SOURCE_DIR}" LICENSE)
    _ydb_sdk_install_dependency_notices(abseil "${abseil-cpp_SOURCE_DIR}" LICENSE)
    _ydb_sdk_install_dependency_notices(protobuf "${YDB_SDK_PROTOBUF_SOURCE_DIR}" LICENSE)
    _ydb_sdk_install_dependency_notices(protobuf/utf8-range "${YDB_SDK_PROTOBUF_SOURCE_DIR}"
      third_party/utf8_range/LICENSE)
    _ydb_sdk_install_dependency_notices(c-ares "${c-ares_SOURCE_DIR}" LICENSE.md)
    _ydb_sdk_install_dependency_notices(re2 "${re2_SOURCE_DIR}" LICENSE)
    _ydb_sdk_install_dependency_notices(grpc "${gRPC_SOURCE_DIR}" LICENSE NOTICE.txt)
    _ydb_sdk_install_dependency_notices(grpc/utf8-range "${gRPC_SOURCE_DIR}"
      third_party/utf8_range/LICENSE)
    _ydb_sdk_install_dependency_notices(brotli "${Brotli_SOURCE_DIR}" LICENSE)
    _ydb_sdk_install_dependency_notices(xxhash "${xxHash_SOURCE_DIR}" LICENSE)
    _ydb_sdk_install_dependency_notices(zstd "${zstd_SOURCE_DIR}" LICENSE)
    _ydb_sdk_install_dependency_notices(bzip2 "${bzip2_SOURCE_DIR}" LICENSE)
    _ydb_sdk_install_dependency_notices(lz4 "${lz4_SOURCE_DIR}" lib/LICENSE)
    _ydb_sdk_install_dependency_notices(snappy "${Snappy_SOURCE_DIR}" COPYING)
    _ydb_sdk_install_dependency_notices(double-conversion "${double-conversion_SOURCE_DIR}" LICENSE)
    _ydb_sdk_install_dependency_notices(rapidjson "${RapidJSON_SOURCE_DIR}" license.txt)
    _ydb_sdk_install_dependency_notices(googleapis "${YDB_SDK_GOOGLEAPIS_SOURCE_DIR}" LICENSE)
  endif()
  _ydb_sdk_install_dependency_notices(jwt-cpp "${jwt-cpp_SOURCE_DIR}" LICENSE)
  _ydb_sdk_install_dependency_notices(fastlz "${YDB_SDK_FASTLZ_SOURCE_DIR}" LICENSE.MIT)
  _ydb_sdk_install_dependency_notices(curl "${curl_SOURCE_DIR}" COPYING)
  _ydb_sdk_install_dependency_notices(opentelemetry-cpp "${opentelemetry-cpp_SOURCE_DIR}" LICENSE)
  _ydb_sdk_install_dependency_notices(opentelemetry-proto "${opentelemetry-proto_SOURCE_DIR}" LICENSE)
  _ydb_sdk_install_dependency_notices(googletest "${googletest_SOURCE_DIR}" LICENSE)

  if (WIN32)
    # Preserve the notices embedded in the vendored Windows libc sources.
    _ydb_sdk_install_dependency_notices(libc_compat
      "${YDB_SDK_SOURCE_DIR}/contrib/libs/libc_compat"
      memrchr.c explicit_bzero.c stpcpy.c strlcat.c strlcpy.c strcasestr.c
      strsep.c reallocarray/reallocarray.c)

    set(CPACK_GENERATOR ZIP)
    option(YDB_SDK_PACKAGE_LIBIDN "Include the release build of Libidn in the SDK package" OFF)
    if (YDB_SDK_PACKAGE_LIBIDN)
      set(_libidn_recipe "${YDB_SDK_SOURCE_DIR}/.github/actions/build_windows/libidn")
      install(FILES "${IDN_LIBRARIES}" "${_libidn_recipe}/idn-source.txt"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}")
      install(FILES "${IDN_INCLUDE_DIR}/idna.h" "${IDN_INCLUDE_DIR}/idn-int.h"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
      install(FILES
        "${IDN_INCLUDE_DIR}/../COPYING"
        "${IDN_INCLUDE_DIR}/../COPYING.LESSERv2"
        "${IDN_INCLUDE_DIR}/../COPYING.LESSERv3"
        "${IDN_INCLUDE_DIR}/../COPYINGv2"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/libidn")
      install(DIRECTORY "${IDN_INCLUDE_DIR}/../"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/sources/libidn")
      install(FILES "${_libidn_recipe}/CMakeLists.txt"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/sources/libidn")
    endif()
  else()
    set(CPACK_GENERATOR TGZ)
  endif()

  configure_file("${CMAKE_CURRENT_LIST_DIR}/RelocateSDKHelpers.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/RelocateSDKHelpers.cmake" @ONLY)
  install(SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/RelocateSDKHelpers.cmake" COMPONENT libydb-cpp)
  configure_file("${CMAKE_CURRENT_LIST_DIR}/PrepareSDKArchive.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/PrepareSDKArchive.cmake" @ONLY)
  list(APPEND CPACK_PRE_BUILD_SCRIPTS "${CMAKE_CURRENT_BINARY_DIR}/PrepareSDKArchive.cmake")

  include(CPack)
  return()
endif()

set(CPACK_GENERATOR DEB)
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_PACKAGING_INSTALL_PREFIX "/usr/share/yandex")
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_COMPONENTS_ALL libydb-cpp libydb-cpp-iam libydb-cpp-otel-metrics libydb-cpp-otel-tracing)
if (YDB_SDK_ODBC)
  list(APPEND CPACK_COMPONENTS_ALL ydb-odbc)
endif()

set(CPACK_DEBIAN_LIBYDB_CPP_PACKAGE_NAME "libydb-cpp-dev")
set(CPACK_DEBIAN_LIBYDB_CPP_PACKAGE_DEPENDS
  "libidn11-dev, libssl-dev, zlib1g-dev, libprotobuf-dev, libgrpc++-dev, protobuf-compiler-grpc, libabsl-dev, pkg-config, libbrotli-dev, liblz4-dev, libzstd-dev, libbz2-dev, libxxhash-dev, libsnappy-dev, libdouble-conversion-dev, libre2-dev, libc-ares-dev, rapidjson-dev, yandex-googleapis-api-common-protos"
)

set(CPACK_DEBIAN_LIBYDB_CPP_IAM_PACKAGE_NAME "libydb-cpp-iam-dev")
set(CPACK_DEBIAN_LIBYDB_CPP_IAM_PACKAGE_DEPENDS "libydb-cpp-dev (= ${YDB_SDK_VERSION})")

set(CPACK_DEBIAN_LIBYDB_CPP_OTEL_METRICS_PACKAGE_NAME "libydb-cpp-otel-metrics-dev")
set(CPACK_DEBIAN_LIBYDB_CPP_OTEL_METRICS_PACKAGE_DEPENDS "libydb-cpp-dev (= ${YDB_SDK_VERSION})")

set(CPACK_DEBIAN_LIBYDB_CPP_OTEL_TRACING_PACKAGE_NAME "libydb-cpp-otel-tracing-dev")
set(CPACK_DEBIAN_LIBYDB_CPP_OTEL_TRACING_PACKAGE_DEPENDS
  "libydb-cpp-dev (= ${YDB_SDK_VERSION}), libydb-cpp-otel-metrics-dev (= ${YDB_SDK_VERSION})")

if (YDB_SDK_ODBC)
  set("CPACK_DEBIAN_YDB-ODBC_PACKAGE_NAME" "ydb-odbc")
  set("CPACK_DEBIAN_YDB-ODBC_PACKAGE_DEPENDS" "odbcinst")
  set("CPACK_DEBIAN_YDB-ODBC_PACKAGE_SHLIBDEPS" ON)
  set("CPACK_DEBIAN_YDB-ODBC_PACKAGE_CONTROL_EXTRA"
    "${YDB_ODBC_DEBIAN_CONTROL_EXTRA}")
  set("CPACK_DEBIAN_YDB-ODBC_PACKAGE_CONTROL_STRICT_PERMISSION" ON)
  set("CPACK_DEBIAN_YDB-ODBC_PACKAGE_SECTION" "database")
  set("CPACK_DEBIAN_YDB-ODBC_DESCRIPTION"
    "YDB ODBC driver\n Shared ODBC driver and unixODBC registration for YDB.")
endif()

foreach(component IN ITEMS libydb-cpp libydb-cpp-iam libydb-cpp-otel-metrics libydb-cpp-otel-tracing)
  string(TOUPPER "${component}" component_upper)
  string(REPLACE "-" "_" component_var "${component_upper}")
  set("CPACK_DEBIAN_${component_upper}_PACKAGE_NAME" "${CPACK_DEBIAN_${component_var}_PACKAGE_NAME}")
  set("CPACK_DEBIAN_${component_upper}_PACKAGE_DEPENDS" "${CPACK_DEBIAN_${component_var}_PACKAGE_DEPENDS}")
endforeach()

include(CPack)
