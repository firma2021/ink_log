#!/usr/bin/env python3
"""Split a monolithic log.hpp into modular headers under src/.

One-time migration / regeneration tool for the monolithic source. The modular
tree (src/) and the generated single header (log.hpp) are kept in sync via:

    # fold src/ back into a single header
    python3 amalgamate.py src/log.hpp -o log.hpp

    # re-derive src/ from a (newer) monolithic log.hpp
    python3 tools/split_log.py --input /path/to/monolithic/log.hpp

The --input file must be the raw monolithic header (line-number layout that the
RANGES table below was computed against); the amalgamated log.hpp produced by
amalgamate.py has a different layout and is NOT a valid input.

Extracts exact line ranges (verbatim, no content edits) from the input file and
prepends `#pragma once` + a per-module include block. Each module is
self-contained: it includes exactly the std headers it uses and quoted-includes
its local dependencies, so it compiles standalone.
"""
import argparse
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src"

# name -> (start_line, end_line)  [1-based, inclusive]
RANGES = {
    "common":                 (46, 109),
    "source_location":       (111, 290),
    "time":                  (292, 446),
    "format":                (448, 655),
    "sink_list":             (657, 726),
    "stream_io":             (728, 863),
    "console_sink":          (865, 1063),
    "file_sink":             (1065, 1179),
    "rotating_file_sink":    (1181, 1426),
    "memory":                (1431, 1826),
    "signal":                (1828, 1960),
    "serialize":             (1962, 2161),
    "async_core":            (2163, 2549),
    "trampoline":            (2551, 2606),
    "logger_base":           (2608, 2719),
    "sync_logger":           (2721, 2894),
    "async_logger":          (2896, 3298),
    "pipe":                  (3299, 3540),
    "macros":                (3542, 3668),
}

# name -> (local includes, std includes, platform includes)
# platform: ("__linux__", [...]) / ("_WIN32", [...])
INCLUDES = {
    "common": (
        [],
        ["array", "cstdio", "functional", "stdexcept", "string", "string_view",
         "type_traits", "utility"],
        [],
    ),
    "source_location": (
        [],
        ["algorithm", "array", "charconv", "cstring", "filesystem",
         "source_location", "string", "string_view"],
        [],
    ),
    "time": (
        [],
        ["chrono", "cstring", "format", "sstream", "string", "string_view", "thread"],
        [("__linux__", ["unistd.h"]), ("_WIN32", ["process.h"])],
    ),
    "format": (
        ["common", "source_location", "time"],
        ["algorithm", "chrono", "concepts", "cstring", "format",
         "source_location", "string", "string_view"],
        [],
    ),
    "sink_list": (
        ["common", "format"],
        ["tuple"],
        [],
    ),
    "stream_io": (
        ["common"],
        ["cerrno", "cstdio", "cstring", "format"],
        [],
    ),
    "console_sink": (
        ["common", "format", "stream_io"],
        ["cstdio", "cstring", "string_view"],
        [("__linux__", ["unistd.h"]), ("_WIN32", ["io.h"])],
    ),
    "file_sink": (
        ["common", "format", "stream_io"],
        ["cstdio", "cstring", "filesystem", "string", "utility"],
        [],
    ),
    "rotating_file_sink": (
        ["common", "format", "stream_io"],
        ["cerrno", "chrono", "cstdio", "cstring", "filesystem", "format",
         "string", "utility"],
        [],
    ),
    "memory": (
        [],
        ["atomic", "cstddef", "cstdio", "memory", "utility"],
        [("__linux__", ["fcntl.h", "sys/mman.h", "unistd.h"]), ("_WIN32", ["windows.h"])],
    ),
    "signal": (
        [],
        ["atomic", "csignal", "cstring"],
        [("__linux__", ["unistd.h"])],
    ),
    "serialize": (
        ["common", "format", "source_location"],
        ["cstddef", "cstdint", "cstring", "limits", "string",
         "string_view", "type_traits", "utility", "vector"],
        [],
    ),
    "async_core": (
        ["common", "format", "memory", "sink_list", "signal", "time", "serialize"],
        ["atomic", "chrono", "cstdint", "cstring", "format", "mutex",
         "string", "string_view", "thread", "utility", "vector"],
        [("__linux__", ["pthread.h", "sched.h"])],
    ),
    "trampoline": (
        ["async_core", "common", "format", "serialize", "source_location"],
        ["cstddef", "cstdint", "cstring", "memory"],
        [],
    ),
    "logger_base": (
        ["common", "source_location"],
        ["functional", "source_location", "string", "string_view", "utility"],
        [],
    ),
    "sync_logger": (
        ["common", "format", "logger_base", "sink_list", "source_location"],
        ["atomic", "format", "functional", "mutex", "source_location", "string",
         "string_view", "tuple", "type_traits", "utility", "variant", "vector"],
        [],
    ),
    "async_logger": (
        ["async_core", "common", "format", "logger_base", "serialize",
         "source_location", "trampoline"],
        ["atomic", "cstddef", "cstdint", "cstring", "format", "iterator", "limits",
         "memory", "mutex", "optional", "source_location", "string", "string_view",
         "tuple", "type_traits", "utility", "vector"],
        [],
    ),
    "pipe": (
        ["async_logger", "common", "console_sink", "format", "logger_base",
         "sink_list", "source_location", "sync_logger"],
        ["memory", "optional", "tuple", "type_traits", "utility", "vector"],
        [],
    ),
    "macros": (
        ["common", "console_sink", "format", "logger_base", "sink_list",
         "source_location", "sync_logger"],
        ["chrono", "format", "source_location", "string_view", "utility"],
        [],
    ),
}

