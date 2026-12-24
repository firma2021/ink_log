#!/usr/bin/env bash
# ink_log 0.2.0 发布检查入口（可从任意目录执行；所有路径均从脚本所在项目根目录推导）。
#
# 用法：
#   scripts/verify_release.sh
#   INK_LOG_BUILD_ROOT=/path/to/build scripts/verify_release.sh   # 可选，覆盖默认 build/step11-release-check
#
# 覆盖：0.2.0 版本、A2/D1 默认宏与回滚宏构建、单个文件重新生成与 cmp、正式预处理测试钩子检查、
# Release/Debug/ASan+UBSan/TSan 全量 CTest（46 个测试，含新增 45_posix_time_backend_test）、示例构建与运行、模块化头编译、
# flush_interval=0 语义测试、公开 API 安装/导出探针、find_package 消费者与版本探针、
# 测试 39 enabled/disabled + 40/42/43 各 50 轮（含回滚目标）、17_pipeline_test 100 轮。
# 说明：17_pipeline_test 使用 on_backend_thread_start 测试钩子统计后端线程，
# 不再依赖 /proc/self/task（避免混入 TSan 内部线程）；TSan 全量套件必须全部通过，不排除 17。

set -euo pipefail

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_ROOT="${INK_LOG_BUILD_ROOT:-${PROJECT_ROOT}/build/step11-release-check}"
LOG_DIR="${BUILD_ROOT}/logs"
CXX_BIN="${CXX:-c++}"
CC_BIN="${CC:-${CXX_BIN}}"
CXX_FLAGS="${INK_LOG_CI_CXX_FLAGS:-${INK_LOG_VERIFY_CXX_FLAGS:-}}"
PYTHON_BIN="${PYTHON:-python3}"
JOBS="${INK_LOG_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}"
EXPECTED_VERSION="0.2.0"
CMAKE_GENERATOR_ARGS=()
if command -v ninja >/dev/null 2>&1; then
    CMAKE_GENERATOR_ARGS=(-G Ninja)
fi
CMAKE_FLAG_ARGS=()
if [[ -n "${CXX_FLAGS}" ]]; then
    CMAKE_FLAG_ARGS=("-DCMAKE_CXX_FLAGS=${CXX_FLAGS}")
fi
CATCH2_VERSION="3.8.1"
CATCH2_SOURCE="${INK_LOG_CATCH2_SOURCE_DIR:-${BUILD_ROOT}/catch2-src}"
CATCH2_ARGS=(-DINK_LOG_FETCH_CATCH2=ON -DINK_LOG_CATCH2_SOURCE_DIR="${CATCH2_SOURCE}")

cd "${PROJECT_ROOT}"
rm -rf "${BUILD_ROOT}"
mkdir -p "${LOG_DIR}"

log() { printf '[release-check] %s\n' "$*"; }
fail() { printf '[release-check] FAILED: %s\n' "$*" >&2; exit 1; }

configure() {
    local build_dir="$1"
    shift
    CC="${CC_BIN}" CXX="${CXX_BIN}" cmake -S "${PROJECT_ROOT}" -B "${build_dir}" \
        ${CMAKE_GENERATOR_ARGS[@]+"${CMAKE_GENERATOR_ARGS[@]}"} \
        ${CMAKE_FLAG_ARGS[@]+"${CMAKE_FLAG_ARGS[@]}"} "$@"
}

build() {
    local build_dir="$1"
    shift
    cmake --build "${build_dir}" --parallel "${JOBS}" "$@"
}

is_multi_config() {
    local dir="$1"
    local cache="${dir}/CMakeCache.txt"
    if [[ ! -f "${cache}" ]]; then return 1; fi
    tr -d '\r' < "${cache}" | grep -Eq '^CMAKE_CONFIGURATION_TYPES:[^=]*=.+'
}

extract_time_backend() {
    local log_file="$1"
    sed -n 's/^.*TIME_BACKEND=\([^ ]*\).*/\1/p' "${log_file}" | head -1
}

