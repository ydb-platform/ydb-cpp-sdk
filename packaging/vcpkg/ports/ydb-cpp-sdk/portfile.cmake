if(NOT VCPKG_HOST_IS_WINDOWS OR NOT TARGET_TRIPLET STREQUAL "x64-windows-static")
    message(FATAL_ERROR "Build ydb-cpp-sdk on Windows with the x64-windows-static triplet.")
endif()

get_filename_component(source_path "${CURRENT_PORT_DIR}/../../../.." ABSOLUTE)
if(NOT EXISTS "${source_path}/cmake/PackSDK.cmake")
    message(FATAL_ERROR "Use the ydb-cpp-sdk overlay from the full YDB C++ SDK checkout.")
endif()

set(VCPKG_BUILD_TYPE release)
set(VCPKG_POLICY_EMPTY_INCLUDE_FOLDER enabled)

file(TO_CMAKE_PATH "$ENV{VSINSTALLDIR}" vs_install_dir)
find_program(clang_cl NAMES clang-cl PATHS
    "${vs_install_dir}/VC/Tools/Llvm/x64/bin"
    "${vs_install_dir}/VC/Tools/Llvm/bin"
)
if(NOT clang_cl)
    message(FATAL_ERROR "Install the C++ Clang tools for Windows component in Visual Studio.")
endif()

vcpkg_find_acquire_program(GIT)
vcpkg_find_acquire_program(NINJA)
vcpkg_find_acquire_program(PYTHON3)
vcpkg_find_acquire_program(YASM)
get_filename_component(git_dir "${GIT}" DIRECTORY)
get_filename_component(yasm_dir "${YASM}" DIRECTORY)
vcpkg_add_to_path(PREPEND "${CURRENT_HOST_INSTALLED_DIR}/tools" "${git_dir}" "${yasm_dir}")

# Use the GNU Libidn sources and build recipe used by the Windows ZIP build.
set(libidn_revision e46132c842de6045117a9869b28f7a28ac9918ea)
set(libidn_checkout "${CURRENT_BUILDTREES_DIR}/libidn-${libidn_revision}")
set(libidn_source "${libidn_checkout}/contrib/libs/libidn")
if(NOT EXISTS "${libidn_checkout}/.ready")
    file(REMOVE_RECURSE "${libidn_checkout}")
    file(MAKE_DIRECTORY "${libidn_checkout}")
    vcpkg_execute_required_process(ALLOW_IN_DOWNLOAD_MODE
        COMMAND "${GIT}" init --quiet
        WORKING_DIRECTORY "${libidn_checkout}"
        LOGNAME libidn-git-init
    )
    vcpkg_execute_required_process(ALLOW_IN_DOWNLOAD_MODE
        COMMAND "${GIT}" remote add origin https://github.com/ydb-platform/ydb.git
        WORKING_DIRECTORY "${libidn_checkout}"
        LOGNAME libidn-git-remote
    )
    vcpkg_execute_required_process(ALLOW_IN_DOWNLOAD_MODE
        COMMAND "${GIT}" sparse-checkout set --cone contrib/libs/libidn
        WORKING_DIRECTORY "${libidn_checkout}"
        LOGNAME libidn-git-sparse-checkout
    )
    vcpkg_execute_required_process(ALLOW_IN_DOWNLOAD_MODE
        COMMAND "${GIT}" fetch --depth=1 --filter=blob:none origin "${libidn_revision}"
        WORKING_DIRECTORY "${libidn_checkout}"
        LOGNAME libidn-git-fetch
    )
    vcpkg_execute_required_process(ALLOW_IN_DOWNLOAD_MODE
        COMMAND "${GIT}" checkout --quiet --detach FETCH_HEAD
        WORKING_DIRECTORY "${libidn_checkout}"
        LOGNAME libidn-git-checkout
    )
    file(TOUCH "${libidn_checkout}/.ready")
endif()

set(libidn_build "${CURRENT_BUILDTREES_DIR}/${TARGET_TRIPLET}-libidn")
file(REMOVE_RECURSE "${libidn_build}")
vcpkg_execute_required_process(
    COMMAND "${CMAKE_COMMAND}" -G Ninja
        -S "${source_path}/.github/actions/build_windows/libidn" -B "${libidn_build}"
        "-DCMAKE_MAKE_PROGRAM=${NINJA}" "-DCMAKE_C_COMPILER=${clang_cl}"
        -DCMAKE_BUILD_TYPE=Release "-DLIBIDN_SOURCE_DIR=${libidn_source}"
    WORKING_DIRECTORY "${CURRENT_BUILDTREES_DIR}"
    LOGNAME libidn-configure
)
vcpkg_execute_required_process(
    COMMAND "${CMAKE_COMMAND}" --build "${libidn_build}" --parallel "${VCPKG_CONCURRENCY}"
    WORKING_DIRECTORY "${CURRENT_BUILDTREES_DIR}"
    LOGNAME libidn-build
)

# Keep CPM libraries and headers out of the shared vcpkg prefix so their
# files can coexist with equivalent vcpkg ports.
set(share_path "${CURRENT_PACKAGES_DIR}/share/${PORT}")
set(sdk_prefix "${share_path}/sdk")
vcpkg_cmake_configure(
    SOURCE_PATH "${source_path}"
    GENERATOR Ninja
    OPTIONS
        "-DCMAKE_INSTALL_PREFIX=${sdk_prefix}"
        "-DCMAKE_C_COMPILER=${clang_cl}"
        "-DCMAKE_CXX_COMPILER=${clang_cl}"
        -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded
        "-DGIT_EXECUTABLE=${GIT}"
        "-DPython3_EXECUTABLE=${PYTHON3}"
        "-DOPENSSL_ROOT_DIR=${CURRENT_INSTALLED_DIR}"
        "-DIDN_INCLUDE_DIR=${libidn_source}/lib"
        "-DIDN_LIBRARIES=${libidn_build}/idn.lib"
        "-DCPM_SOURCE_CACHE=${DOWNLOADS}/ydb-cpp-sdk-cpm"
        -DCURL_USE_PKGCONFIG=OFF
        -DFETCHCONTENT_FULLY_DISCONNECTED=OFF
        -DYDB_SDK_DEPENDENCY_MODE=CPM
        -DYDB_SDK_ENABLE_OTEL_METRICS=ON
        -DYDB_SDK_ENABLE_OTEL_TRACE=ON
        -DYDB_SDK_EXAMPLES=OFF
        -DYDB_SDK_INSTALL=ON
        -DYDB_SDK_PACKAGE_LIBIDN=ON
        -DYDB_SDK_TESTS=OFF
)
vcpkg_cmake_install()

# The private dependencies are exposed through their CMake configurations.
file(REMOVE_RECURSE "${sdk_prefix}/lib/pkgconfig" "${sdk_prefix}/share/pkgconfig")
file(REMOVE "${sdk_prefix}/bin/curl-config")
file(INSTALL
    "${CURRENT_PORT_DIR}/ydb-cpp-sdk-config.cmake"
    "${CURRENT_PORT_DIR}/ydb-cpp-sdk-config-version.cmake"
    DESTINATION "${share_path}")
file(INSTALL "${CURRENT_PORT_DIR}/usage.txt" DESTINATION "${share_path}" RENAME usage)
vcpkg_install_copyright(FILE_LIST "${source_path}/LICENSE")
