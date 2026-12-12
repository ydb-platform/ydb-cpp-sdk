add_library(ydb-odbc-objects OBJECT
  src/utils/escape.cpp
  src/utils/sql_type_map.cpp
  src/utils/cursor.cpp
  src/utils/types.cpp
  src/utils/util.cpp
  src/utils/status_util.cpp
  src/utils/convert.cpp
  src/utils/error_manager.cpp
  src/utils/handle.cpp
  src/odbc_driver.cpp
  src/connection_attr.cpp
  src/connection_config.cpp
  src/connection.cpp
  src/statement.cpp
  src/statement_metadata.cpp
  src/environment.cpp
  src/metadata.cpp
  src/descriptor.cpp
)
add_library(ydb-odbc SHARED)
target_link_libraries(ydb-odbc PRIVATE ydb-odbc-objects)

if (WIN32)
  set(YDB_ODBCINST_LIBRARY odbccp32 CACHE STRING "Windows ODBC installer library")
  target_sources(ydb-odbc PRIVATE packaging/ydb-odbc.def)
  target_compile_definitions(ydb-odbc-objects PUBLIC SQL_NOUNICODEMAP)
  if (MSVC)
    # The Windows SDK's ODBC installer library references legacy stdio symbols.
    target_link_libraries(ydb-odbc-objects PUBLIC legacy_stdio_definitions)
  endif()
else()
  get_filename_component(_ydb_odbc_library_dir "${ODBC_LIBRARY}" DIRECTORY)
  get_filename_component(_ydb_odbc_library_name "${ODBC_LIBRARY}" NAME)
  if (_ydb_odbc_library_name MATCHES "[iI][oO][dD][bB][cC]")
    set(_ydb_odbcinst_name iodbcinst)
  else()
    set(_ydb_odbcinst_name odbcinst)
  endif()
  find_library(YDB_ODBCINST_LIBRARY
    NAMES ${_ydb_odbcinst_name}
    HINTS "${_ydb_odbc_library_dir}"
    REQUIRED
  )
  unset(_ydb_odbc_library_dir)
  unset(_ydb_odbc_library_name)
  unset(_ydb_odbcinst_name)
endif()

target_include_directories(ydb-odbc-objects
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${ODBC_INCLUDE_DIRS}
)

target_compile_definitions(ydb-odbc-objects
  PRIVATE
    YDB_ODBC_DRIVER_VERSION="${YDB_SDK_VERSION}"
)

target_link_libraries(ydb-odbc-objects
  PUBLIC
    YDB-CPP-SDK::Query
    YDB-CPP-SDK::Table
    YDB-CPP-SDK::Scheme
    YDB-CPP-SDK::Driver
    YDB-CPP-SDK::Credentials
    YDB-CPP-SDK::Helpers
    YDB-CPP-SDK::Iam
    ${YDB_ODBCINST_LIBRARY}
)

if (APPLE)
  add_executable(ydb-odbc-register-macos
    packaging/register_macos.cpp
  )
  target_include_directories(ydb-odbc-register-macos
    PRIVATE
      ${ODBC_INCLUDE_DIRS}
  )
  target_link_libraries(ydb-odbc-register-macos
    PRIVATE
      ${YDB_ODBCINST_LIBRARY}
  )
  add_dependencies(ydb-odbc ydb-odbc-register-macos)
endif()

set_target_properties(ydb-odbc-objects PROPERTIES
  POSITION_INDEPENDENT_CODE ON
)

include(GNUInstallDirs)

if (YDB_SDK_DEPENDENCY_MODE STREQUAL "SYSTEM" AND CMAKE_LIBRARY_ARCHITECTURE)
  set(_ydb_odbc_default_libdir "/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}")
  set(_ydb_odbc_default_datadir "/usr/share/ydb-odbc")
else()
  set(_ydb_odbc_default_libdir "${CMAKE_INSTALL_LIBDIR}")
  set(_ydb_odbc_default_datadir "${CMAKE_INSTALL_DATAROOTDIR}/ydb-odbc")
endif()

set(YDB_ODBC_INSTALL_LIBDIR "${_ydb_odbc_default_libdir}" CACHE STRING
  "Directory where the YDB ODBC shared library is installed")
set(YDB_ODBC_INSTALL_DATADIR "${_ydb_odbc_default_datadir}" CACHE STRING
  "Directory where the YDB ODBC driver registration template is installed")
unset(_ydb_odbc_default_libdir)
unset(_ydb_odbc_default_datadir)