run_ctest() {
    local build_dir="$1"
    local log_file="$2"
    ctest --test-dir "${build_dir}" --output-on-failure --no-tests=error | tee "${log_file}"
}

log "project root: ${PROJECT_ROOT}"
log "build root:   ${BUILD_ROOT}"
log "compiler:     $(${CXX_BIN} --version | head -1)"
log "cxx flags:    ${CXX_FLAGS:-<none>}"
log "version:      ${EXPECTED_VERSION}"
grep -q "VERSION ${EXPECTED_VERSION}" "${PROJECT_ROOT}/CMakeLists.txt" \
    || fail "CMakeLists.txt does not declare VERSION ${EXPECTED_VERSION}"

# ── 1. 单头文件只读一致性检查（两次独立生成 + 仓库 log.hpp 逐字节比较）──
log "checking single header freshness (read-only; fails before any CMake configure)"
if ! "${PYTHON_BIN}" "${PROJECT_ROOT}/scripts/check_single_header.py" \
    --project-root "${PROJECT_ROOT}" --expected-out "${BUILD_ROOT}/log_expected.hpp" \
    > "${LOG_DIR}/single_header_check.log" 2>&1; then
    cat "${LOG_DIR}/single_header_check.log" >&2 || true
    fail "single header freshness check failed before configure"
fi
cat "${LOG_DIR}/single_header_check.log"
sha256sum "${PROJECT_ROOT}/log.hpp" | tee "${LOG_DIR}/log_sha256.txt"
stat -c%s "${PROJECT_ROOT}/log.hpp" > "${LOG_DIR}/log_size.txt" 2>/dev/null || wc -c < "${PROJECT_ROOT}/log.hpp" > "${LOG_DIR}/log_size.txt"
cat "${LOG_DIR}/log_sha256.txt" "${LOG_DIR}/log_size.txt"

# ── 1.05 独立原生 SPSC 映射探针（不依赖 chrono tzdb/std::format/Catch2）──
log "running native SPSC mapping probe before Catch2/capability/configure"
if ! CXX="${CXX_BIN}" PYTHON="${PYTHON_BIN}" \
    INK_LOG_MAPPING_PROBE_CXX_FLAGS="${CXX_FLAGS}" \
    INK_LOG_MAPPING_PROBE_BUILD_ROOT="${BUILD_ROOT}/mapping-probe" \
    "${PROJECT_ROOT}/scripts/mapping_probe.sh" > "${LOG_DIR}/mapping_probe.log" 2>&1; then
    cat "${LOG_DIR}/mapping_probe.log" >&2 || true
    fail "native SPSC mapping probe failed before Catch2/capability/configure"
fi
cat "${LOG_DIR}/mapping_probe.log"

# ── 1.1 固定版本 Catch2 v3 准备（仅测试 ON 使用；库-only/消费者不触发）──
log "preparing pinned Catch2 v${CATCH2_VERSION} for test builds"
if ! PYTHON="${PYTHON_BIN}" "${PROJECT_ROOT}/scripts/prepare_catch2.sh" "${CATCH2_SOURCE}" \
    > "${LOG_DIR}/prepare_catch2.log" 2>&1; then
    cat "${LOG_DIR}/prepare_catch2.log" >&2 || true
    fail "Catch2 preparation failed"
fi
cat "${LOG_DIR}/prepare_catch2.log"

# ── 1.2 能力探针（同一工具链/标志，在项目配置/构建之前）───────────────
log "checking toolchain/stdlib capability before configure"
set +e
CXX="${CXX_BIN}" CC="${CC_BIN}" PYTHON="${PYTHON_BIN}" \
    INK_LOG_CAPABILITY_CXX_FLAGS="${CXX_FLAGS}" \
    INK_LOG_CAPABILITY_BUILD_ROOT="${LOG_DIR}/capability" \
    "${PROJECT_ROOT}/scripts/capability_probe.sh" > "${LOG_DIR}/capability_probe.log" 2>&1
