# ── 基准优化选项：所有基准目标（含外部对比）保持一致，不依赖 CMAKE_BUILD_TYPE
function(ink_log_benchmark_options target)
    target_compile_options(${target} PRIVATE -O3)
endfunction()

# ── 微基准测试（不依赖外部库）──────────────────────
#
# 01: 时间格式化微基准
add_executable(bench_time_format 01_time_format.cpp)
target_link_libraries(bench_time_format PRIVATE ink_log::ink_log)
ink_log_benchmark_options(bench_time_format)

# 02: Sink 写入策略微基准
add_executable(bench_sink_write 02_sink_write.cpp)
target_link_libraries(bench_sink_write PRIVATE ink_log::ink_log)
ink_log_benchmark_options(bench_sink_write)

# ── 对比基准测试（依赖外部日志库）─────────────────
#
# 这些基准测试需要第三方日志库（quill, reckless, xtr 等），
# 仅当对应的 external 库存在且依赖满足时才构建。

option(INK_LOG_BENCH_EXTERNAL "Build benchmarks against external log libraries" OFF)

if(INK_LOG_BENCH_EXTERNAL)
    # 关闭外部库的 samples/tests/benchmarks
    set(QUILL_BUILD_EXAMPLES OFF CACHE BOOL "")
    set(QUILL_BUILD_TESTS    OFF CACHE BOOL "")
    set(QUILL_BUILD_BENCHMARKS OFF CACHE BOOL "")
    set(QUILL_DISABLE_NON_PREFIXED_MACROS ON CACHE BOOL "")

    set(RECKLESS_BUILD_EXAMPLES OFF CACHE BOOL "")

    set(HACLOG_BUILD_EXAMPLE   OFF CACHE BOOL "")
    set(HACLOG_BUILD_BENCHMARK OFF CACHE BOOL "")
    set(HACLOG_BUILD_GBENCHMARK OFF CACHE BOOL "")

    set(BUILD_BENCHMARK     OFF CACHE BOOL "")
    set(BUILD_SINGLE_HEADER OFF CACHE BOOL "")
    set(ENABLE_LTO          OFF CACHE BOOL "")
    set(XTR_USE_IO_URING    OFF CACHE BOOL "")

    find_package(fmt REQUIRED)

    # 外部库子目录：可选加载
    foreach(lib IN ITEMS haclog-master quill-master reckless-master xtr-master)
        set(lib_path "${CMAKE_CURRENT_SOURCE_DIR}/../extern/${lib}")
        if(EXISTS "${lib_path}")
            add_subdirectory("${lib_path}" "${CMAKE_BINARY_DIR}/${lib}")
        else()
            message(WARNING "External lib not found: ${lib}, skipping related benchmarks")
        endif()
    endforeach()

    # 03: 热路径延迟（haclog/quill/reckless/xtr）
    if(TARGET haclog AND TARGET quill AND TARGET reckless AND TARGET xtr)
        add_executable(bench_hot_path 03_hot_path_latency.cpp)
        target_compile_definitions(bench_hot_path PRIVATE QUILL_DISABLE_NON_PREFIXED_MACROS)
        target_link_libraries(bench_hot_path PRIVATE
            haclog quill reckless xtr fmt::fmt Threads::Threads
        )
        target_include_directories(bench_hot_path PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/../extern/reckless-master/reckless/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/../extern/reckless-master/performance_log/include"
        )
        ink_log_benchmark_options(bench_hot_path)
    endif()

    # 04: ink_log vs quill
    if(TARGET quill)
        add_executable(bench_ink_log_vs_quill 04_ink_log_vs_quill.cpp)
        target_compile_definitions(bench_ink_log_vs_quill PRIVATE QUILL_DISABLE_NON_PREFIXED_MACROS)
        target_link_libraries(bench_ink_log_vs_quill PRIVATE
            ink_log::ink_log quill fmt::fmt Threads::Threads
        )
        ink_log_benchmark_options(bench_ink_log_vs_quill)
    endif()
endif()

# ── ink_log 自身性能工具（无外部依赖）──────────────────
#
# 基准必须在优化模式下构建，否则数字没有意义。
# ink_log_benchmark_options() 对所有基准目标统一追加 -O3，
# 不依赖 CMAKE_BUILD_TYPE；正式测量仍使用 Release 构建并记录编译选项。

#
# 05: io_uring sink（可选，需要 liburing）
# 06: 异步前端/后端/分配基准
# 07: 后端成本拆解（判断该优化哪里）
# 08: echo / std::format / PrintStream 对比

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/06_async_perf.cpp")
    add_executable(bench_async_perf 06_async_perf.cpp)
    target_link_libraries(bench_async_perf PRIVATE ink_log::ink_log)
    ink_log_benchmark_options(bench_async_perf)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/07_backend_breakdown.cpp")
    add_executable(bench_backend_breakdown 07_backend_breakdown.cpp)
    target_link_libraries(bench_backend_breakdown PRIVATE ink_log::ink_log)
    ink_log_benchmark_options(bench_backend_breakdown)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/10_sync_format.cpp")
    add_executable(bench_sync_format 10_sync_format.cpp)
    target_link_libraries(bench_sync_format PRIVATE ink_log::ink_log)
    ink_log_benchmark_options(bench_sync_format)
endif()

# 11: Step 05B 异步后端格式化 A/B/C/D/E 对比（每个宏值一个目标）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/11_async_format.cpp")
    foreach(mode_idx RANGE 0 4)
        add_executable(bench_async_format_${mode_idx} 11_async_format.cpp)
        target_compile_definitions(bench_async_format_${mode_idx}
            PRIVATE INK_LOG_ASYNC_FORMAT_MODE=${mode_idx})
        target_link_libraries(bench_async_format_${mode_idx} PRIVATE ink_log::ink_log)
        ink_log_benchmark_options(bench_async_format_${mode_idx})
    endforeach()
