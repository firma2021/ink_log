#!/usr/bin/env bash
# 0.3-4 CI 通用构建检查：单头文件只读一致性、固定 Catch2 v3、能力探针、
# Release/Debug 单配置 CTest/示例/安装消费者、库-only 隔离测试和平台探针。
set -euo pipefail
PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_ROOT="${INK_LOG_CI_BUILD_ROOT:-${PROJECT_ROOT}/build/ci}"
CXX_BIN="${CXX:-c++}"
CC_BIN="${CC:-${CXX_BIN}}"
CXX_FLAGS="${INK_LOG_CI_CXX_FLAGS:-}"
PYTHON_BIN="${PYTHON:-python3}"
if ! command -v "${PYTHON_BIN}" >/dev/null 2>&1 && command -v python >/dev/null 2>&1; then
    PYTHON_BIN=python
fi
JOBS="${INK_LOG_JOBS:-2}"
EXE_SUFFIX=""
if [[ "${OS:-}" == "Windows_NT" ]]; then EXE_SUFFIX=".exe"; fi
CATCH2_VERSION="3.8.1"
CATCH2_SOURCE="${INK_LOG_CATCH2_SOURCE_DIR:-${BUILD_ROOT}/catch2-src}"
if [[ "${INK_LOG_USE_SYSTEM_CATCH2:-0}" == "1" ]]; then
    CATCH2_PROVIDER="system"
else
    CATCH2_PROVIDER="pinned-fetch"
fi
CMAKE_GEN_ARGS=()
GENERATOR_NAME="Unix Makefiles"
if command -v ninja >/dev/null 2>&1; then
    CMAKE_GEN_ARGS=(-G Ninja)
    GENERATOR_NAME="Ninja"
elif [[ "${OS:-}" == "Windows_NT" ]]; then
    printf '[ci-check] FAILED: Ninja is required on Windows for single-config CI\n' >&2
    exit 1
fi
CMAKE_FLAG_ARGS=()
if [[ -n "${CXX_FLAGS}" ]]; then
    CMAKE_FLAG_ARGS=("-DCMAKE_CXX_FLAGS=${CXX_FLAGS}")
fi
CATCH2_ARGS=()
if [[ "${CATCH2_PROVIDER}" == "pinned-fetch" ]]; then
    CATCH2_ARGS=(-DINK_LOG_FETCH_CATCH2=ON -DINK_LOG_CATCH2_SOURCE_DIR="${CATCH2_SOURCE}")