CAPABILITY_RC=$?
set -e
cat "${LOG_DIR}/capability_probe.log"
if [[ ${CAPABILITY_RC} -ne 0 ]]; then
    fail "required toolchain/stdlib/time capability failed (code=${CAPABILITY_RC}; stage logs in ${LOG_DIR}/capability/probe/logs)"
fi
TIME_BACKEND="$(extract_time_backend "${LOG_DIR}/capability_probe.log")"
[[ -n "${TIME_BACKEND}" ]] || fail "capability probe did not report TIME_BACKEND"
log "time backend: ${TIME_BACKEND}"

# ── 2. 正式预处理结果：测试钩子符号必须为 0 ────────────────────────────
log "checking production preprocessed header has no test hook symbols"
"${CXX_BIN}" -std=c++23 -I"${PROJECT_ROOT}" -E -P "${PROJECT_ROOT}/log.hpp" \
    -o "${BUILD_ROOT}/log_prod_preprocessed.ii" > "${LOG_DIR}/preprocess.log" 2>&1
HOOK_NAMES=(
    on_pattern_format_collect
    on_shared_time_collect
    on_producer_event_time_collect
    on_backend_thread_start
    on_block_wait_enter
    on_stop_begin
    after_wake_notify
    after_flush_ticket
    after_idle_poll
    before_idle_wake_load
    ink_log_mapping_test_hook
    ink_log_rotating_test_hook
    ink_log_time_test_hook
)
: > "${LOG_DIR}/hook_check.txt"
for symbol in "${HOOK_NAMES[@]}"; do
    count="$(grep -c "${symbol}" "${BUILD_ROOT}/log_prod_preprocessed.ii" || true)"
    printf '%s=%s\n' "${symbol}" "${count}" >> "${LOG_DIR}/hook_check.txt"
    if [[ "${count}" != "0" ]]; then
        fail "production preprocessed header contains test hook symbol ${symbol} (${count})"
    fi
done
cat "${LOG_DIR}/hook_check.txt"

# ── 2.1 版本/默认宏/回滚宏探针 ────────────────────────────────────────
log "checking A2/D1 default macro state and rollback macro builds"
cat > "${BUILD_ROOT}/macro_default_probe.cpp" <<'CPP'
#include "log.hpp"
#include <type_traits>
#include <variant>
static_assert(INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE == 1);
static_assert(INK_LOG_ENABLE_TLS_MRU_FASTPATH == 1);
static_assert(INK_LOG_ENABLE_LEGACY_RAW_SKIP == 1);
static_assert(std::variant_size_v<ink_log::detail::EngineVariant> == 8);
static_assert(sink_list_runtime_plan_aware_v<ink_log::detail::MixedPlainRuntimeSinks>);
static_assert(sink_list_runtime_plan_aware_v<ink_log::detail::MixedMetaRuntimeSinks>);
int main() { return 0; }
CPP
"${CXX_BIN}" -std=c++23 -O2 -I"${PROJECT_ROOT}" "${BUILD_ROOT}/macro_default_probe.cpp" \
    -o "${BUILD_ROOT}/macro_default_probe" -pthread > "${LOG_DIR}/macro_default_probe.log" 2>&1 \
    || fail "default macro probe compile failed"
"${BUILD_ROOT}/macro_default_probe" >> "${LOG_DIR}/macro_default_probe.log" 2>&1 \
    || fail "default macro probe run failed"
echo "A2 default=1 variant_size=8; D1 default=1; legacy_raw_skip default=1" \
    >> "${LOG_DIR}/macro_default_probe.log"

