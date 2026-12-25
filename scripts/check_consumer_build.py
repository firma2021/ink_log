#!/usr/bin/env python3
"""Validate an isolated installed-package consumer build and run.

Checks the actual CMake cache build type (single-config) or config list and
built artifact (multi-config), ink_log_DIR under the install staging prefix,
the compile command's installed include path/stdlib flag, and the consumer's
runtime probe output. Any missing/wrong build type fails loudly.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shlex
import sys


def fail(message: str) -> "None":
    print(f"consumer_check=FAIL: {message}", file=sys.stderr)
    raise SystemExit(1)


def canon(value: str) -> str:
    value = value.replace("\\", "/").rstrip("/")
    if os.name == "nt" or sys.platform == "win32":
        value = value.lower()
    return value


def parse_cache(path: Path) -> dict[str, str]:
    if not path.is_file():
        fail(f"missing CMakeCache.txt: {path}")
    values: dict[str, str] = {}
    for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.rstrip("\r")
        if not line or line.startswith(("#", "//")):
            continue
        key_type, sep, value = line.partition("=")
        if not sep or ":" not in key_type:
            continue
        key = key_type.split(":", 1)[0]
        values[key] = value
    return values


def find_artifact(build_dir: Path, config: str, exe_name: str, multi: bool) -> Path:
    names = [exe_name] if os.name != "nt" else [exe_name + ".exe", exe_name]
    candidates: list[Path] = []
    if multi:
        base = build_dir / config
        candidates.extend(base / name for name in names)
        # Some multi-config generators append a Debug/Release subfolder.
        for name in names:
            candidates.extend(base.rglob(name))
    else:
        candidates.extend(build_dir / name for name in names)
    seen: set[Path] = set()
    for candidate in candidates:
        if candidate in seen:
            continue
        seen.add(candidate)
        if candidate.is_file() and candidate.stat().st_size > 0:
            return candidate
    fail(f"consumer executable missing (multi={multi}, config={config}, dir={build_dir})")


def load_compile_entry(build_dir: Path, source_name: str) -> dict:
    cc_path = build_dir / "compile_commands.json"
    if not cc_path.is_file():
        fail(f"missing compile_commands.json: {cc_path} (consumer must configure with CMAKE_EXPORT_COMPILE_COMMANDS=ON)")
    try:
        entries = json.loads(cc_path.read_text(encoding="utf-8"))
    except Exception as exc:  # noqa: BLE001 - report validation failure
        fail(f"invalid compile_commands.json: {exc}")
    if not isinstance(entries, list):
        fail("compile_commands.json is not a JSON array")
    candidates = []
    for entry in entries:
        if not isinstance(entry, dict):
            continue
        source = entry.get("file", "")
        if Path(source.replace("\\", "/")).name == source_name:
            candidates.append(entry)
    if not candidates:
        fail(f"no compile command entry for source {source_name} in {cc_path}")
    return candidates[0]


def command_text(entry: dict) -> str:
    if "arguments" in entry and isinstance(entry["arguments"], list):
        return " ".join(str(arg) for arg in entry["arguments"])
    command = entry.get("command", "")
    if not isinstance(command, str) or not command.strip():
        fail("compile command entry has neither arguments nor command")
    return command


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", required=True)
    parser.add_argument("--stage", required=True)
    parser.add_argument("--config", required=True)
    parser.add_argument("--run-log", required=True)
    parser.add_argument("--source", default="22_platform_probe.cpp")
    parser.add_argument("--required-flags", default="")
    parser.add_argument("--expected-backend", default="")
    parser.add_argument("--exe-name", default="consumer")
    args = parser.parse_args()

    build_dir = Path(args.build_dir)
    stage = Path(args.stage)
    cache = parse_cache(build_dir / "CMakeCache.txt")
    build_type = cache.get("CMAKE_BUILD_TYPE", "")
    config_types_raw = cache.get("CMAKE_CONFIGURATION_TYPES", "")
    config_types = [item for item in config_types_raw.split(";") if item]
    ink_log_dir_raw = cache.get("ink_log_DIR", "")
    if not ink_log_dir_raw:
        fail("ink_log_DIR missing from CMakeCache.txt")

    multi = bool(config_types)
    if multi:
        if args.config not in config_types:
            fail(
                f"multi-config generator {config_types!r} does not contain requested config {args.config!r}"
            )
    else:
        if not build_type:
            fail(
                f"CMAKE_BUILD_TYPE is empty for single-config generator; expected {args.config!r}"
            )
        if build_type != args.config:
            fail(
                f"CMAKE_BUILD_TYPE={build_type!r} does not match requested {args.config!r}"
            )

    stage_can = canon(str(stage))
    ink_can = canon(ink_log_dir_raw)
    stage_real = canon(os.path.realpath(str(stage)))
    ink_real = canon(os.path.realpath(ink_log_dir_raw))
    inside = False
    for stage_prefix, ink_path in ((stage_can, ink_can), (stage_real, ink_real)):
        if ink_path.startswith(stage_prefix.rstrip("/") + "/"):
            inside = True
            break
    if not inside:
        fail(f"ink_log_DIR={ink_log_dir_raw!r} is not inside install prefix {str(stage)!r}")
    if not (ink_can.endswith("/cmake/ink_log") or ink_real.endswith("/cmake/ink_log")):
        fail(f"ink_log_DIR={ink_log_dir_raw!r} does not point to .../cmake/ink_log")

    exe_path = find_artifact(build_dir, args.config, args.exe_name, multi)
    entry = load_compile_entry(build_dir, args.source)
    cmd = command_text(entry)
    cmd_can = cmd.replace("\\", "/")
    if os.name == "nt" or sys.platform == "win32":
        cmd_can = cmd_can.lower()

    stage_include = canon(str(stage)) + "/include"
    if stage_include not in cmd_can:
        fail(
            f"consumer compile command does not reference installed include dir {stage_include!r}: {cmd}"
        )

    std_ok = False
    lower_cmd = cmd_can.lower()
    for token in ("-std=c++23",
                  "-std=gnu++23",
                  "-std:c++23",
                  "-std:c++latest",
                  "-std:c++23preview",
                  "/std:c++latest",
                  "/std:c++23",
                  "/std:c++23preview"):
        if token in lower_cmd:
            std_ok = True
            break
    if not std_ok:
        fail(f"consumer compile command lacks C++23 standard flag: {cmd}")

    required_flags = shlex.split(args.required_flags) if args.required_flags.strip() else []
    for flag in required_flags:
        flag_can = flag.replace("\\", "/")
        if os.name == "nt" or sys.platform == "win32":
            flag_can = flag_can.lower()
        if flag_can not in cmd_can:
            fail(f"consumer compile command missing required flag {flag!r}: {cmd}")

    run_log = Path(args.run_log)
    if not run_log.is_file():
        fail(f"missing consumer run log: {run_log}")
    run_text = run_log.read_text(encoding="utf-8", errors="replace")
    if "PLATFORM_PROBE_OK" not in run_text:
        fail(f"consumer run log does not contain PLATFORM_PROBE_OK: {run_log}")
    if "PROBE_INFO mapping_mirrored=1" not in run_text:
        fail(f"consumer run log does not report mirrored mapping: {run_log}")
    if args.expected_backend:
        backend_line = f"PROBE_INFO time_backend={args.expected_backend}"
        if backend_line not in run_text:
            fail(
                f"consumer run log does not report expected time backend {backend_line!r}: {run_log}"
            )

    mode = "multi-config" if multi else "single-config"
    print(
        "consumer_check=PASS "
        f"mode={mode} config={args.config} build_type={build_type or '<multi>'} "
        f"ink_log_DIR={ink_log_dir_raw} include_ok=1 std_flag_ok=1 "
        f"exe={exe_path} run_ok=1 backend={args.expected_backend or '<any>'}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