endif()

# 12: Step 06A 字段需求/按需共享时间端到端基准
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/12_field_requirements.cpp")
    add_executable(bench_field_requirements 12_field_requirements.cpp)
    target_link_libraries(bench_field_requirements PRIVATE ink_log::ink_log)
    ink_log_benchmark_options(bench_field_requirements)
endif()

# 13: Step 06C-1 生产者事件元数据基准
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/13_producer_metadata.cpp")
    add_executable(bench_producer_metadata 13_producer_metadata.cpp)
    target_link_libraries(bench_producer_metadata PRIVATE ink_log::ink_log)
    ink_log_benchmark_options(bench_producer_metadata)
endif()

# 14: Step 07A 公开 Runtime/Logger 与旧 API 基准
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/14_public_api.cpp")
    add_executable(bench_public_api 14_public_api.cpp)
    target_link_libraries(bench_public_api PRIVATE ink_log::ink_log)
    ink_log_benchmark_options(bench_public_api)
endif()

# 15: Step 08A raw-only 语义与性能设计验证基准
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/15_raw_only_design.cpp")
    add_executable(bench_raw_only_design 15_raw_only_design.cpp)
    target_link_libraries(bench_raw_only_design PRIVATE ink_log::ink_log)
    ink_log_benchmark_options(bench_raw_only_design)
endif()

# 17: Step 09 最终综合性能基线（sync/async/Multi Sink/Sink 类型/创建成本）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/17_step09_baseline.cpp")
    add_executable(bench_step09_baseline 17_step09_baseline.cpp)
    target_link_libraries(bench_step09_baseline PRIVATE ink_log::ink_log)
    ink_log_benchmark_options(bench_step09_baseline)
endif()

# 18: Step 11 0.2-2 A2 Universal Public Bridge（enabled / disabled 回滚两目标）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/18_step11_universal_bridge.cpp")
    add_executable(bench_step11_universal_bridge 18_step11_universal_bridge.cpp)
    target_link_libraries(bench_step11_universal_bridge PRIVATE ink_log::ink_log)
    target_compile_definitions(bench_step11_universal_bridge PRIVATE
        INK_LOG_ASYNC_TEST_HOOKS
        INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=1
    )
    ink_log_benchmark_options(bench_step11_universal_bridge)

    add_executable(bench_step11_universal_bridge_disabled 18_step11_universal_bridge.cpp)
    target_link_libraries(bench_step11_universal_bridge_disabled PRIVATE ink_log::ink_log)
    target_compile_definitions(bench_step11_universal_bridge_disabled PRIVATE
        INK_LOG_ASYNC_TEST_HOOKS
        INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0
    )
    ink_log_benchmark_options(bench_step11_universal_bridge_disabled)
endif()

# 19: Step 11 0.2-2 D1 TLS MRU fast slot（enabled / disabled 回滚两目标）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/19_step11_d1_tls_mru.cpp")
    add_executable(bench_step11_d1_tls_mru 19_step11_d1_tls_mru.cpp)
    target_link_libraries(bench_step11_d1_tls_mru PRIVATE ink_log::ink_log)
    target_compile_definitions(bench_step11_d1_tls_mru PRIVATE
        INK_LOG_ENABLE_TLS_MRU_FASTPATH=1
    )
    ink_log_benchmark_options(bench_step11_d1_tls_mru)

    add_executable(bench_step11_d1_tls_mru_disabled 19_step11_d1_tls_mru.cpp)
    target_link_libraries(bench_step11_d1_tls_mru_disabled PRIVATE ink_log::ink_log)
    target_compile_definitions(bench_step11_d1_tls_mru_disabled PRIVATE
        INK_LOG_ENABLE_TLS_MRU_FASTPATH=0
    )
    ink_log_benchmark_options(bench_step11_d1_tls_mru_disabled)
endif()

# 16: Step 08B-1 已实现 legacy raw-only Pattern skip（new / legacy 回退两目标）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/16_raw_only_implemented.cpp")
    add_executable(bench_raw_only_implemented 16_raw_only_implemented.cpp)
    target_link_libraries(bench_raw_only_implemented PRIVATE ink_log::ink_log)
    target_compile_definitions(bench_raw_only_implemented PRIVATE INK_LOG_ASYNC_TEST_HOOKS)
    ink_log_benchmark_options(bench_raw_only_implemented)

    add_executable(bench_raw_only_implemented_legacy 16_raw_only_implemented.cpp)
    target_link_libraries(bench_raw_only_implemented_legacy PRIVATE ink_log::ink_log)
    target_compile_definitions(bench_raw_only_implemented_legacy PRIVATE
        INK_LOG_ASYNC_TEST_HOOKS
        INK_LOG_ENABLE_LEGACY_RAW_SKIP=0
    )
    ink_log_benchmark_options(bench_raw_only_implemented_legacy)
endif()

# 08 需要 PrintStream 参考组件（可选）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/08_echo_vs_printstream.cpp")
    add_executable(bench_echo_vs_printstream 08_echo_vs_printstream.cpp)
    target_link_libraries(bench_echo_vs_printstream PRIVATE ink_log::ink_log)
    ink_log_benchmark_options(bench_echo_vs_printstream)

    if(TARGET PrintStream::PrintStream)
        target_link_libraries(bench_echo_vs_printstream PRIVATE PrintStream::PrintStream)
    else()
        # 未启用 INK_LOG_BUILD_REFERENCE 时，直接加头文件搜索路径
        target_include_directories(bench_echo_vs_printstream PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/../reference/printstream")
    endif()
endif()