cat > "${BUILD_ROOT}/macro_rollback_probe.cpp" <<'CPP'
#include "log.hpp"
#include <type_traits>
#include <variant>
static_assert(INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE == 0);
static_assert(INK_LOG_ENABLE_TLS_MRU_FASTPATH == 0);
static_assert(std::variant_size_v<ink_log::detail::EngineVariant> == 24);
static_assert(!sink_list_runtime_plan_aware_v<ink_log::detail::MixedPlainRuntimeSinks>);
int main() { return 0; }
CPP
"${CXX_BIN}" -std=c++23 -O2 -I"${PROJECT_ROOT}" \
    -DINK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0 -DINK_LOG_ENABLE_TLS_MRU_FASTPATH=0 \
    "${BUILD_ROOT}/macro_rollback_probe.cpp" -o "${BUILD_ROOT}/macro_rollback_probe" \
    -pthread > "${LOG_DIR}/macro_rollback_probe.log" 2>&1 \
    || fail "rollback macro probe compile failed"
"${BUILD_ROOT}/macro_rollback_probe" >> "${LOG_DIR}/macro_rollback_probe.log" 2>&1 \
    || fail "rollback macro probe run failed"
echo "A2 rollback=0 variant_size=24; D1 rollback=0 linear scan" \
    >> "${LOG_DIR}/macro_rollback_probe.log"
cat "${LOG_DIR}/macro_default_probe.log" "${LOG_DIR}/macro_rollback_probe.log"

# ── 3. Release / Debug / ASan+UBSan / TSan 全量构建与 CTest ────────────
REL_DIR="${BUILD_ROOT}/release"
DBG_DIR="${BUILD_ROOT}/debug"
ASAN_DIR="${BUILD_ROOT}/asan-ubsan"
TSAN_DIR="${BUILD_ROOT}/tsan"

log "configuring/building/Testing Release"
configure "${REL_DIR}" -DCMAKE_BUILD_TYPE=Release \
    -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
    ${CATCH2_ARGS[@]+"${CATCH2_ARGS[@]}"}
build "${REL_DIR}"
run_ctest "${REL_DIR}" "${LOG_DIR}/ctest_release.log"

log "configuring/building/testing Debug"
configure "${DBG_DIR}" -DCMAKE_BUILD_TYPE=Debug \
    -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
    ${CATCH2_ARGS[@]+"${CATCH2_ARGS[@]}"}
build "${DBG_DIR}"
run_ctest "${DBG_DIR}" "${LOG_DIR}/ctest_debug.log"

log "configuring/building/testing ASan+UBSan"
configure "${ASAN_DIR}" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
    -DCMAKE_CXX_FLAGS="${CXX_FLAGS:+${CXX_FLAGS} }-fsanitize=address,undefined -fno-sanitize-recover=all -g" \
    ${CATCH2_ARGS[@]+"${CATCH2_ARGS[@]}"}
build "${ASAN_DIR}"
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
    ctest --test-dir "${ASAN_DIR}" --output-on-failure --no-tests=error | tee "${LOG_DIR}/ctest_asan_ubsan.log"

log "configuring/building/testing TSan (full suite, 17_pipeline_test included)"
configure "${TSAN_DIR}" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
    -DCMAKE_CXX_FLAGS="${CXX_FLAGS:+${CXX_FLAGS} }-fsanitize=thread -g" \
    ${CATCH2_ARGS[@]+"${CATCH2_ARGS[@]}"}
build "${TSAN_DIR}"
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir "${TSAN_DIR}" --output-on-failure --no-tests=error \
    | tee "${LOG_DIR}/ctest_tsan.log"

# ── 4. 示例构建 + 新示例运行 ──────────────────────────────────────────
EXAMPLES_DIR="${BUILD_ROOT}/examples"
log "configuring/building examples"
configure "${EXAMPLES_DIR}" -DCMAKE_BUILD_TYPE=Release \
    -DINK_LOG_BUILD_TEST=OFF -DINK_LOG_BUILD_EXAMPLES=ON -DINK_LOG_BUILD_BENCH=OFF
