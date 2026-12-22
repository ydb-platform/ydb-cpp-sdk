cmake_minimum_required(VERSION 3.22)
project(sdk_helper_relocation NONE)

set(parent_pc "prefix=${CMAKE_INSTALL_PREFIX}/parent\nlibdir=\${prefix}/lib\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/parent.pc" "${parent_pc}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/parent.pc" DESTINATION lib/pkgconfig COMPONENT libydb-cpp)

add_subdirectory(sdk)

string(CONFIGURE [[
  set(pc_dir "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/lib/pkgconfig")
  file(READ "${pc_dir}/parent.pc" parent)
  file(READ "${pc_dir}/sdk.pc" sdk)
  file(READ "@CMAKE_CURRENT_BINARY_DIR@/parent.pc" original_parent)
  if (NOT parent STREQUAL original_parent)
    message(FATAL_ERROR "The parent project's .pc file was modified.")
  endif()
  if (NOT sdk STREQUAL "prefix=\${pcfiledir}/../..\nlibdir=\${prefix}/lib\n")
    message(FATAL_ERROR "The SDK's .pc file was not relocated.")
  endif()
]] check_relocation @ONLY)
install(CODE "${check_relocation}" COMPONENT libydb-cpp)
