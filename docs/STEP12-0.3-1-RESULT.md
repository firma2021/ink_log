# ink_log Step 12 / 0.3-1 结果：0.3 API 整理基线与兼容审计

状态：完成。当前工作目录为 `/home/firma/Documents/my_cpp_projects/ink_log`；从当前 0.2.0 代码重新执行 0.3-1 的基线、审计与完整发布验证，**生产源码/测试/示例/基准/脚本无变更**，只新增 0.3-1 文档与原始运行日志。0.2.0 保持冻结兼容状态；0.3-1 不引入任何 API 破坏、不实现可选设计。

## 1. 初始工作区确认（实际命令与输出）

执行命令：

```bash
cd /home/firma/Documents/my_cpp_projects/ink_log
{ echo '$ pwd'; pwd;
  echo '$ find docs -maxdepth 1 -type f -name "STEP12*" -print';
  find docs -maxdepth 1 -type f -name 'STEP12*' -print;
  echo '$ git status --short'; git status --short 2>&1 || true;
  echo '$ find src test bench scripts -type f -newermt "2026-12-22 20:03" -print';
  find src test bench scripts -type f -newermt '2026-12-22 20:03' -print; } \
  | tee build/step12_initial_checks.log
```

实际输出：

```text
/home/firma/Documents/my_cpp_projects/ink_log
[find docs -name 'STEP12*']：无输出（当时不存在 STEP12 文档）
[git status --short]：致命错误：不是 Git 仓库（或者直至挂载点 / 的任何父目录）
[find src test bench scripts -newermt '2026-12-22 20:03']：无输出
```

说明：该目录没有 `.git` 元数据，因此不能用 `git status` 提供 diff；已通过初始 `find`、`pwd` 与后续文件/哈希核对确认修改范围。没有在其他目录交叠的 0.3-1 工作产物；本次直接在上述目录生成。

## 2. 修改文件与实际运行命令

### 2.1 新增/修改文件

- 新增文档：
  - `docs/STEP12-0.3-1-PLAN.md`
  - `docs/STEP12-0.3-1-DEEPSEEK-PROMPT.md`
  - `docs/STEP12-0.3-1-RESULT.md`（本文件）
- 原始日志/构建产物（不属生产源码）：
  - `build/step12_initial_checks.log`
  - `build/step12_0_3_1_work/verify1_console.log`、`build/step12_0_3_1_work/verify1/logs/*`
  - `build/step12_0_3_1_work/bench17_run1.log`、`bench17_run2.log`、`bench17_compile.log`
  - `build/step12_0_3_1_work/compile_probes/compile_raw.log` 及 `out/` 产物
  - `build/step12_0_3_1_work/api_audit.txt`
- 生产源码/测试/示例/基准/脚本/CMake：**无内容变更**（0.3-1 只做基线与兼容审计）。发布脚本会按设计重新生成根 `log.hpp`，内容与 0.2.0 完全一致：374,952B，SHA-256 `da4593ad3dc3183d7ff4413b65059625e79967a6da8050faa1cd14e2ef3c47a1`。

### 2.2 完整发布验证命令

```bash
INK_LOG_BUILD_ROOT="$PWD/build/step12_0_3_1_work/verify1" scripts/verify_release.sh \
  > build/step12_0_3_1_work/verify1_console.log 2>&1
```

该脚本实际执行并记录：单头文件两次生成 `cmp`、正式预处理钩子符号检查、0.2.0 版本与安装 ConfigVersion/README/CHANGELOG 检查、A2/D1 默认宏与回滚宏探针、Release/Debug/ASan+UBSan/TSan 全量 CTest、示例构建与运行、模块化头编译、安装后公开头探针、`find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者与版本探针、`flush_interval=0` 语义测试、关键测试 50 轮循环与 17 100 轮循环、Clang+libstdc++ 探针。退出码 `0`，最终输出：

```text
[release-check] ALL RELEASE CHECKS PASSED
[release-check] single-header: da4593ad3dc3183d7ff4413b65059625e79967a6da8050faa1cd14e2ef3c47a1  .../log.hpp size=374952
```

### 2.3 基线基准命令

```bash
g++ -std=c++23 -O3 -I. -Ibench bench/17_step09_baseline.cpp \
  -o build/step12_0_3_1_work/bench17 -pthread
