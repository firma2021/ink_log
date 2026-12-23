# ink_log Step 10 发布检查清单

状态：Step 10 发布前收尾、文档、打包与最终验证清单。本阶段不增加日志功能，不实现 native raw_message、动态 Sink、版本化 DispatchPlan 或新复杂性能优化。

## 1. 发布结构审计

| 项目 | 现状/修复 | 状态 |
| --- | --- | --- |
| 项目名统一 `ink_log` | CMake `project(ink_log ...)`、CMake target `ink_log`/alias `ink_log::ink_log`、安装 export `ink_logTargets.cmake`、Config `ink_logConfig.cmake`、单头安装目录 `include/ink_log`、文档/README/CHANGELOG 统一 | 完成 |
| 版本号唯一定义 | 唯一来源 `CMakeLists.txt` 的 `project(VERSION 0.1.0)`；`INK_LOG_VERSION` 派生；ConfigVersion 由其生成（`SameMinorVersion`）；README/CHANGELOG/兼容文档引用 0.1.0 | 完成 |
| CMake 目标/安装/导出一致 | INTERFACE target `ink_log` + alias；`install(TARGETS ink_log EXPORT ink_logTargets)`；`install(EXPORT ... NAMESPACE ink_log:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ink_log)`；Config/ConfigVersion 安装同目录 | 完成 |
| 头文件安装路径 | 根 `log.hpp` 安装到 `<prefix>/include/ink_log/log.hpp`；导出 target `INSTALL_INTERFACE` include 为 `${CMAKE_INSTALL_INCLUDEDIR}`；不安装 `src/` 模块化内部头 | 完成 |
| `src/log.hpp` 与根 `log.hpp` 职责 | 文档明确：`src/log.hpp` 模块化源码根；根 `log.hpp` 由 `amalgamate.py` 生成单头文件分发产物；构建树额外生成 `<build>/include/ink_log/log.hpp` 供 `<ink_log/log.hpp>` 编译测试 | 完成 |
| 单头文件生成命令/依赖 | `python3 amalgamate.py src/log.hpp -o log.hpp --force`；发布脚本两次生成并 `cmp`、记录大小/SHA-256；源码修改必须重新生成 | 完成 |
| 可选目标不被默认库使用者强制构建 | `INK_LOG_BUILD_TEST`/`INK_LOG_BUILD_EXAMPLES`/`INK_LOG_BUILD_BENCH`/`INK_LOG_BUILD_REFERENCE` 默认全部 OFF；无论独立配置或作为 `add_subdirectory` 子项目都不会强制构建测试/示例/基准；`find_package(Catch2)` 仅在 `INK_LOG_BUILD_TEST=ON` 内执行 | 完成（独立/子项目默认关闭已配置验证） |
| C++ 标准明确 | `CMAKE_CXX_STANDARD 23`、`CXX_STANDARD_REQUIRED ON`、`CXX_EXTENSIONS OFF`；`target_compile_features(ink_log INTERFACE cxx_std_23)` | 完成 |
| 依赖/平台条件说明 | Unix `Threads::Threads`；Config `find_dependency(Threads)`；README/COMPATIBILITY 说明无第三方运行时依赖、Catch2 仅单测、外部 benchmark 可选 | 完成 |
| LICENSE/README/变更/版本兼容 | 新增 `LICENSE`（MIT）、`README.md`（公开 API/安装/限制/成本）、`CHANGELOG.md`、`docs/COMPATIBILITY.md`；旧 `readme.md` 归档为 `docs/LEGACY-DESIGN-NOTES.md` 并标注历史说明 | 完成 |
| 安装/导出最小配置 | 新增 `cmake/ink_logConfig.cmake.in` 与安装规则；发布脚本 `cmake --install` 暂存安装 + 安装后 `<ink_log/log.hpp>` 探针 + `find_package(ink_log CONFIG REQUIRED)` 消费者构建/运行 | 完成 |

## 2. 公开 API 文档覆盖检查（见根目录 `README.md`）

