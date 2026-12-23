# Changelog

本项目版本号唯一来源为 `CMakeLists.txt` 中的 `project(ink_log VERSION ...)`；本文件按版本记录用户可见变化与兼容边界。

## [0.2.0] - 2026-12-22

0.2 收敛发布版本（Step 11 / 0.2-2 与 0.2-4）。性能与工程成本优化，不增加新的日志语义；公开 API 与旧模板 API 保持兼容。

### 新增与主要变化

- **A2 Universal Public Bridge 默认开启**（`INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=1`）：
  - 公开 Runtime 内部 `EngineVariant` 从 24 个组合收敛为 8 个（Default/Minimal × async/sync × producer metadata on/off）；
  - Sink 组合（raw-only/rendered-only/mixed）改由配置期 `DispatchPlan.runtime_flags` 决定；热路径只读不可变计划，不逐条遍历 Sink 列表、不逐条查询 `requirements()`；
  - 保留 raw-only legacy-safe Pattern skip：`test39` enabled 的 `pattern_calls()==0` 保持，unsafe Pattern/header 超预算继续完整回退；mixed 每条一次 Pattern、rendered-only 每条一次；
  - 旧模板 API 不使用 Universal Bridge（无 public bridge/RuntimeState 符号），保持原路径与性能；
  - 公开异步/同步 TU 对象与最小可执行相对 24 变体约下降 **67% / 58%**，编译 wall 约下降 **31–42%**；输出字节、Json 内容 hash、交付、稳态 0 alloc/msg 语义不变；
  - 回滚宏 `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0` 恢复 24 变体路径，测试/基准可同时编译运行。
- **D1 Async Core TLS MRU 快速槽默认开启**（`INK_LOG_ENABLE_TLS_MRU_FASTPATH=1`）：
  - 每生产者线程每模板实例化新增约 16B 非堆静态快速槽 `(last_core_id, last_ctx)`；先比较 `core_id`，未命中继续原 vector 扫描并回填；
  - 无锁、无 shared_ptr、无每消息动态分配、不改变 `ThreadContext` 所有权/线程退出释放/SPSC 帧布局；单调 `core_id` 防止旧 Core 悬空 ThreadContext 误命中；
  - 长命线程顺序使用 64/256 个短 Runtime 后的后续 front p50 分别从约 39–42ns / 123–125ns 降至约 28–30ns / 28ns（N=256 约 -77%）；N<=16 无回退，drain/内存不变；
  - 回滚宏 `INK_LOG_ENABLE_TLS_MRU_FASTPATH=0` 完整恢复原线性扫描实现。
- **修复 `RotatingFileSink::Config::flush_interval == 0` 语义不一致**：
  - 采用文档已声明语义：`flush_interval > 0` 按时间间隔自动 flush；`flush_interval == 0` 每次 write 后自动 flush；
  - 新增测试覆盖 0、1ms、较大非零间隔，同步、异步后台、ManualPump、`flush()`、`sync()`、文件轮转与写入/轮转异常恢复，并以独立读句柄可观察文件可见性验证实际自动 flush（非仅最终文件内容）；
  - 新增示例 `examples/21_rotating_flush_interval.cpp`；不实现日期/时区缓存。
- 版本更新至 **0.2.0**：CMake `project(VERSION 0.2.0)`、安装 `ink_logConfigVersion.cmake`（SameMinorVersion）、README、CHANGELOG、`docs/COMPATIBILITY.md`、发布脚本与消费者版本探针同步更新；发布脚本检查 A2/D1 默认宏状态与两个回滚宏构建，并显式检查 `flush_interval=0` 语义测试。
- 新增 0.2 回归测试与基准：`test/42_step11_runtime_optimizations_test.cpp`、`test/43_d1_tls_mru_test.cpp`（含 enabled/disabled 回滚目标）、`bench/18_step11_universal_bridge.cpp`、`bench/19_step11_d1_tls_mru.cpp`；`test/39` variant 断言按 8/24 适配；`test/34` 增加 `flush_interval` 语义测试。

### 兼容与验证

