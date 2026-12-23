# ink_log Step 10 实施报告：发布前收尾、文档、打包与最终验证

状态：**基本完成（0.1.0 发布候选冻结）**。本阶段未增加日志功能，未实现 native `raw_message`、动态 Sink、版本化 DispatchPlan 或新复杂性能优化；完成发布结构/安装导出、公开 API 文档、Step 10 示例与公开 API 编译测试、可重复发布检查脚本、明显可移植性静态修复，以及 Release/Debug/ASan+UBSan/TSan/示例/模块化/单头文件/安装消费者/测试 39&40 各 50 轮的最终验证。发布检查脚本连续两次完整通过。

## 1. 实际修改与新增文件

### 1.1 构建、安装与导出

- **`CMakeLists.txt`**
  - 保持项目名 `ink_log`，版本唯一来源 `project(ink_log VERSION 0.1.0)`；`INK_LOG_VERSION` 派生；
  - 加入 `GNUInstallDirs`、`CMakePackageConfigHelpers`；导出 `ink_log::ink_log`；
  - 公开构建树 include：根目录（兼容 `#include "log.hpp"`）+ `<build>/include/ink_log/log.hpp`（由根 `log.hpp` 配置期复制，支持 `#include <ink_log/log.hpp>`）；安装树 include：`${CMAKE_INSTALL_INCLUDEDIR}`，安装头到 `<prefix>/include/ink_log/log.hpp`；
  - `target_compile_features(ink_log INTERFACE cxx_std_23)`，明确 C++23 要求；Unix 链接 `Threads::Threads`；
  - 所有可选目标（`INK_LOG_BUILD_TEST`/`EXAMPLES`/`BENCH`/`REFERENCE`）默认 **OFF**；独立配置及 `add_subdirectory` 子项目均不强制构建测试/示例/benchmark；`find_package(Catch2)` 仅 `INK_LOG_BUILD_TEST=ON` 内；
  - `install(TARGETS ink_log EXPORT ink_logTargets)`、`install(EXPORT ... NAMESPACE ink_log:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ink_log)`、Config/ConfigVersion（`SameMinorVersion`）、LICENSE/README/CHANGELOG 安装到 `${CMAKE_INSTALL_DATAROOTDIR}/doc/ink_log`。
- **`cmake/ink_logConfig.cmake.in`**（新增）：`@PACKAGE_INIT@` + Unix `find_dependency(Threads)` + include `ink_logTargets.cmake` + `check_required_components`。
- **`scripts/verify_release.sh`**（新增，可执行）：项目根目录由脚本位置推导、默认 `build/step10-release-check`、支持 `INK_LOG_BUILD_ROOT` 覆盖；不依赖未声明本机路径。
- **`LICENSE`**（新增）：项目原先无 LICENSE；本发布候选采用 **MIT License**（Copyright 2026 ink_log contributors）。如组织有既定许可证，发布前仅需替换该文件而不影响代码/构建。
- **`.amalgamate/log.hpp.manifest`**：随单头文件重新生成自动更新。

### 1.2 文档

- **`README.md`**（新增，替代旧的 `readme.md` 作为当前公开文档）：安装/CMake 选项/单头文件职责、快速开始、完整公开 API 文档（覆盖所有 Step 10 要求条目）、raw/rendered/mixed、SinkConfig 绑定、长消息与同步长消息既有分配、性能/编译开销、平台验证边界、已实现/已接受成本/未实现/未来可选工作、贡献与发布验证。
- **`docs/LEGACY-DESIGN-NOTES.md`**：将旧 `readme.md` 归档并顶部加说明（早期设计笔记，部分结论已被当前实现取代，以 `README.md`/`docs/COMPATIBILITY.md` 为准）。
- **`docs/COMPATIBILITY.md`**（新增）：版本号/包版本策略、推荐公开 API 与旧 API 兼容范围、输出/记录语义兼容、`src/log.hpp` vs 根 `log.hpp`、宏与编译配置表、平台/工具链验证矩阵（实测/探针/未实测）、实现/成本/未实现/未来项。
- **`CHANGELOG.md`**（新增）：0.1.0 初始版本记录（能力、修复/兼容、已知边界、未实现项）。
- **`docs/STEP10-RELEASE-CHECKLIST.md`**、**`docs/STEP10-DEEPSEEK-PROMPT.md`**、**`docs/STEP10-RESULT.md`**（本文件）。

