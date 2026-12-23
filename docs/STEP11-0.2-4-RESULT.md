# ink_log Step 11 / 0.2-4 结果：0.2.0 发布收敛

状态：**全部通过，0.2.0 冻结**。Release/Debug/ASan+UBSan/TSan 全量 **45/45 CTest** 通过；发布检查脚本连续两次完整运行通过，原始日志已保存。未实现 Rotating 日期缓存、未改同步长消息格式化策略、未实现 native `raw_message`/动态 Sink/版本化 `DispatchPlan`、未改 SPSC 帧布局或 JsonEventSink 语义，A2/D1 回滚开关与旧模板 API 均保留。

## 1. 最终版本号与文件更新

- **最终版本号：`0.2.0`**（唯一来源 `CMakeLists.txt` `project(ink_log VERSION 0.2.0)`）；
- `CMakeLists.txt`：版本 0.1.0 → 0.2.0；安装 `ink_logConfigVersion.cmake` 由 `PROJECT_VERSION` 生成（`SameMinorVersion`），`find_package(ink_log 0.2 CONFIG REQUIRED)` 解析 0.2.0；
- `src/rotating_file_sink.hpp`：修复 `flush_interval=0` 语义（见第 2 节）；
- `README.md`：版本 0.2.0、安装 ConfigVersion、45 CTest、公开 API/lifecycle/SinkConfig 唯一绑定、A2 8 EngineVariant、D1 TLS MRU、回滚宏、raw-only skip、公开 vs 旧 API 延迟/编译/体积成本、平台验证边界、未实现项与未来可选工作；
- `docs/COMPATIBILITY.md`：0.2.0 版本策略、宏表（A2/D1/legacy raw skip）、输出/flush 语义、平台状态、已实现/已接受成本/未实现项；
- `CHANGELOG.md`：新增 `[0.2.0] - 2026-12-22` 段；历史 `[0.1.0]` 保留；
- `scripts/verify_release.sh`：0.2.0 版本检查、默认宏/回滚宏探针、`flush_interval` 测试、安装 ConfigVersion/文档检查、消费者版本探针、39/39disabled/40/42/43 及回滚目标 50 轮、17 100 轮、示例 21；所有路径由脚本位置推导，不依赖项目外绝对路径；
- `examples/21_rotating_flush_interval.cpp` + `examples/CMakeLists.txt`：新增 `flush_interval=0` 公开 API 示例；既有示例 1–20 保持并可构建运行；
- `test/34_producer_metadata_test.cpp`：新增 `flush_interval` 语义测试（保持 CTest 总数 45，不新增测试目标）；
- `log.hpp`：重新生成单头文件（30 文件、**374,952 B**、SHA-256 `da4593ad3dc3183d7ff4413b65059625e79967a6da8050faa1cd14e2ef3c47a1`），两次生成 `cmp` 一致；
- 新增报告：`docs/STEP11-0.2-4-PLAN.md`、`docs/STEP11-0.2-4-DEEPSEEK-PROMPT.md`、`docs/STEP11-0.2-4-RESULT.md`（本文件）。

## 2. flush_interval=0 的最终语义与选择理由

**最终语义（采用文档已声明语义）**：

- `RotatingFileSink::Config::flush_interval > 0`：按时间间隔自动 flush（`now - last_flush >= flush_interval`）；
- `flush_interval == 0`：**每次 write 后自动 flush**。

**选择理由**：现有 `RotatingFileSink::Config` 注释、README/既有文档均声明 `0 = 每次 write 后 flush`，而生产代码实际 `count() > 0` 导致 0 不自动 flush。采用文档声明语义可保持公开约定一致；反向保留旧实现需要改写 Config 注释、README、示例、兼容文档，改变既有用户对 0 的预期，因此不选。

**实现**：`RotatingFileSink::write_impl` 条件改为
`config.flush_interval.count() == 0 || now - last_flush >= config.flush_interval`，并同步更新注释/README/COMPATIBILITY/CHANGELOG；不实现日期/时区缓存。

**新增测试**（在 `test/34_producer_metadata_test.cpp` 中新增 3 个 TEST_CASE；test34 共 13 cases / 7252 assertions）：

- 覆盖 `0`、`1ms`、较大非零间隔（`std::chrono::hours(1)`）；
- 覆盖同步写入、后台异步写入、ManualPump；
- 覆盖 `flush()`、`sync()`；
- 覆盖文件轮转（`max_file_size` 触发；interval=0 与 interval=大间隔分别验证）；
- 覆盖异常恢复：目录设为只读使下一次 write 触发 rotate/open 失败并抛 `LogError`，恢复权限后下一 write 成功，且 interval=0 自动 flush 仍生效；
- **可观察验证**：通过独立读句柄/文件大小观察 writer 尚未关闭、未显式 flush 时的可见内容（interval=0 每次 write 后立即见行；较大间隔写入后不可见，显式 `flush()`/`sync()` 后可见；轮转时旧 FILE* 关闭刷出、新文件保持缓冲直至显式 flush），不是只检查最终文件内容。