- [x] `ink_log::sync()` / `ink_log::async()` 签名、重载、默认 Sink/选项
- [x] `Runtime` 与 `Logger` 职责、非复制 Runtime、共享状态
- [x] Logger 复制（共享）、移动（源无效）、析构（不停止共享；最后引用析构停止）语义
- [x] Runtime 析构、显式 `stop()`、`flush()`、`sync()`、`poll()`、`initialized()`、`queue_capacity()`
- [x] `flush()` 与 `sync()` 区别（用户态刷新 vs flush + fsync/_commit；自定义 RuntimeSink 默认 sync 退化 flush）
- [x] Console、File、RotatingFile、Json（legacy）、JsonEvent（event）Sink 工厂、模式、时间/线程语义与转义
- [x] `SinkConfig` 拥有型值语义、移动后为空、复制共享、`RuntimeSink` 实例终身唯一 Runtime 绑定、事务回滚、不可动态增删
- [x] `RuntimeSink::requirements()` 配置期仅调用一次及字段语义；`LogRecordView`/`RenderedLine` 非拥有视图生命周期
- [x] raw-only、rendered-only、mixed 组合、安全 raw-only skip / unsafe 回退、mixed 单次 Pattern 渲染
- [x] 默认级别 `info`、默认队列 256KiB/生产者线程、默认 `Overflow::drop` / `Block` 行为、默认 `Polling::balanced`、默认 Pattern、默认 `manual_pump=false`、`flush_on/every` 默认关闭
- [x] ManualPump 使用方式与 `poll()/flush()/sync()/stop()`
- [x] 旧模板 API 兼容范围（SyncLogger/AsyncLogger/管道/旧 Sink/FormattedMsg/宏/Global console/SharedBackend 等）
- [x] 长消息 1024B 截断规则、`...<truncated>` marker、header 预算、raw legacy body 限制
- [x] 同步长消息既有分配行为（>1024B 宏探测+回退、旧/新 API 1 alloc/msg 等）
- [x] 公开 API 相对旧 API 的运行时开销与 24 EngineVariant 编译/对象/二进制约 2× / 4–6× 成本（引用 Step09 实测并标为已接受成本）
- [x] 当前完整验证只在 Linux x86_64 + GCC 16.2.1 的事实；Clang/libc++/Windows/macOS 未实测边界
- [x] 明确区分：已实现并测试 / 已接受成本 / 尚未实现 / 未来可选工作（README 第 3.11–4 节、COMPATIBILITY 第 5 节）

## 3. 示例与编译验证

新增示例（`examples/CMakeLists.txt` 登记，均使用当前真实公开 API，`#include <ink_log/log.hpp>`）：

| 示例 | 覆盖要求 |
| --- | --- |
| `13_public_sync.cpp` | 最小同步日志（公开 `ink_log::sync` + `console()` + 宏/无宏） |
| `14_public_async.cpp` | 最小异步日志（公开 `ink_log::async` + 后台线程） |
| `15_runtime_multi_logger.cpp` | 显式 `Runtime` 与多个 `Logger` 共享后端，flush/sync/stop |
| `16_multi_sink.cpp` | 文件 `FileSink` 与控制台 `ConsoleSink` 多 Sink |
| `17_json_event_sink.cpp` | `JsonEventSink` 事件语义与转义 |
| `18_manual_pump.cpp` | ManualPump `poll()` 排空 + flush/sync/stop |
| `19_flush_sync_stop.cpp` | `flush()`/`sync()`/`stop()` 区别与 Logger 复制共享停止 |
| `20_public_api_probe.cpp` | 安装公开头 `<ink_log/log.hpp>` 下旧模板 API + 管道 API + 新 Runtime/Logger API + 单头文件 API 探针 |

- 既有示例 1–12（旧管道/旧模板/echo）全部保留并编译通过；无已删除或不存在 API。
- 新增公开 API 编译测试 `test/41_public_api_compile_test.cpp`（CMake/Ctest `ink_log.41_public_api_compile_test`），只包含 `<ink_log/log.hpp>`，验证旧 `SyncLogger`/`AsyncLogger`/`sync_logger` 管道、公开 `Runtime`/`Logger`/mixed Sink/工厂函数、Logger 复制/移动/停止后 no-op。
- 发布脚本额外执行安装后 `<ink_log/log.hpp>` 编译运行探针和 `find_package` 消费者探针。

## 4. 发布检查入口