### 1.3 示例与测试

- 新增公开 API 示例（`examples/`，CMake 登记；均使用当前真实 API、`#include <ink_log/log.hpp>`）：
  - `13_public_sync.cpp`：最小同步日志（`ink_log::sync` + `console()` + 宏/无宏）；
  - `14_public_async.cpp`：最小异步日志（`ink_log::async` + 默认后台线程）；
  - `15_runtime_multi_logger.cpp`：显式 `Runtime` + 多个 `Logger` 共享后端，以及 flush/sync/stop；
  - `16_multi_sink.cpp`：文件 `FileSink` + 控制台 `ConsoleSink` 多 Sink；
  - `17_json_event_sink.cpp`：`JsonEventSink` 事件语义与转义；
  - `18_manual_pump.cpp`：ManualPump `poll()` 排空 + flush/sync/stop；
  - `19_flush_sync_stop.cpp`：flush/sync/stop 区别、Logger 复制共享与 stop 后 no-op；
  - `20_public_api_probe.cpp`：安装公开头 `<ink_log/log.hpp>` 探针，覆盖旧模板 API（`SyncLogger`/`AsyncLogger`/`sync_logger` 管道）+ 新 Runtime/Logger/工厂 API + 单头文件 API。
- **`examples/CMakeLists.txt`**：登记 13–20；保留原有 1–12（全部编译通过，无废弃/不存在调用）。
- **`test/41_public_api_compile_test.cpp`**（新增，Ctest `ink_log.41_public_api_compile_test`，2 cases / 16 assertions）与 **`test/CMakeLists.txt`**：只包含 `<ink_log/log.hpp>`，验证旧模板/管道、公开 Runtime/Logger mixed Sink、sync/async 工厂、停止后 no-op、Logger 复制/移动。
- CTest 总数由 39 增至 **40**。

### 1.4 可移植性静态修复（Windows/macOS/Clang 相关）

> 说明：以下为静态检查/条件编译修复；当前环境只有 Linux x86_64 + GCC 16.2.1（及 Clang 23.1.7 + libstdc++ 探针），**Windows/MSVC、macOS、Clang+libc++ 均未实测**。

- **`src/memory.hpp`**：
  - `NOMINMAX`/`WIN32_LEAN_AND_MEAN` 后包含 `<windows.h>`，避免 Windows `min/max` 宏污染后继头文件；
  - Windows 修复 `mapping_handle` 赋值、移动构造/赋值转移与析构 `CloseHandle`；`CreateFileMappingW` 拆分 64 位大小；保留 `VirtualAlloc` 的 2× 保留区并在映射失败时释放、映射完成前不提前 `VirtualFree`；析构 unmaps + `VirtualFree`；
  - 非 Linux POSIX（`__unix__`/`__APPLE__`）新增匿名 `mmap` 单映射非镜像回退（`mirrored=false`，`MAP_ANONYMOUS`/`MAP_ANON` 条件），析构 `munmap`；不支持平台抛明确异常而不是静默返回空映射。
- **`src/time.hpp`**：
  - Windows 下在 `NOMINMAX`/`WIN32_LEAN_AND_MEAN` 后包含 `<windows.h>`；
  - `set_thread_name` 增加 Windows 分支：UTF-8→UTF-16 后动态解析 `kernel32!SetThreadDescription`（Windows 10 1607+）尽力同步 OS 线程名；GetProcAddress 不可用时静默仅保留 TLS 缓冲；Linux 保留 `pthread_setname_np`；线程 ID/数值 ID 的 Linux `gettid` 与 Windows/非 Linux 回退（`std::thread::id` 字符串/哈希）保持；
  - Windows `_getpid()` / `<process.h>` 保留。
