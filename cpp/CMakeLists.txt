cmake_minimum_required(VERSION 3.12)
project(melt_solver LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_library(melt
    src/melt_solver.cpp
    src/melt_capi.cpp)
target_include_directories(melt PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(melt PRIVATE -Wall -Wextra)

# 同时产出静态库与动态库（melt / melt_static）
add_library(melt_static STATIC src/melt_solver.cpp src/melt_capi.cpp)
target_include_directories(melt_static PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(melt_static PROPERTIES OUTPUT_NAME melt)

add_executable(melt_cli cli/melt_cli.cpp)
target_link_libraries(melt_cli PRIVATE melt_static)

enable_testing()
add_executable(test_melt tests/test_melt.cpp)
target_link_libraries(test_melt PRIVATE melt_static)
add_test(NAME acceptance COMMAND test_melt)
