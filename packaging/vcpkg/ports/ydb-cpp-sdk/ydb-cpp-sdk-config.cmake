function(_ydb_sdk_vcpkg_find_dependencies)
    get_filename_component(_sdk_prefix "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/sdk" REALPATH)
    set(_sdk_dependency_targets
        protobuf::libprotobuf protobuf::libprotobuf-lite
        gRPC::grpc++ gRPC::grpc
        absl::base absl::flat_hash_map)
    foreach(_target IN LISTS _sdk_dependency_targets)
        if(TARGET "${_target}")
            get_target_property(_sdk_dependency_prefix "${_target}" _YDB_SDK_VCPKG_PREFIX)
            if(NOT _sdk_dependency_prefix STREQUAL _sdk_prefix)
                message(FATAL_ERROR
                    "ydb-cpp-sdk requires its bundled Protobuf, gRPC and Abseil targets. "
                    "${_target} was already provided by another package. "
                    "Use the SDK's bundled dependencies instead of the corresponding vcpkg ports.")
            endif()
        endif()
    endforeach()

    # Package-specific cache entries take precedence over CMAKE_PREFIX_PATH.
    # Shadow them in this function so visible vcpkg ports cannot replace the
    # dependency versions used to build the SDK.
    list(PREPEND CMAKE_PREFIX_PATH "${_sdk_prefix}")
    set(absl_DIR "${_sdk_prefix}/lib/cmake/absl")
    set(Protobuf_DIR "${_sdk_prefix}/cmake")
    set(gRPC_DIR "${_sdk_prefix}/lib/cmake/grpc")
    find_package(absl CONFIG REQUIRED NO_DEFAULT_PATH)
    find_package(Protobuf CONFIG REQUIRED NO_DEFAULT_PATH)
    find_package(gRPC CONFIG REQUIRED NO_DEFAULT_PATH)

    foreach(_target IN ITEMS protobuf::libprotobuf gRPC::grpc++ absl::base)
        get_target_property(_sdk_dependency_location "${_target}" IMPORTED_LOCATION_RELEASE)
        if(NOT _sdk_dependency_location)
            get_target_property(_sdk_dependency_location "${_target}" IMPORTED_LOCATION)
        endif()
        set(_sdk_dependency_is_bundled FALSE)
        if(_sdk_dependency_location)
            get_filename_component(_sdk_dependency_location "${_sdk_dependency_location}" REALPATH)
            cmake_path(IS_PREFIX _sdk_prefix "${_sdk_dependency_location}" NORMALIZE _sdk_dependency_is_bundled)
        endif()
        if(NOT _sdk_dependency_is_bundled)
            message(FATAL_ERROR
                "ydb-cpp-sdk requires its bundled Protobuf, gRPC and Abseil targets. "
                "${_target} was resolved outside ${_sdk_prefix}.")
        endif()
    endforeach()

    foreach(_target IN LISTS _sdk_dependency_targets)
        if(TARGET "${_target}")
            set_property(TARGET "${_target}" PROPERTY _YDB_SDK_VCPKG_PREFIX "${_sdk_prefix}")
        endif()
    endforeach()
endfunction()

_ydb_sdk_vcpkg_find_dependencies()

set(_ydb_sdk_saved_prefix_path "${CMAKE_PREFIX_PATH}")
list(PREPEND CMAKE_PREFIX_PATH "${CMAKE_CURRENT_LIST_DIR}/sdk")
include("${CMAKE_CURRENT_LIST_DIR}/sdk/lib/cmake/ydb-cpp-sdk/ydb-cpp-sdk-config.cmake")
set(CMAKE_PREFIX_PATH "${_ydb_sdk_saved_prefix_path}")
unset(_ydb_sdk_saved_prefix_path)
