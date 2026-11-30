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

if (WIN32 OR APPLE)
  install(FILES "${YDB_SDK_SOURCE_DIR}/LICENSE"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/ydb-cpp-sdk")

  if (WIN32)
    set(CPACK_GENERATOR ZIP)
    set(CPACK_MONOLITHIC_INSTALL ON)
    set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY OFF)
    option(YDB_SDK_PACKAGE_LIBIDN "Include the release build of Libidn in the SDK package" OFF)
    if (YDB_SDK_PACKAGE_LIBIDN)
      install(FILES "${IDN_LIBRARIES}" DESTINATION "${CMAKE_INSTALL_LIBDIR}")
      install(FILES "${IDN_INCLUDE_DIR}/idna.h" "${IDN_INCLUDE_DIR}/idn-int.h"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
      install(FILES
        "${IDN_INCLUDE_DIR}/../COPYING"
        "${IDN_INCLUDE_DIR}/../COPYING.LESSERv2"
        "${IDN_INCLUDE_DIR}/../COPYING.LESSERv3"
        "${IDN_INCLUDE_DIR}/../COPYINGv2"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/libidn")
    endif()
  else()
    set(CPACK_GENERATOR productbuild)
    set(CPACK_PACKAGING_INSTALL_PREFIX "/usr/local/ydb-cpp-sdk")
    set(CPACK_PRODUCTBUILD_IDENTIFIER "tech.ydb.cpp-sdk")
    configure_file("${CPACK_RESOURCE_FILE_LICENSE}" LICENSE.txt COPYONLY)
    set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_BINARY_DIR}/LICENSE.txt")
    get_cmake_property(sdk_package_components COMPONENTS)
    foreach(component IN LISTS sdk_package_components)
      string(TOUPPER "${component}" component_upper)
      set("CPACK_COMPONENT_${component_upper}_REQUIRED" ON)
    endforeach()
  endif()

  include(CPack)
  return()
endif()

set(CPACK_GENERATOR DEB)
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_PACKAGING_INSTALL_PREFIX "/usr/share/yandex")
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_COMPONENTS_ALL libydb-cpp libydb-cpp-iam libydb-cpp-otel-metrics libydb-cpp-otel-tracing)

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

foreach(component IN ITEMS libydb-cpp libydb-cpp-iam libydb-cpp-otel-metrics libydb-cpp-otel-tracing)
  string(TOUPPER "${component}" component_upper)
  string(REPLACE "-" "_" component_var "${component_upper}")
  set("CPACK_DEBIAN_${component_upper}_PACKAGE_NAME" "${CPACK_DEBIAN_${component_var}_PACKAGE_NAME}")
  set("CPACK_DEBIAN_${component_upper}_PACKAGE_DEPENDS" "${CPACK_DEBIAN_${component_var}_PACKAGE_DEPENDS}")
endforeach()

include(CPack)
