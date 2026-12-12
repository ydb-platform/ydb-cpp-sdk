enable_testing()

include(GoogleTest)

set(YDB_SDK_TEST_TARGETS "" CACHE STRING "Register CTest tests only for these targets")
mark_as_advanced(YDB_SDK_TEST_TARGETS)

function(add_ydb_test)
  set(opts GTEST)
  set(oneval_args NAME WORKING_DIRECTORY OUTPUT_DIRECTORY TIMEOUT)
  set(multival_args INCLUDE_DIRS SOURCES LINK_LIBRARIES LABELS TEST_ARG ENV)
  cmake_parse_arguments(YDB_TEST
    "${opts}"
    "${oneval_args}"
    "${multival_args}"
    ${ARGN}
  )

  if (YDB_TEST_WORKING_DIRECTORY AND NOT EXISTS "${YDB_TEST_WORKING_DIRECTORY}")
    file(MAKE_DIRECTORY "${YDB_TEST_WORKING_DIRECTORY}")
  endif()

  if (YDB_TEST_OUTPUT_DIRECTORY AND NOT EXISTS "${YDB_TEST_OUTPUT_DIRECTORY}")
    file(MAKE_DIRECTORY "${YDB_TEST_OUTPUT_DIRECTORY}")
  endif()

  add_executable(${YDB_TEST_NAME})
  _ydb_sdk_apply_coverage(${YDB_TEST_NAME})
  target_include_directories(${YDB_TEST_NAME} PRIVATE ${YDB_TEST_INCLUDE_DIRS})
  target_link_libraries(${YDB_TEST_NAME} PRIVATE ${YDB_TEST_LINK_LIBRARIES})
  target_sources(${YDB_TEST_NAME} PRIVATE ${YDB_TEST_SOURCES})

  if (CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64" OR CMAKE_SYSTEM_PROCESSOR STREQUAL "AMD64")
    target_link_libraries(${YDB_TEST_NAME} PRIVATE
      cpuid_check
    )
  endif()

  if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(${YDB_TEST_NAME} PRIVATE
      -ldl
      -lrt
      -Wl,--no-as-needed
      -lpthread
    )
  elseif (CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    target_link_options(${YDB_TEST_NAME} PRIVATE
      -framework
      CoreFoundation
    )
  endif()

  if (YDB_TEST_GTEST)
    target_link_libraries(${YDB_TEST_NAME} PRIVATE
      GTest::gtest_main
      GTest::gmock_main
    )
  else()
    target_link_libraries(${YDB_TEST_NAME} PRIVATE
      cpp-testing-unittest_main
    )
  endif()
  vcs_info(${YDB_TEST_NAME})

  if (YDB_SDK_TEST_TARGETS AND NOT YDB_TEST_NAME IN_LIST YDB_SDK_TEST_TARGETS)
    return()
  endif()

  if (YDB_TEST_GTEST)
    set(timeout_property "")
    if (YDB_TEST_TIMEOUT)
      set(timeout_property TIMEOUT ${YDB_TEST_TIMEOUT})
    endif()
    set(env_vars "")
    foreach(env_var IN LISTS YDB_TEST_ENV)
      list(APPEND env_vars "ENVIRONMENT")
      list(APPEND env_vars "${env_var}")
    endforeach()
    gtest_discover_tests(${YDB_TEST_NAME}
      EXTRA_ARGS ${YDB_TEST_TEST_ARG}
      WORKING_DIRECTORY ${YDB_TEST_WORKING_DIRECTORY}
      PROPERTIES
        ENVIRONMENT "YDB_TEST_ROOT=sdk_tests"
        ${timeout_property}
        ${env_vars}
    )

    # Discovered tests only exist when CTest loads this directory. Assign
    # labels from a second include so a semicolon-separated label list stays a
    # single property value rather than becoming extra property/value pairs.
    if (YDB_TEST_LABELS)
      set(test_labels_file
        "${CMAKE_CURRENT_BINARY_DIR}/${YDB_TEST_NAME}_labels.cmake")
      string(CONCAT test_labels_content
        "if(DEFINED ${YDB_TEST_NAME}_TESTS)\n"
        "  set_tests_properties(\${${YDB_TEST_NAME}_TESTS} PROPERTIES LABELS \"${YDB_TEST_LABELS}\")\n"
        "endif()\n")
      file(GENERATE OUTPUT "${test_labels_file}" CONTENT "${test_labels_content}")
      set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${test_labels_file}")
    endif()

  else()
    add_test(NAME ${YDB_TEST_NAME}
      WORKING_DIRECTORY ${YDB_TEST_WORKING_DIRECTORY}
      COMMAND ${YDB_TEST_NAME}
        --print-before-suite
        --print-before-test
        --fork-tests
        --print-times
        --show-fails
        ${YDB_TEST_TEST_ARG}
    )

    set_tests_properties(${YDB_TEST_NAME} PROPERTIES LABELS "${YDB_TEST_LABELS}")
    set_tests_properties(${YDB_TEST_NAME} PROPERTIES ENVIRONMENT "YDB_TEST_ROOT=sdk_tests")
    if (YDB_TEST_ENV)
      set_tests_properties(${YDB_TEST_NAME} PROPERTIES ENVIRONMENT ${YDB_TEST_ENV})
    endif()
  endif()
endfunction()

if (YDB_SDK_ODBC)
  function(add_odbc_test)
    set(opts "")
    set(oneval_args NAME WORKING_DIRECTORY OUTPUT_DIRECTORY)
    set(multival_args SOURCES LINK_LIBRARIES LABELS)
    cmake_parse_arguments(ODBC_TEST
      "${opts}"
      "${oneval_args}"
      "${multival_args}"
      ${ARGN}
    )

    add_ydb_test(GTEST
      NAME ${ODBC_TEST_NAME}
      SOURCES ${ODBC_TEST_SOURCES}
      LINK_LIBRARIES
        ${ODBC_TEST_LINK_LIBRARIES}
        ODBC::ODBC
      LABELS
        integration
        ${ODBC_TEST_LABELS}
    )

    target_compile_definitions(${ODBC_TEST_NAME} 
      PRIVATE 
        ODBC_DRIVER_PATH="$<TARGET_FILE:ydb-odbc>"
        ODBC_DRIVER_VERSION="${YDB_SDK_VERSION}"
        ODBC_TEST_ODBCINI="${YDB_ODBC_TEST_INI}"
        ODBC_TEST_ODBCSYSINI="${YDB_ODBC_TEST_CONFIG_DIR}"
    )
    if (ODBC_LIBRARY MATCHES "[iI][oO][dD][bB][cC]")
      target_compile_definitions(${ODBC_TEST_NAME} PRIVATE ODBC_TEST_IODBC=1)
    endif()

    add_dependencies(${ODBC_TEST_NAME} ydb-odbc)
  endfunction()
endif()
