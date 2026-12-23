# ink_log 版本与兼容策略（0.2.0）

## 1. 版本号与包版本

- **唯一版本来源**：根目录 `CMakeLists.txt` 的 `project(ink_log VERSION 0.2.0)`。
- 安装包版本文件 `ink_logConfigVersion.cmake` 由 `PROJECT_VERSION` 生成，兼容策略为 `SameMinorVersion`：`find_package(ink_log 0.2 CONFIG REQUIRED)` 解析为 0.2.0；0.2.x 保持同 minor 兼容；进入 1.x 后按发布说明调整。
- `README.md`、`CHANGELOG.md`、`scripts/verify_release.sh`、发布检查与 `docs/STEP11-0.2-4-RESULT.md` 引用同一版本号；不在头文件中复制独立版本常量。
- 当前为 **0.2.0** 发布版本：公开 API 与旧模板兼容范围按下述策略维护；内部实现/内部宏/二进制布局不承诺跨 minor 稳定。

## 2. 兼容范围

### 2.1 推荐公开 API（0.2.0）

`ink_log::Runtime`、`ink_log::Logger`、`ink_log::SinkConfig`、`ink_log::SyncOptions`、`ink_log::AsyncOptions`、
`ink_log::Overflow`、`ink_log::Polling`、`ink_log::PatternPreset`、`ink_log::sync()`、`ink_log::async()`，
以及 `console()/file()/rotating_file()/json()/json_event()/sink()/runtime_sink()` 工厂与 `RuntimeSink` 扩展接口。

0.2.x 目标：保持这些 API 源码兼容与语义兼容；新增字段/重载/选项为源兼容扩展，不删除/重命名已有参数/方法。
0.2.0 相对 0.1.0 不增加新的公开日志语义或新公开配置选项；A2/D1 只通过默认开启的内部回滚宏控制，底层公开 API 形态保持不变。

### 2.2 旧 API 兼容范围

以下旧路径继续保留并可编译运行（由现有测试与示例覆盖）：

- `SyncLogger<PatternType, SinksType, ThreadSafe, Name>`、`AsyncLogger<PatternType, SinksType, Name, BufferCapacity, FullPolicy, RuntimeConfigurable=false>`；
- 管道 DSL：`sync_logger<>()` / `async_logger<>()` / `LoggerPipe`，节点 `MinLevel`/`Filter`/`FlushOn`/`FlushEvery`/`ManualPump`，Pattern 类型与旧 Sink concept；
- 旧 `Sink` concept：`write(const FormattedMsg&, const ErrorHandler&)` + `flush(const ErrorHandler&)`；可选 `sync(const ErrorHandler&)` 或无则退化为 `flush`；
- `FormattedMsg` 字段/视图、`RecordMetadataView`、`LogRecordView`、`RenderedLine`；
- `ConsoleSink`/`FileSink`/`RotatingFileSink`/legacy `JsonSink` 与原样输出行为；`JsonEventSink` 事件语义；
- 宏 `LOG_TRACE/DEBUG/INFO/WARN/ERROR`、`LOG_LIMIT_*`、`LOG_EVERY_N_*`、无参数全局 `console()`；
- `SharedBackend`/`make_backend`/`shared_logger`（旧共享后端 API）、`ink_log::echo`、`SignalHandler`。

`AsyncLogger` 第 6 个模板参数 `bool RuntimeConfigurable = false` 为源兼容默认参数；旧实例化参数不变。
**旧模板 API 不使用 A2 Universal Public Bridge**：其引擎/编译期 Sink 分发路径与原路径保持（编译探针中 old_sync/old_async 的 public bridge 与 RuntimeState 符号均为 0；旧 API 对象与运行基线保持）。

### 2.3 输出与记录语义兼容

