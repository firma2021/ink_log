# ── 单元测试（Catch2）───────────────────────────────

if(INK_LOG_FETCH_CATCH2)
    include(FetchContent)
    if(INK_LOG_CATCH2_SOURCE_DIR)
        if(NOT EXISTS "${INK_LOG_CATCH2_SOURCE_DIR}/CMakeLists.txt")
            message(FATAL_ERROR "INK_LOG_CATCH2_SOURCE_DIR does not contain Catch2 source: ${INK_LOG_CATCH2_SOURCE_DIR}")
        endif()
        FetchContent_Declare(Catch2 SOURCE_DIR "${INK_LOG_CATCH2_SOURCE_DIR}")
        message(STATUS "ink_log tests: Catch2 pinned v${INK_LOG_CATCH2_VERSION} source=${INK_LOG_CATCH2_SOURCE_DIR}")
    else()
        FetchContent_Declare(Catch2
            URL "${INK_LOG_CATCH2_URL}"
            URL_HASH SHA256=${INK_LOG_CATCH2_SHA256}
        )
        message(STATUS "ink_log tests: Catch2 pinned v${INK_LOG_CATCH2_VERSION} url=${INK_LOG_CATCH2_URL}")
    endif()
    set(CATCH_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(CATCH_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
    set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "" FORCE)
    set(CATCH_DEVELOPMENT_BUILD OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(Catch2)
else()
    find_package(Catch2 3 REQUIRED)
    message(STATUS "ink_log tests: system Catch2 version=${Catch2_VERSION} dir=${Catch2_DIR}")
endif()

# ── CTest 注册的单元测试 ──────────────────────────────
set(UNIT_TEST_SOURCES
    01_string_literal_test.cpp
    02_log_level_test.cpp
    03_time_formatter_test.cpp
    04_pattern_test.cpp
    05_sync_logger_test.cpp
    06_async_logger_test.cpp
    07_ring_buffer_test.cpp
    08_serialization_test.cpp
    09_multithread_test.cpp
    12_serialization_macro_free_test.cpp
    14_format_with_location_test.cpp
    15_macro_free_interface_test.cpp
    16_sink_advanced_test.cpp
    17_pipeline_test.cpp
    18_echo_test.cpp
    19_async_integrity_test.cpp
    20_features_test.cpp
    21_allocation_test.cpp
    22_manual_pump_test.cpp
    23_shared_backend_test.cpp
    24_async_flush_test.cpp
    25_spsc_wrap_test.cpp
    26_overflow_policy_test.cpp
    27_async_lifecycle_test.cpp
    28_sync_format_test.cpp
    29_sync_allocation_test.cpp
    30_async_format_test.cpp
    31_async_format_alloc_test.cpp
    32_field_requirements_test.cpp
    33_sink_requirements_test.cpp
    34_producer_metadata_test.cpp
    35_logrecord_dispatch_test.cpp
    36_public_api_test.cpp
    37_runtime_ownership_test.cpp
    38_raw_only_design_test.cpp
    39_raw_only_skip_test.cpp
    40_step09_audit_test.cpp
    41_public_api_compile_test.cpp
    42_step11_runtime_optimizations_test.cpp
    43_d1_tls_mru_test.cpp
    44_mapping_failure_test.cpp
    45_posix_time_backend_test.cpp
)

foreach(source IN LISTS UNIT_TEST_SOURCES)
    get_filename_component(name ${source} NAME_WE)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE
        ink_log::ink_log
        Catch2::Catch2WithMain
    )
    add_test(
        NAME ink_log.${name}
        COMMAND ${name}
    )
    if(source STREQUAL "17_pipeline_test.cpp")
        target_compile_definitions(${name} PRIVATE INK_LOG_ASYNC_TEST_HOOKS)
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 20)
    endif()
    if(source STREQUAL "24_async_flush_test.cpp")
        target_compile_definitions(${name} PRIVATE INK_LOG_ASYNC_TEST_HOOKS)
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 20)
    endif()
    if(source STREQUAL "25_spsc_wrap_test.cpp")
        target_compile_definitions(${name} PRIVATE INK_LOG_MIRRORED_MAPPING_TEST_HOOKS)
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 60)
    endif()
    if(source STREQUAL "44_mapping_failure_test.cpp")
        target_compile_definitions(${name} PRIVATE INK_LOG_MIRRORED_MAPPING_TEST_HOOKS)
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 60)
    endif()
    if(source STREQUAL "26_overflow_policy_test.cpp")
        target_compile_definitions(${name} PRIVATE INK_LOG_ASYNC_TEST_HOOKS)
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 20)
    endif()
    if(source STREQUAL "27_async_lifecycle_test.cpp")
        target_compile_definitions(${name} PRIVATE INK_LOG_ASYNC_TEST_HOOKS)
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 20)
    endif()
    if(source STREQUAL "32_field_requirements_test.cpp")
        target_compile_definitions(${name} PRIVATE INK_LOG_ASYNC_TEST_HOOKS)
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 20)
    endif()
    if(source STREQUAL "34_producer_metadata_test.cpp")
        target_compile_definitions(${name} PRIVATE
            INK_LOG_ASYNC_TEST_HOOKS
            INK_LOG_ROTATING_TEST_HOOKS
        )
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 20)
    endif()
    if(source STREQUAL "39_raw_only_skip_test.cpp")
        target_compile_definitions(${name} PRIVATE INK_LOG_ASYNC_TEST_HOOKS)
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 20)
    endif()
    if(source STREQUAL "42_step11_runtime_optimizations_test.cpp")
        target_compile_definitions(${name} PRIVATE INK_LOG_ASYNC_TEST_HOOKS)
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 20)
    endif()
    if(source STREQUAL "43_d1_tls_mru_test.cpp")
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 60)
    endif()
    if(source STREQUAL "45_posix_time_backend_test.cpp")
        if(UNIX)
            target_compile_definitions(${name} PRIVATE
                INK_LOG_TIME_FORCE_POSIX=1
                INK_LOG_TIME_TEST_HOOKS
                INK_LOG_ROTATING_TEST_HOOKS
            )
        endif()
        set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 60)
    endif()