if (IS_ABSOLUTE "${YDB_ODBC_INSTALL_LIBDIR}")
  set(YDB_ODBC_DRIVER_INSTALL_DIR "${YDB_ODBC_INSTALL_LIBDIR}")
else()
  set(YDB_ODBC_DRIVER_INSTALL_DIR
    "${CMAKE_INSTALL_PREFIX}/${YDB_ODBC_INSTALL_LIBDIR}")
endif()

if (IS_ABSOLUTE "${YDB_ODBC_INSTALL_DATADIR}")
  set(YDB_ODBC_DRIVER_TEMPLATE_DIR "${YDB_ODBC_INSTALL_DATADIR}")
else()
  set(YDB_ODBC_DRIVER_TEMPLATE_DIR
    "${CMAKE_INSTALL_PREFIX}/${YDB_ODBC_INSTALL_DATADIR}")
endif()

set(YDB_ODBC_TEST_CONFIG_DIR "${CMAKE_CURRENT_BINARY_DIR}")
if (CMAKE_CONFIGURATION_TYPES)
  string(APPEND YDB_ODBC_TEST_CONFIG_DIR "/$<CONFIG>")
endif()
file(GENERATE
  OUTPUT "${YDB_ODBC_TEST_CONFIG_DIR}/odbcinst.ini"
  CONTENT "[YDB]
Description=YDB ODBC Driver
Driver=$<TARGET_FILE:ydb-odbc>
Setup=$<TARGET_FILE:ydb-odbc>
"
)

set(YDB_ODBC_DRIVER_PATH
  "${YDB_ODBC_DRIVER_INSTALL_DIR}/libydb-odbc${CMAKE_SHARED_LIBRARY_SUFFIX}")

set(YDB_ODBC_DRIVER_TEMPLATE_PATH
  "${YDB_ODBC_DRIVER_TEMPLATE_DIR}/odbcinst.ini")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/debian")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/packaging/postinst.in"
  "${CMAKE_CURRENT_BINARY_DIR}/debian/postinst"
  @ONLY
)
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/packaging/prerm.in"
  "${CMAKE_CURRENT_BINARY_DIR}/debian/prerm"
  @ONLY
)
set(YDB_ODBC_DEBIAN_CONTROL_EXTRA
  "${CMAKE_CURRENT_BINARY_DIR}/debian/postinst;${CMAKE_CURRENT_BINARY_DIR}/debian/prerm"
  CACHE INTERNAL "Debian control scripts for the ydb-odbc package")

if (WIN32)
  install(TARGETS ydb-odbc
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    COMPONENT ydb-odbc
  )
else()
  if (NOT IS_ABSOLUTE "${YDB_ODBC_INSTALL_LIBDIR}")
    set(YDB_ODBC_DRIVER_INSTALL_DIR "\${CMAKE_INSTALL_PREFIX}/${YDB_ODBC_INSTALL_LIBDIR}")
  endif()
  install(CODE "
    set(YDB_ODBC_DRIVER_PATH \"${YDB_ODBC_DRIVER_INSTALL_DIR}/$<TARGET_FILE_NAME:ydb-odbc>\")
    cmake_path(NORMAL_PATH YDB_ODBC_DRIVER_PATH)
    configure_file(\"${CMAKE_CURRENT_SOURCE_DIR}/odbcinst.ini.in\"
                   \"${CMAKE_CURRENT_BINARY_DIR}/ydb-odbc-odbcinst.ini\" @ONLY)
  " COMPONENT ydb-odbc)
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/ydb-odbc-odbcinst.ini"
    DESTINATION "${YDB_ODBC_INSTALL_DATADIR}"
    RENAME odbcinst.ini
    COMPONENT ydb-odbc
  )
  install(TARGETS ydb-odbc
    LIBRARY DESTINATION "${YDB_ODBC_INSTALL_LIBDIR}"
    COMPONENT ydb-odbc
  )
endif()

if (APPLE)
  install(CODE "
    if (\"\$ENV{DESTDIR}\" STREQUAL \"\")
      execute_process(
        COMMAND \"$<TARGET_FILE:ydb-odbc-register-macos>\"
                \"\${YDB_ODBC_DRIVER_PATH}\"
        RESULT_VARIABLE _ydb_odbc_register_result
      )
      if (NOT _ydb_odbc_register_result EQUAL 0)
        message(FATAL_ERROR \"Failed to register the YDB ODBC driver with iODBC\")
      endif()
    endif()
  " COMPONENT ydb-odbc)
endif()

if (YDB_SDK_EXAMPLES)
  add_subdirectory(examples)
endif()

if (YDB_SDK_TESTS)
  add_subdirectory(tests)
endif()
