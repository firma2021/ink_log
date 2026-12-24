cmake_minimum_required(VERSION 3.24)
project(ink_log_capability_probe LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CODE 0)
set(STATUS "ok")
set(BACKEND "unknown")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/logs")

file(WRITE "${CMAKE_BINARY_DIR}/basic.cpp" [=[
#include <cstdio>
int main() { std::puts("BASIC_OK"); return 0; }
]=])
file(WRITE "${CMAKE_BINARY_DIR}/std_format.cpp" [=[
#include <cstdio>
#include <format>
int main() {
    auto s = std::format("{}:{}", 42, 7);
    std::puts(s.c_str());
    return s == "42:7" ? 0 : 1;
}
]=])
file(WRITE "${CMAKE_BINARY_DIR}/select_backend.cpp" [=[
#include <cstdio>
#include <version>
int main() {
#if (defined(INK_LOG_TIME_FORCE_POSIX) && INK_LOG_TIME_FORCE_POSIX) || \
    (defined(__linux__) && defined(_LIBCPP_VERSION)) || \
    (defined(__APPLE__) && defined(_LIBCPP_VERSION))
    constexpr const char* backend = "posix-localtime_r";
#else
    constexpr const char* backend = "chrono-tzdb";
#endif
    std::puts(backend);
    return 0;
}
]=])

# 1) Basic compile/link/run. A failure here is a toolchain/config problem (20),
#    while a non-zero runtime exit is a runtime failure (24).
try_run(BASIC_RUN_RESULT BASIC_COMPILE_OK
    "${CMAKE_BINARY_DIR}/basic_build"
    "${CMAKE_BINARY_DIR}/basic.cpp"
    CXX_STANDARD 23
    COMPILE_OUTPUT_VARIABLE BASIC_COMPILE_OUT
    RUN_OUTPUT_VARIABLE BASIC_RUN_OUT)
file(WRITE "${CMAKE_BINARY_DIR}/logs/01_basic.log"
    "compile_ok=${BASIC_COMPILE_OK}\nrun_result=${BASIC_RUN_RESULT}\n"
    "--- compile output ---\n${BASIC_COMPILE_OUT}\n"
    "--- run output ---\n${BASIC_RUN_OUT}\n")
if(NOT BASIC_COMPILE_OK)
    set(CODE 20)
    set(STATUS "toolchain-basic-compile-or-link-failed")
elseif(NOT BASIC_RUN_RESULT EQUAL 0)
    set(CODE 24)
    set(STATUS "runtime-basic-program-failure")
