cmake_minimum_required(VERSION 3.16)

# 允许两种用法：
#   1. add_subdirectory(reference/printstream)   —— 作为父项目的一部分
#   2. cmake -S reference/printstream -B build   —— 独立构建
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(PrintStream LANGUAGES CXX)
endif()

# ==========================================
# PrintStream —— 独立的调试打印工具（参考实现）
#
# 这是一个与 ink_log 日志库**完全独立**的组件：
#   - 不使用 ink_log 的任何头文件，也不被 ink_log 使用
#   - 有自己的命名空间使用方式（见下）
#   - 只依赖标准库
#
# 定位：面向开发者的对象检查工具。给定任意值，自动给出可读表示，
# 例如容器截断、tuple 展开、optional/variant 状态、智能指针引用计数。
# 它不是日志库的格式化器，也不适合放进热路径。
#
# 用法：
#   add_subdirectory(reference/printstream)
#   target_link_libraries(你的目标 PRIVATE PrintStream::PrintStream)
#
# 或者直接包含头文件（单头文件库，无需链接）：
#   #include "PrintStream.hpp"
#
# 注意：该头文件包含 `using namespace std;`（原作者的习惯）。
# 只应在独立的调试用翻译单元里包含，不要放进生产头文件。
# ==========================================

add_library(PrintStream INTERFACE)
add_library(PrintStream::PrintStream ALIAS PrintStream)

target_include_directories(PrintStream
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
)

target_compile_features(PrintStream INTERFACE cxx_std_20)

# ── 示例：每个 test/*.cpp 是一个可独立运行的示例 ──────
option(PRINTSTREAM_BUILD_EXAMPLES "Build PrintStream examples" OFF)

if(PRINTSTREAM_BUILD_EXAMPLES)
    file(GLOB PRINTSTREAM_EXAMPLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/test/*.cpp")

    foreach(source IN LISTS PRINTSTREAM_EXAMPLE_SOURCES)
        get_filename_component(name "${source}" NAME_WE)
        add_executable(printstream_${name} "${source}")
        target_link_libraries(printstream_${name} PRIVATE PrintStream::PrintStream)
    endforeach()
endif()