build "${EXAMPLES_DIR}" > "${LOG_DIR}/examples_build.log" 2>&1
for ex in 13_public_sync 14_public_async 15_runtime_multi_logger 16_multi_sink \
          17_json_event_sink 18_manual_pump 19_flush_sync_stop 20_public_api_probe \
          21_rotating_flush_interval 22_platform_probe; do
    "${EXAMPLES_DIR}/examples/${ex}" > "${LOG_DIR}/example_${ex}.log" 2>&1
    if [[ "${ex}" == "22_platform_probe" ]]; then
        grep -q 'PLATFORM_PROBE_OK' "${LOG_DIR}/example_${ex}.log" \
            || fail "example 22 did not report PLATFORM_PROBE_OK"
        grep -q "PROBE_INFO time_backend=${TIME_BACKEND}" "${LOG_DIR}/example_${ex}.log" \
            || fail "example 22 time backend mismatch: expected ${TIME_BACKEND}"
    fi
    log "example ok: ${ex}"
done

# ── 4.1 平台探针（公开/旧 API、Sink 组合、回滚宏、模块化头） ──────────
log "running cross-platform probes"
CXX="${CXX_BIN}" CC="${CC_BIN}" PYTHON="${PYTHON_BIN}" \
    INK_LOG_PLATFORM_CXX_FLAGS="${CXX_FLAGS}" \
    INK_LOG_PLATFORM_BUILD_ROOT="${LOG_DIR}/platform-probe" \
    "${PROJECT_ROOT}/scripts/platform_probe.sh" > "${LOG_DIR}/platform_probe_script.log" 2>&1 \
    || fail "platform_probe.sh failed; inspect ${LOG_DIR}/platform_probe_script.log"
grep -q "TIME_BACKEND=${TIME_BACKEND}" "${LOG_DIR}/platform_probe_script.log" \
    || fail "platform_probe.sh time backend mismatch: expected ${TIME_BACKEND}"
tail -5 "${LOG_DIR}/platform_probe_script.log"

# ── 5. 模块化头编译 ──────────────────────────────────────────────────
MOD_DIR="${BUILD_ROOT}/modular"
mkdir -p "${MOD_DIR}"
cat > "${MOD_DIR}/mod_src_log.cpp" <<'CPP'
#include "src/log.hpp"
int main() { SyncLogger<MinimalPattern, SinkList<ConsoleSink>, ThreadSafe::False, "mod"> l; LOG_INFO(l, "mod {}", 1); return 0; }
CPP
cat > "${MOD_DIR}/mod_root_log.cpp" <<'CPP'
#include "log.hpp"
int main() { auto l = ink_log::sync("mod", {ink_log::file("/dev/null")}); LOG_INFO(l, "mod {}", 1); return 0; }
CPP
cat > "${MOD_DIR}/mod_public_api.cpp" <<'CPP'
#include "src/public_api.hpp"
struct DummySink : ink_log::RuntimeSink {
    SinkRequirements requirements() const noexcept override { return {}; }
    void write_record(const LogRecordView&, const ErrorHandler&) override {}
    void write_line(const RenderedLine&, const ErrorHandler&) override {}
    void flush(const ErrorHandler&) override {}
    void sync(const ErrorHandler&) override {}
};
int main() { ink_log::AsyncOptions o; o.manual_pump = true; auto cfg = ink_log::runtime_sink(std::make_shared<DummySink>()); ink_log::Runtime r(o, {std::move(cfg)}); return 0; }
CPP
cat > "${MOD_DIR}/mod_raw_pattern.cpp" <<'CPP'
#include "src/raw_pattern.hpp"
static_assert(ink_log_detail::RawPatternSafety<MinimalPattern>::template legacy_skip_available<LogLevel::info>());
int main() { return 0; }
CPP
cat > "${MOD_DIR}/mod_sinks.cpp" <<'CPP'
#include "src/file_sink.hpp"
#include "src/console_sink.hpp"
#include "src/json_sink.hpp"
#include "src/rotating_file_sink.hpp"
int main() { return 0; }
CPP
: > "${LOG_DIR}/modular_compile.log"
for f in mod_src_log mod_root_log mod_public_api mod_raw_pattern mod_sinks; do
    "${CXX_BIN}" -std=c++23 -O2 -I"${PROJECT_ROOT}" "${MOD_DIR}/${f}.cpp" \
        -o "${MOD_DIR}/${f}" -pthread >> "${LOG_DIR}/modular_compile.log" 2>&1
    "${MOD_DIR}/${f}" >> "${LOG_DIR}/modular_compile.log" 2>&1
    echo "ok ${f}" >> "${LOG_DIR}/modular_compile.log"