- **`src/console_sink.hpp`**：`isatty`/`fileno` 条件扩展为 Windows `_isatty(_fileno(fp))` 与 Unix/Apple `isatty(fileno(fp))`；非支持平台返回 false。
- **`src/stream_io.hpp`（已核对，保留现有分支）**：Linux/glibc `fwrite_unlocked`/`fflush_unlocked`，Windows `_fwrite_nolock`/`_fflush_nolock`/`_commit`/`_fileno`（`<io.h>`），Unix/Apple `fsync`/`fileno`，其他平台 `fwrite`/`fflush` 回退；短写循环/`ferror`/`clearerr`/`errno`/错误回调保留；`flush` 与 `sync` 持久化分离保留。
- **`log.hpp`**：重新生成以包含上述源码修改（最终 30 文件、362,276B、sha256 `30bf1b9fea7724b20ee13a41a064e2d56a522936a26f5f253e3f7ed014f65b48`）；发布脚本两次生成 `cmp` 一致。
- **后续测试钩子修复（Step 10 收尾修订）**：
  - `src/memory.hpp`：仅在 `INK_LOG_ASYNC_TEST_HOOKS` 下新增 `ink_log_test_hook::on_backend_thread_start`（与既有测试钩子同机制）；正式预处理结果无该符号。
  - `src/async_core.hpp`：`AsyncLoggerCore::consume_loop()` 入口触发一次 `on_backend_thread_start`（仅测试宏编译；生产构建无额外代码）。
  - `test/17_pipeline_test.cpp`：惰性物化测试改用 `on_backend_thread_start` 统计真正启动的后台线程：物化前 `== 0`，首次真正使用并 flush 后 `== 1`（严格等于 1，未放宽为 `>=`，额外线程会失败）；删除 `/proc/self/task` 遍历与 `<filesystem>` 依赖，测试不再限制 Linux；RAII hook guard 测试结束清除指针并重置计数。
  - `test/CMakeLists.txt`：为 `17_pipeline_test` 添加 `INK_LOG_ASYNC_TEST_HOOKS` 编译定义与超时。
  - `scripts/verify_release.sh`：TSan 全量必须 40/40 通过、移除排除 17 的兜底分支；预处理钩子检查加入 `on_backend_thread_start`（共 10 项）；增加 `17_pipeline_test` 连续 100 轮。

### 1.5 未修改的功能/性能实现

- 未新增日志功能；未实现 native `raw_message`、动态 Sink、版本化 DispatchPlan；
- 未改 24 EngineVariant、Rotating 日期缓存、同步长消息回退重复格式化、TLS 淘汰、实验 `INK_LOG_ASYNC_FORMAT_MODE` 分支（仅评估记录，见第 7 节）。

## 2. 发布目录与安装方式

### 2.1 安装方式

```bash
# 构建并安装（测试/示例默认 OFF，需要时显式 ON）
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DINK_LOG_BUILD_TEST=OFF -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build build/release --parallel
cmake --install build/release --prefix /opt/ink_log
```

安装后目录（发布脚本已实际 `cmake --install` 验证到 `build/step10-release-check/stage`）：

```text
<prefix>/include/ink_log/log.hpp
<prefix>/lib/cmake/ink_log/ink_logConfig.cmake
<prefix>/lib/cmake/ink_log/ink_logConfigVersion.cmake
<prefix>/lib/cmake/ink_log/ink_logTargets.cmake
<prefix>/share/doc/ink_log/LICENSE
<prefix>/share/doc/ink_log/README.md
<prefix>/share/doc/ink_log/CHANGELOG.md
```