## 3. A2/D1 默认状态与回滚验证

- **A2 Universal Public Bridge**：`INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE` 默认 `1`，公开 Runtime 内部 `EngineVariant` 8 个（Default/Minimal × async/sync × producer metadata on/off），三种 Sink 组合由配置期不可变 `DispatchPlan.runtime_flags` 决定；旧模板 API 不使用 Universal Bridge；
- **D1 TLS MRU 快速槽**：`INK_LOG_ENABLE_TLS_MRU_FASTPATH` 默认 `1`，每生产者线程每模板约 16B 非堆静态快速槽 `(last_core_id, last_ctx)`，先比较 `core_id` 再回退原 vector 线性扫描；无锁/无 shared_ptr/无每消息分配/不改所有权/帧布局；单调 `core_id` 防止旧 Core 悬空 ThreadContext 误命中；
- **回滚开关**：
  - `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0`：恢复原 24 `EngineVariant` 路径与原 Sink 组合引擎选择；
  - `INK_LOG_ENABLE_TLS_MRU_FASTPATH=0`：完整恢复原 thread_local vector 线性扫描；
  - 保留 `INK_LOG_ENABLE_LEGACY_RAW_SKIP=0`；
- **脚本与测试验证**：
  - `macro_default_probe.log`：`A2 default=1 variant_size=8; D1 default=1; legacy_raw_skip default=1`，并静态验证 MixedPlain/MixedMeta plan-aware；
  - `macro_rollback_probe.log`：同时以 A2=0/D1=0 编译运行，`variant_size=24`、trait=false、D1 回退线性扫描；
  - CTest 中含 `39_raw_only_skip_universal_disabled_test`、`42_step11_universal_bridge_disabled_test`、`43_d1_tls_mru_disabled_test`；脚本 50 轮同时运行 enabled 与 disabled 回滚目标全部通过；
  - `test39` enabled 的 `pattern_calls()==0` 保持，未放宽断言；
  - 0.2-2 产物/基准证据保留：A2 enabled/disabled 输出字节、完整 Json 归一化 hash（`882832a25227c223`）、交付、Pattern、requirements 计数一致；D1 enabled/disabled 交付/内存/0 alloc 一致，rollback 复现 N=64/256 线性扫描延迟。

## 4. 最终测试矩阵（两次完整发布检查）

原始日志：

- `build/step11_0_2_4_work/verify1_console.log` + `verify1/logs/`
- `build/step11_0_2_4_work/verify2_console.log` + `verify2/logs/`

两次均输出 `ALL RELEASE CHECKS PASSED`。

