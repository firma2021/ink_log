#!/usr/bin/env bash
# 独立于项目头之前的能力探针，使用与主构建相同工具链/标准/CMAKE_CXX_FLAGS。
# 退出码:
#   0=OK
#   20=工具链/编译器/配置错误（含非法编译参数、编译器初始化失败）
#   21=缺少必需标准库特性（<format>/std::format 编译或基础 stdlib 头缺失）
#   22=缺少必需时间接口（chrono tzdb 或 POSIX localtime_r 按编译期后端）
#   23=时间/时区运行时转换失败（tzdata/local time 输出错误）
#   24=基础程序或 std::format 运行时失败
# 每个阶段使用独立 CMake 构建目录并保存编译诊断与运行输出到 logs/。
set -euo pipefail
PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_ROOT="${INK_LOG_CAPABILITY_BUILD_ROOT:-${PROJECT_ROOT}/build/capability-probe}"
CXX_BIN="${CXX:-c++}"
CC_BIN="${CC:-${CXX_BIN}}"
CXX_FLAGS="${INK_LOG_CAPABILITY_CXX_FLAGS:-${INK_LOG_CI_CXX_FLAGS:-}}"
CMAKE_GEN_ARGS=()
if command -v ninja >/dev/null 2>&1; then
    CMAKE_GEN_ARGS=(-G Ninja)
fi
FLAG_ARGS=()
if [[ -n "${CXX_FLAGS}" ]]; then
    FLAG_ARGS=("-DCMAKE_CXX_FLAGS=${CXX_FLAGS}")
fi
mkdir -p "${BUILD_ROOT}"
rm -rf "${BUILD_ROOT}/probe" "${BUILD_ROOT}/logs"
mkdir -p "${BUILD_ROOT}/logs"
log() { printf '[capability-probe] %s\n' "$*"; }

if ! command -v "${CXX_BIN}" >/dev/null 2>&1; then
    log "CAPABILITY_FAILURE category=toolchain status=missing-toolchain compiler=${CXX_BIN} (code=20)"
    exit 20
fi
if ! command -v cmake >/dev/null 2>&1; then
    log "CAPABILITY_FAILURE category=toolchain status=missing-cmake (code=20)"
    exit 20
fi
COMPILER_VERSION="$(${CXX_BIN} --version 2>&1 | head -1 || true)"
log "compiler: ${COMPILER_VERSION}"
log "flags: ${CXX_FLAGS:-<none>}"

set +e
CC="${CC_BIN}" CXX="${CXX_BIN}" cmake -S "${PROJECT_ROOT}/scripts/capability_probe" \
    -B "${BUILD_ROOT}/probe" ${CMAKE_GEN_ARGS[@]+"${CMAKE_GEN_ARGS[@]}"} -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_STANDARD=23 ${FLAG_ARGS[@]+"${FLAG_ARGS[@]}"} \
    > "${BUILD_ROOT}/logs/configure.log" 2>&1
CONFIGURE_RC=$?
set -e
if [[ ${CONFIGURE_RC} -ne 0 || ! -f "${BUILD_ROOT}/probe/capability_result.txt" ]]; then
    if grep -Eiq 'unknown argument|unrecognized command-line option|unknown option|invalid (argument|option)|unsupported option|D8021|D9002' \
        "${BUILD_ROOT}/logs/configure.log"; then
        log "CAPABILITY_FAILURE category=toolchain status=invalid-compiler-flags compiler=${CXX_BIN} (code=20)"
        tail -60 "${BUILD_ROOT}/logs/configure.log" >&2 || true
        exit 20
    fi
    if grep -Eiq 'fatal error:.*(not found|no such file)|fatal error: .*file not found|cannot find -l|找不到 -l|没有那个文件或目录|library not found|stdlib\.h.*not found|linker command failed' \
        "${BUILD_ROOT}/logs/configure.log"; then
        log "CAPABILITY_MISSING_FEATURE category=missing-feature status=missing-stdlib-or-compiler-support compiler=${CXX_BIN} (code=21)"
        tail -60 "${BUILD_ROOT}/logs/configure.log" >&2 || true
        exit 21
    fi
    log "CAPABILITY_FAILURE category=toolchain status=compiler-initialization-failed compiler=${CXX_BIN} (code=20)"
    tail -80 "${BUILD_ROOT}/logs/configure.log" >&2 || true
    exit 20
fi

read -r CODE STATUS < "${BUILD_ROOT}/probe/capability_result.txt"
BACKEND="$(tr -d '\r\n' < "${BUILD_ROOT}/probe/capability_backend.txt" 2>/dev/null || true)"
if [[ -z "${BACKEND}" ]]; then BACKEND="unknown"; fi
log "TIME_BACKEND=${BACKEND}"

if [[ "${CODE}" == "0" ]]; then
    grep -h -E 'TIME_BACKEND=|LOCALTIME_OK|zone=|zoned_time_ok|offset=' \
        "${BUILD_ROOT}/probe/logs"/*.log 2>/dev/null || true
    if [[ -f "${BUILD_ROOT}/probe/info_chrono_tzdb_status.txt" ]]; then
        cat "${BUILD_ROOT}/probe/info_chrono_tzdb_status.txt"
    fi
    log "stage_logs: ${BUILD_ROOT}/probe/logs"
    log "CAPABILITY_OK status=${STATUS} time_backend=${BACKEND} (code=0)"
    exit 0
fi

case "${CODE}" in
    20) CATEGORY=toolchain ;;
    21|22) CATEGORY=missing-feature ;;
    23|24) CATEGORY=runtime ;;
    *) CATEGORY=unknown ;;
esac
log "CAPABILITY_FAILURE category=${CATEGORY} status=${STATUS} time_backend=${BACKEND} (code=${CODE})"
for f in "${BUILD_ROOT}/probe/logs"/*.log; do
    if [[ -f "$f" ]]; then
        echo "--- $(basename "$f") ---" >&2
        cat "$f" >&2 || true
    fi
done
exit "${CODE}"
