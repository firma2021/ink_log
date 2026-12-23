# ── Examples ──────────────────────────────────────────

set(EXAMPLE_SOURCES
    1_quick_start.cpp
    2_sink.cpp
    3_pattern.cpp
    4_sync_logger.cpp
    5_async_logger.cpp
    6_multithread.cpp
    7_custom_sink.cpp
    8_formatted_msg.cpp
    9_macro_free.cpp
    10_pipeline.cpp
    11_production.cpp
    12_echo.cpp
    13_public_sync.cpp
    14_public_async.cpp
    15_runtime_multi_logger.cpp
    16_multi_sink.cpp
    17_json_event_sink.cpp
    18_manual_pump.cpp
    19_flush_sync_stop.cpp
    20_public_api_probe.cpp
    21_rotating_flush_interval.cpp
    22_platform_probe.cpp
)

foreach(src IN LISTS EXAMPLE_SOURCES)
    string(REGEX REPLACE "\\.[^.]+$" "" name ${src})
    add_executable(${name} ${src})
    target_link_libraries(${name} PRIVATE ink_log::ink_log)
endforeach()