消费方式：

```cmake
find_package(ink_log CONFIG REQUIRED)          # 版本请求如 find_package(ink_log 0.1 CONFIG REQUIRED) 已验证
target_link_libraries(app PRIVATE ink_log::ink_log)
```

```cpp
#include <ink_log/log.hpp>
```

或手动编译 `g++ -std=c++23 -O2 -I<prefix>/include app.cpp -pthread`。导出 target 已包含 `cxx_std_23` 与 Unix `Threads::Threads`；发布脚本实际完成安装后 `<ink_log/log.hpp>` 编译运行探针，以及 `find_package` 消费者项目配置/构建/运行探针。`find_package(ink_log 0.1 CONFIG REQUIRED)` 版本请求探针输出 `ink_log version=0.1.0`。

### 2.2 源码树职责

- `src/log.hpp`：模块化源码根（`src/*.hpp`），不安装；
- 根 `log.hpp`：`python3 amalgamate.py src/log.hpp -o log.hpp --force` 生成单头文件分发产物；
- `<build>/include/ink_log/log.hpp`：CMake 配置时复制根 `log.hpp`，用于构建树公开头编译测试/示例；
- 安装树：仅单头文件 `include/ink_log/log.hpp`。

### 2.3 版本与兼容策略

- 版本号唯一来源：`CMakeLists.txt` `project(ink_log VERSION 0.1.0)`；ConfigVersion 由其生成，`SameMinorVersion`；
- 0.1.0 为预 1.0 发布候选：推荐公开 API 与旧模板/管道 API 保持 0.1.x 源兼容；不承诺内部实现/内部宏/跨编译器 ABI（header-only 随编译器构建）；
- 旧 API 兼容范围、`LogRecordView.message` legacy 语义、legacy `JsonSink`/`JsonEventSink` 输出与事件语义、宏/内部开关表见 `docs/COMPATIBILITY.md`；
- 详细兼容/约束见 `README.md` 第 3–4 节与 `docs/COMPATIBILITY.md`。

## 3. 公开 API 示例（实际可编译）

以下示例均已由 CMake 构建并在发布脚本中运行（13–20）：

```cpp
// examples/13_public_sync.cpp 核心
auto log = ink_log::sync("minimal-sync", {ink_log::console()},
                         ink_log::SyncOptions {.level = LogLevel::info,
                                               .pattern = ink_log::PatternPreset::minimal_pattern});
LOG_INFO(log, "minimal sync log: {}", 42);
log.info("method-style API: {}", "hello");
log.flush();
```

```cpp
// examples/15_runtime_multi_logger.cpp 核心
ink_log::AsyncOptions options {}; // 默认: queue 256KiB, drop, balanced, info, default_pattern
ink_log::Runtime runtime(options, {ink_log::console(),
                                    ink_log::file(path, FileSink::Mode::Trunc)});
auto app_log = runtime.async_logger("app");
auto audit_log = runtime.async_logger("audit");
LOG_INFO(app_log, "service started");
LOG_INFO(audit_log, "audit record {}", 1);
runtime.flush(); // 消费+用户态 Sink 刷新
runtime.sync();  // + Sink::sync（FileSink fsync/_commit）
runtime.stop();  // 幂等停止，影响共享 Runtime 的所有 Logger
```

```cpp
// examples/18_manual_pump.cpp 核心
ink_log::AsyncOptions options {};
options.manual_pump = true;
auto log = ink_log::async("manual-pump", {ink_log::file(path, FileSink::Mode::Trunc)}, options);
LOG_INFO(log, "manual message {}", 1);
while (log.poll()) {} // 消费当前可见消息；执行后端格式化与 Sink 写出
log.flush();          // 排空剩余 + 刷新 Sink 用户态缓冲
log.sync();           // + Sink::sync
log.stop();
```