build/step12_0_3_1_work/bench17 --run 1 > build/step12_0_3_1_work/bench17_run1.log 2>&1
build/step12_0_3_1_work/bench17 --run 2 > build/step12_0_3_1_work/bench17_run2.log 2>&1
```

### 2.4 编译探针命令

```bash
build/step12_0_3_1_work/compile_probes/run.sh
# 内部实际命令（每轮每 TU）：
# g++ -std=c++23 -O2 -I<root> -c <tu>.cpp -o <tu>.o
# g++ <tu>.o -o <tu>.bin -pthread
```

### 2.5 API/文档审计命令

```bash
grep -n "VERSION" CMakeLists.txt
grep -n "INK_LOG_ENABLE" src/*.hpp
find test -maxdepth 1 -name '*_test.cpp' | sort
find examples -maxdepth 1 -name '*.cpp' | sort
find bench -maxdepth 1 -name '*.cpp' | sort
grep -n "class Runtime\|class Logger\|class SinkConfig\|enum class Overflow\|enum class Polling\|enum class PatternPreset\|struct SyncOptions\|struct AsyncOptions" src/public_api.hpp
grep -n "0.2.0" CMakeLists.txt README.md CHANGELOG.md docs/COMPATIBILITY.md
```

输出保存在 `build/step12_0_3_1_work/api_audit.txt`。审计结果：版本唯一来源 `CMakeLists.txt: VERSION 0.2.0`；公开 API 包含稳定非模板 `ink_log::Runtime`/`Logger`/`SinkConfig`/工厂与选项；`README.md`/`CHANGELOG.md`/`docs/COMPATIBILITY.md` 均已标注 0.2.0 并覆盖生命周期、SinkConfig 唯一 Runtime 绑定、A2 8 变体、D1 快速槽、回滚宏、未实现与未实测边界；`test/` 下 41 个 `*_test.cpp`（45 个 CTest 目标含回滚/fallback 目标），`examples/` 21 个示例，`bench/` 19 个基准源文件。

## 3. 测试结果与发布验证矩阵

原始日志：`build/step12_0_3_1_work/verify1/logs/`。

| 验证项 | 实际结果 |
| --- | --- |
| 初始 `find docs STEP12*` | 无结果（本次随后生成 3 个 STEP12 文档） |
| `git status --short` | 非 Git 仓库（无 `.git`）；用文件清单/哈希核对 |
| Release 全量 CTest | **45/45 通过**（0.33s） |
| Debug 全量 CTest | **45/45 通过**（0.52s） |
| ASan+UBSan 全量 CTest（`detect_leaks=1`, `halt_on_error=1`） | **45/45 通过**（1.57s），无报告 |
| TSan 全量 CTest（含 `17_pipeline_test`，不排除） | **45/45 通过**（1.07s），无竞争报告 |
| A2/D1 默认宏探针 | `A2 default=1 variant_size=8; D1 default=1; legacy_raw_skip default=1` |
| A2/D1 回滚宏探针 | `A2 rollback=0 variant_size=24; D1 rollback=0 linear scan` |
| 单头文件生成两次并 `cmp` | 一致；374,952B；SHA-256 `da4593ad3dc3183d7ff4413b65059625e79967a6da8050faa1cd14e2ef3c47a1` |
| 正式预处理 10 项测试钩子符号 | 全部 `0` |
| `flush_interval=0` 语义测试（test34，含 0/1ms/大间隔/同步/异步后台/ManualPump/flush/sync/轮转/异常恢复） | 通过（13 cases / 7252 assertions） |
| 39 enabled/disabled + 40 + 42 + 43 + 回滚目标各 50 轮 | 全部通过 |
| `17_pipeline_test` 100 轮（`on_backend_thread_start` 钩子，不用 `/proc/self/task`） | 通过 |
| 示例构建与运行 | 21 个示例目标全部构建；13–21 运行通过（1–12 亦构建） |
| 模块化头独立 TU | `src/log.hpp`、根 `log.hpp`、`src/public_api.hpp`、`src/raw_pattern.hpp`、Sink 独立头 5 TU 全部编译运行通过 |
| 安装后 `<ink_log/log.hpp>` 探针 | 编译运行通过 |
| `find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者/版本探针 | 通过，日志输出 `-- ink_log consumer version=0.2.0` |
| 安装文件清单 | `include/ink_log/log.hpp`、`lib/cmake/ink_log/` Config/ConfigVersion/Targets、`share/doc/ink_log/` LICENSE/README/CHANGELOG |
| Clang 23.1.7 + libstdc++ 安装公开头探针 | 编译+运行通过 |
| Clang + libc++ | 无 C++23 libc++ 头文件：**NOT TESTED** |

## 4. 0.3-1 基线数据

### 4.1 运行时基线（`bench/17_step09_baseline.cpp`，GCC 16.2.1 Release `-O3`，两轮 Run1/Run2）

所有数据行 `delivered_ok=1`（每轮 50/50 数据行），稳态异步/常规同步 `allocs_per_msg=0.0000`；输出字节按语义区分，不跨不同字节语义混比。

| 场景（128B 除非注明） | Run1 | Run2 |
| --- | --- | --- |
| SYNC NULL old p50 ns / bytes | 70.88 / 135 | 69.85 / 135 |
| SYNC NULL public p50 ns / bytes | 87.08 / 135 | 83.00 / 135 |
| ASYNC public RENDERED front p50 / manual drain ns | 33.33 / 98.65 | 30.70 / 98.93 |
| ASYNC public RAW_ONLY front p50 / manual drain ns | 33.38 / 85.71 | 29.89 / 82.09 |
| ASYNC public RAW+RENDERED front p50 / manual drain ns | 33.19 / 117.48 | 29.32 / 99.80 |
| ASYNC public JSON_LEGACY manual drain ns | 370.59 | 354.43 |
| ASYNC public JSON_EVENT manual drain ns | 324.32 | 287.00 |
| ASYNC public ROTATING manual drain ns | 644.46 | 539.06 |
| ASYNC public 128B bytes/msg RENDERED/RAW/MIXED | 135 / 128 / 263 | 135 / 128 / 263 |
| SYNC NULL 1024B old/public p50 ns | 83.16 / 106.40 | 66.42 / 85.63 |
| SYNC NULL 8192B old/public p50 ns（alloc/msg） | 663.05 / 693.51（1.0） | 709.34 / 529.40（1.0） |
| SYNC NULL 65536B old/public p50 ns（alloc/msg） | 4401.35 / 4406.30（1.0） | 6724.20 / 6862.45（1.0） |
| 1024/8192/65536B public sink bytes/msg | 1023 | 1023 |
| MULTI_LOGGER bg_e2e p50 ns / alloc | 159.78 / 0 | 165.00 / 0 |
| CREATE PUBLIC_RUNTIME_NULL p50 ns / alloc per op | 12,854 / 11 | 19,627 / 11 |
| CREATE PUBLIC_LOGGER_HANDLE p50 ns / alloc per op | 90 / 0 | 100 / 0 |

（宿主 powersave/调度导致绝对值跨进程波动；同输出字节同轮关系与 0.2-2/0.2-4 结论一致。）

### 4.2 编译/对象/二进制基线（5 TU × 2 轮，`compile_probes/compile_raw.log`）

| TU | 轮次 wall/user/sys (s) | `.o` bytes | 最小可执行 bytes | bridge 符号 | RuntimeState 符号 |
| --- | --- | --- | --- | --- | --- |
| include_only | 1.924/1.826/0.044；2.711/2.575/0.053 | 1,960 | 15,896 | 0 | 0 |
| old_sync | 3.988/3.902/0.040；4.836/4.614/0.070 | 249,144 | 167,320 | 0 | 0 |
| old_async | 4.479/4.398/0.030；5.576/5.281/0.063 | 303,104 | 197,944 | 0 | 0 |
| public_async | 7.698/7.442/0.080；8.108/7.842/0.087 | 598,632 | 340,296 | 127 | 15 |
| public_sync | 8.942/8.593/0.100；8.928/8.601/0.098 | 546,240 | 313,272 | 83 | 14 |

对象/最小可执行与 0.2-4 记录逐字节一致；公开异步/同步仍约为单旧 API 对象 2.0–2.2×、可执行 1.7–1.9×，但相对于旧 24 变体已显著收敛；旧 API 的 bridge/RuntimeState 符号均为 0。编译 wall 本次轮次整体偏慢，仅作同环境相对参考，绝对值受宿主负载影响。

## 5. 未实测平台

- **完整实测仅 Linux x86_64 + GCC 16.2.1（C++23/libstdc++）**：本 0.3-1 的 45/45 CTest、sanitizer、示例、模块化、安装/消费者、发布脚本与基准均在该环境运行；
- **Clang 23.1.7 + libstdc++**：仅安装公开头编译+运行探针通过，未跑完整 CTest/sanitizer 矩阵；
- **Clang + libc++**：无 C++23 libc++ 头文件，NOT TESTED；
- **Windows / MSVC**：未实测；仅保留既有静态条件编译修复；
- **macOS / 其他 POSIX**：未实测；仅保留条件 mmap/isatty/fsync 分支；
- **ARM/其他架构**：未实测。

## 6. 0.3 后续工作与结论

0.3-1 审计确认 0.2.0 已具备路线图要求的稳定非模板 `Runtime`/`Logger`/工厂 API、可选旧模板/宏兼容路径、完整生命周期/Sink/flush/sync/stop 文档与 A2/D1 回滚开关；本阶段未发现需要在 0.3-1 立即修改的公开 API 缺陷，因此保持生产源码零变更。

0.3 后续仍为**可选/待决策**、当前未实现的项目：

1. RotatingFileSink 日期/时区缓存与跨平台 DST/tzdb 证明（0.3 若做需独立设计/验证，不在 0.3-1 实现）；
2. 同步长消息单遍/增长缓冲优化与自定义 formatter 语义政策决策（当前保持既有分配/二次格式化）；
3. D2 TLS 条目压缩/清理评估（D1 已解决主要延迟）；
4. `INK_LOG_ASYNC_FORMAT_MODE` 实验模式清理；
5. 稳定公开 API 的进一步整理/弃用政策（例如 `Polling` 非支持枚举、扩展 `RuntimeSink` 的接口组织）需在后续 0.3 阶段显式决策并保持兼容；
6. Windows/MSVC、macOS、ARM、Clang+libc++ 完整平台 CI 与固定硬件基线复测。

**结论**：0.3-1 基线与兼容审计完成，所有门禁通过；0.2.0 保持冻结，0.3 后续工作需按独立阶段计划执行，不将上述可选设计视为已实现功能。