done
tail -10 "${LOG_DIR}/modular_compile.log"

# ── 6. 安装/导出 + 安装后公开头编译探针 + find_package 消费者 ──────────
STAGE_DIR="${BUILD_ROOT}/stage"
log "installing to staging prefix and validating installed public header/export"
cmake --install "${REL_DIR}" --prefix "${STAGE_DIR}" > "${LOG_DIR}/install.log" 2>&1
test -f "${STAGE_DIR}/include/ink_log/log.hpp" || fail "installed header missing"
find "${STAGE_DIR}" -path "*/cmake/ink_log/ink_logConfig.cmake" | grep -q . || fail "installed Config missing"
find "${STAGE_DIR}" -path "*/cmake/ink_log/ink_logTargets.cmake" | grep -q . || fail "installed Targets missing"
test -f "${STAGE_DIR}/share/doc/ink_log/LICENSE" || fail "installed LICENSE missing"
test -f "${STAGE_DIR}/share/doc/ink_log/README.md" || fail "installed README missing"
test -f "${STAGE_DIR}/share/doc/ink_log/CHANGELOG.md" || fail "installed CHANGELOG missing"
CONFIG_VERSION_FILE="$(find "${STAGE_DIR}" -path "*/cmake/ink_log/ink_logConfigVersion.cmake" | head -1)"
test -n "${CONFIG_VERSION_FILE}" || fail "installed ConfigVersion missing"
grep -q "set(PACKAGE_VERSION \"${EXPECTED_VERSION}\")" "${CONFIG_VERSION_FILE}" \
    || fail "ConfigVersion does not declare ${EXPECTED_VERSION}"
grep -q "${EXPECTED_VERSION}" "${STAGE_DIR}/share/doc/ink_log/README.md" \
    || fail "installed README does not reference ${EXPECTED_VERSION}"
grep -q "${EXPECTED_VERSION}" "${STAGE_DIR}/share/doc/ink_log/CHANGELOG.md" \
    || fail "installed CHANGELOG does not reference ${EXPECTED_VERSION}"
"${CXX_BIN}" -std=c++23 -O2 -I"${STAGE_DIR}/include" \
    "${PROJECT_ROOT}/examples/20_public_api_probe.cpp" \
    -o "${BUILD_ROOT}/installed_header_probe" -pthread \
    > "${LOG_DIR}/installed_probe_compile.log" 2>&1
"${BUILD_ROOT}/installed_header_probe" > "${LOG_DIR}/installed_probe_run.log" 2>&1
if ! "${PYTHON_BIN}" "${PROJECT_ROOT}/scripts/check_single_header.py" \
    --project-root "${PROJECT_ROOT}" --check-installed "${STAGE_DIR}/include/ink_log/log.hpp" \
    > "${LOG_DIR}/installed_header_check.log" 2>&1; then
    cat "${LOG_DIR}/installed_header_check.log" >&2 || true
    fail "installed header differs from validated single header"
fi
cat "${LOG_DIR}/installed_header_check.log"
if grep -Riq "catch2" "${STAGE_DIR}/lib/cmake/ink_log" 2>/dev/null; then
    fail "installed ink_log CMake export references Catch2"
fi
log "installed-header public API compile/run probe and byte-consistency check ok"

