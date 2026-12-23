cmake_minimum_required(VERSION 3.24)

project(ink_log
    VERSION 0.2.0
    DESCRIPTION "C++23 high-performance header-only logging library"
    LANGUAGES CXX
)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# ── 版本号唯一来源：project(VERSION ...) ─────────────
# 安装包 ConfigVersion、README/CHANGELOG 与发布检查均围绕 project VERSION 维护。
set(INK_LOG_VERSION "${PROJECT_VERSION}")

# ── 全局 C++ 标准要求 ─────────────────────────────────
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

# ── Header-only 库 ──────────────────────────────────
# 构建树公开 include：
#   - 根 log.hpp（生成后的单头文件，保持旧示例 `#include "log.hpp"` 兼容）
#   - <build>/include/ink_log/log.hpp（公开路径 `#include <ink_log/log.hpp>`）
# 安装树只安装单头文件到 <prefix>/include/ink_log/log.hpp。
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/include/ink_log")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/log.hpp"
    "${CMAKE_CURRENT_BINARY_DIR}/include/ink_log/log.hpp"
    COPYONLY
)

add_library(ink_log INTERFACE)
add_library(ink_log::ink_log ALIAS ink_log)

target_compile_features(ink_log INTERFACE cxx_std_23)
# MSVC 默认旧预处理器不启用标准 C++20 __VA_OPT__ 宏（日志宏依赖它）。
# 通过 INTERFACE 选项传递给测试、示例与安装后的消费者，避免逐目标遗漏。
target_compile_options(ink_log INTERFACE
    "$<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>"
)
target_include_directories(ink_log
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# 平台依赖：Unix 线程库；Windows 由系统库提供
if(UNIX)
    find_package(Threads REQUIRED)
    target_link_libraries(ink_log INTERFACE Threads::Threads)
endif()

# ── 可选开发目标：作为子项目使用时默认全部关闭 ────────
option(INK_LOG_BUILD_EXAMPLES "Build examples" OFF)
option(INK_LOG_BUILD_TEST "Build unit tests (requires Catch2)" OFF)
option(INK_LOG_BUILD_BENCH "Build benchmarks" OFF)
option(INK_LOG_BUILD_REFERENCE "Build reference components (independent, not part of the library)" OFF)

# 仅在 INK_LOG_BUILD_TEST=ON 内使用；默认库用户/仅安装/独立消费者不会触发
# 任何 Catch2 查找或下载，也不会把测试依赖写入 ink_log::ink_log 导出接口。
option(INK_LOG_FETCH_CATCH2 "Fetch pinned Catch2 v3 for tests instead of system find_package" OFF)
set(INK_LOG_CATCH2_VERSION "3.8.1" CACHE STRING "Pinned Catch2 v3 version for tests")
set(INK_LOG_CATCH2_SOURCE_DIR "" CACHE PATH "Prepared Catch2 v3.8.1 source tree (optional)")
set(INK_LOG_CATCH2_URL "https://github.com/catchorg/Catch2/archive/refs/tags/v${INK_LOG_CATCH2_VERSION}.tar.gz" CACHE STRING "Pinned Catch2 v3 source URL")
set(INK_LOG_CATCH2_SHA256 "18b3f70ac80fccc340d8c6ff0f339b2ae64944782f8d2fca2bd705cf47cadb79" CACHE STRING "Pinned Catch2 v3.8.1 tarball SHA-256")

if(INK_LOG_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(INK_LOG_BUILD_TEST)
    enable_testing()
    add_subdirectory(test)
endif()

if(INK_LOG_BUILD_BENCH)
    add_subdirectory(bench)
endif()

# 参考组件：与库本身完全独立，默认关闭
if(INK_LOG_BUILD_REFERENCE)
    add_subdirectory(reference/printstream)
endif()

# ── 安装与导出（最小可用 CMake package）─────────────
install(TARGETS ink_log EXPORT ink_logTargets)

install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/log.hpp"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ink_log"
)

install(EXPORT ink_logTargets
    FILE ink_logTargets.cmake
    NAMESPACE ink_log::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/ink_log"
)

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ink_logConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/ink_logConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/ink_log"
)

write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/ink_logConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMinorVersion
)

install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/ink_logConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/ink_logConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/ink_log"
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
        "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
        "${CMAKE_CURRENT_SOURCE_DIR}/CHANGELOG.md"
        DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/doc/ink_log"
        OPTIONAL
    )
endif()
