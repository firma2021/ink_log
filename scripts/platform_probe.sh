#!/usr/bin/env bash
# 0.3-3 平台编译/运行探针（不依赖项目外路径；可在 Linux/macOS/等支持 bash+POSIX 编译器的环境运行）。
# Windows/MSVC 由 CMake/CI 使用同一 examples/22_platform_probe.cpp 构建运行。
set -euo pipefail
PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_ROOT="${INK_LOG_PLATFORM_BUILD_ROOT:-${PROJECT_ROOT}/build/step14-platform-probe}"
CXX_BIN="${CXX:-c++}"
CXX_FLAGS="${INK_LOG_PLATFORM_CXX_FLAGS:-}"
PYTHON_BIN="${PYTHON:-python3}"
if ! command -v "${PYTHON_BIN}" >/dev/null 2>&1 && command -v python >/dev/null 2>&1; then
    PYTHON_BIN=python
fi
LOG_DIR="${BUILD_ROOT}/logs"
INCLUDE_DIR="${BUILD_ROOT}/include"
rm -rf "${BUILD_ROOT}"
mkdir -p "${LOG_DIR}" "${INCLUDE_DIR}/ink_log"
cp "${PROJECT_ROOT}/log.hpp" "${INCLUDE_DIR}/ink_log/log.hpp"

CAPABILITY_ONLY=0
if [[ "${1:-}" == "--capability-only" ]]; then CAPABILITY_ONLY=1; fi
log() { printf '[platform-probe] %s\n' "$*"; }
run_compile() {
    local name="$1"
    local source="$2"
    shift 2
    local out="${BUILD_ROOT}/${name}"
    local compile_log="${LOG_DIR}/${name}_compile.log"
    local run_log="${LOG_DIR}/${name}_run.log"
    # shellcheck disable=SC2086
    if ! "${CXX_BIN}" -std=c++23 -O2 ${CXX_FLAGS} "$@" "${source}" -o "${out}" -pthread \
        > "${compile_log}" 2>&1; then
        log "PROJECT_COMPILE_FAILURE target=${name} code=1"
        head -40 "${compile_log}" >&2 || true
        exit 1
    fi
    if ! "${out}" > "${run_log}" 2>&1; then
        log "PROJECT_RUN_FAILURE target=${name} code=1"
        cat "${run_log}" >&2 || true
        exit 1
    fi
    cat "${run_log}"
}

log "build root: ${BUILD_ROOT}"
log "single header: $(wc -c < "${PROJECT_ROOT}/log.hpp") bytes"

# 映射探针保持前置（直接编译 src/memory.hpp，不依赖 chrono/std::format）。
# 随后能力探针在任何项目公开头编译之前执行：先基础程序、std::format，再编译/运行
# 实际选用的时间接口；区分工具链(20)/缺特性(21/22)/运行时(23/24)，项目错误另见下方。
if [[ "${CAPABILITY_ONLY}" == "0" ]]; then
    log "running native SPSC mapping probe (before capability/project headers)"
    if ! CXX="${CXX_BIN}" CC="${CC:-${CXX_BIN}}" \
        INK_LOG_MAPPING_PROBE_CXX_FLAGS="${CXX_FLAGS}" \
        INK_LOG_MAPPING_PROBE_BUILD_ROOT="${BUILD_ROOT}/mapping-probe" \
        "${PROJECT_ROOT}/scripts/mapping_probe.sh" > "${LOG_DIR}/mapping_probe.log" 2>&1; then
        log "MAPPING_PROBE_FAILURE (native mapping layer; not chrono/std::format)"
        cat "${LOG_DIR}/mapping_probe.log" >&2 || true
        exit 1
    fi
    tail -8 "${LOG_DIR}/mapping_probe.log"
    log "mapping probe ok"
fi

set +e
CXX="${CXX_BIN}" CC="${CC:-${CXX_BIN}}" \
    INK_LOG_CAPABILITY_CXX_FLAGS="${CXX_FLAGS}" \
    INK_LOG_CAPABILITY_BUILD_ROOT="${LOG_DIR}/capability" \
    "${PROJECT_ROOT}/scripts/capability_probe.sh" > "${LOG_DIR}/capability_probe.log" 2>&1
CAPABILITY_RC=$?
set -e
cat "${LOG_DIR}/capability_probe.log"
if [[ ${CAPABILITY_RC} -ne 0 ]]; then
    log "CAPABILITY_GATE_FAILURE code=${CAPABILITY_RC} (mandatory matrix: fail; stage logs in ${LOG_DIR}/capability/probe/logs)"
    exit "${CAPABILITY_RC}"
fi
TIME_BACKEND="$(sed -n 's/^.*TIME_BACKEND=\([^ ]*\).*/\1/p' "${LOG_DIR}/capability_probe.log" | head -1)"
[[ -n "${TIME_BACKEND}" ]] || { log "CAPABILITY_GATE_FAILURE missing TIME_BACKEND"; exit 24; }
log "CAPABILITY_RESULT=ok code=0 time_backend=${TIME_BACKEND}"
if [[ "${CAPABILITY_ONLY}" == "1" ]]; then
    log "capability-only probe ok"
    exit 0
fi

cat > "${BUILD_ROOT}/include_only.cpp" <<'CPP'
#include <ink_log/log.hpp>
int main() { return 0; }
CPP
run_compile include_only "${BUILD_ROOT}/include_only.cpp" -I"${INCLUDE_DIR}"
log "include-only probe ok"

# 完整公开/旧 API/各 Sink 探针（默认宏状态）
run_compile platform_probe "${PROJECT_ROOT}/examples/22_platform_probe.cpp" -I"${INCLUDE_DIR}"
grep -q 'PLATFORM_PROBE_OK' "${LOG_DIR}/platform_probe_run.log"
grep -q "PROBE_INFO time_backend=${TIME_BACKEND}" "${LOG_DIR}/platform_probe_run.log" \
    || { log "PROJECT_RUN_FAILURE target=platform_probe reason=time_backend_mismatch expected=${TIME_BACKEND}"; exit 1; }
log "platform probe default macros ok (time_backend=${TIME_BACKEND})"

# 三个回滚宏分别编译/运行
for macro in INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE INK_LOG_ENABLE_TLS_MRU_FASTPATH INK_LOG_ENABLE_LEGACY_RAW_SKIP; do
    run_compile "platform_probe_${macro}=0" "${PROJECT_ROOT}/examples/22_platform_probe.cpp" \
        -I"${INCLUDE_DIR}" "-D${macro}=0"
    grep -q 'PLATFORM_PROBE_OK' "${LOG_DIR}/platform_probe_${macro}=0_run.log"
    grep -q "PROBE_INFO time_backend=${TIME_BACKEND}" "${LOG_DIR}/platform_probe_${macro}=0_run.log" \
        || { log "PROJECT_RUN_FAILURE target=platform_probe_${macro}=0 reason=time_backend_mismatch expected=${TIME_BACKEND}"; exit 1; }
    log "rollback probe ok: ${macro}=0"
done

# 仅包含模块化根头（src/log.hpp）
cat > "${BUILD_ROOT}/modular_include_only.cpp" <<'CPP'
#include "src/log.hpp"
int main() { return 0; }
CPP
run_compile modular_include_only "${BUILD_ROOT}/modular_include_only.cpp" -I"${PROJECT_ROOT}"
log "modular include probe ok"

log "ALL PLATFORM PROBES PASSED"
log "logs: ${LOG_DIR}"