示例清单：13 最小同步、14 最小异步、15 Runtime 多 Logger、16 文件+控制台多 Sink、17 JsonEventSink、18 ManualPump、19 flush/sync/stop 区别、20 安装公开头旧/新 API 编译探针；既有示例 1–12 全部保留并编译通过（共 20 个示例构建目标）。

## 4. 发布检查脚本

`scripts/verify_release.sh`（无本机绝对路径依赖；根目录由脚本位置推导，默认构建根 `build/step10-release-check`，可用 `INK_LOG_BUILD_ROOT` 覆盖）执行顺序：

1. 单头文件重新生成两次 + `cmp` + sha256/大小；
2. 正式预处理 `log.hpp` 并检查 10 个测试钩子符号（含 `on_backend_thread_start`）全部为 0；
3. Release / Debug / ASan+UBSan / TSan 全量构建与 CTest；TSan 全量包含 `17_pipeline_test`，必须全部通过，不再排除；
4. Release 示例构建（20 个目标）并运行 13–20 新示例；
5. 模块化头独立 TU 编译/运行（`src/log.hpp`、根 `log.hpp`、`src/public_api.hpp`、`src/raw_pattern.hpp`、Sink 独立头）；
6. `cmake --install` 到暂存 prefix，检查头/Config/Targets/ConfigVersion/LICENSE/README/CHANGELOG，编译运行安装后公开头探针（`examples/20_public_api_probe.cpp`），配置/构建/运行 `find_package(ink_log CONFIG REQUIRED)` 消费者；
7. 测试 39 enabled、39 disabled、40 各连续 50 轮；`17_pipeline_test` 连续 100 轮；
8. 若存在 `clang++` 则对安装后公开头编译+运行探针；有 libc++ 头则额外检查，否则记录 NOT TESTED。

脚本本身已在最终代码上**连续完整运行两次**（均 exit 0）：

| 项目 | 最终运行 1 | 最终运行 2 |
| --- | --- | --- |
| 脚本总结果 | ALL RELEASE CHECKS PASSED | ALL RELEASE CHECKS PASSED |
| 原始日志 | `/home/firma/ink_log_step10_work/release_check_fix_run1.log` + `release_logs_fix_run1/` | `release_check_fix_run2.log` + `release_logs_fix_run2/` |
| 单头文件大小/SHA-256 | 362,276B / `30bf1b9fea7724b20ee13a41a064e2d56a522936a26f5f253e3f7ed014f65b48` | 同左（`cmp` 一致） |
| 钩子符号 | 10 项全部 0（含 `on_backend_thread_start`） | 同左 |
| Release CTest | 40/40（0.26s） | 40/40（0.27s） |
| Debug CTest | 40/40（0.43s） | 40/40（0.42s） |
| ASan+UBSan CTest | 40/40（1.00s，无报告） | 40/40（1.02s，无报告） |
| TSan 全量（含 17，不排除） | 40/40（0.77s，无竞争报告） | 40/40（0.77s，无竞争报告） |
| 17_pipeline_test 连续 100 轮 | Release 100 轮通过 | Release 100 轮通过；另 TSan 构建连续 100 轮通过（`test17_tsan_loops_100.log`） |
| 示例构建 | 20/20 链接成功；13–20 全部运行 exit 0 | 同左 |
| 模块化编译 | 5 TU 全部 ok | 同左 |
| 安装后公开头探针 | ok | ok |
| `find_package` 消费者 | ok | ok |
| 安装文档文件 | LICENSE/README/CHANGELOG 已安装 | 同左 |
| 测试 39 enabled/disabled + 40 | 各 50 轮全部通过 | 各 50 轮全部通过 |
| Clang/libstdc++ 探针 | 编译+运行通过 | 编译+运行通过 |
| Clang/libc++ | 头文件不可用，NOT TESTED | NOT TESTED |

