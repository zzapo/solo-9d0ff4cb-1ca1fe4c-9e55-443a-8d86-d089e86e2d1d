cmake_minimum_required(VERSION 3.12)
project(melt_solver LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# 求解库：原单侧扫描 + 冰砖工单引擎
add_library(melt
    src/melt_solver.cpp
    src/melt_capi.cpp
    src/melt_order.cpp)
target_include_directories(melt PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(melt PRIVATE -Wall -Wextra)

# 同时产出静态库与动态库（melt / melt_static）
add_library(melt_static STATIC
    src/melt_solver.cpp
    src/melt_capi.cpp
    src/melt_order.cpp)
target_include_directories(melt_static PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(melt_static PROPERTIES OUTPUT_NAME melt)

# 原单侧 CLI（保持兼容），支持 `melt_cli order ...` 子命令
add_executable(melt_cli cli/melt_cli.cpp)
target_link_libraries(melt_cli PRIVATE melt_static)

# 冰砖工单 CLI（JSON 协议 + 状态持久化 + selftest）
add_executable(melt_order cli/melt_order.cpp)
target_link_libraries(melt_order PRIVATE melt_static)

enable_testing()
add_executable(test_melt tests/test_melt.cpp)
target_link_libraries(test_melt PRIVATE melt_static)
add_test(NAME acceptance COMMAND test_melt)

add_executable(test_order tests/test_order.cpp)
target_link_libraries(test_order PRIVATE melt_static)
add_test(NAME work_order COMMAND test_order)