| 验证项 | 结果（verify1 / verify2） |
| --- | --- |
| 0.2.0 版本检查（CMake/ConfigVersion/README/CHANGELOG/消费者版本探针） | 通过 / 通过；消费者配置日志 `-- ink_log consumer version=0.2.0` |
| A2/D1 默认宏与回滚宏探针 | 通过 / 通过 |
| 单头文件重新生成两次 + `cmp` | 一致 / 一致；374,952 B；SHA-256 `da4593ad3dc3183d7ff4413b65059625e79967a6da8050faa1cd14e2ef3c47a1` |
| 正式预处理 10 项测试钩子符号 | 全部 0 / 全部 0 |
| Release 全量 CTest | **45/45** / **45/45** |
| Debug 全量 CTest | **45/45** / **45/45** |
| ASan+UBSan 全量 CTest（`detect_leaks=1:halt_on_error=1`, `UBSAN_OPTIONS=halt_on_error=1`） | **45/45** / **45/45**，无报告 |
| TSan 全量 CTest（含 `17_pipeline_test`，不排除） | **45/45** / **45/45**，无竞争报告 |
| `flush_interval=0` 语义测试（test34） | 13 cases / 7252 assertions 通过 / 同左 |
| 39 enabled 50 轮 | 通过 / 通过 |
| 39 disabled（legacy raw skip=0）50 轮 | 通过 / 通过 |
| 40 50 轮 | 通过 / 通过 |
| 42 50 轮（含 Universal disabled 目标） | 通过 / 通过 |
| 43 50 轮（含 D1 disabled 目标） | 通过 / 通过 |
| 额外 50 轮回滚目标（39 universal disabled / 42 disabled / 43 disabled） | 通过 / 通过（脚本同一循环） |
| `17_pipeline_test` 100 轮 | 通过（`on_backend_thread_start` 钩子计数） / 通过 |
| 示例构建与运行 | 全部 21 个示例目标构建；13–21 全部运行 exit 0 / 同左 |
| 模块化头编译/运行 | `src/log.hpp`、根 `log.hpp`、`src/public_api.hpp`、`src/raw_pattern.hpp`、Sink 独立头 5 TU 全部通过 / 同左 |
| 安装后 `<ink_log/log.hpp>` 探针 | 编译运行通过 / 通过 |
| `find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者构建/运行 | 通过 / 通过 |
| Clang 23.1.7 + libstdc++ 安装公开头探针 | 编译+运行通过 / 通过 |
| Clang + libc++ | 当前环境无 libc++ C++23 头文件：NOT TESTED / NOT TESTED |

TSan 说明：`17_pipeline_test` 继续使用 `INK_LOG_ASYNC_TEST_HOOKS` 下 `on_backend_thread_start` 钩子（物化前 0、首次使用后恰为 1），不再使用 `/proc/self/task` 绝对线程数；TSan 全量 45/45 通过，不排除 17，未出现需要归因给历史问题的新失败。

## 5. 安装与消费者验证

`cmake --install` 暂存安装（verify2/stage）实际包含并检查：

```text
<prefix>/include/ink_log/log.hpp
<prefix>/lib/cmake/ink_log/ink_logConfig.cmake
<prefix>/lib/cmake/ink_log/ink_logConfigVersion.cmake   # PACKAGE_VERSION "0.2.0"
<prefix>/lib/cmake/ink_log/ink_logTargets.cmake
<prefix>/share/doc/ink_log/LICENSE
<prefix>/share/doc/ink_log/README.md                    # 含 0.2.0
<prefix>/share/doc/ink_log/CHANGELOG.md                # 含 [0.2.0]
```

- 安装后 `<ink_log/log.hpp>` 编译并运行公开 API 探针成功；
- 消费者 CMake 项目使用 `find_package(ink_log 0.2 CONFIG REQUIRED)` 配置/构建/运行成功，输出 `-- ink_log consumer version=0.2.0`；
- 发布脚本两次运行均验证同一安装布局与文档版本。

## 6. 未实测平台

- **完整实测环境**：仅 Linux x86_64 + GCC 16.2.1（C++23/libstdc++）；本结果全部 45/45 CTest、sanitizer、示例、模块化、单头文件、安装/消费者与发布脚本均在该环境完成；
- **Clang 23.1.7 + libstdc++**：仅安装后公开头编译+运行探针通过，未跑完整 sanitizer/CTest 矩阵；
- **Clang + libc++**：当前环境无 C++23 libc++ 头文件，NOT TESTED；
- **Windows / MSVC**：未实测（仅保留静态条件编译修复，如 `_fwrite_nolock`/`_fflush_nolock`/`_commit`/`_fileno`、`NOMINMAX`/`WIN32_LEAN_AND_MEAN`/线程名动态探测/映射所有权）；
- **macOS / 其他 POSIX**：未实测（仅条件 mmap 回退、`isatty`/`fsync` 分支）；
- **ARM/其他架构**：未实测。

## 7. 0.2 之后仍保留的可选工作（未实现）

以下项目在 0.2 中均未实现，仅保留设计/基准/文档，不应视为已承诺功能：

1. `RotatingFileSink` 日期/时区边界缓存（本次只修复 `flush_interval=0` 语义，不实现日期缓存）；
2. 同步 >1024B 长消息探测+回退的重复格式化/分配优化（0.2 保留既有二次格式化与 1 alloc/msg 行为，不改变 formatter 调用/异常语义）；
3. 长命线程跨多 Core TLS 条目压缩/清理（D2；D1 已解决主要延迟，条目仍随线程退出释放）；
4. `INK_LOG_ASYNC_FORMAT_MODE` 实验分支清理/隔离；
5. 跨平台完整 CI（Windows/MSVC、macOS、ARM、Clang+libc++）与固定硬件/频率最终基线复测；
6. 0.2-3 可选设计项（跨平台时区/DST 证明、B 自定义 formatter 语义政策、其他清理评估）未进入 0.2 生产实现；
7. native `raw_message`/任意 Pattern Pattern-free raw、运行中动态增删 Sink、版本化 DispatchPlan、新批处理 DSL、跨进程日志消费者仍明确不属于 0.2。

## 8. 冻结结论

版本号、回滚宏、`flush_interval=0` 语义、文档、示例、发布脚本、安装/消费者、单头文件可复现、45 个测试矩阵和 sanitizer 验证全部通过。**0.2.0 可以冻结。**