补充独立探针（最终日志 `/home/firma/ink_log_step10_work/clang_probe.log`）：`clang++ 23.1.7` 对安装后 `<ink_log/log.hpp>`（`examples/20_public_api_probe.cpp`）编译+运行通过，对 `src/log.hpp` 与根 `log.hpp` 语法探针通过；**Clang + libc++ 未实测**。

### 4.1 `17_pipeline_test` 线程计数修复与 TSan

- **旧问题**：测试统计整个进程 `/proc/self/task` 目录项数量并断言 `== before + 1`；TSan 可能在两次统计之间启动内部线程，出现 `3 == 2`，该断言无法区分 ink_log 后台线程与 TSan 线程。
- **修复**：`on_backend_thread_start` 测试钩子仅 `INK_LOG_ASYNC_TEST_HOOKS` 下存在，`AsyncLoggerCore::consume_loop()` 入口触发一次；测试验证管道物化前为 0、首次真正使用并 flush 后恰为 1（严格等于 1，非 `>=`），并删除 `/proc/self/task` 统计与 Linux 限制。生产构建/正式预处理无该钩子符号。
- **验证**：最终两次发布检查中完整 TSan 均为 **40/40 通过（含 17，不排除）**，无数据竞争报告；`17_pipeline_test` 在 Release 与 TSan 构建下各连续运行 100 轮全部通过（日志 `test17_tsan_loops_100.log`、`test17_loops_100.log`）。

### 4.2 公开 API 编译测试

- CTest `ink_log.41_public_api_compile_test`（`test/41_public_api_compile_test.cpp`）仅包含 `<ink_log/log.hpp>`，2 cases / 16 assertions 通过；验证旧 `SyncLogger`/`AsyncLogger`/`sync_logger` 管道、公开 Runtime mixed Sink、`ink_log::sync/async` 工厂、stop 后提交 no-op、Logger 复制/移动；
- `examples/20_public_api_probe.cpp` 在构建树和安装后 `<ink_log/log.hpp>` 均编译/运行通过；
- `find_package(ink_log 0.1 CONFIG REQUIRED)` 请求版本探针通过并解析 `0.1.0`。

## 5. 未实测平台与限制（必须保留说明）

- **完整实测仅 Linux x86_64 + GCC 16.2.1**（C++23、libstdc++、AMD Ryzen AI 9 H 365、20 逻辑核、powersave 主机）。
- **Clang 23.1.7 + libstdc++**：已通过公开头编译+运行探针及 `src/log.hpp`/根 `log.hpp` 语法探针；**未运行** Clang 的 Release/Debug/ASan/TSan 完整 CTest 矩阵。
- **Clang + libc++**：当前环境缺少 libc++ C++23 头文件，**NOT TESTED**。
- **Windows / MSVC**：**未实测**。仅静态修复/检查 `_fwrite_nolock`/`_fflush_nolock`/`_commit`/`_fileno`、`NOMINMAX`/`WIN32_LEAN_AND_MEAN`、`SetThreadDescription` 动态解析、`mapping_handle` 所有权/64 位大小/失败清理；尚未在 MSVC 编译或运行。Windows 控制台 ANSI 颜色/旧系统 API 兼容仍需实机验证。
- **macOS / 其他 POSIX**：**未实测**。已加入非 Linux POSIX 匿名 `mmap` 非镜像回退、`isatty`/`fsync` 条件；未在 macOS/BSD 编译运行；`pthread_setname_np` 仅 Linux 调用，macOS OS 线程名同步未实现。
- **ARM/其他架构**：未实测。
- 报告中不将上述静态修复或可移植性探针声称为平台验证通过。

## 6. 已接受性能与兼容成本

沿用 Step 09 冻结结论与最终数据（未在 Step 10 修改热路径性能实现）：

