#!/usr/bin/env bash
# Native SPSC mirrored-mapping probe: compiles production src/memory.hpp directly
# (no log.hpp/Catch2/std::format/chrono tzdb dependency) and runs alias/cross-tail checks.
set -euo pipefail
PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_ROOT="${INK_LOG_MAPPING_PROBE_BUILD_ROOT:-${PROJECT_ROOT}/build/mapping-probe}"
CXX_BIN="${CXX:-c++}"
CC_BIN="${CC:-${CXX_BIN}}"
CXX_FLAGS="${INK_LOG_MAPPING_PROBE_CXX_FLAGS:-}"
LOG_DIR="${BUILD_ROOT}/logs"
EXE_SUFFIX=""
if [[ "${OS:-}" == "Windows_NT" ]]; then EXE_SUFFIX=".exe"; fi
GEN_ARGS=()
if command -v ninja >/dev/null 2>&1; then
    GEN_ARGS=(-G Ninja)
elif [[ "${OS:-}" == "Windows_NT" ]]; then
    printf '[mapping-probe] FAILED: Ninja required on Windows\n' >&2
    exit 40
fi
FLAG_ARGS=()
if [[ -n "${CXX_FLAGS}" ]]; then
    FLAG_ARGS=("-DCMAKE_CXX_FLAGS=${CXX_FLAGS}")
fi
rm -rf "${BUILD_ROOT}"
mkdir -p "${LOG_DIR}"
log() { printf '[mapping-probe] %s\n' "$*"; }
log "root=${PROJECT_ROOT} build=${BUILD_ROOT}"
log "compiler=${CXX_BIN} cc=${CC_BIN} flags=${CXX_FLAGS:-<default>}"
log "compiler_version=$(${CXX_BIN} --version 2>&1 | head -1 || true)"
log "generator=$(command -v ninja >/dev/null 2>&1 && echo Ninja || echo 'Unix Makefiles')"

if ! CC="${CC_BIN}" CXX="${CXX_BIN}" cmake -S "${PROJECT_ROOT}/scripts/mapping_probe" \
    -B "${BUILD_ROOT}/probe" ${GEN_ARGS[@]+"${GEN_ARGS[@]}"} -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_STANDARD=23 ${FLAG_ARGS[@]+"${FLAG_ARGS[@]}"} > "${LOG_DIR}/configure.log" 2>&1; then
    log "MAPPING_PROBE_COMPILE_FAILURE stage=configure (not a chrono/std::format test)"
    head -50 "${LOG_DIR}/configure.log" >&2 || true
    tail -30 "${LOG_DIR}/configure.log" >&2 || true
    exit 40
fi
if ! cmake --build "${BUILD_ROOT}/probe" --parallel "${INK_LOG_JOBS:-2}" \
    > "${LOG_DIR}/build.log" 2>&1; then
    log "MAPPING_PROBE_COMPILE_FAILURE stage=build (not a chrono/std::format test)"
    grep -n -m1 -A10 -B3 -E 'error:|error [A-Z]|fatal error|FAILED:' "${LOG_DIR}/build.log" >&2 || true
    tail -40 "${LOG_DIR}/build.log" >&2 || true
    exit 40
fi
binary="${BUILD_ROOT}/probe/mapping_probe${EXE_SUFFIX}"
test -x "${binary}" || { log "MAPPING_PROBE_MISSING binary=${binary}"; exit 42; }
set +e
"${binary}" > "${LOG_DIR}/run.log" 2>&1
RUN_RC=$?
set -e
cat "${LOG_DIR}/run.log"
if [[ ${RUN_RC} -ne 0 ]]; then
    log "MAPPING_PROBE_FAILURE run_rc=${RUN_RC} (alias/cross-tail/is_mirrored check failed)"
    exit 41
fi
if ! grep -q '^MAPPING_PROBE_RESULT PASS ' "${LOG_DIR}/run.log" || \
   ! grep -q '^SPSC_MAPPING_PROBE_OK$' "${LOG_DIR}/run.log"; then
    log "MAPPING_PROBE_INVALID missing PASS/SPSC_MAPPING_PROBE_OK marker"
    exit 42
fi
if ! grep -q '^MAPPING_PROBE INFO ' "${LOG_DIR}/run.log"; then
    log "MAPPING_PROBE_INVALID no Q/M/is_mirrored/alias info lines"
    exit 42
fi
if grep -qE 'is_mirrored=0|alias_ok=0|cross_tail_ok=0' "${LOG_DIR}/run.log"; then
    log "MAPPING_PROBE_FAILURE negative marker in probe output"
    exit 41
fi
log "MAPPING_PROBE_OK"
log "logs: ${LOG_DIR}"