# Canonical umbrella order (== topological order of the include DAG)
UMBRELLA_ORDER = [
    "common", "source_location", "time", "format", "sink_list", "stream_io",
    "console_sink", "file_sink", "rotating_file_sink", "memory", "signal",
    "serialize", "async_core", "trampoline", "logger_base", "sync_logger",
    "async_logger", "pipe", "macros",
]


def build_include_block(name):
    local, std, platform = INCLUDES[name]
    lines = []
    for inc in local:
        lines.append(f'#include "{inc}.hpp"')
    for inc in std:
        lines.append(f"#include <{inc}>")
    for guard, incs in platform:
        lines.append(f"#ifdef {guard}")
        for inc in incs:
            lines.append(f"    #include <{inc}>")
        lines.append("#endif")
    return lines


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, default=ROOT / "log.hpp",
                        help="monolithic log.hpp to split (default: <repo>/log.hpp)")
    parser.add_argument("--check", action="store_true",
                        help="validate line ranges against the input and exit")
    args = parser.parse_args()

    all_lines = args.input.read_text(encoding="utf-8").splitlines(keepends=False)

    prev_end = None
    for (s, e) in RANGES.values():
        if prev_end is not None and s <= prev_end:
            raise SystemExit(f"overlapping ranges: prev_end={prev_end} next_start={s}")
        prev_end = e
    if prev_end != len(all_lines):
        raise SystemExit(f"last range end {prev_end} != total lines {len(all_lines)}")

    SRC.mkdir(exist_ok=True)
    for name, (start, end) in RANGES.items():
        body = all_lines[start - 1:end]
        content = "\n".join(body).rstrip("\n") + "\n"

        header = ["#pragma once", ""]
        inc = build_include_block(name)
        if inc:
            header.extend(inc)
            header.append("")

        (SRC / f"{name}.hpp").write_text("\n".join(header) + content, encoding="utf-8")
        print(f"wrote src/{name}.hpp  ({len(body)} lines)")

    umb = ["#pragma once", "",
           "// ink_log modular source tree. Regenerate the single-header",
           "// log.hpp with:  python3 amalgamate.py src/log.hpp -o log.hpp",
           "//", ""]
    for m in UMBRELLA_ORDER:
        umb.append(f'#include "{m}.hpp"')
    umb.append("")
    (SRC / "log.hpp").write_text("\n".join(umb), encoding="utf-8")
    print(f"wrote src/log.hpp (umbrella, {len(UMBRELLA_ORDER)} modules)")


if __name__ == "__main__":
    main()