fi
log() { printf '[ci-check] %s\n' "$*"; }
fail() { printf '[ci-check] FAILED: %s\n' "$*" >&2; exit 1; }
configure() {
    local dir="$1"; shift
    local cfglog="${BUILD_ROOT}/logs/configure_$(basename "$dir").log"
    if ! CC="${CC_BIN}" CXX="${CXX_BIN}" cmake -S "${PROJECT_ROOT}" -B "${dir}" \
        ${CMAKE_GEN_ARGS[@]+"${CMAKE_GEN_ARGS[@]}"} -DCMAKE_CXX_STANDARD=23 "$@" ${CMAKE_FLAG_ARGS[@]+"${CMAKE_FLAG_ARGS[@]}"} \
        > "${cfglog}" 2>&1; then
        log "CONFIGURE_FAILURE dir=${dir}"
        head -50 "${cfglog}" >&2 || true
        tail -30 "${cfglog}" >&2 || true
        fail "configure failed (log: ${cfglog})"
    fi
}
build_logged() {
    local dir="$1" name="$2"
    shift 2
    local build_log="${BUILD_ROOT}/logs/build_${name}.log"
    if ! cmake --build "${dir}" --parallel "${JOBS}" "$@" > "${build_log}" 2>&1; then
        log "BUILD_FAILURE name=${name} dir=${dir}"
        grep -n -m1 -A8 -B3 -E 'error:|error [A-Z]|FAILED:|fatal error' "${build_log}" >&2 || true
        tail -40 "${build_log}" >&2 || true
        fail "build failed (log: ${build_log})"
    fi
}
check_ctest_targets() {
    local dir="$1" name="$2"
    local list_log="${BUILD_ROOT}/logs/ctest_list_${name}.log"
    ctest --test-dir "${dir}" -N > "${list_log}" 2>&1
    tr -d '\r' < "${list_log}" > "${list_log}.lf"
    local required=(
    "01_string_literal_test"
    "02_log_level_test"
    "03_time_formatter_test"
    "04_pattern_test"
    "05_sync_logger_test"
    "06_async_logger_test"
    "07_ring_buffer_test"
    "08_serialization_test"
    "09_multithread_test"
    "12_serialization_macro_free_test"
    "14_format_with_location_test"
    "15_macro_free_interface_test"
    "16_sink_advanced_test"
    "17_pipeline_test"
    "18_echo_test"
    "19_async_integrity_test"
    "20_features_test"
    "21_allocation_test"
    "22_manual_pump_test"
    "23_shared_backend_test"
    "24_async_flush_test"
    "25_spsc_wrap_test"
    "26_overflow_policy_test"
    "27_async_lifecycle_test"
    "28_sync_format_test"
    "29_sync_allocation_test"
    "30_async_format_test"
    "31_async_format_alloc_test"
    "32_field_requirements_test"
    "33_sink_requirements_test"
    "34_producer_metadata_test"
    "35_logrecord_dispatch_test"
    "36_public_api_test"
    "37_runtime_ownership_test"
    "38_raw_only_design_test"
    "39_raw_only_skip_test"
    "40_step09_audit_test"
    "41_public_api_compile_test"
    "42_step11_runtime_optimizations_test"
    "43_d1_tls_mru_test"
    "44_mapping_failure_test"
    "45_posix_time_backend_test"
    "39_raw_only_skip_disabled_test"
    "39_raw_only_skip_universal_disabled_test"
    "42_step11_universal_bridge_disabled_test"
    "43_d1_tls_mru_disabled_test"
    )
    for t in "${required[@]}"; do
        grep -Fq "ink_log.${t}" "${list_log}.lf" || fail "missing required CTest target ink_log.${t} in ${name}"
    done
    if grep -Fq "ink_log.25_spsc_fallback_test" "${list_log}.lf"; then
        fail "obsolete fallback target ink_log.25_spsc_fallback_test still registered on this platform"
    fi
    log "ctest -N inventory (${name}): $(grep -c 'Test[[:space:]]*#' "${list_log}.lf" || true) tests"
}
run_examples() {
    local dir="$1" name="$2"
    for ex in 13_public_sync 14_public_async 15_runtime_multi_logger 16_multi_sink \
              17_json_event_sink 18_manual_pump 19_flush_sync_stop 20_public_api_probe \
              21_rotating_flush_interval 22_platform_probe; do
        local bin="${dir}/examples/${ex}${EXE_SUFFIX}"
        test -x "${bin}" || fail "example binary missing: ${bin}"
        "${bin}" > "${BUILD_ROOT}/logs/example_${name}_${ex}.log" 2>&1 \
            || fail "example failed: ${ex} (${name})"
        if [[ "${ex}" == "22_platform_probe" ]]; then
            grep -q 'PLATFORM_PROBE_OK' "${BUILD_ROOT}/logs/example_${name}_${ex}.log" \
                || fail "platform probe did not report PLATFORM_PROBE_OK (${name})"
            if [[ -n "${TIME_BACKEND:-}" ]]; then
                grep -q "PROBE_INFO time_backend=${TIME_BACKEND}" \
                    "${BUILD_ROOT}/logs/example_${name}_${ex}.log" \
                    || fail "platform probe time backend mismatch (${name}): expected ${TIME_BACKEND}"
            fi
        fi
    done
    log "examples 13-22 ok (${name})"
}
is_multi_config() {
    local dir="$1"
    local cache="${dir}/CMakeCache.txt"
    if [[ ! -f "${cache}" ]]; then return 1; fi
    tr -d '\r' < "${cache}" | grep -Eq '^CMAKE_CONFIGURATION_TYPES:[^=]*=.+'
}