- 公开 API 相对旧模板 API：典型每条约 **+8–20ns** 前端/同步包装开销；稳态异步/同步常规消息 0 alloc/msg；`sync` 控制路径多约 1–2µs 级；Runtime 创建约 16–17µs/次、11 次一次性分配；Logger 句柄创建/复制约 60ns、0 alloc。后台端到端受 powersave/调度波动大，仅作范围参考。
- **24 EngineVariant 编译/体积成本**：公开 Runtime TU 相对单旧 API TU 编译约 **2×**（异步 6.3s vs 3.8s；同步 6.1s vs 2.9s），对象/最小可执行约 **4–6×**（公开异步对象 1.78MB/可执行 816KB vs 旧异步 0.30MB/198KB；公开同步 1.63MB/751KB vs 旧同步 0.25MB/167KB）。这是保留 Runtime 生命周期/所有权/不可变计划/三种组合与元数据语义的交换；旧 API 仍是更小/更低开销路径。
- **同步长消息既有行为**：>1024B 宏/公开无宏保留“有界探测 + 拥有回退”的重复格式化尝试与 1 alloc/msg（8KiB/64KiB old/public 相同）；输出按 1024B 预算截断并带 `...<truncated>`。不是 Step 10 新回退。
- **长消息/队列容量**：默认每生产者线程 256KiB 队列；`Block` 对无法容纳帧抛 `std::length_error`，`Drop` 计数丢弃并报告；默认 `Overflow::drop`；`Polling::balanced` 唯一支持值。
- **TLS**：未新增 TLS；所有默认 TLS 清单/接受成本沿用 Step09（`async_core` per-Core 缓存条目保留至线程退出、靠 core_id 防误命中；JSON/格式化复用缓冲；时间缓存等）。
- **许可**：项目原无 LICENSE，已采用 MIT（如组织有既定许可证请替换）。

## 7. 仍保留的可选后续工作（本阶段仅评估，未改生产代码）

1. **24 EngineVariant 编译体积**：评估拆分 sync/async RuntimeState 或更薄分发层，需保持公开 API/生命周期/所有权/三种组合并重测基线；否则保留并文档说明旧 API 轻量选择。
2. **RotatingFileSink 日期/时区缓存**：当前每条写做 `zoned_time{current_zone(), now}` 日期检查（Step09 实测 128B drain 约 427ns vs File 91ns）；缓存涉及本地日期/DST/时区法规与跨平台 `current_zone` 生命周期，需独立语义设计与基准，暂未改。
3. **同步长消息探测+回退重复格式化/分配**：保持既有截断/异常与分配语义；未来若要消除需独立基准与长消息路径设计（例如可增长缓冲/拥有回退）。
4. **长命线程多 Core TLS 缓存淘汰**：`async_core` per-Core 条目保留到线程退出；清理协议/上限策略需证明不影响热路径延迟且不引入锁/新分配，暂未改。
5. **实验格式化模式**：`INK_LOG_ASYNC_FORMAT_MODE=0/1/3/4` 为内部基准分支（默认 2，不属公开 API）；发布前可决定删除或保留供 `bench/11` 对照。
6. **跨平台完整 CI 与发布基线**：Windows/MSVC、macOS、Clang+libc++、ARM 实机编译/运行与 sanitizer；固定硬件/频率下最终基线重跑；Windows 控制台 VT 颜色/旧系统 `SetThreadDescription` 兼容确认。

## 8. 最终结论

Step 10 的发布结构、API 文档、示例、公开 API 编译测试、安装/导出与发布脚本全部落地；最终 Release、Debug、ASan+UBSan、TSan（全量含 17、不排除）、20 个示例、模块化头、单头文件两次生成 `cmp`、预处理钩子 0、安装后公开头/`find_package` 消费者、测试 39 enabled/disabled 与 40 各 50 轮、17_pipeline_test（Release/TSan 各 100 轮）均通过，发布检查脚本连续两次完整通过。**当前 0.1.0 版本标记为基本完成**；上述未实测平台与可选后续工作已明确记录，不扩大本次交付范围。
