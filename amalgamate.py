#!/usr/bin/env python3
"""
amalgamate.py —— 把一组 C++ 头文件（模块化源码）合并成一个"单一头文件"。

通用工具：适用于任意 C++ 项目，不写死任何路径，不依赖任何外部命令（纯 Python 标准库）。
它从用户指定的主头文件（位置参数，如 xxx.h 或 xxx.hpp）出发，把其引号包含
（#include "..."）的整个依赖闭包内联进一个文件；尖括号系统头（#include <...>）
保持原位，文件顶部放一个 #pragma once，未解析的包含按原样保留——这些都是安全的
最佳实践默认值，因此没有多余开关。

算法
----
基于深度优先遍历解析包含闭包：

  * 原位内联：每遇到一个 `#include "..."`，就在该位置用目标文件的内容替换；每个文件
    只发射一次（等价于 #pragma once 语义，菱形依赖不会重复展开）。
  * 环检测：真正的包含环（A -> B -> A）会打印完整链路并报错；文件"包含自身"视为
    无害的自包含守卫，直接跳过。

增量模式（类 make，且不依赖 make）—— 默认行为
--------------------------------------------
严格遵循 make 的模型：不做文件内局部修补（输出是单个文件，且 make 本身在依赖变化时
也是重编整个目标）。

  * 一个 JSON manifest 记录依赖清单及每个文件的 mtime(纳秒)+size，作为构建的依赖簿记。
  * 最新（up to date）快速路径：若每个记录文件的时间戳/大小都没变、且 manifest 与输出
    都完好，则什么都不做（如同 make 的"无需动作"）。
  * 否则整个头文件从头重新生成——永远正确，且与 --force 强制的全量结果逐字节一致。
  * 任何不一致（缺 manifest、include 目录改变、源文件缺失、输出被外部改动）都视为过期。

默认输出
--------
用户用位置参数指定输入主头文件（如 src/log.hpp 或 src/xxx.h）。脚本假定多个源文件
放在同一个文件夹内（如 src/），于是把合并结果输出到"该文件夹的上级目录"，文件名为
"主头文件的主名 .hpp"：

  * src/log.hpp        -> 上级目录/log.hpp
  * include/foo/bar.h  -> include/bar.hpp   （源码目录 include/foo 的上级是 include/）

可用 -o 显式覆盖输出路径。

产物
----
只写输出头文件，以及输出文件旁边的隐藏目录：
  <输出目录>/.amalgamate/<输出文件名>.manifest
除此之外不再生成任何文件。

用法
----
    python3 amalgamate.py src/log.hpp            # 合并 src/log.hpp -> 上级/log.hpp
    python3 amalgamate.py src/log.hpp --force    # 强制全量重生成
    python3 amalgamate.py lib/x.h -o single.hpp  # 自定义输出路径
    python3 amalgamate.py src/log.hpp -o -       # 输出到 stdout（不写 manifest）

每次运行都会打印拓扑发射顺序与执行进度；警告始终输出。

参数
----
  FILE                主头文件（输入），必填位置参数；如 xxx.h / xxx.hpp
  -o, --output FILE   输出路径；缺省 = 源码目录上级目录下的 <同名>.hpp
  -I, --include-dir DIR 引号包含搜索目录（可重复）。缺省为根目录所在目录 + 当前目录。
                       解析时总是先搜"包含者自己所在目录"，再依次搜这些目录。
      --force         即使 up to date 也强制重生成
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from pathlib import Path
from typing import Optional, Sequence

# --------------------------------------------------------------------------
# 正则：识别 C++ 预处理指令
# --------------------------------------------------------------------------
# 引号包含：  # include "path"
LOCAL_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"(?P<file>[^"]+)"')
# 系统包含：  # include <path>
SYSTEM_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*<(?P<file>[^>]+)>')
# #pragma once（内联时全部剥掉，只保留输出顶部那一个）
PRAGMA_ONCE_RE = re.compile(r'^\s*#\s*pragma\s+once\s*$')
# 廉价预过滤：行首（去空白后）是否为 '#'。绝大多数行不是预处理指令，
# 用这一个快速判断即可跳过后续的正则匹配，性能更好。
HASH_PREFIX_RE = re.compile(r'^\s*#')

# 输出头文件顶部的来源说明注释。刻意不写时间戳，保证输出可复现（字节稳定）。
BANNER = """\
// ============================================================================
//  单一头文件，由 amalgamate.py 自动生成。
//  请勿直接编辑——请修改模块化源码后重新生成。
//  主头文件: {root}
// ============================================================================
"""

# manifest 格式版本号。格式不兼容时强制全量重生成，避免误用旧数据。
MANIFEST_VERSION = 1


class AmalgamationError(RuntimeError):
    """自定义异常：报告包含环、IO 错误、未解析包含等致命问题。"""

    pass


class FileInfo:
    """单个源文件的解析视图（内容缓存在 Amalgamator 中，避免重复读取）。"""

    __slots__ = ("path", "lines", "local", "system", "mtime_ns", "size")

    def __init__(self, path: Path, lines: list[str], mtime_ns: int, size: int):
        self.path = path                 # 绝对路径
        self.lines = lines               # 文件全部行（无行尾换行符）
        self.mtime_ns = mtime_ns         # 最后修改时间（纳秒），用于增量判断
        self.size = size                 # 文件字节数，mtime 之外的额外防护
        self.local: list[tuple[int, str]] = []   # (行号, 引号包含名) 列表
        self.system: list[str] = []              # 原始 '#include <...>' 行
        # 逐行扫描，只关注以 '#' 开头的预处理指令行
        for i, line in enumerate(lines):
            if HASH_PREFIX_RE.match(line) is None:
                continue
            m = LOCAL_INCLUDE_RE.match(line)
            if m is not None:
                self.local.append((i, m.group("file")))
                continue
            m = SYSTEM_INCLUDE_RE.match(line)
            if m is not None:
                self.system.append(line)


class Amalgamator:
    """合并器：负责解析包含闭包、内联生成输出、以及增量判断。"""

    def __init__(
        self,
        root: Path,
        include_dirs: Sequence[Path],
    ):
        self.root = root.resolve()                  # 主头文件绝对路径
        self.search_dirs = [d.resolve() for d in include_dirs]  # 引号包含搜索目录

        # 三个缓存：文件内容 / 包含解析结果 / 文件解析视图，均按绝对路径键控，
        # 保证每个文件只被读取、解析一次。
        self._content_cache: dict[Path, list[str]] = {}
        self._resolve_cache: dict[tuple[Path, str], Optional[Path]] = {}
        self._info_cache: dict[Path, FileInfo] = {}

        self.emission_order: list[FileInfo] = []    # 拓扑发射顺序（用于打印）
        self.warnings: list[str] = []               # 累积的警告

        self._emitted: set[Path] = set()            # 已发射文件（去重，菱形依赖只一次）
        self._stack: list[Path] = []                # 当前递归链（用于环检测）

    # ------------------------------------------------------------------
    # I/O 与解析辅助
    # ------------------------------------------------------------------
    def _read_lines(self, path: Path) -> list[str]:
        """读取文件全部行并缓存（每个文件只读一次）。"""
        cached = self._content_cache.get(path)
        if cached is None:
            try:
                cached = path.read_text(encoding="utf-8").splitlines()
            except OSError as exc:
                raise AmalgamationError(f"无法读取文件 '{path}': {exc}") from exc
            self._content_cache[path] = cached
        return cached

    def analyze(self, path: Path) -> FileInfo:
        """解析文件为 FileInfo（带缓存，同一路径只解析一次）。"""
        path = path.resolve()
        info = self._info_cache.get(path)
        if info is None:
            st = path.stat()
            info = FileInfo(path, self._read_lines(path), st.st_mtime_ns, st.st_size)
            self._info_cache[path] = info
        return info

    def _warn(self, msg: str) -> None:
        """记录警告（始终累积，结束后统一打印到 stderr）。"""
        self.warnings.append(msg)

    def _info(self, msg: str) -> None:
        """进度信息（始终打印到 stderr，不污染 stdout 输出）。"""
        print(msg, file=sys.stderr)

    def _resolve(self, name: str, from_dir: Path) -> Optional[Path]:
        """解析引号包含名。按标准 C++ 规则：先搜包含者所在目录，再依次搜 -I 目录。

        返回绝对路径；找不到返回 None（调用方决定保留原行还是报错）。
        结果按 (来源目录, 名字) 缓存，避免重复文件系统探测。
        """
        name = name.replace("\\", "/")  # 兼容 Windows 风格路径分隔符
        key = (from_dir, name)
        cached = self._resolve_cache.get(key)
        if cached is not None:
            return cached
        resolved: Optional[Path] = None
        for base in (from_dir, *self.search_dirs):
            p = base / name
            if p.is_file():
                resolved = p.resolve()
                break
        self._resolve_cache[key] = resolved
        return resolved

    @staticmethod
    def _rel(path: Path) -> str:
        """转为相对路径，统一使用 '/' 以保证跨平台生成字节一致。"""
        try:
            rel = os.path.relpath(path)
        except ValueError:
            rel = str(path)
        return rel.replace(os.sep, '/').replace('\\', '/')

    # ------------------------------------------------------------------
    # 内联发射
    # ------------------------------------------------------------------
    def _emit(self, path: Path) -> list[str]:
        """核心算法：原位内联发射一个文件的全部行。

        规则：
          * 每个本地引号包含被替换为其目标文件的递归展开结果；
          * 已发射过的文件直接返回空（去重，等价于 #pragma once）；
          * #pragma once 行全部剥掉（输出顶部只保留一个）；
          * 未解析的引号包含按原样保留（保持可编译/可读）；
          * 文件包含自身视为无害自包含守卫，跳过；
          * 真正的环（A -> B -> A）抛出 AmalgamationError 并打印链路。
        """
        path = path.resolve()
        if path in self._emitted:        # 已发射过：去重，菱形依赖只出现一次
            return []
        if path in self._stack:          # 出现在当前递归链中 = 存在包含环
            chain = [p.name for p in self._stack] + [path.name]
            raise AmalgamationError("检测到包含环: " + " -> ".join(chain))
        self._stack.append(path)
        info = self.analyze(path)
        out: list[str] = []
        for line in info.lines:
            if HASH_PREFIX_RE.match(line) is None:
                out.append(line)        # 普通代码行，原样保留
                continue
            if PRAGMA_ONCE_RE.match(line):
                continue                # 剥掉；输出顶部统一放一个
            m = LOCAL_INCLUDE_RE.match(line)
            if m is not None:
                target = self._resolve(m.group("file"), path.parent)
                if target is None:
                    out.append(line)    # 未解析：原样保留
                elif target == path:
                    continue            # 自包含守卫
                else:
                    out.extend(self._emit(target))  # 递归展开依赖内容
                continue
            out.append(line)            # 系统头 <...> 保持原位
        self._stack.pop()
        self._emitted.add(path)
        return out

    def build_order(self) -> list[FileInfo]:
        """按深度优先遍历得到包含闭包的拓扑顺序（供打印，辅助核对）。"""
        order: list[FileInfo] = []
        visited: set[Path] = set()

        def visit(path: Path) -> None:
            path = path.resolve()
            if path in visited or path in self._stack:
                return
            self._stack.append(path)
            info = self.analyze(path)
            order.append(info)
            for _, name in info.local:
                target = self._resolve(name, path.parent)
                if target is None or target == path:
                    continue
                visit(target)
            self._stack.pop()
            visited.add(path)

        visit(self.root)
        self.emission_order = order
        return order

    def assemble(self, header: list[str], body: list[str]) -> str:
        """把头部（banner + #pragma once + 空行）与内联主体拼装成最终文本。

        用 '\n' 连接各元素，并保证恰好以一个换行结尾——与历史版本行为一致，
        输出字节稳定。
        """
        parts = list(header)
        parts.extend(body)
        text = "\n".join(parts)
        return text if text.endswith("\n") else text + "\n"

    def _compute_text(self) -> tuple[list[FileInfo], str]:
        """计算完整输出文本（原位内联）与文件顺序。

        先做内联发射，再单独跑一遍拓扑遍历拿文件列表（用于打印 / manifest）。
        """
        self._emitted.clear()
        self._stack.clear()
        body = self._emit(self.root)            # 核心内联
        self._stack.clear()
        order = self.build_order()              # 拓扑顺序（文件清单）
        header = [BANNER.format(root=self._rel(self.root)), "#pragma once", ""]
        text = self.assemble(header, body)
        return order, text

    # ------------------------------------------------------------------
    # 产物：输出文件旁的隐藏目录 .amalgamate/
    # ------------------------------------------------------------------
    @staticmethod
    def _artifact_dir(output_path: Path) -> Path:
        """产物目录 = 输出文件所在目录下的 .amalgamate/，避免污染目录。"""
        return output_path.parent / ".amalgamate"

    def _manifest_path(self, output_path: Path) -> Path:
        """manifest 路径：<输出目录>/.amalgamate/<输出文件名>.manifest"""
        return self._artifact_dir(output_path) / (output_path.name + ".manifest")

    def _write_manifest(self, path: Path, order: list[FileInfo],
                        output_mtime_ns: int) -> None:
        """写 manifest：记录根、include 目录、输出 mtime 以及每个文件的
        (路径, mtime_ns, size)。增量模式靠它做"是否过期"的快速判断。"""
        data = {
            "version": MANIFEST_VERSION,
            "root": str(self.root),
            "include_dirs": [str(d) for d in self.search_dirs],
            "output_mtime_ns": output_mtime_ns,
            "files": [
                {"path": str(info.path), "mtime_ns": info.mtime_ns, "size": info.size}
                for info in order
            ],
        }
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(data, indent=1) + "\n", encoding="utf-8")

    @staticmethod
    def _load_manifest(path: Path) -> Optional[dict]:
        """读取 manifest；不存在 / 损坏 / 版本不符时返回 None（触发全量重生成）。"""
        if not path.is_file():
            return None
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except Exception:
            return None
        if data.get("version") != MANIFEST_VERSION:
            return None
        return data

    # ------------------------------------------------------------------
    # 全量重生成
    # ------------------------------------------------------------------
    def _full(self, output_path: Path, reason: str, record: bool) -> int:
        """从头重新生成输出（并视 record 决定是否写 manifest）。

        reason: 触发重生成的原因（用于提示）；record: 增量模式下 True。
        """
        self._info(f"正在全量重生成（{reason}）")
        order, text = self._compute_text()

        output_path.parent.mkdir(parents=True, exist_ok=True)
        # 固定 LF，避免 Windows 文本模式把 \n 翻译成 \r\n，保证逐字节一致。
        with output_path.open("w", encoding="utf-8", newline="\n") as stream:
            stream.write(text)
        out_st = output_path.stat()
        if record:
            self._write_manifest(self._manifest_path(output_path), order, out_st.st_mtime_ns)
        print(f"amalgamate.py: 已写入 {self._rel(output_path)} "
              f"（{len(order)} 个文件，{len(text)} 字节）", file=sys.stderr)
        return 0

    # ------------------------------------------------------------------
    # 增量（类 make：最新则跳过，否则全量重生成）
    # ------------------------------------------------------------------
    def _incremental(self, output_path: Path, force: bool) -> int:
        """增量主逻辑。

        以下任一情况判定为"过期"，走全量重生成：
          * --force 强制；
          * manifest 缺失 / 输出文件缺失；
          * root 或 include 目录与上次不同（解析结果可能改变）；
          * 输出文件 mtime 与 manifest 记录不符（被外部改动过，基准不可信）；
          * 某个源文件缺失，或其 mtime/size 变化。
        全部通过则视为 up to date，什么都不做。
        """
        if force:
            return self._full(output_path, "强制", record=True)

        manifest_path = self._manifest_path(output_path)
        man = self._load_manifest(manifest_path)
        if man is None:
            return self._full(output_path, "缺少 manifest", record=True)
        if not output_path.is_file():
            return self._full(output_path, "输出文件缺失", record=True)
        if (man.get("root") != str(self.root)
                or man.get("include_dirs") != [str(d) for d in self.search_dirs]):
            return self._full(output_path, "根/include 目录已改变", record=True)
        if man.get("output_mtime_ns") != output_path.stat().st_mtime_ns:
            return self._full(output_path, "输出被外部修改", record=True)

        files = man.get("files") or []
        for f in files:
            p = Path(f["path"])
            if not p.is_file():
                return self._full(output_path, f"源文件缺失: {p.name}", record=True)
            st = p.stat()
            if st.st_mtime_ns != f["mtime_ns"] or st.st_size != f["size"]:
                return self._full(output_path, f"源文件已变化: {p.name}", record=True)

        # 用 manifest 里的记录构造轻量 FileInfo（不读文件内容），
        # 保证 up to date 时也能打印拓扑顺序，同时保持纯 stat 的快速路径。
        self.emission_order = [
            FileInfo(Path(f["path"]), [], f["mtime_ns"], f["size"]) for f in files
        ]
        print(f"amalgamate.py: up to date（{len(files)} 个文件）", file=sys.stderr)
        return 0

    # ------------------------------------------------------------------
    # 入口（对文件输出，跳过/重生成是默认行为）
    # ------------------------------------------------------------------
    def run(self, output_path: Path, force: bool) -> int:
        try:
            rc = self._incremental(output_path, force)
        except AmalgamationError as exc:
            print(f"amalgamate.py: 错误: {exc}", file=sys.stderr)
            return 2

        for w in self.warnings:
            print(f"amalgamate.py: 警告: {w}", file=sys.stderr)

        print("拓扑发射顺序:", file=sys.stderr)
        for i, info in enumerate(self.emission_order, 1):
            print(f"  {i:3d}. {self._rel(info.path)}", file=sys.stderr)
        print(f"  {len(self.emission_order)} 个文件", file=sys.stderr)
        return rc


# --------------------------------------------------------------------------
# 命令行入口
# --------------------------------------------------------------------------
def build_parser() -> argparse.ArgumentParser:
    """构建命令行参数解析器（帮助文本取自模块 docstring）。"""
    p = argparse.ArgumentParser(
        prog="amalgamate.py",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    p.add_argument("root", metavar="FILE",
                   help="主头文件（输入），必填；如 xxx.h / xxx.hpp")
    p.add_argument("-o", "--output", metavar="FILE", default=None,
                   help="输出路径；缺省 = 源码目录上级目录下的 <同名>.hpp")
    p.add_argument("-I", "--include-dir", metavar="DIR", action="append", default=[],
                   help="引号包含搜索目录（可重复）")
    p.add_argument("--force", action="store_true",
                   help="即使 up to date 也强制重生成")
    return p


def default_output_for(root: Path) -> Path:
    """默认输出路径。

    脚本假定多个源文件放在同一个文件夹（root 所在的文件夹）内，因此把合并结果
    输出到"该文件夹的上级目录"，文件名取 root 的主名并强制 .hpp 后缀：
      src/log.hpp        -> 上级目录/log.hpp
      include/foo/bar.h  -> include/bar.hpp
    """
    out_dir = root.parent.parent            # 源码文件夹的上级目录
    out_name = root.stem + ".hpp"           # 主名 + .hpp（.h 输入也统一输出 .hpp）
    return out_dir / out_name


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = build_parser().parse_args(argv)

    root = Path(args.root)
    # include 搜索目录：显式给出则追加当前目录；否则用 root 所在目录 + 当前目录。
    include_dirs = [Path(d) for d in args.include_dir]
    if not include_dirs:
        include_dirs = [root.parent if str(root.parent) else Path("."), Path(".")]
    else:
        include_dirs.append(Path("."))

    # 输出路径：-o 显式指定，否则用默认（源码目录上级目录下的 <同名>.hpp）。
    output = args.output if args.output is not None else str(default_output_for(root))

    if output == "-":
        # stdout 模式：无法增量（输出不是持久文件），只做全量内联并打印到 stdout。
        if args.force:
            print("amalgamate.py: 错误: --force 需要真实的输出文件（-o FILE）",
                  file=sys.stderr)
            return 2
        am = Amalgamator(root=root, include_dirs=include_dirs)
        try:
            _, text = am._compute_text()
        except AmalgamationError as exc:
            print(f"amalgamate.py: 错误: {exc}", file=sys.stderr)
            return 2
        for w in am.warnings:
            print(f"amalgamate.py: 警告: {w}", file=sys.stderr)
        print("拓扑发射顺序:", file=sys.stderr)
        for i, info in enumerate(am.emission_order, 1):
            print(f"  {i:3d}. {am._rel(info.path)}", file=sys.stderr)
        try:
            # stdout 固定 UTF-8 + LF 原始字节，避免 Windows 文本模式换行翻译。
            sys.stdout.buffer.write(text.encode("utf-8"))
            sys.stdout.buffer.flush()
        except BrokenPipeError:
            # 下游（如 `head`）提前关闭了管道——这不是错误，正常退出即可
            devnull = os.open(os.devnull, os.O_WRONLY)
            os.dup2(devnull, sys.stdout.fileno())
        return 0

    am = Amalgamator(root=root, include_dirs=include_dirs)
    return am.run(Path(output), force=args.force)


if __name__ == "__main__":
    sys.exit(main())
