#!/usr/bin/env bash
# 为启用测试的构建准备固定版本 Catch2 v3（默认 v3.8.1），不依赖 runner 预装包。
# 用法: scripts/prepare_catch2.sh [destination_dir]
set -euo pipefail
PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="${1:-${PROJECT_ROOT}/build/catch2-src}"
PYTHON_BIN="${PYTHON:-python3}"
if ! command -v "${PYTHON_BIN}" >/dev/null 2>&1 && command -v python >/dev/null 2>&1; then
    PYTHON_BIN=python
fi
CATCH2_VERSION="${INK_LOG_CATCH2_VERSION:-3.8.1}"
CATCH2_URL="${INK_LOG_CATCH2_URL:-https://github.com/catchorg/Catch2/archive/refs/tags/v${CATCH2_VERSION}.tar.gz}"
CATCH2_SHA256="${INK_LOG_CATCH2_SHA256:-18b3f70ac80fccc340d8c6ff0f339b2ae64944782f8d2fca2bd705cf47cadb79}"
if [[ "${CATCH2_VERSION}" != "3.8.1" ]]; then
    printf '[prepare-catch2] ERROR: only pinned Catch2 v3.8.1 is supported here, got %s\n' "${CATCH2_VERSION}" >&2
    exit 1
fi
if [[ -f "${DEST}/CMakeLists.txt" && -f "${DEST}/.ink_log_catch2_ready" ]] && \
   grep -q "version=${CATCH2_VERSION}" "${DEST}/.ink_log_catch2_ready" 2>/dev/null; then
    printf '[prepare-catch2] CATCH2_VERSION=%s CATCH2_SOURCE=%s CATCH2_SHA256=%s (cached)\n' \
        "${CATCH2_VERSION}" "${DEST}" "${CATCH2_SHA256}"
    exit 0
fi
"${PYTHON_BIN}" - "${CATCH2_URL}" "${CATCH2_SHA256}" "${DEST}" "${CATCH2_VERSION}" <<'PY'
import hashlib
import io
import shutil
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path

url, expected_sha, dest_arg, version = sys.argv[1:5]
dest = Path(dest_arg).resolve()
try:
    with urllib.request.urlopen(url, timeout=60) as resp:
        archive = resp.read()
except Exception as exc:
    sys.stderr.write(f"[prepare-catch2] download failed ({url}): {exc}\n")
    raise SystemExit(1)
actual_sha = hashlib.sha256(archive).hexdigest()
if actual_sha != expected_sha:
    sys.stderr.write(
        f"[prepare-catch2] SHA-256 mismatch for {url}: expected {expected_sha}, got {actual_sha}\n"
    )
    raise SystemExit(1)
with tempfile.TemporaryDirectory(prefix="ink_log_catch2_") as tmp:
    tmp_path = Path(tmp)
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:gz") as tar:
        tar.extractall(tmp_path)
    children = [p for p in tmp_path.iterdir() if p.is_dir()]
    if len(children) != 1:
        raise SystemExit("[prepare-catch2] unexpected Catch2 archive layout")
    if dest.exists():
        shutil.rmtree(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.move(str(children[0]), str(dest))
(dest / ".ink_log_catch2_ready").write_text(
    f"version={version}\nurl={url}\nsha256={actual_sha}\n", encoding="utf-8", newline="\n"
)
print(f"[prepare-catch2] CATCH2_VERSION={version} CATCH2_SOURCE={dest} CATCH2_SHA256={actual_sha}")
PY