else()
    # 2) std::format compile/link/run.
    try_run(STD_FORMAT_RUN_RESULT STD_FORMAT_COMPILE_OK
        "${CMAKE_BINARY_DIR}/std_format_build"
        "${CMAKE_BINARY_DIR}/std_format.cpp"
        CXX_STANDARD 23
        COMPILE_OUTPUT_VARIABLE STD_FORMAT_COMPILE_OUT
        RUN_OUTPUT_VARIABLE STD_FORMAT_RUN_OUT)
    file(WRITE "${CMAKE_BINARY_DIR}/logs/02_std_format.log"
        "compile_ok=${STD_FORMAT_COMPILE_OK}\nrun_result=${STD_FORMAT_RUN_RESULT}\n"
        "--- compile output ---\n${STD_FORMAT_COMPILE_OUT}\n"
        "--- run output ---\n${STD_FORMAT_RUN_OUT}\n")
    if(NOT STD_FORMAT_COMPILE_OK)
        set(CODE 21)
        set(STATUS "missing-stdlib-std-format")
    elseif(NOT STD_FORMAT_RUN_RESULT EQUAL 0)
        set(CODE 24)
        set(STATUS "stdlib-format-runtime-failure")
    else()
        # 3) Select the same compile-time backend as src/time_backend.hpp and
        #    print the actual selected implementation.
        try_run(SELECT_RUN_RESULT SELECT_COMPILE_OK
            "${CMAKE_BINARY_DIR}/select_backend_build"
            "${CMAKE_BINARY_DIR}/select_backend.cpp"
            CXX_STANDARD 23
            COMPILE_OUTPUT_VARIABLE SELECT_COMPILE_OUT
            RUN_OUTPUT_VARIABLE SELECT_RUN_OUT)
        file(WRITE "${CMAKE_BINARY_DIR}/logs/03_time_backend_select.log"
            "compile_ok=${SELECT_COMPILE_OK}\nrun_result=${SELECT_RUN_RESULT}\n"
            "--- compile output ---\n${SELECT_COMPILE_OUT}\n"
            "--- run output ---\n${SELECT_RUN_OUT}\n")
        if(NOT SELECT_COMPILE_OK)
            set(CODE 21)
            set(STATUS "missing-stdlib-version-header")
        elseif(NOT SELECT_RUN_RESULT EQUAL 0)
            set(CODE 24)
            set(STATUS "runtime-time-backend-select-failure")
        else()
            string(STRIP "${SELECT_RUN_OUT}" BACKEND)
            if(NOT BACKEND STREQUAL "posix-localtime_r" AND NOT BACKEND STREQUAL "chrono-tzdb")
                set(CODE 24)
                set(STATUS "runtime-time-backend-select-unexpected-output")
            elseif(BACKEND STREQUAL "posix-localtime_r")
                # 4) Required POSIX localtime_r + calendar capability.
                file(WRITE "${CMAKE_BINARY_DIR}/time_posix.cpp" [=[
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
int main() {
    ::setenv("TZ", "UTC0", 1);
    ::tzset();
    const std::time_t t = 1700000000; // 2023-11-14 22:13:20 UTC
    std::tm tm {};
    if (::localtime_r(&t, &tm) == nullptr) {
        std::puts("LOCALTIME_ERROR null");
        return 3;
    }
    if (tm.tm_year + 1900 != 2023 || tm.tm_mon + 1 != 11 || tm.tm_mday != 14 ||
        tm.tm_hour != 22 || tm.tm_min != 13 || tm.tm_sec != 20) {
        std::printf("LOCALTIME_ERROR utc mismatch %d-%d-%d %d:%d:%d\n",
                    tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                    tm.tm_hour, tm.tm_min, tm.tm_sec);
        return 4;
    }
    ::setenv("TZ", "IST-5:30", 1);
    ::tzset();
    std::tm offset {};
    if (::localtime_r(&t, &offset) == nullptr) {
        std::puts("LOCALTIME_ERROR offset null");
        return 5;
    }
    if (offset.tm_year + 1900 != 2023 || offset.tm_mon + 1 != 11 || offset.tm_mday != 15 ||
        offset.tm_hour != 3 || offset.tm_min != 43 || offset.tm_sec != 20) {
        std::printf("LOCALTIME_ERROR offset mismatch %d-%d-%d %d:%d:%d\n",
                    offset.tm_year + 1900, offset.tm_mon + 1, offset.tm_mday,
                    offset.tm_hour, offset.tm_min, offset.tm_sec);
        return 6;
    }
    const std::chrono::year_month_day ymd {
        std::chrono::year {2023}, std::chrono::month {11}, std::chrono::day {15}};
    if (!ymd.ok()) { return 7; }
    const auto days = std::chrono::sys_days {ymd}.time_since_epoch().count();
    if (days <= 0) { return 8; }
    std::puts("TIME_BACKEND=posix-localtime_r");
    std::puts("LOCALTIME_OK 2023-11-14 22:13:20 UTC; IST-5:30 2023-11-15 03:43:20");
    return 0;
}
]=])
                try_run(POSIX_RUN_RESULT POSIX_COMPILE_OK
                    "${CMAKE_BINARY_DIR}/time_posix_build"
                    "${CMAKE_BINARY_DIR}/time_posix.cpp"
                    CXX_STANDARD 23
                    COMPILE_OUTPUT_VARIABLE POSIX_COMPILE_OUT
                    RUN_OUTPUT_VARIABLE POSIX_RUN_OUT)
                file(WRITE "${CMAKE_BINARY_DIR}/logs/04_time_posix_required.log"
                    "compile_ok=${POSIX_COMPILE_OK}\nrun_result=${POSIX_RUN_RESULT}\n"
                    "--- compile output ---\n${POSIX_COMPILE_OUT}\n"
                    "--- run output ---\n${POSIX_RUN_OUT}\n")
                if(NOT POSIX_COMPILE_OK)
                    set(CODE 22)
                    set(STATUS "missing-time-api-posix-localtime_r")
                elseif(NOT POSIX_RUN_RESULT EQUAL 0)
                    set(CODE 23)
                    set(STATUS "runtime-posix-local-time-failure")
                elseif(NOT POSIX_RUN_OUT MATCHES "LOCALTIME_OK")
                    set(CODE 23)
                    set(STATUS "runtime-posix-local-time-missing-marker")
                endif()

                # Optional informational probe: chrono tzdb is NOT required by
                # the POSIX backend; only compile-check and record availability.
                file(WRITE "${CMAKE_BINARY_DIR}/info_current_zone.cpp" [=[
#include <chrono>
int main() { auto* z = std::chrono::current_zone(); (void)z; return 0; }
]=])
                try_compile(INFO_CHRONO_TZDB_OK
                    "${CMAKE_BINARY_DIR}/info_chrono_tzdb_build"
                    SOURCES "${CMAKE_BINARY_DIR}/info_current_zone.cpp"
                    CXX_STANDARD 23
                    OUTPUT_VARIABLE INFO_CHRONO_TZDB_OUT)
                if(INFO_CHRONO_TZDB_OK)
                    set(INFO_CHRONO_TZDB_STATUS "available")
                else()
                    set(INFO_CHRONO_TZDB_STATUS "unavailable")
                endif()
                file(WRITE "${CMAKE_BINARY_DIR}/logs/05_info_chrono_tzdb.log"
                    "compile_ok=${INFO_CHRONO_TZDB_OK}\nstatus=${INFO_CHRONO_TZDB_STATUS}\n"
                    "--- compile output ---\n${INFO_CHRONO_TZDB_OUT}\n")
                file(WRITE "${CMAKE_BINARY_DIR}/info_chrono_tzdb_status.txt"
                    "INFO_CHRONO_TZDB=${INFO_CHRONO_TZDB_STATUS}\n")
            else()
                # 4) Required std::chrono tzdb interface (compile + run) for the
                #    chrono-tzdb backend. Each probe uses its own build directory.
                file(WRITE "${CMAKE_BINARY_DIR}/current_zone.cpp" [=[
#include <chrono>
#include <cstdio>
#include <exception>
int main() {
    try {
        auto* z = std::chrono::current_zone();
        if (!z) { std::puts("TZDATA_ERROR null"); return 3; }
        auto n = z->name();
        std::printf("zone=%.*s\n", static_cast<int>(n.size()), n.data());
        return 0;
    } catch (const std::exception& e) {
        std::printf("TZDATA_ERROR:%s\n", e.what());
        return 3;
    }
}
]=])
                file(WRITE "${CMAKE_BINARY_DIR}/zoned_time.cpp" [=[
#include <chrono>
#include <cstdio>
#include <exception>
int main() {
    try {
        auto now = std::chrono::system_clock::now();
        auto z = std::chrono::zoned_time {std::chrono::current_zone(), now};
        auto local = z.get_local_time();
        (void)local;
        std::puts("zoned_time_ok");
        return 0;
    } catch (const std::exception& e) {
        std::printf("TZDATA_ERROR:%s\n", e.what());
        return 3;
    }
}
]=])
                file(WRITE "${CMAKE_BINARY_DIR}/get_info.cpp" [=[
#include <chrono>
#include <cstdio>
#include <exception>
int main() {
    try {
        auto now = std::chrono::system_clock::now();
        auto info = std::chrono::current_zone()->get_info(now);
        std::printf("offset=%lld\n", static_cast<long long>(info.offset.count()));
        return 0;
    } catch (const std::exception& e) {
        std::printf("TZDATA_ERROR:%s\n", e.what());
        return 3;
    }
}
]=])
                foreach(probe IN ITEMS current_zone zoned_time get_info)
                    try_run(PROBE_RUN_RESULT PROBE_COMPILE_OK
                        "${CMAKE_BINARY_DIR}/${probe}_build"
                        "${CMAKE_BINARY_DIR}/${probe}.cpp"
                        CXX_STANDARD 23
                        COMPILE_OUTPUT_VARIABLE PROBE_COMPILE_OUT
                        RUN_OUTPUT_VARIABLE PROBE_RUN_OUT)
                    file(WRITE "${CMAKE_BINARY_DIR}/logs/04_chrono_${probe}.log"
                        "compile_ok=${PROBE_COMPILE_OK}\nrun_result=${PROBE_RUN_RESULT}\n"
                        "--- compile output ---\n${PROBE_COMPILE_OUT}\n"
                        "--- run output ---\n${PROBE_RUN_OUT}\n")
                    if(NOT PROBE_COMPILE_OK)
                        set(CODE 22)
                        set(STATUS "missing-chrono-tzdb-api-${probe}")
                        break()
                    elseif(NOT PROBE_RUN_RESULT EQUAL 0)
                        set(CODE 23)
                        set(STATUS "runtime-tzdata-unavailable-${probe}")
                        break()
                    endif()
                endforeach()
            endif()
        endif()
    endif()
endif()

file(WRITE "${CMAKE_BINARY_DIR}/capability_result.txt" "${CODE} ${STATUS}\n")
file(WRITE "${CMAKE_BINARY_DIR}/capability_backend.txt" "${BACKEND}\n")
message(STATUS "CAPABILITY_STATUS: code=${CODE} status=${STATUS} time_backend=${BACKEND}")
