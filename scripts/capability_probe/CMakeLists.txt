cmake_minimum_required(VERSION 3.24)
project(ink_log_capability_probe LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CODE 0)
set(STATUS "ok")

file(WRITE "${CMAKE_BINARY_DIR}/format_include.cpp" "#include <format>\nint main(){return 0;}\n")
file(WRITE "${CMAKE_BINARY_DIR}/std_format.cpp" "#include <format>\n#include <cstdio>\nint main(){auto s=std::format(\"{}:{}\",42,7); std::puts(s.c_str()); return s==\"42:7\"?0:1;}\n")
file(WRITE "${CMAKE_BINARY_DIR}/current_zone.cpp" "#include <chrono>\n#include <cstdio>\n#include <exception>\nint main(){try{auto* z=std::chrono::current_zone(); if(!z){std::fprintf(stderr,\"TZDATA_ERROR:null\\\\n\");return 3;} auto n=z->name(); std::printf(\"zone=%.*s\\\\n\",(int)n.size(),n.data()); return 0;}catch(const std::exception&e){std::fprintf(stderr,\"TZDATA_ERROR:%s\\\\n\",e.what());return 3;}}\n")
file(WRITE "${CMAKE_BINARY_DIR}/zoned_time.cpp" "#include <chrono>\n#include <cstdio>\n#include <exception>\nint main(){try{auto now=std::chrono::system_clock::now(); auto z=std::chrono::zoned_time{std::chrono::current_zone(),now}; auto local=z.get_local_time(); (void)local; std::puts(\"zoned_time_ok\"); return 0;}catch(const std::exception&e){std::fprintf(stderr,\"TZDATA_ERROR:%s\\\\n\",e.what());return 3;}}\n")
file(WRITE "${CMAKE_BINARY_DIR}/get_info.cpp" "#include <chrono>\n#include <cstdio>\n#include <exception>\nint main(){try{auto now=std::chrono::system_clock::now(); auto info=std::chrono::current_zone()->get_info(now); std::printf(\"offset=%lld\\\\n\",(long long)info.offset.count()); return 0;}catch(const std::exception&e){std::fprintf(stderr,\"TZDATA_ERROR:%s\\\\n\",e.what());return 3;}}\n")

# 1) <format> header availability
try_compile(FORMAT_INCLUDE_OK "${CMAKE_BINARY_DIR}/format_include_build"
    SOURCES "${CMAKE_BINARY_DIR}/format_include.cpp"
    CXX_STANDARD 23
    OUTPUT_VARIABLE FORMAT_INCLUDE_OUT)
if(NOT FORMAT_INCLUDE_OK)
    set(CODE 21)
    set(STATUS "missing-stdlib-format-header")
    file(WRITE "${CMAKE_BINARY_DIR}/format_include_fail.txt" "${FORMAT_INCLUDE_OUT}")
else()
    # 2) std::format compile + run
    try_run(STD_FORMAT_RUN_RESULT STD_FORMAT_COMPILE_OK
        "${CMAKE_BINARY_DIR}/std_format_build"
        "${CMAKE_BINARY_DIR}/std_format.cpp"
        CXX_STANDARD 23
        RUN_OUTPUT_VARIABLE STD_FORMAT_OUT)
    if(NOT STD_FORMAT_COMPILE_OK)
        set(CODE 21)
        set(STATUS "missing-stdlib-std-format")
        file(WRITE "${CMAKE_BINARY_DIR}/std_format_fail.txt" "${STD_FORMAT_OUT}")
    elseif(NOT STD_FORMAT_RUN_RESULT EQUAL 0)
        set(CODE 24)
        set(STATUS "stdlib-format-runtime-failure")
    else()
        # 3/4/5) chrono current_zone / zoned_time / get_info compile then run
        foreach(probe IN ITEMS current_zone zoned_time get_info)
            try_run(RUN_RESULT COMPILE_OK
                "${CMAKE_BINARY_DIR}/${probe}_build"
                "${CMAKE_BINARY_DIR}/${probe}.cpp"
                CXX_STANDARD 23
                RUN_OUTPUT_VARIABLE RUN_OUT)
            if(NOT COMPILE_OK)
                set(CODE 22)
                set(STATUS "missing-chrono-tzdb-api-${probe}")
                file(WRITE "${CMAKE_BINARY_DIR}/${probe}_fail.txt" "${RUN_OUT}")
                break()
            elseif(NOT RUN_RESULT EQUAL 0)
                set(CODE 23)
                set(STATUS "runtime-tzdata-unavailable-${probe}")
                file(WRITE "${CMAKE_BINARY_DIR}/${probe}_fail.txt" "${RUN_OUT}")
                break()
            endif()
        endforeach()
    endif()
endif()

file(WRITE "${CMAKE_BINARY_DIR}/capability_result.txt" "${CODE} ${STATUS}\n")
message(STATUS "CAPABILITY_STATUS: code=${CODE} status=${STATUS}")