- 0.2.0 完整验证：Release/Debug/ASan+UBSan/TSan 全量 **45/45 CTest**；单头文件两次生成 `cmp` 一致（sha256 见 `docs/STEP11-0.2-4-RESULT.md`）；正式预处理测试钩子符号 0；示例构建运行；模块化头编译；安装后 `<ink_log/log.hpp>` 探针与 `find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者/版本探针；Clang 23.1.7 + libstdc++ 探针通过；测试 39 enabled/disabled、40、42、43 各 50 轮，17_pipeline_test 100 轮；发布检查脚本连续两次完整通过。
- TSan `17_pipeline_test` 继续使用 `on_backend_thread_start` 测试钩子（不依赖 `/proc/self/task` 绝对线程数，不排除测试）。
- 字符边界/平台：完整实测仍仅 Linux x86_64 + GCC 16.2.1；Clang+libstdc++ 仅探针通过；Windows/MSVC、macOS、ARM、Clang+libc++ 未实测。
- 未实现且仍不在 0.2：native `raw_message`、动态 Sink、版本化 DispatchPlan、Rotating 日期/时区缓存、同步长消息单遍优化、D2 TLS 清理等；详见 `docs/COMPATIBILITY.md`。

## [0.1.0] - 2026-12-22

首个基本完成版本（Step 01–10）。头文件单头/模块化 C++23 日志库，Linux x86_64 + GCC 16.2.1 完整实测。

### 新增与主要能力

- 五级日志等级 `trace/debug/info/warn/error`，编译期 `INK_LOG_ACTIVE_LEVEL` 裁剪与运行期级别/过滤。
- **公开非模板 API**：`ink_log::Runtime`、`ink_log::Logger`、`ink_log::sync()`、`ink_log::async()`，
  `SinkConfig` 与 `console()/file()/rotating_file()/json()/json_event()/sink()/runtime_sink()` 工厂。
- **Sink 体系**：`ConsoleSink`、`FileSink`、`RotatingFileSink`、legacy `JsonSink`、`JsonEventSink`，
  以及自定义旧 Sink concept 与 `RuntimeSink` 虚接口适配。
- **raw / rendered / mixed Sink 组合**：配置期一次生成不可变 DispatchPlan；raw-only 对
  `RawPatternSafety` 判定安全的 Pattern 跳过 Pattern 调用，其他情况保守回退完整 Pattern。
- **生产者事件元数据**：raw-record Sink 需要时在异步帧记录事件时间与线程快照；
  `JsonEventSink` 使用生产者元数据，legacy `JsonSink` 保持旧消费者时间/线程语义。
- **生命周期与所有权**：Runtime 线性化析构、显式 `stop()`、`flush()`/`sync()` 区分；
  `SinkConfig` 拥有型值语义与 `RuntimeSink` 实例终身唯一 Runtime 绑定；配置失败事务回滚。
- **ManualPump**：`AsyncOptions::manual_pump` / 旧 `ManualPump{}`，由调用线程 `poll()/flush()/sync()` 驱动。
- **同步/异步性能路径**：SPSC 镜像环形缓冲、参数延迟格式化、原始 raw-only skip、
  `flush`/`sync`/`stop` 票据、零稳态分配（同步超长消息既有回退除外）。
- **安装与发布**：CMake `install` 单头到 `<prefix>/include/ink_log/log.hpp`、导出
  `ink_log::ink_log` target 与 `ink_logConfig.cmake`/`ink_logConfigVersion.cmake`；
  `scripts/verify_release.sh` 发布检查入口；新增 Step 10 公开 API 示例与编译测试。

### 修复与兼容

- 修复 legacy raw 截断双实现、单行日志误入多行两段 `fwrite`、`const char*` 参数重复 `strlen`。
- 修复 `17_pipeline_test` 的线程计数断言：新增测试专用 `on_backend_thread_start` 钩子（仅 `INK_LOG_ASYNC_TEST_HOOKS`），`AsyncLoggerCore::consume_loop()` 入口触发一次；测试验证物化前 0、首次使用后恰为 1，不再依赖 `/proc/self/task`，TSan 全量套件不再排除 17。
- 修复/完善 Windows CMake/头文件分支静态可移植性（`_fwrite_nolock`/`_fflush_nolock`/`_commit`/`_fileno`、
  thread name/id best-effort、Windows mapping handle 所有权、`NOMINMAX`）；非 Linux POSIX 增加非镜像 mmap 回退。
- 旧的 `SyncLogger<>`/`AsyncLogger<>`/管道 DSL/`LoggerPipe`/旧 Sink concept/`FormattedMsg`/宏接口保留兼容；
  legacy `JsonSink` 与 `JsonEventSink` 输出格式保持既有语义。
- 当前仅 Linux x86_64 + GCC 16.2.1 完整实测；Windows/MSVC、macOS、Clang/libc++ 未完整实测，详见 `docs/COMPATIBILITY.md`。

### 已知边界与未实现

- 不提供 `LogRecordView.raw_message`/native raw 语义/任意 Pattern 的 Pattern-free raw（raw-only skip 仅限安全 Pattern）。
- 不支持运行中动态增删/替换 Sink 或版本化 DispatchPlan；需要新建 Runtime。
- 同步超过 1024B 消息保留既有 `std::format`/`std::vformat` 回退分配；异步稳态通常零分配，但超大帧受队列容量约束。
- 公开 Runtime 的 24 个 EngineVariant 带来约 2× 编译时间与约 4–6× 最小对象/可执行体积（相对单旧 API TU），已作为接受成本记录。
- RotatingFileSink 每条日期/时区转换成本、实验格式化模式清理、长命线程多 Core TLS 淘汰等仅记录为后续可选工作。
- 当前完整验证仅 Linux x86_64/GCC 16.2.1；其他平台只做静态修复/可用探针，未宣称通过。