endforeach()

# 强制关闭 legacy raw-only Pattern skip，验证回滚路径与 JsonEventSink 字节差分
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/39_raw_only_skip_test.cpp")
    add_executable(39_raw_only_skip_disabled_test 39_raw_only_skip_test.cpp)
    target_link_libraries(39_raw_only_skip_disabled_test PRIVATE
        ink_log::ink_log
        Catch2::Catch2WithMain
    )
    target_compile_definitions(39_raw_only_skip_disabled_test PRIVATE
        INK_LOG_ASYNC_TEST_HOOKS
        INK_LOG_ENABLE_LEGACY_RAW_SKIP=0
    )
    add_test(
        NAME ink_log.39_raw_only_skip_disabled_test
        COMMAND 39_raw_only_skip_disabled_test
    )
    set_tests_properties(ink_log.39_raw_only_skip_disabled_test PROPERTIES TIMEOUT 20)
endif()

# 回滚开关目标：Universal Public Bridge 24 变体路径 / D1 线性扫描路径。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/39_raw_only_skip_test.cpp")
    add_executable(39_raw_only_skip_universal_disabled_test 39_raw_only_skip_test.cpp)
    target_link_libraries(39_raw_only_skip_universal_disabled_test PRIVATE
        ink_log::ink_log
        Catch2::Catch2WithMain
    )
    target_compile_definitions(39_raw_only_skip_universal_disabled_test PRIVATE
        INK_LOG_ASYNC_TEST_HOOKS
        INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0
    )
    add_test(
        NAME ink_log.39_raw_only_skip_universal_disabled_test
        COMMAND 39_raw_only_skip_universal_disabled_test
    )
    set_tests_properties(ink_log.39_raw_only_skip_universal_disabled_test PROPERTIES TIMEOUT 20)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/42_step11_runtime_optimizations_test.cpp")
    add_executable(42_step11_universal_bridge_disabled_test
        42_step11_runtime_optimizations_test.cpp)
    target_link_libraries(42_step11_universal_bridge_disabled_test PRIVATE
        ink_log::ink_log
        Catch2::Catch2WithMain
    )
    target_compile_definitions(42_step11_universal_bridge_disabled_test PRIVATE
        INK_LOG_ASYNC_TEST_HOOKS
        INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0
    )
    add_test(
        NAME ink_log.42_step11_universal_bridge_disabled_test
        COMMAND 42_step11_universal_bridge_disabled_test
    )
    set_tests_properties(ink_log.42_step11_universal_bridge_disabled_test PROPERTIES TIMEOUT 20)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/43_d1_tls_mru_test.cpp")
    add_executable(43_d1_tls_mru_disabled_test 43_d1_tls_mru_test.cpp)
    target_link_libraries(43_d1_tls_mru_disabled_test PRIVATE
        ink_log::ink_log
        Catch2::Catch2WithMain
    )
    target_compile_definitions(43_d1_tls_mru_disabled_test PRIVATE
        INK_LOG_ENABLE_TLS_MRU_FASTPATH=0
    )
    add_test(
        NAME ink_log.43_d1_tls_mru_disabled_test
        COMMAND 43_d1_tls_mru_disabled_test
    )
    set_tests_properties(ink_log.43_d1_tls_mru_disabled_test PROPERTIES TIMEOUT 60)
endif()

# ── 性能基准：Catch2 Benchmark，不注册为 CTest ────────
file(GLOB BENCH_SOURCES "10_*.cpp" "11_*.cpp")

foreach(source IN LISTS BENCH_SOURCES)
    get_filename_component(name ${source} NAME_WE)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE
        ink_log::ink_log
        Catch2::Catch2WithMain
    )
endforeach()