- `scripts/verify_release.sh`（可执行，项目根目录由脚本位置推导，默认 `build/step10-release-check`，可用 `INK_LOG_BUILD_ROOT` 覆盖）。覆盖：
  - [x] 单头文件两次生成 + `cmp` + SHA-256/大小
  - [x] 正式预处理测试钩子符号全 0
  - [x] Release / Debug / ASan+UBSan / TSan 全量构建与 CTest；TSan 全量包含 17_pipeline_test（已改用 `on_backend_thread_start` 测试钩子统计后端线程，不依赖 `/proc/self/task`，不排除 17）
  - [x] 示例构建 + 13–20 新示例运行
  - [x] 模块化头独立 TU 编译/运行
  - [x] 暂存安装 + 安装后公开头探针 + `find_package` 消费者
  - [x] 测试 39 enabled/disabled 与 40 各连续 50 轮；17_pipeline_test 连续 100 轮
  - [x] 若可用则 Clang 编译/运行探针；libc++ 无头文件记录未实测
- 本机需至少运行两次并保存日志；不依赖未声明本机绝对路径。

## 5. 跨平台准备

已做静态修复/检查（**Windows/MSVC、macOS、Clang+libc++ 未实机验证**）：

- Windows I/O：`stream_io.hpp` 已有 `_fwrite_nolock`/`_fflush_nolock`/`_commit`/`_fileno` 分支与 `<io.h>`；`console_sink.hpp` 修正 `_isatty`/`_fileno` 使用；Linux/POSIX `isatty/fileno` 扩展到 unix/Apple。
- Windows macro/线程：`time.hpp`/`memory.hpp` 增加 `NOMINMAX`/`WIN32_LEAN_AND_MEAN`；`time.hpp` Windows thread name 动态解析 `SetThreadDescription`（UTF-8→UTF-16，不可用则保留 TLS 名）；thread_id/数字 ID 继续走 `std::thread::id` 字符串/hash 回退；`process_id` 保持 `_getpid()`。
- Windows memory mapping：修复 `mapping_handle` 赋值/移动转移/析构关闭所有权、`CreateFileMappingW` 64 位大小拆分、保留区未释放前映射与失败清理。
- POSIX 回退：非 Linux POSIX 新增匿名 `mmap` 单映射非镜像回退（`mirrored=false`，析构 `munmap`；`MAP_ANONYMOUS`/`MAP_ANON` 条件）；`fsync`/`unistd.h` 路径保留；`SetThreadDescription`/pthread name 不可用平台降级。
- Clang/libc++：本机 `clang++` 23.1.7 可用（libstdc++），发布脚本执行公开头编译/运行探针并通过；`src/log.hpp`/根 `log.hpp` 语法探针通过；libc++ 头文件当前环境不可用，记录 NOT TESTED；未跑 Clang 全量 sanitizer/CTest。
- 未实测清单：Windows/MSVC、macOS、Clang+libc++、ARM/其他架构；报告中不得写成平台验证通过。

## 6. 可选性能项处理（仅评估，不改生产代码）

| 项 | Step 10 处置 |
| --- | --- |
| 24 EngineVariant 编译体积 | 保留；Step09 已量化约 2× 编译、4–6× 最小对象/可执行；记录为已接受成本与未来优化候选 |
| RotatingFileSink 日期/时区缓存 | 保留当前每写转换语义；基准成本已记录；涉及时区/DST/轮转语义，不在收尾阶段修改 |
| 同步长消息探测+回退重复格式化 | 保留既有 1024B 截断/回退行为；未改变分配/异常语义；列入后续路线 |
| 长命线程多 Core TLS 缓存淘汰 | 保留当前 core_id 校验 + 线程退出释放；清理协议需独立设计与基准，不新增 TLS/锁 |
| 删除实验格式化模式 | `INK_LOG_ASYNC_FORMAT_MODE` 非默认、非公开；保留供 `bench/11` 对照并记录为内部实验/后续整理项 |

## 7. 最终验证门禁

- [x] Release 全量 CTest
- [x] Debug 全量 CTest
- [x] ASan+UBSan 全量 CTest
- [x] TSan 全量 CTest（40/40，含 17_pipeline_test，不再排除）
- [x] 示例构建（1–20）+ Step 10 新示例运行
- [x] 模块化头编译/运行
- [x] 单头文件两次生成 + `cmp`
- [x] 关键测试 39 enabled/disabled 与 40 各连续 50 轮；17_pipeline_test 连续 100 轮（Release 与 TSan）
- [x] 公开 API 编译测试（CTest 41 + 安装后公开头探针 + find_package 消费者）
- [x] 发布检查脚本至少两次（原始日志见 `docs/STEP10-RESULT.md`）
- [x] 正式预处理测试钩子符号 0