install_and_consumer() {
    local dir="$1" name="$2" config="$3"
    local stage="${BUILD_ROOT}/stage_${name}"
    cmake --install "${dir}" --prefix "${stage}" > "${BUILD_ROOT}/logs/install_${name}.log" 2>&1 \
        || fail "install failed (${name})"
    if grep -Riq "catch2" "${stage}/lib/cmake/ink_log" 2>/dev/null; then
        fail "installed CMake export references Catch2 (${name})"
    fi
    "${PYTHON_BIN}" "${PROJECT_ROOT}/scripts/check_single_header.py" \
        --check-installed "${stage}/include/ink_log/log.hpp" \
        > "${BUILD_ROOT}/logs/installed_header_${name}.log" 2>&1 \
        || { cat "${BUILD_ROOT}/logs/installed_header_${name}.log" >&2; fail "installed header mismatch (${name})"; }
    local consumer_src="${BUILD_ROOT}/consumer-src-${name}"
    local consumer_build="${BUILD_ROOT}/consumer-build-${name}"
    mkdir -p "${consumer_src}"
    cat > "${consumer_src}/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.24)
project(ink_log_consumer LANGUAGES CXX)
find_package(ink_log 0.2 CONFIG REQUIRED)
if(NOT ink_log_VERSION VERSION_EQUAL 0.2.0)
    message(FATAL_ERROR "unexpected ink_log version: ${ink_log_VERSION}")
endif()
message(STATUS "ink_log consumer version=${ink_log_VERSION}")
add_executable(consumer 22_platform_probe.cpp)
target_link_libraries(consumer PRIVATE ink_log::ink_log)
CMAKE
    cp "${PROJECT_ROOT}/examples/22_platform_probe.cpp" "${consumer_src}/22_platform_probe.cpp"
    if ! CC="${CC_BIN}" CXX="${CXX_BIN}" cmake -S "${consumer_src}" -B "${consumer_build}" \
        ${CMAKE_GEN_ARGS[@]+"${CMAKE_GEN_ARGS[@]}"} -DCMAKE_CXX_STANDARD=23 -DCMAKE_PREFIX_PATH="${stage}" \
        -DCMAKE_BUILD_TYPE="${config}" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
        -DCMAKE_DISABLE_FIND_PACKAGE_Catch2=TRUE -DINK_LOG_FETCH_CATCH2=OFF \
        ${CMAKE_FLAG_ARGS[@]+"${CMAKE_FLAG_ARGS[@]}"} > "${BUILD_ROOT}/logs/consumer_configure_${name}.log" 2>&1; then
        cat "${BUILD_ROOT}/logs/consumer_configure_${name}.log" >&2 || true
        fail "consumer configure failed (${name})"
    fi
    grep -q "ink_log consumer version=0.2.0" "${BUILD_ROOT}/logs/consumer_configure_${name}.log" \
        || fail "consumer version probe failed (${name})"
    local consumer_exe
    if is_multi_config "${consumer_build}"; then
        build_logged "${consumer_build}" "consumer_${name}" --config "${config}"
        consumer_exe="${consumer_build}/${config}/consumer${EXE_SUFFIX}"
    else
        build_logged "${consumer_build}" "consumer_${name}"
        consumer_exe="${consumer_build}/consumer${EXE_SUFFIX}"
    fi
    test -x "${consumer_exe}" || fail "consumer executable missing (${name}): ${consumer_exe}"
    "${consumer_exe}" > "${BUILD_ROOT}/logs/consumer_run_${name}.log" 2>&1 \
        || fail "consumer run failed (${name})"
    grep -q 'PLATFORM_PROBE_OK' "${BUILD_ROOT}/logs/consumer_run_${name}.log" \
        || fail "consumer platform probe report missing (${name})"
    if [[ -n "${TIME_BACKEND:-}" ]]; then
        "$PYTHON_BIN" "${PROJECT_ROOT}/scripts/check_consumer_build.py" \
            --build-dir "${consumer_build}" --stage "${stage}" --config "${config}" \
            --run-log "${BUILD_ROOT}/logs/consumer_run_${name}.log" \
            --source 22_platform_probe.cpp --required-flags="${CXX_FLAGS}" \
            --expected-backend "${TIME_BACKEND}" \
            > "${BUILD_ROOT}/logs/consumer_validate_${name}.log" 2>&1 \
            || { cat "${BUILD_ROOT}/logs/consumer_validate_${name}.log" >&2; fail "consumer build/run validation failed (${name})"; }
    else
        "$PYTHON_BIN" "${PROJECT_ROOT}/scripts/check_consumer_build.py" \
            --build-dir "${consumer_build}" --stage "${stage}" --config "${config}" \
            --run-log "${BUILD_ROOT}/logs/consumer_run_${name}.log" \
            --source 22_platform_probe.cpp --required-flags="${CXX_FLAGS}" \
            > "${BUILD_ROOT}/logs/consumer_validate_${name}.log" 2>&1 \
            || { cat "${BUILD_ROOT}/logs/consumer_validate_${name}.log" >&2; fail "consumer build/run validation failed (${name})"; }
    fi
    cat "${BUILD_ROOT}/logs/consumer_validate_${name}.log"
    log "installed header/consumer ok (${name}) config=${config}"
}
check_library_only_without_catch2() {
    local dir="${BUILD_ROOT}/library_off"
    log "configuring/installing library-only build with Catch2 isolated/disabled"
    if ! CC="${CC_BIN}" CXX="${CXX_BIN}" cmake -S "${PROJECT_ROOT}" -B "${dir}" \
        ${CMAKE_GEN_ARGS[@]+"${CMAKE_GEN_ARGS[@]}"} -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=23 \
        -DINK_LOG_BUILD_TEST=OFF -DINK_LOG_BUILD_EXAMPLES=ON -DINK_LOG_BUILD_BENCH=OFF \
        -DINK_LOG_FETCH_CATCH2=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Catch2=TRUE \
        ${CMAKE_FLAG_ARGS[@]+"${CMAKE_FLAG_ARGS[@]}"} > "${BUILD_ROOT}/logs/configure_library_off.log" 2>&1; then
        cat "${BUILD_ROOT}/logs/configure_library_off.log" >&2 || true
        fail "library-only configure failed without Catch2"
    fi
    if grep -Riq "FetchContent.*Catch2\|Catch2.*download\|_deps/catch2" "${dir}" --include='*.log' 2>/dev/null; then
        fail "library-only config unexpectedly touched Catch2"
    fi
    build_logged "${dir}" "library_off"
    "${dir}/examples/22_platform_probe${EXE_SUFFIX}" > "${BUILD_ROOT}/logs/example_library_off_22.log" 2>&1 \
        || fail "library-only example 22 failed"
    grep -q 'PLATFORM_PROBE_OK' "${BUILD_ROOT}/logs/example_library_off_22.log"
    install_and_consumer "${dir}" "library_off" "Release"
}