CONSUMER_SRC="${BUILD_ROOT}/consumer-src"
CONSUMER_BUILD="${BUILD_ROOT}/consumer-build"
mkdir -p "${CONSUMER_SRC}"
cat > "${CONSUMER_SRC}/CMakeLists.txt" <<'CMAKE'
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
cp "${PROJECT_ROOT}/examples/22_platform_probe.cpp" "${CONSUMER_SRC}/22_platform_probe.cpp"
CC="${CC_BIN}" CXX="${CXX_BIN}" cmake -S "${CONSUMER_SRC}" -B "${CONSUMER_BUILD}" \
    ${CMAKE_GENERATOR_ARGS[@]+"${CMAKE_GENERATOR_ARGS[@]}"} \
    ${CMAKE_FLAG_ARGS[@]+"${CMAKE_FLAG_ARGS[@]}"} \
    -DCMAKE_CXX_STANDARD=23 -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DCMAKE_PREFIX_PATH="${STAGE_DIR}" > "${LOG_DIR}/consumer_configure.log" 2>&1
grep -q "ink_log consumer version=${EXPECTED_VERSION}" "${LOG_DIR}/consumer_configure.log" \
    || fail "consumer version probe did not report ${EXPECTED_VERSION}"
if is_multi_config "${CONSUMER_BUILD}"; then
    cmake --build "${CONSUMER_BUILD}" --parallel "${JOBS}" --config Release \
        > "${LOG_DIR}/consumer_build.log" 2>&1
    CONSUMER_EXE="${CONSUMER_BUILD}/Release/consumer"
else
    cmake --build "${CONSUMER_BUILD}" --parallel "${JOBS}" \
        > "${LOG_DIR}/consumer_build.log" 2>&1
    CONSUMER_EXE="${CONSUMER_BUILD}/consumer"
fi
test -x "${CONSUMER_EXE}" || fail "consumer executable missing: ${CONSUMER_EXE}"
"${CONSUMER_EXE}" > "${LOG_DIR}/consumer_run.log" 2>&1
grep -q 'PLATFORM_PROBE_OK' "${LOG_DIR}/consumer_run.log" \
    || fail "consumer platform probe report missing"
"${PYTHON_BIN}" "${PROJECT_ROOT}/scripts/check_consumer_build.py" \
    --build-dir "${CONSUMER_BUILD}" --stage "${STAGE_DIR}" --config Release \
    --run-log "${LOG_DIR}/consumer_run.log" --source 22_platform_probe.cpp \
    --required-flags="${CXX_FLAGS}" --expected-backend "${TIME_BACKEND}" \
    > "${LOG_DIR}/consumer_validate.log" 2>&1 \
    || { cat "${LOG_DIR}/consumer_validate.log" >&2; fail "consumer build/run validation failed"; }
cat "${LOG_DIR}/consumer_validate.log"
log "find_package(ink_log 0.2 CONFIG REQUIRED) / ink_log::ink_log consumer/version probe ok"

# ── 7. flush_interval 语义 + 关键测试 39 enabled/disabled、40/42/43 各 50 轮 ──
log "checking RotatingFileSink flush_interval=0 semantics test"
"${REL_DIR}/test/34_producer_metadata_test" > "${LOG_DIR}/flush_interval_semantics.log" 2>&1 \
    || fail "RotatingFileSink flush_interval semantics test failed"
echo "RotatingFileSink flush_interval=0/1ms/large/sync/async/ManualPump/flush/sync/rotation/recovery passed" \
    | tee -a "${LOG_DIR}/flush_interval_semantics.log"

log "running key tests 39 enabled/disabled, 40, 42, 43 (+ rollback targets) for 50 consecutive rounds"
KEY_TESTS=(
    39_raw_only_skip_test
    39_raw_only_skip_disabled_test
    40_step09_audit_test
    42_step11_runtime_optimizations_test
    43_d1_tls_mru_test
    44_mapping_failure_test
    39_raw_only_skip_universal_disabled_test
    42_step11_universal_bridge_disabled_test
    43_d1_tls_mru_disabled_test
)
for round in $(seq 1 50); do
    for t in "${KEY_TESTS[@]}"; do
        "${REL_DIR}/test/${t}" > "${LOG_DIR}/${t}_last.log" 2>&1 \
            || fail "key test ${t} failed in round ${round}; inspect ${LOG_DIR}/${t}_last.log"
    done
