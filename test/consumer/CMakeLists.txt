# Uses the installed package the way other projects will. CI: cmake --install, then build and run this.
cmake_minimum_required(VERSION 3.24)
project(zlib_cpp_consumer LANGUAGES CXX)

find_package(zlib_cpp CONFIG REQUIRED)
add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE zlib_cpp::zlib_cpp)

enable_testing()
add_test(NAME consumer COMMAND consumer)