cd "${PROJECT_ROOT}"
rm -rf "${BUILD_ROOT}"
mkdir -p "${BUILD_ROOT}/logs"

log "root=${PROJECT_ROOT} build=${BUILD_ROOT}"
log "compiler=${CXX_BIN} cc=${CC_BIN} cxx_flags=${CXX_FLAGS:-<default>}"
log "compiler_version=$(${CXX_BIN} --version 2>&1 | head -1 || true)"
log "cmake_version=$(cmake --version | head -1)"
log "generator=${GENERATOR_NAME} single-config"
log "catch2_provider=${CATCH2_PROVIDER} catch2_version=${CATCH2_VERSION} catch2_source=${CATCH2_SOURCE}"

# 1) 单头文件一致性（只读；配置前失败；不覆盖仓库文件）
log "checking single header freshness (read-only)"
if ! "${PYTHON_BIN}" scripts/check_single_header.py --expected-out "${BUILD_ROOT}/log_expected.hpp" \
    > "${BUILD_ROOT}/logs/single_header_check.log" 2>&1; then
    cat "${BUILD_ROOT}/logs/single_header_check.log" >&2 || true
    fail "single header check failed before configure"
fi
cat "${BUILD_ROOT}/logs/single_header_check.log"

# 1.5) 独立原生 SPSC 映射探针（直接编译 src/memory.hpp；不依赖 Catch2/std::format/tzdb）
log "running native SPSC mapping probe"
if ! CXX="${CXX_BIN}" CC="${CC_BIN}" INK_LOG_MAPPING_PROBE_CXX_FLAGS="${CXX_FLAGS}" \
    INK_LOG_MAPPING_PROBE_BUILD_ROOT="${BUILD_ROOT}/mapping-probe" \
    "${PROJECT_ROOT}/scripts/mapping_probe.sh" > "${BUILD_ROOT}/logs/mapping_probe.log" 2>&1; then
    cat "${BUILD_ROOT}/logs/mapping_probe.log" >&2 || true
    fail "native SPSC mapping probe failed (before Catch2/capability/full build)"
fi
cat "${BUILD_ROOT}/logs/mapping_probe.log"

