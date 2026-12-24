#!/usr/bin/env bash
# 独立于项目头之前的能力探针，使用与主构建相同工具链/标准/CMAKE_CXX_FLAGS。
# 退出码: 0=OK, 20=缺工具链/编译器不可用, 21=缺标准库 <format>/std::format,
#         22=缺 chrono tzdb API, 23=运行时缺时区数据, 24=标准库运行失败。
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
    log "CAPABILITY_UNSUPPORTED missing-toolchain compiler=${CXX_BIN} (code=20)"
    exit 20
fi
COMPILER_VERSION="$(${CXX_BIN} --version 2>&1 | head -1 || true)"
log "compiler: ${COMPILER_VERSION}"
log "flags: ${CXX_FLAGS}"
set +e
CC="${CC_BIN}" CXX="${CXX_BIN}" cmake -S "${PROJECT_ROOT}/scripts/capability_probe" \
    -B "${BUILD_ROOT}/probe" ${CMAKE_GEN_ARGS[@]+"${CMAKE_GEN_ARGS[@]}"} -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_STANDARD=23 ${FLAG_ARGS[@]+"${FLAG_ARGS[@]}"} \
    > "${BUILD_ROOT}/logs/configure.log" 2>&1
CONFIGURE_RC=$?
set -e
if [[ ${CONFIGURE_RC} -ne 0 || ! -f "${BUILD_ROOT}/probe/capability_result.txt" ]]; then
    # 编译器可执行存在但标准库头/编译环境不可用（例如 libc++ 未安装）归为
    # 标准库能力不足（21），与“缺工具链可执行”（20）区分。
    if grep -q "is not able to compile a simple test program\|No such file or directory\|fatal error" "${BUILD_ROOT}/logs/configure.log"; then
        log "CAPABILITY_UNSUPPORTED missing-stdlib-or-compiler-support ${CXX_BIN} (code=21)"
        tail -40 "${BUILD_ROOT}/logs/configure.log" >&2 || true
        exit 21
    fi
    log "CAPABILITY_UNSUPPORTED compiler-initialization-failed ${CXX_BIN} (code=20)"
    tail -40 "${BUILD_ROOT}/logs/configure.log" >&2 || true
    exit 20
fi
read -r CODE STATUS < "${BUILD_ROOT}/probe/capability_result.txt"
if [[ "${CODE}" == "0" ]]; then
    log "CAPABILITY_OK ${STATUS}"
    grep -h "zone=\|offset=\|zoned_time_ok\|42:7" "${BUILD_ROOT}/probe"/*_build/CMakeFiles/*.dir/* 2>/dev/null || true
    exit 0
fi
log "CAPABILITY_UNSUPPORTED ${STATUS} (code=${CODE})"
for f in "${BUILD_ROOT}/probe"/*_fail.txt; do
    if [[ -f "$f" ]]; then
        echo "--- $(basename "$f") ---" >&2
        head -30 "$f" >&2 || true
    fi
done
tail -20 "${BUILD_ROOT}/logs/configure.log" >&2 || true
exit "${CODE}"