- 默认文本 Pattern（`DefaultPattern`、`MinimalPattern`、`FullPattern`、`ThreadedPattern` 等）文本格式与长消息 `...<truncated>` 截断规则保持；
- legacy `JsonSink`：输出字段顺序/转义/写出时时间与写出线程名语义保持逐字节兼容；`JsonEventSink`：事件时间/生产者线程元数据语义保持逐字节兼容；`LogRecordView.message` 始终是 legacy body 语义（不含追加尾换行，raw-only 截断遵循 Pattern header 预算），**不是** native raw 消息；
- raw-only/rendered-only/raw+rendered/Json legacy/Json event 输出字节、颜色隔离、事件时间、生产者线程名/线程 ID、source、logger_name 在 A2 Universal Bridge enabled/disabled 下逐字节一致（0.2-2 基准与测试验证）；
- `DispatchPlan` 不可变、Sink 单 Runtime 终身绑定、`flush/flush-sync/stop/poll/Block/Drop` 语义保持；A2 在 Universal 混合桥下按 `has_rendered_sinks` 门控 line bridge flush/sync，精确保留旧 24 路径 raw-only（仅 `PublicRawBridge`）的既有 flush/sync 调用语义；
- `RotatingFileSink::Config::flush_interval`：**`> 0` 按时间间隔自动 flush；`== 0` 每次 write 后自动 flush**。0.2.0 按文档已声明语义修复了 0 值此前不自动 flush 的不一致（并覆盖同步/异步/ManualPump/flush/sync/轮转/异常恢复测试）；不实现日期/时区缓存；
- `requirements()` 只在配置阶段每 Sink 调用一次；公共热路径不查询 requirements、不逐条遍历 vector 判断 Sink 组合。

### 2.4 单头文件与模块化源码

- `src/log.hpp`：开发/模块化源码根（include 同目录 `src/*.hpp`），不是安装产物；
- 根目录 `log.hpp`：由 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 生成的**单头文件分发产物**；请勿直接编辑；
- 安装只安装根 `log.hpp` 到 `<prefix>/include/ink_log/log.hpp`；`src/` 模块化头不安装；
- 单头文件可复现（相同源码生成相同字节，发布检查脚本两次生成 `cmp`）；
- 任何对 `src/*.hpp` 的修改必须重新生成根 `log.hpp` 并运行 `scripts/verify_release.sh`。

## 3. 宏与编译配置

| 名称 | 状态 | 语义/取值 |
| --- | --- | --- |
| `INK_LOG_ACTIVE_LEVEL` | 公开编译配置 | 默认 `0`（全部等级）；取值 0..4：trace=0..error=4；被裁剪等级在调用点消失且不求值参数 |
| `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE` | 0.2 内部回滚开关（非新公开 API） | 默认 `1`：公开 Runtime 使用 Universal Public Bridge，`EngineVariant` 8 个（Default/Minimal × async/sync × meta on/off），Sink 组合由配置期 `DispatchPlan.runtime_flags` 决定；`0`：恢复原 24 变体路径与原 Sink 组合引擎选择；旧模板 API 始终不走该桥 |
| `INK_LOG_ENABLE_TLS_MRU_FASTPATH` | 0.2 内部回滚开关（非新公开 API） | 默认 `1`：`AsyncLoggerCore` 每线程 TLS 增加 16B 静态 MRU 快速槽 `(last_core_id, last_ctx)`，命中先于 vector 扫描；`0`：完整回退原 thread_local vector 线性扫描；无堆分配/锁/shared_ptr，不改变所有权/帧布局 |
| `INK_LOG_ENABLE_LEGACY_RAW_SKIP` | 内部回滚开关（非新公开 API） | 默认 `1`；置 `0` 关闭 legacy raw-only Pattern skip，回到完整 Pattern，验证回滚路径用；Universal Bridge 下由配置期 `allow_legacy_raw_only_skip` 读取 |
| `INK_LOG_ASYNC_FORMAT_MODE` | 内部基准实验宏 | 默认 `2`（生产）；0/1/3/4 仅用于 `bench/11` 对照，不属于公开 API |
| `INK_LOG_ASYNC_TEST_HOOKS` | 仅测试编译 | 仅测试目标启用（包含 `on_pattern_format_collect`、`on_backend_thread_start` 等测试钩子）；正式发布单头/预处理必须不出现任何 hook 符号 |
| `INK_LOG_TEST_FORCED_FALLBACK` | 仅测试编译 | 仅 `25_spsc_fallback_test` 包装 `shm_open` 失败回退验证 |