done
echo "50 rounds passed: 39 enabled/disabled + 40 + 42 + 43 + 44 mapping failure + rollback variants (A2/D1 disabled)" \
    | tee "${LOG_DIR}/loops_50.log"
for round in $(seq 1 100); do
    "${REL_DIR}/test/17_pipeline_test" > "${LOG_DIR}/test17_last.log" 2>&1
done
echo "100 rounds passed: 17_pipeline_test (hook-based lazy materialization)" \
    | tee "${LOG_DIR}/test17_loops_100.log"

# ── 8. 可选 Clang 静态编译探针（可用时执行；libc++ 无头文件时记录未实测）──
if command -v clang++ >/dev/null 2>&1; then
    log "clang++ detected: running C++23 compile probe against installed header"
    clang++ -std=c++23 -O2 -I"${STAGE_DIR}/include" \
        "${PROJECT_ROOT}/examples/20_public_api_probe.cpp" \
        -o "${BUILD_ROOT}/clang_public_api_probe" -pthread \
        > "${LOG_DIR}/clang_probe.log" 2>&1 || fail "clang++ probe compile failed; inspect ${LOG_DIR}/clang_probe.log"
    "${BUILD_ROOT}/clang_public_api_probe" >> "${LOG_DIR}/clang_probe.log" 2>&1 || fail "clang++ probe run failed"
    clang++ -std=c++23 -O2 -I"${STAGE_DIR}/include" \
        "${PROJECT_ROOT}/examples/22_platform_probe.cpp" \
        -o "${BUILD_ROOT}/clang_platform_probe" -pthread \
        >> "${LOG_DIR}/clang_probe.log" 2>&1 || fail "clang++ platform probe compile failed; inspect ${LOG_DIR}/clang_probe.log"
    "${BUILD_ROOT}/clang_platform_probe" >> "${LOG_DIR}/clang_probe.log" 2>&1 || fail "clang++ platform probe run failed"
    echo "clang++ (libstdc++) compile+run probes passed (20 + 22 platform)" >> "${LOG_DIR}/clang_probe.log"
    if clang++ -stdlib=libc++ -std=c++23 -x c++ -fsyntax-only - >/dev/null 2>&1 <<'CPP'
#include <format>
int main() { return 0; }
CPP
    then
        : > "${LOG_DIR}/clang_libcxx_probe.log"
        clang++ -stdlib=libc++ -std=c++23 -O2 -I"${STAGE_DIR}/include" \
            "${PROJECT_ROOT}/examples/22_platform_probe.cpp" \
            -o "${BUILD_ROOT}/clang_libcxx_platform_probe" -pthread \
            >> "${LOG_DIR}/clang_libcxx_probe.log" 2>&1 \
            || fail "clang++ libc++ platform probe compile failed; inspect ${LOG_DIR}/clang_libcxx_probe.log"
        "${BUILD_ROOT}/clang_libcxx_platform_probe" >> "${LOG_DIR}/clang_libcxx_probe.log" 2>&1 \
            || fail "clang++ libc++ platform probe run failed"
        echo "clang++ (libc++) compile+run platform probe passed" >> "${LOG_DIR}/clang_libcxx_probe.log"
    else
        echo "clang++ exists but libc++ C++23 headers unavailable: libc++ probe NOT TESTED" \
            > "${LOG_DIR}/clang_libcxx_probe.log"
    fi
else
    echo "clang++ unavailable: Clang probe NOT TESTED" > "${LOG_DIR}/clang_probe.log"
fi

log "ALL RELEASE CHECKS PASSED"
log "logs: ${LOG_DIR}"
log "single-header: $(cat "${LOG_DIR}/log_sha256.txt") size=$(cat "${LOG_DIR}/log_size.txt")"