# 2) 固定 Catch2 v3 准备（仅测试 ON 使用；库-only/消费者不触发）
if [[ "${CATCH2_PROVIDER}" == "pinned-fetch" ]]; then
    log "preparing pinned Catch2 v${CATCH2_VERSION}"
    if ! PYTHON="${PYTHON_BIN}" scripts/prepare_catch2.sh "${CATCH2_SOURCE}" \
        > "${BUILD_ROOT}/logs/prepare_catch2.log" 2>&1; then
        cat "${BUILD_ROOT}/logs/prepare_catch2.log" >&2 || true
        fail "Catch2 preparation failed"
    fi
    cat "${BUILD_ROOT}/logs/prepare_catch2.log"
fi

# 3) 能力探针（同一工具链/标志；在项目头/完整配置之前）
log "checking toolchain/stdlib capability before configure"
set +e
CC="${CC_BIN}" CXX="${CXX_BIN}" INK_LOG_CAPABILITY_CXX_FLAGS="${CXX_FLAGS}" \
    INK_LOG_CAPABILITY_BUILD_ROOT="${BUILD_ROOT}/logs/capability" \
    "${PROJECT_ROOT}/scripts/capability_probe.sh" > "${BUILD_ROOT}/logs/capability_probe.log" 2>&1
CAPABILITY_RC=$?
set -e
cat "${BUILD_ROOT}/logs/capability_probe.log"
if [[ ${CAPABILITY_RC} -ne 0 ]]; then
    log "CAPABILITY_GATE_FAILURE code=${CAPABILITY_RC} (mandatory matrix: job fails; capability logs in ${BUILD_ROOT}/logs/capability/probe/logs)"
    fail "required toolchain/stdlib/time capability check failed (code=${CAPABILITY_RC})"
fi
TIME_BACKEND="$(sed -n 's/^.*TIME_BACKEND=\([^ ]*\).*/\1/p' "${BUILD_ROOT}/logs/capability_probe.log" | head -1)"
[[ -n "${TIME_BACKEND}" ]] || fail "capability probe did not report TIME_BACKEND"
log "time_backend=${TIME_BACKEND}"

# 4) Release / Debug：测试 ON，单配置生成器，构建/CTest/示例/安装/消费者
for cfg in Release Debug; do
    dir="${BUILD_ROOT}/test_${cfg}"
    log "configure/build/test ${cfg} with pinned Catch2 v${CATCH2_VERSION}"
    configure "${dir}" -DCMAKE_BUILD_TYPE="${cfg}" \
        -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=ON -DINK_LOG_BUILD_BENCH=OFF \
        ${CATCH2_ARGS[@]+"${CATCH2_ARGS[@]}"}
    build_logged "${dir}" "test_${cfg}"
    check_ctest_targets "${dir}" "test_${cfg}"
    ctest --test-dir "${dir}" --output-on-failure --no-tests=error \
        | tee "${BUILD_ROOT}/logs/ctest_${cfg}.log"
    run_examples "${dir}" "test_${cfg}"
    install_and_consumer "${dir}" "test_${cfg}" "${cfg}"
done

# 5) 库-only（测试 OFF + 系统 Catch2 隔离）构建/安装/独立消费者
check_library_only_without_catch2

# 6) POSIX 完整平台探针（Windows MSVC 由上面的示例/消费者覆盖同一 platform probe）
if [[ "${OS:-}" != "Windows_NT" ]]; then
    log "running platform_probe.sh"
    if ! CXX="${CXX_BIN}" CC="${CC_BIN}" INK_LOG_PLATFORM_CXX_FLAGS="${CXX_FLAGS}" \
        INK_LOG_PLATFORM_BUILD_ROOT="${BUILD_ROOT}/logs/platform-probe" \
        "${PROJECT_ROOT}/scripts/platform_probe.sh" \
        > "${BUILD_ROOT}/logs/platform_probe_script.log" 2>&1; then
        tail -60 "${BUILD_ROOT}/logs/platform_probe_script.log" >&2 || true
        fail "platform_probe.sh failed"
    fi
    grep -q "TIME_BACKEND=${TIME_BACKEND}" "${BUILD_ROOT}/logs/platform_probe_script.log" \
        || fail "platform_probe.sh time backend mismatch: expected ${TIME_BACKEND}"
    tail -5 "${BUILD_ROOT}/logs/platform_probe_script.log"
fi

log "CI CHECK PASSED"