C++ 标准要求：**C++23**（`CMAKE_CXX_STANDARD 23`、`CXX_STANDARD_REQUIRED ON`、`CXX_EXTENSIONS OFF`；导出 target 带 `cxx_std_23`）。不使用 GNU 扩展作为公开 API 前提；Linux 线程库通过 `Threads::Threads` 传递。

## 4. 平台与工具链验证状态

| 环境 | 状态 | 说明 |
| --- | --- | --- |
| Linux x86_64 + GCC 16.2.1 (libstdc++) + C++23（本机） | **完整实测** | 0.3-4：更新后 `ci_check.sh` 覆盖 Release/Debug 各 45/45 CTest（`ctest --no-tests=error`）、示例 13–22、安装/独立消费者、单头文件只读新鲜度检查、固定 Catch2 v3.8.1（隔离系统 Catch2 后 tests ON/OFF 均验证）；另 ASan+UBSan/TSan 各 45/45、39 enabled/disabled + 40/42/43 + 回滚目标 50 轮、17 100 轮、`flush_interval=0` 测试；修复 MSVC `/Zc:preprocessor` 配置后重新配置/构建/CTest 仍 Release/Debug/ASan+UBSan/TSan 各 45/45；见 `docs/STEP15-0.3-4-RESULT.md` |
| Linux x86_64 + Clang 23.1.7 + libstdc++ + C++23（本机） | **完整实测** | 0.3-4：更新后 `ci_check.sh` 覆盖 Release/Debug 各 45/45 CTest、示例 13–22、安装/消费者、单头文件、固定 Catch2、平台/回滚探针；ASan+UBSan/TSan 各 45/45（测试分配器替换在 sanitizer 下按既有策略 SKIP）；MSVC 配置修复后重新配置/构建/CTest 仍四套各 45/45；见 `docs/STEP15-0.3-4-RESULT.md` |
| GitHub Actions Ubuntu GCC 15.2.0（libstdc++）/ Ubuntu Clang 21.1.8（libstdc++）/ Ubuntu GCC sanitizers | **真实 runner 首轮通过** | `ubuntu-gcc` Release/Debug 各 45/45 CTest、示例 13–22、单头文件、安装/消费者、平台探针通过；`ubuntu-clang` 同上通过；`ubuntu-gcc-sanitizers` ASan+UBSan 45/45、TSan 45/45；用户提供结果（无 run URL/revision）；见 `docs/STEP15-0.3-4-RESULT.md` §2.3.2 |
| Linux x86_64 + Clang + libc++ | **未验证/工具链能力不足（不计通过）** | 本机 Clang 23.1.7 缺 libc++ C++23 头/库（能力探针 code=21 `missing-stdlib-or-compiler-support`）；真实 Ubuntu runner Clang 21.1.8 + libc++ 返回 code=22 `missing-chrono-tzdb-api-current_zone`，正式构建/测试/安装被跳过；workflow 已输出 `::warning` + `GITHUB_STEP_SUMMARY`“NOT VERIFIED”，不得写成 libc++ 通过 |
| Windows / MSVC | **真实 runner 首轮失败；已修复配置，待重跑** | GitHub `windows-msvc`（MSVC 19.52.37032）：configure 与 Catch2 v3.8.1 准备正常；Release 构建到 `examples/1_quick_start.cpp` 因 MSVC 旧预处理器不支持 `__VA_OPT__` 失败（`C5109`/`C2146`/`C2672`/`C3861`），未进入 CTest/Debug/安装/探针。已在 `ink_log::ink_log` 增加 `$<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>` INTERFACE 选项（测试/示例/安装消费者自动继承；手写 `cl` 编译需自行加）；本地安装导出/消费者/回归另验证，Windows runner 尚未重跑，所有 Windows 运行时/映射/控制台/线程名仍待实测 |
| macOS / AppleClang + libc++ | **未实测（runner 取消，无任何步骤执行）** | GitHub `macos-appleclang` 首轮等待 hosted runner 约 15 分钟后因容量限制 cancelled，零步骤/无产物；静态审计非 Linux POSIX `mmap`/`munmap`、`fsync`/`fileno`/`isatty`、`pthread_setname_np` API 差异（当前仅 Linux 调用，macOS 仅 TLS 线程名）、POSIX `process_id()`、chrono tzdb/format 能力；需重跑 |
| ARM/其他架构 | **未实测** | 无交叉编译器/实机；无平台特定 SIMD 依赖假设未验证 |

