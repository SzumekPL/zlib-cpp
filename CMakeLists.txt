cmake_minimum_required(VERSION 3.24)
project(zlib_cpp LANGUAGES C CXX)

include(FetchContent)
# static only: no DLL to put next to the test
set(ZLIB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ZLIB_INSTALL OFF CACHE BOOL "" FORCE) # our install rules below put zlib where it cannot clash
FetchContent_Declare(zlib
    GIT_REPOSITORY https://github.com/madler/zlib.git
    GIT_TAG        v1.4 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(zlib)

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(tl_expected span_lite)

include(GNUInstallDirs)
add_library(zlib_cpp INTERFACE)
add_library(zlib_cpp::zlib_cpp ALIAS zlib_cpp) # same name as after find_package
target_include_directories(zlib_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # include/zlib_cpp first: its zlib.h must win over another package's zlib.h in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/zlib_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(zlib_cpp INTERFACE ZLIB::ZLIBSTATIC)
target_compile_features(zlib_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(zlib_cpp CONFIG) + zlib_cpp::zlib_cpp.
# zlib's own install rules are off; its library goes into our export set under a name of its own,
# so it never overwrites a system libz in the same prefix. Both properties replace what zlib itself sets.
set_target_properties(zlibstatic PROPERTIES ARCHIVE_OUTPUT_NAME zlib_cpp_z PUBLIC_HEADER "")
install(FILES include/zlib.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# In a subdirectory, so they never overwrite another package's copy of the same headers.
install(FILES ${zlib_SOURCE_DIR}/zlib.h ${zlib_BINARY_DIR}/zconf.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/zlib_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/zlib_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/zlib_cpp/nonstd)
install(TARGETS zlib_cpp zlibstatic EXPORT zlib_cpp-targets)
install(EXPORT zlib_cpp-targets NAMESPACE zlib_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zlib_cpp)
install(FILES cmake/zlib_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zlib_cpp)

enable_testing()
add_executable(zlib_test test/zlib_test.cpp)
target_link_libraries(zlib_test PRIVATE zlib_cpp)
add_test(NAME zlib_test COMMAND zlib_test)