构建/测试依赖边界（0.3-4）：Catch2 v3.8.1 仅在 `INK_LOG_BUILD_TEST=ON` 时通过 `INK_LOG_FETCH_CATCH2=ON`/`INK_LOG_CATCH2_SOURCE_DIR` 或系统 `find_package(Catch2 3 REQUIRED)` 使用；默认库用户、仅安装、独立 `find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者不查找/下载 Catch2，安装导出不引用 Catch2。`log.hpp` 由 `scripts/check_single_header.py` 在配置前只读生成两次并逐字节比较仓库文件（固定 UTF-8/LF；`.gitattributes` 固定换行策略），过期头文件直接失败并打印更新命令。MSVC 消费者：通过 `ink_log::ink_log` 自动获得 `/Zc:preprocessor`；不通过 CMake 直接调用 `cl` 时需手动提供该选项（`src/macros.hpp` 的 `__VA_OPT__` 日志宏依赖标准预处理器）。
**事实边界**：当前完整验证在 Linux x86_64（本机 GCC 16.2.1/Clang 23.1.7 + libstdc++；CI G++ 15.2.0/Clang 21.1.8 + libstdc++ 及 G++ sanitizer）；真实 CI 首轮 Windows/MSVC 失败（修复待重跑），macOS 无 runner 结果，Clang+libc++ 能力不足未验证，ARM 未实测；除上述实测/探针外不要宣称平台验证通过。`17_pipeline_test` 使用 `INK_LOG_ASYNC_TEST_HOOKS` 下的 `on_backend_thread_start` 钩子（物化前 0、首次使用后 1），删除 `/proc/self/task` 统计；TSan 全量套件（含 17）必须全部通过，不再排除该测试。

## 5. 已知行为/成本与未实现项

### 已实现并测试（0.2.0）
- 公开 Runtime/Logger、Sink 工厂与旧模板/管道 API 互通；Runtime/Logger 生命周期、SinkConfig 所有权/单 Runtime 终身绑定、事务回滚；
- 8 EngineVariant A2 Universal Public Bridge（默认开启），配置期不可变 `DispatchPlan.runtime_flags`，raw-only skip 在 Universal 下 `pattern_calls()==0`，旧 API 不走桥；回滚宏 `=0` 可恢复 24 变体；
- D1 TLS MRU 快速槽（默认开启）：16B 静态 TLS，无锁/无新分配/shared_ptr，`core_id` 单调防旧 Core 悬空命中；回滚宏 `=0` 恢复线性扫描；
- raw/rendered/mixed 组合、raw-only 安全 skip 与回退、事件元数据；Json legacy/event 语义与逐字节兼容；
- `flush()`（用户态缓冲刷新）与 `sync()`（Sink sync/持久化）语义区分、ManualPump、stop/poll/Block/Drop；
- `RotatingFileSink::Config::flush_interval == 0` 每次 write 后自动 flush、`>0` 按间隔自动 flush（同步/异步/ManualPump/flush/sync/轮转/异常恢复可见性测试覆盖）；
- 单头文件安装/导出/消费探测；正式预处理测试钩子符号 0；
- 0.3-4 可复现构建：只读单头文件新鲜度检查（含过期负向测试）、固定 Catch2 v3.8.1 准备脚本/CMake FetchContent 隔离（tests OFF/ON 均验证）、平台临时目录唯一子路径迁移（test/examples 无硬编码 `/tmp/`）、独立能力探针（区分缺工具链/缺 stdlib format/缺 chrono tzdb/运行时缺 tzdata）、Linux GCC/Clang libstdc++ 完整 CI 本地及真实 Ubuntu runner 通过；真实 CI Windows/MSVC 首轮失败已加 `/Zc:preprocessor` 修复待重跑、macOS runner 取消未实测、Clang+libc++ 能力不足 code=22 未验证。

### 已接受成本
- 公开 API 相对旧 API 的每条约 **+8–20ns** 前端/同步包装开销，稳态零分配；`sync()` 控制路径多约 1–2µs；Runtime 构造约 16–17µs/11 次一次性分配；Logger 句柄约 60ns、0 alloc；
- A2 后公开 Runtime TU 仍大于单旧 API：公开 async `.o` 598,632B / 最小可执行 340,296B / 编译约 4.8–5.5s vs 旧 async 303,104B / 197,944B / 约 3.5–3.7s；公开 sync 546,240B / 313,272B / 约 4.8–5.2s vs 旧 sync 249,144B / 167,320B / 约 3.1–3.7s（约 1.4–1.5× 编译、2.0–2.2× 对象、1.7–1.9× 可执行）；相对 24 变体已降约 67% 对象/58% 可执行；回滚宏 0 恢复 public_async 1,804,472B/818,376B、public_sync 1,663,032B/753,208B；旧 API 不使用桥（old_sync 249,144B / old_async 303,104B，无 bridge/RuntimeState 符号）；
- 同步 >1024B 长消息保留既有探测+回退 `std::format`/`std::vformat` 的分配（8KiB/64KiB 旧/新均 1 alloc/msg 既有行为）与二次格式化语义；
- RotatingFileSink 每条日期/时区转换成本（当前保持语义，未实现日期缓存）；
- D1 新增 16B/线程/模板静态 TLS 快速槽；长命线程跨多 Core/Runtime 的 `entries` vector 残留仍只随线程退出释放（靠单调 `core_id` 防误命中；D2 仅保留设计）；
- Windows/macOS/其他平台与 Clang+libc++ 未完整实测的成本/风险边界同第 4 节。

### 尚未实现（明确未承诺）
- `LogRecordView.raw_message` / native raw 语义 / 任意 Pattern 的 Pattern-free raw（含无/多 Message、Message 后字段、自定义 Field 等仍保守回退完整 Pattern）；
- 运行中动态 Sink 增删/替换、版本化 DispatchPlan（需新建 Runtime）；
- RotatingFileSink 日期/时区缓存（0.2 不实现，仅保留设计与基准）；
- 同步长消息单遍/增长缓冲优化（会改变 formatter 调用次数/异常等语义，0.2 不实现）；
- 新复杂批处理 DSL、跨进程日志消费者、原生 Windows/macOS 全面平台实现与实测；
- 长消息独立拥有路径/可增长公开输出语义（现保持 1024B 截断策略）；
- `std::println`/`writev`/`ofstream` 生产替代（无稳定全面收益证据，不采用）；
- 实验格式化模式清理/长命 TLS 淘汰（D2）等独立设计/评审（见 0.2-3/Step11 后续文档，未实施）。
