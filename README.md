# ink_log

`ink_log` 是一个 **C++23 高性能 header-only 日志库**，提供：

- 极低开销的编译期 Pattern/旧模板 API（`SyncLogger<>`/`AsyncLogger<>`/管道 DSL）；
- 推荐的公开非模板 API：`ink_log::Runtime`、`ink_log::Logger`、`ink_log::sync()`、`ink_log::async()`；
- Console / File / RotatingFile / Json（legacy）/ JsonEvent（raw-record 事件元数据）Sink；
- SPSC 每线程队列、参数延迟格式化、批量消费、ManualPump、`flush`/`sync`/`stop` 分离；
- 不可变 DispatchPlan、配置期 Sink 需求合并与单头文件分发。

当前版本：**0.2.0**（版本唯一来源为 `CMakeLists.txt` 的 `project(ink_log VERSION 0.2.0)`）。

> **验证范围说明（重要）**：版本仍为 **0.2.0**。Step16A 的三端原生双镜像 SPSC（Linux `shm_open`+`mmap MAP_FIXED`、Windows `VirtualAlloc2`+Placeholder+`MapViewOfFile3`、macOS `mach_vm_allocate`+`mach_vm_remap`）与 Step16B 的异常清理修复、编译期时间后端已通过真实 GitHub Actions run [51709506062](https://github.com/firma2021/ink_log/actions/runs/51709506062)（提交 `3bcbaa1`）：六个 job 全部成功——**Ubuntu GCC/Clang（libstdc++）Release/Debug 各 46/46 CTest、Ubuntu Clang+libc++ Release/Debug 各 46/46 CTest、Ubuntu GCC ASan+UBSan/TSan 各 46/46、Windows MSVC x64 Release/Debug 各 46/46、macOS AppleClang 21.0.0 arm64 Release/Debug 各 46/46**；各平台示例 13–22、安装/消费者校验、库-only、映射探针与平台探针均通过。**macOS 与 Linux libc++ 自动选择 POSIX `localtime_r`（`time_backend=posix-localtime_r`），Windows/Linux libstdc++ 保持 `chrono-tzdb`**；本地 Linux GCC 16.2.1/Clang 23.1.7（libstdc++）`verify_release.sh` 与本地 libc++ 23.1.7 `ci_check.sh` 亦通过 46/46。单头文件 **417,784 B**，SHA-256 `d5fca65c95023559bcf5bc9f2c4dcf9006bc102c2cdacf3dc1b9677fd68ae600`。剩余未实测仅：Intel macOS 4K 页、Linux ARM64/其他架构、其他非 Linux/macOS Unix（其他 Unix 异步显式不支持）；详见 [docs/COMPATIBILITY.md](docs/COMPATIBILITY.md) 与 [docs/STEP16B-PLATFORM-RC-RESULT.md](docs/STEP16B-PLATFORM-RC-RESULT.md)。

---

## 1. 安装与构建

### 1.1 CMake 安装（推荐）

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DINK_LOG_BUILD_TEST=OFF -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build build
cmake --install build --prefix /opt/ink_log
```

安装结果（最小可用 CMake package）：

```text
<prefix>/include/ink_log/log.hpp                     # 生成的单头文件
<prefix>/lib/cmake/ink_log/ink_logConfig.cmake
<prefix>/lib/cmake/ink_log/ink_logTargets.cmake       # 导出 ink_log::ink_log
<prefix>/lib/cmake/ink_log/ink_logConfigVersion.cmake # 0.2.0，SameMinorVersion
<prefix>/share/doc/ink_log/{LICENSE,README.md,CHANGELOG.md}
```

消费端：

```cmake
find_package(ink_log CONFIG REQUIRED)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE ink_log::ink_log)  # 自动带 C++23 与 Unix Threads 依赖
```

```cpp
#include <ink_log/log.hpp>
```

### 1.2 直接使用单头文件

复制 `log.hpp` 为 `include/ink_log/log.hpp`，编译时使用 `-std=c++23 -O2 -I<prefix>/include`；Unix 需链接线程库（`-pthread`）。

```bash
g++ -std=c++23 -O2 -I/opt/ink_log/include app.cpp -o app -pthread
```

### 1.3 开发树与单头文件职责

| 路径 | 职责 |
| --- | --- |
| `src/log.hpp` | 模块化源码根，按顺序 include `src/*.hpp`；开发/测试/逐模块编译入口，**不安装** |
| 根 `log.hpp` | 由 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 生成的单头文件分发产物；**勿直接编辑**；安装到 `<prefix>/include/ink_log/log.hpp` |
| `build/<build-dir>/include/ink_log/log.hpp` | CMake 配置时从根 `log.hpp` 复制出的构建树公开 include，用于 `#include <ink_log/log.hpp>` 编译测试/示例 |

修改 `src/*.hpp` 后必须重新生成根 `log.hpp` 并运行发布检查：

```bash
python3 amalgamate.py src/log.hpp -o log.hpp --force
scripts/verify_release.sh
```

### 1.4 CMake 选项与要求

- **C++ 标准**：严格 **C++23**（`CMAKE_CXX_STANDARD 23`、`CXX_STANDARD_REQUIRED ON`、`CXX_EXTENSIONS OFF`；`ink_log::ink_log` 导出 `cxx_std_23`）。
- 平台依赖：Unix 需要 CMake `Threads::Threads`；Windows 使用系统库。库本身无第三方运行时依赖。
- 单测需要 **Catch2 v3**（只在 `INK_LOG_BUILD_TEST=ON` 时 `find_package`）；外部 benchmark 需要可选的 `INK_LOG_BENCH_EXTERNAL=ON` 和 `extern/` 依赖（默认 OFF）。

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `INK_LOG_BUILD_TEST` | **OFF** | 构建 46 个 CTest 单测（需要 Catch2；含新增 `45_posix_time_backend_test`，非 POSIX 平台该目标仅跳过 POSIX 用例） |
| `INK_LOG_BUILD_EXAMPLES` | **OFF** | 构建示例 |
| `INK_LOG_BUILD_BENCH` | OFF | 构建 benchmark |
| `INK_LOG_BUILD_REFERENCE` | OFF | 构建独立参考组件 `PrintStream` |
| `INK_LOG_BENCH_EXTERNAL` | OFF | 仅 bench 子目录使用，构建外部库对比 benchmark |

所有测试、示例、基准与参考组件默认关闭；无论是独立配置还是作为 `add_subdirectory(ink_log)` 依赖使用，都不会强制引入 Catch2 或构建额外目标。需要时显式开启对应 `-DINK_LOG_BUILD_*=ON`（`scripts/verify_release.sh` 已显式开启）。

常用构建配置（发布检查脚本 `scripts/verify_release.sh` 自动完成）：

```bash
# Release / Debug 测试
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF
cmake --build build/release --parallel
ctest --test-dir build/release --output-on-failure

# ASan+UBSan
cmake -S . -B build/asan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=all -g" \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF
cmake --build build/asan --parallel
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  ctest --test-dir build/asan --output-on-failure

# TSan（全量包含 17_pipeline_test；后端线程数由测试钩子统计，不依赖 /proc/self/task）
cmake -S . -B build/tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -g" -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF
cmake --build build/tsan --parallel
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir build/tsan --output-on-failure
```

---

## 2. 快速开始

### 2.1 最小同步日志

```cpp
#include <ink_log/log.hpp>

int main()
{
    auto log = ink_log::sync("minimal-sync", {ink_log::console()});
    LOG_INFO(log, "server started on port {}", 8080);
    log.info("no-macro API works too: {}", 42);
    log.flush();
}
```

### 2.2 最小异步日志

```cpp
#include <ink_log/log.hpp>

int main()
{
    ink_log::AsyncOptions options {};
    options.pattern = ink_log::PatternPreset::minimal_pattern;
    auto log = ink_log::async("minimal-async", {ink_log::console()}, options);
    LOG_INFO(log, "async hello: {}", 42);
    log.flush(); // 等待此前消息被消费并刷新 Sink 用户态缓冲（不保证持久化）
}
```

### 2.3 显式 Runtime + 多个 Logger

```cpp
#include <ink_log/log.hpp>

int main()
{
    ink_log::AsyncOptions options {};
    options.queue_capacity = 64 * 1024;
    options.overflow = ink_log::Overflow::drop;
    options.pattern = ink_log::PatternPreset::minimal_pattern;

    ink_log::Runtime runtime(options, {ink_log::console(),
                                        ink_log::file("service.log", FileSink::Mode::Append)});

    auto app_log = runtime.async_logger("app");
    auto audit_log = runtime.async_logger("audit");

    LOG_INFO(app_log, "service started");
    LOG_INFO(audit_log, "audit event {}", 1);

    runtime.flush(); // 等待同一 Runtime 所有 Logger 的消息被消费并刷新用户态 Sink
    runtime.sync();  // flush + Sink::sync（FileSink 为 flush + fsync/_commit）
    runtime.stop();  // 幂等停止；影响该 Runtime 的所有 Logger 句柄
}
```

完整可编译示例见 `examples/13_public_sync.cpp` 到 `examples/20_public_api_probe.cpp`。

---

## 3. 公开 API（`ink_log` 命名空间）

### 3.1 工厂函数

```cpp
ink_log::Logger sync(std::string name,
                     std::initializer_list<ink_log::SinkConfig> sinks,
                     ink_log::SyncOptions options = {});
ink_log::Logger sync(std::string name, ink_log::SyncOptions options);
ink_log::Logger sync(std::string name);

ink_log::Logger async(std::string name,
                      std::initializer_list<ink_log::SinkConfig> sinks,
                      ink_log::AsyncOptions options = {});
ink_log::Logger async(std::string name, ink_log::AsyncOptions options);
ink_log::Logger async(std::string name);
```

- 返回的 `Logger` 内部持有一个共享 `RuntimeState`；没有单独的 `Runtime` 对象，但这个 Logger 的所有副本共享同一后端/Sink/状态。
- `sinks` 为空（或使用无 sinks 重载）时默认 `console()`。
- `sync` 不启动后台线程，写入在调用线程完成；`async` 默认启动后台线程（要手动驱动请用 `AsyncOptions::manual_pump = true`）。
- 工厂函数创建的 Logger 析构时不立即停止共享状态；最后一个共享句柄释放时 `RuntimeState` 析构执行 stop/flush。

选项默认值：

| 类型 | 字段 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `SyncOptions` | `level` | `LogLevel::info` | 运行时最低级别 |
| `SyncOptions` | `pattern` | `PatternPreset::default_pattern` | `DefaultPattern`；`minimal_pattern` 为 `LEVEL: message` |
| `AsyncOptions` / `RuntimeOptions` | `queue_capacity` | `256 * 1024` **字节/生产者线程** | 每个生产者线程的 SPSC 逻辑容量 `Q`（2 的幂归一化；0 抛 `LogError`）；真实单视图长度 `M = max(Q, 平台粒度)`，双视图占用 `2*M` 虚拟地址、后备 `M` 字节；映射失败抛明确错误，不切换到普通缓冲回退 |
| `AsyncOptions` | `overflow` | `Overflow::drop` | 满队列 Drop 丢弃并计数；`Overflow::block` 阻塞等待（无法容纳的超大帧抛 `std::length_error`） |
| `AsyncOptions` | `polling` | `Polling::balanced` | 当前仅支持 `balanced`；其他值抛 `LogError` |
| `AsyncOptions` | `level` | `LogLevel::info` | 运行时最低级别 |
| `AsyncOptions` | `pattern` | `PatternPreset::default_pattern` | 同上 |
| `AsyncOptions` | `manual_pump` | `false` | `true` 时不创建后台线程，由调用方 `poll()/flush()/sync()` |

**默认日志级别**：`info`（旧 API 的默认最低级别也为 `info`；`trace`/`debug` 默认被过滤）。编译期 `INK_LOG_ACTIVE_LEVEL` 默认 `0`（全部等级编入）；设为 `2` 可将 `trace/debug` 在调用点彻底裁掉（参数不求值），与运行时级别正交。

### 3.2 `Runtime` 与 `Logger` 的职责

| 对象 | 职责 |
| --- | --- |
| `ink_log::Runtime` | 拥有一个共享异步后端/队列/Sink 集合与不可变 DispatchPlan；配置 Sink 集合、创建多个 `Logger` 句柄、提供 Runtime 级 `flush/sync/poll/stop`。**不可复制/不可移动**。 |
| `ink_log::Logger` | 轻量可复制/可移动的日志句柄；保存共享 `RuntimeState` 与 logger 名；转发日志/控制调用；析构单个句柄不停止共享后端；`Logger` 可隐式转换为基类方法调用（`.info/.warn/...`）并可配合 `LOG_*` 宏使用。 |

`Runtime` 构造：

```cpp
explicit Runtime(AsyncOptions options = {},
                 std::initializer_list<SinkConfig> sinks = {});
```

- `Runtime(opts, {sinks...})`：立即配置/绑定 Sink 并创建 `RuntimeState`（`initialized()==true`）。
- `Runtime(opts)`：延迟到第一次 `async_logger(name)`/`async_logger(name, sinks)` 时配置。首个不带 Sink 的 `async_logger` 使用默认 `console()`；首个带 Sink 的调用绑定给定 Sink 集合。
- 一旦配置完成，Sink 集合不可变：再次 `async_logger(name, 非空 sinks)` 抛 `LogError`；后续 `async_logger(name)` 返回共享同一后端的 Logger。
- Runtime 非复制/非移动；错误选项（`queue_capacity==0` 或非 `Polling::balanced`）构造抛 `LogError`。

`Runtime` 方法：

| 方法 | 语义 |
| --- | --- |
| `async_logger(name)` / `async_logger(name, sinks)` | 创建共享 Logger 句柄；首次调用配置；配置后带非空 Sink 抛 `LogError`；`stop()` 后或析构过程中抛 `LogError` |
| `initialized()` | 是否已创建 RuntimeState |
| `queue_capacity()` | 返回配置的队列容量（字节） |
| `flush() const` | 等待此前提交的消息被消费并刷新 Sink 用户态缓冲；**不保证 fsync 落盘**；停止后的 flush 为安全 no-op |
| `sync() const` | 先完成 flush 语义，再执行 `Sink::sync()`（文件 Sink 为 flush + `fsync`/`_commit`）；停止后仍可安全调用并执行 Sink sync |
| `poll() const` | 仅 ManualPump 模式有意义：消费当前可见消息，返回是否有数据被消费；后台/同步引擎返回 false |
| `stop() noexcept` | 幂等停止：排空、刷新并停止后台线程；影响同一 Runtime 所有 Logger；后续提交 no-op，新 `async_logger` 抛 `LogError`；重复 stop/析构不重复 flush |

### 3.3 `Logger` 复制、移动与析构语义

- **复制构造/复制赋值**：共享同一 `RuntimeState`（同一后端/队列/Sink/计划）和同一 logger 名称；不会复制或新建引擎/线程/Sink。
- **移动构造/移动赋值**：转移 `shared_ptr` 和名称，移动后源 `valid()==false()`（仍可安全析构/调用 no-op 方法）；`Logger` 句柄可在容器/类成员中按值保存。
- **析构语义**：单个 Logger 句柄析构只释放其共享引用，不停止共享 Runtime；只有当**最后一个**引用（包括 Runtime 自己的 `state_`，若存在）释放时，`RuntimeState` 析构才执行 stop/flush。
- `Runtime` 先析构而 Logger 句柄仍存活：Runtime 析构先停止/刷新 RuntimeState；存活 Logger 仍持有有效 `RuntimeState` 和 Sink 生命周期，但对已停止状态的新日志为 no-op，`flush()/poll()/stop()` 安全返回，`sync()` 可安全执行；最后一个 Logger 释放后 Sink 才析构。
- **Runtime 显式 `stop()` 与 Logger**：同一 Runtime 的所有 Logger 共享停止状态；调用任一 `Logger::stop()` 等价于停止共享 Runtime 后端，影响其他句柄。
- 请求新 Logger 时 Runtime 已 `stop()`，或 Runtime 正在析构中，抛 `LogError`；`stop()` 之后继续调用已有 Logger 的日志提交是安全 no-op。

Logger 方法：

| 类别 | 方法 |
| --- | --- |
| 状态 | `valid()`, `name()`, `should_log<Level>(fmt, loc)` |
| 控制 | `flush() const`, `sync() const`, `poll() const`, `stop() const noexcept` |
| 运行时配置（适用于所有共享句柄） | `set_level(LogLevel)`, `set_flush_on(std::optional<LogLevel>)`, `set_flush_every(std::size_t)`, `set_filters(std::vector<FilterFn>)`, `set_error_handler(ErrorHandler)` |
| 日志入口 | 宏 `LOG_TRACE/DEBUG/INFO/WARN/ERROR(logger, fmt, args...)`；无宏 `logger.info(fmt, args...)` / `.trace/.debug/.warn/.error(...)`；`log_macro/impl/log_impl/impl_view` 内部适配 |

`Logger::set_flush_on(threshold)`：消费到 `>= threshold` 的消息立即 flush（异步后端）；`set_flush_every(n)`：每消费满 `n` 条 flush 一次（0 关闭，默认关闭）。`set_filters` 谓词在生产者侧、格式化之前执行（`RecordInfo{level, loc, format_string}`）；应在日志真正高并发提交前完成配置。

### 3.4 `flush()`、`sync()`、`stop()`、`poll()` 的区别

| 操作 | 保证 | 不保证/说明 |
| --- | --- | --- |
| `flush()` | 等待此前已提交消息被消费（后台模式通过 flush 票据；ManualPump 先排空再刷新；sync 引擎在互斥区内刷新），并刷新所有 Sink 的用户态缓冲（如 `fflush`） | **不调用 `fsync`/`_commit`**，不保证机器断电持久化；后台线程可能继续异步运行 |
| `sync()` | 完成 `flush()` 的目标消费与用户态刷新，再调用每个 Sink 的 `sync()`；`FileSink`/`RotatingFileSink`/`JsonSinkT` 执行 flush + `fsync`（Unix）/`_commit`（Windows）；自定义 `RuntimeSink` 默认 `sync()` 退化为 `flush()`，文件类可覆盖 | 不会替代 `stop()`；不宣称所有自定义 Sink 都具有持久化实现 |
| `stop()` | 幂等：停止后台线程（若有）、排空已提交消息、刷新 Sink、标记 Runtime 停止；显式 stop 后再析构不会重复调用 Sink flush；ManualPump 由调用线程完成排空/刷新/sync 收尾 | 停止后新提交是 no-op（已有 Logger），新建 Logger 抛 `LogError`；stop 不是重启入口 |
| `poll()` | 仅 ManualPump 有效：由调用线程消费当前可见消息（执行后端格式化并调用 Sink `write_record`/`write_line`），返回本轮是否有数据；`flush()` 在 ManualPump 下会继续排空并刷新 Sink | 不等待未来新消息；后台线程/同步引擎返回 `false`；`poll()` 本身不刷新 Sink 缓冲（只执行写出） |

### 3.5 Sink 工厂与输出语义

```cpp
ink_log::SinkConfig console(ConsoleSink::ColorMode mode = Auto,
                            ConsoleSink::ColorStyle style = HeaderOnly);
ink_log::SinkConfig file(const char* path, FileSink::Mode mode = FileSink::Mode::Append);
ink_log::SinkConfig file(const std::filesystem::path& path, FileSink::Mode mode = Append);
ink_log::SinkConfig file(const std::string& path, FileSink::Mode mode = Append);
ink_log::SinkConfig rotating_file(const char* path, RotatingFileSink::Config config = {});
ink_log::SinkConfig rotating_file(const std::filesystem::path& path, RotatingFileSink::Config config = {});
ink_log::SinkConfig json(const char* path, JsonSink::Mode mode = JsonSink::Mode::Append);
ink_log::SinkConfig json_event(const char* path, JsonEventSink::Mode mode = JsonEventSink::Mode::Append);
template <SinkType> SinkConfig sink(SinkType&& legacy_sink);
template <RuntimeSinkDerived> SinkConfig runtime_sink(std::shared_ptr<RuntimeSinkDerived> sink);
```

| Sink | 请求模式 | 输出语义与配置 |
| --- | --- | --- |
| `ConsoleSink` (`console`) | rendered | 颜色模式 `Auto`/`Always`/`Never`，风格 `HeaderOnly`（默认）/`WholeLine`；`<=warn` 走 stdout，`error` 走 stderr；共享流写入使用锁定 `fwrite`；多行消息后续行重复 header；`Auto` 通过 `isatty` 判断终端（Unix/Windows 分支；非支持平台返回无色）。 |
| `FileSink` (`file`) | rendered | `FILE*` 独占写者，Linux/glibc 使用 `fwrite_unlocked`（Windows `_fwrite_nolock`，其他平台回退 `fwrite`）；`Mode::Append` 默认，`Trunc` 清空；多行消息每行重复 header；`flush` 仅用户态缓冲，`sync` 为 flush + `fsync`/`_commit`。 |
| `RotatingFileSink` (`rotating_file`) | rendered | 配置 `max_file_size=100MB`（0 不限）、`max_backup_files=10`（0 不限）、`flush_interval=3000ms`；`flush_interval > 0` 按时间间隔自动 flush，`flush_interval == 0` **每次 write 后自动 flush**（0.2.0 起代码与文档一致，并覆盖同步/异步/ManualPump/轮转/异常恢复）；当前/备份命名 `{stem}-{index}{ext}`；本地日期变更或超大小触发轮转/备份，每次写按当次本地日期判断；轮转打开失败后保持待重试状态，下一次写重开目标、不空流写入、不重复备份迁移；日期转换失败显式 `LogError` 且保持原文件可用；`flush/sync` 语义同文件；时间后端按平台/标准库编译期选择（chrono-tzdb 或 POSIX `localtime_r`），每条转换成本已记录为接受成本。 |
| legacy `JsonSink` (`json`) | rendered | JSON Lines，一行一条：`{"time":"YYYY-MM-DD HH:MM:SS.mmm","level":"...","thread":"...","msg":"..."}\n`；`time` 为写出时 `system_clock::now()`，`thread` 为写出线程名（**消费者元数据**）；`msg` 为 `FormattedMsg` body（去掉尾换行）；引号/反斜杠/控制字符转义；`flush/sync` 可用。保持旧输出逐字节兼容。 |
| `JsonEventSink` (`json_event`) | **raw-record** | 相同 JSON 字段格式，但走 raw-record 分发：`time` 使用**生产者事件时间**（异步帧元数据；同步/直接调用时在记录点取时钟），`thread` 使用**生产者线程名**；`msg` 为 legacy `LogRecordView.message`（无尾换行，按 Pattern header 预算截断）；要求生产者事件时间与线程元数据（可能增加帧大小）；引号/控制字符转义。 |
| 旧 Sink concept (`sink(legacy_sink)`) | 由 `SinkRequirementsTrait<SinkType>` 决定（未知保守 rendered） | 任何满足 `Sink` concept（`write(FormattedMsg, handler)` + `flush(handler)`）的旧 Sink 可被 `sink(...)` 拥有并接入公开 Runtime；通过 `RuntimeSinkAdapter` 适配，可选 `sync` 否则退化 flush；异常被适配器捕获上报。 |
| 自定义 `RuntimeSink` (`runtime_sink(shared_ptr)`) | 由 `requirements()` 声明 | 共享传入 `shared_ptr`；直接走虚接口 `write_record`/`write_line`/`flush`/`sync`；一个对象终身最多绑定一个 Runtime（见 3.6/3.7）。 |

`JsonSink::Mode`/`JsonEventSink::Mode` 同样为 `Append`（默认）/`Trunc`。

### 3.6 `SinkConfig` 所有权与唯一 Runtime 绑定

- `SinkConfig` 是拥有型值类型：
  - **复制**：共享同一个底层 `shared_ptr<RuntimeSink>`（不复制 Sink 对象，不引用临时对象）。
  - **移动**：转移 `shared_ptr`，源 `empty()==true`；空配置用于配置抛 `LogError`。
  - `empty()` / `operator bool()` 可查询是否仍持有 Sink。
- **唯一绑定限制（严格 one-owner-for-instance-lifetime）**：
  - 每个 `RuntimeSink` 实例在其对象存活期间**至多绑定一个 `Runtime`**（`PublicDispatchState::configure` 时 atomic CAS `claim_owner`，仅在配置阶段一次）；
  - 同一 Runtime 配置重复传入同一个 `RuntimeSink` 实例，或把已绑定/共享同一实例的 `SinkConfig` 用于第二个 Runtime，均抛 `LogError`；配置过程事务化，失败时回滚本次已 claim 的绑定，不留下计划或线程；
  - 正常 Runtime 析构**不解除**绑定：只要 `SinkConfig`/外部 `shared_ptr` 仍持有该 Sink 对象，它仍不能绑定到新 Runtime；需要新 Runtime 请构造新的 Sink 实例（如再次 `file()`/`console()`/`make_shared<MySink>()`）；
  - 不提供隐藏的全局锁/共享 Sink 线程安全包装器；不同 Runtime 需各自独立 Sink 实例（如需共享底层资源请保证自定义 Sink 内部线程安全或自行加锁）；
  - 仅 RuntimeState 构造失败（engine 创建/启动失败等）时回滚已 claim 绑定；对象析构后绑定随对象消失。
- **Sink 回调串行性**：同一 Runtime 内的回调来源是单一后端消费线程、ManualPump 的 `consumer_mutex` 或同步引擎互斥区；因此绑定同一 Runtime 的自定义 Sink 不需要内部并发保护；不同 Runtime 使用不同 Sink 实例互不阻塞。
- **配置不可变**：Runtime 配置完成后 Sink 集合/Plan 不可增删/替换；`requirements()` 只在配置阶段由 `make_dispatch_plan` 调用一次（per Sink 一次），之后热路径不查询 requirements、不查字符串、不分配、不加锁。运行中动态 Sink 若未来需要必须引入版本化 DispatchPlan/RCU 等独立设计（当前未实现）。

### 3.7 `RuntimeSink` 接口与 `requirements()` 配置期语义

```cpp
class RuntimeSink {
public:
    virtual ~RuntimeSink() = default;

    // 配置阶段调用一次（由 Runtime 配置时 make_dispatch_plan 调用）
    [[nodiscard]] virtual SinkRequirements requirements() const noexcept = 0;

    // 仅当 plan 中存在 raw_record 需求（raw-only 或 mixed）时在分发时调用
    virtual void write_record(const LogRecordView& record,
                              const ErrorHandler& error_handler) = 0;

    // 当 plan 中存在 rendered_text 需求（rendered-only 或 mixed）时调用
    virtual void write_line(const RenderedLine& line,
                            const ErrorHandler& error_handler) = 0;

    virtual void flush(const ErrorHandler& error_handler) = 0;

    // 默认退化为 flush；文件类自定义 Sink 应覆盖为 flush + fsync/_commit
    virtual void sync(const ErrorHandler& error_handler) { flush(error_handler); }
};
```

`SinkRequirements` 字段（`sink_requirements.hpp`）：

| 字段 | 含义 |
| --- | --- |
| `fields` | `LogField` 位掩码需求（`time/thread_id/thread_name/source_location/process_id/logger_name/message`）；用于与 Pattern 需求合并，决定是否需要生产者元数据等 |
| `mode` | `SinkMode::rendered_text`（需要完整渲染行）或 `SinkMode::raw_record`（需要 raw 记录视图） |
| `time_source` | `none` / `event_time` / `sink_local_time` |
| `needs_producer_event_time` | 要求生产者帧携带事件时间（`JsonEventSink` 为 true；未知/旧 rendered Sink 为 false，不增加帧大小/生产者时钟） |
| `needs_producer_thread` | 要求生产者帧携带线程 ID/名称快照 |
| `needs_multiline_metadata` | 是否需要多行 header 元数据 |
| `adds_color` / `min_level` / `known` | 颜色需求、Sink 最低级别、是否已知内置需求 |

约束：

- `requirements()` 只在配置期调用（每 Sink 一次），必须在构建 `DispatchPlan` 前返回固定需求；不能在热路径反复查询。
- **视图生命周期**：`LogRecordView`（`level`, `message`, `source`, `logger_name`, `event_time` 指针, `producer_thread_name`, `producer_thread_id`, `valid`）与 `RenderedLine`（`data`, `size`, `header_len`, `level`, `multiline`, `formatted` 指针及 `view()/header_view()/body_view()`）都是**非拥有、仅在当次回调期间有效**；不得保存到 Sink 成员、队列或跨消息使用。需要保留时请复制内容（`std::string` 等）。
- `LogRecordView.valid == false` 表示格式化异常（格式串非法/参数 formatter 抛异常等），raw Sink 不会收到无效记录（`dispatch_runtime_plan_raw` 直接返回），避免输出半条/空壳；下一条正常记录会恢复。
- `RenderedLine::multiline` 忽略末尾单个终止换行（仅正文内部/多重换行时为 true）；`LogRecordView.message` 为 legacy body 语义（不含追加尾换行）。
- 回调异常由分发/刷新/同步边界逐 Sink `try/catch` 捕获并交给 `ErrorHandler`（默认写 stderr），不会越过 `noexcept`/终止进程，也不会阻止其他 Sink 或后续记录；Sink 实现可自行标记 `noexcept`，析构不应抛异常。
- `RuntimeSink` 的私有/配置辅助原子绑定（`claim_owner/release_owner/owned_by/is_bound`）由 Runtime 配置管理，用户 Sink 不应手工操作。

### 3.8 raw-only、rendered-only、mixed Sink 组合与 A2 Universal Public Bridge

`RuntimeState` 在配置期根据 `DispatchPlan.requirements.needs_raw_record` / `needs_rendered_text` 选择三种组合。0.2.0 默认开启 **A2 Universal Public Bridge**（`INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=1`）：

- 公开 Runtime 的内部 `EngineVariant` 从 24 个收敛为 **8 个**：
  `2 PatternPreset（Default/Minimal）× 2（async/sync）× 2（producer metadata on/off）`；
- 三种 Sink 组合（raw-only / rendered-only / mixed）不再各自实例化一组引擎；所有公开引擎统一使用 mixed 桥接集（`MixedPlainRuntimeSinks` / `MixedMetaRuntimeSinks`），由配置期生成的不可变 `DispatchPlan.runtime_flags` 决定热路径行为：
  - `has_raw_sinks` / `has_rendered_sinks`：是否派发 raw/rendered 桥；
  - `needs_raw_record`：是否需要 raw record 视图；
  - `needs_rendered_line`：是否需要构造 `RenderedLine`；
  - `allow_legacy_raw_only_skip`：是否允许 legacy-safe raw-only Pattern skip；
  这些标志只在配置阶段计算，日志热路径只读取已发布的不可变状态，不逐条遍历 Sink vector 判断组合、不逐条查询 `requirements()`；
- **旧模板 API 不使用 Universal Bridge**：`SyncLogger<>`/`AsyncLogger<>`/管道 DSL/旧 Sink concept 保持原编译期路径与性能；编译探针中旧 API 的 public bridge / RuntimeState 符号为 0；
- **回滚开关** `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0`：恢复原 24 `EngineVariant` 与按 Sink 组合选择引擎的路径，保持原输出和 raw-only skip，用于回滚验证/构建；不是新公开 API；
- raw-only Pattern skip 语义保持：`RawPatternSafety<PatternType>` 判定安全的 Pattern（恰好一个末尾 `Message`、前置仅固定长度安全 header 且 header 可容纳）在 raw-only 配置下不调用 `format_pattern`（`pattern_calls()==0`）；unsafe Pattern/header 超预算继续完整回退；mixed 每条只执行一次 Pattern；rendered-only 每条一次 Pattern；
- 旧路径的 raw-only `flush/sync` 组合语义（`PublicRawBridge` 原本为空操作）也通过 `has_rendered_sinks` 门控精确保留，rendered-only/mixed 保持原一次 flush/sync；
- `INK_LOG_ENABLE_LEGACY_RAW_SKIP=0` 继续可关闭 legacy raw-only skip 进行回滚验证。

三种组合的行为要点：

| 组合 | 选择条件 | 行为 |
| --- | --- | --- |
| **raw-only** | 全部 Sink 为 `mode == raw_record` | 不创建 `RenderedLine`、不调用 `write_line`；只需 raw 记录。安全 Pattern 跳过 `format_pattern`，仅格式化消息正文并重建 legacy raw body；不安全 Pattern 回退完整 Pattern 后取 legacy body。 |
| **rendered-only** | 全部 Sink 为 `mode == rendered_text` | Pattern 每条恰好渲染一次到 1024B `FormattedMsg` 缓冲，Sink 接收 `RenderedLine`（或经旧 Sink 适配接收 `FormattedMsg`）；不执行 raw 桥写出/不调用 `write_record`。 |
| **mixed** | 同时存在 raw-record 与 rendered-text Sink | Pattern 每条**只执行一次**，渲染结果同时供 rendered Sink 与 raw Sink（通过 legacy message 视图）使用；不会为 raw+rendered 重复渲染；raw 与 rendered 回调都发生。 |

- `JsonEventSink` 是 raw-record Sink；legacy `JsonSink` 是 rendered-text Sink；`ConsoleSink`/`FileSink`/`RotatingFileSink` 是 rendered-text Sink。
- 当前公开 API **没有** `raw_message` / native raw 语义 / 任意 Pattern 的 Pattern-free raw；raw-only skip 仅是 legacy body 兼容的性能优化，内容与完整 Pattern 路径逐字节一致。

### 3.9 旧模板 API 兼容范围

以下旧路径与公开 API 共用同一引擎，保留源兼容（当前测试与示例覆盖）：

```cpp
auto logger = sync_logger<ThreadSafe::False, "app">() | MinimalPattern {} |
              MinLevel {LogLevel::info} | ConsoleSink {};

auto alog = async_logger<"async", 512 * 1024>() | DefaultPattern {} |
            FileSink {"app.log"};
```

- `SyncLogger<PatternType, SinksType, ThreadSafe, Name>`、
  `AsyncLogger<PatternType, SinksType, Name, BufferCapacity=256*1024, FullPolicy=Drop, RuntimeConfigurable=false>`；
- 管道 DSL：`sync_logger<>()`、`async_logger<>()`、`|` 组合 `Pattern`/`MinLevel`/`Filter`/`FlushOn`/`FlushEvery`/`ManualPump`/多个 Sink；
- 旧 Sink concept：`write(const FormattedMsg&, ErrorHandler const&)` + `flush(ErrorHandler const&)`（可选模板 `template<LogLevel> write(...)`、可选 `sync(...)`）；
- `FormattedMsg`（`buf[1024]`, `total_len`, `header_len`, `level`, `view/header_view/body_view`）、`LoggerPipe`、`SharedBackend`/`shared_logger`/`make_backend`、`ink_log::echo`、`SignalHandler`；
- 宏：`LOG_TRACE/DEBUG/INFO/WARN/ERROR`、`LOG_LIMIT_*`、`LOG_EVERY_N_*`；无 logger 参数宏调用到固定类型全局 `console()`（sync + DefaultPattern + ConsoleSink，不可运行时替换）；
- 旧 API 的 `AsyncLogger`/`SyncLogger` 现也提供 `stop()`/`sync()`，且 `AsyncLogger` 新增默认模板参数 `RuntimeConfigurable=false`（旧显式实参实例化保持兼容）；旧 `JsonSink`/`JsonEventSink` 输出语义保持；
- 旧 API 与公开 API 可混用：例如用旧 `sync_logger<>()` 或直接 `SyncLogger`/`AsyncLogger`，也可通过 `ink_log::sink(legacy_sink)` 把旧 Sink 接入公开 Runtime；
- 旧模板 API 不经过 A2 Universal Public Bridge / 8 变体运行时计划标志。

### 3.10 长消息截断与既有分配行为

**输出缓冲**：`FormattedMsg` 固定 1024 字节；Pattern 渲染可用 `buf_end = buf + 1023`，并在 `total_len < 1023` 时追加换行，因此渲染输出 `total_len` 最大 1023 字节（含行尾换行）。

- **超长消息**：`Message` 字段放不下时不静默截断，而是保留能放下的前缀并追加 `...<truncated>` 标记；为行尾换行预留 1 字节（预算规则：`space = 1023 - header_len`；超限时 `budget = space - 1`，保留 `budget - 14` 字节前缀 + 14B marker，空间不足时截短 marker）。增加 `header_len` 会减少消息空间。
  - Pattern 渲染（rendered / mixed）：`MinimalPattern`（header `"INFO: "`=6B）长消息正文最大 1016B；`DefaultPattern`（header 33B）最大 989B；总输出 `total_len` 不超过 1023B（含尾换行）。
  - raw-only legacy `LogRecordView.message` 使用同一 legacy body 语义（去掉追加尾换行；raw skip 重建同一字节）；它**不是** native raw 缓冲区。
- **超过 1024B 的同步消息分配（既有行为）**：
  - 同步宏路径先用 `std::format_to_n` 栈上 1024B 探测；若完整格式化长度超限，回退 `std::format` 构造完整 `std::string` 再交给 Pattern 截断 → **每条长消息 1 次堆分配**（旧 `sync_logger` 与公开 `sync` 均如此）；
  - 同步无宏路径：旧 `SyncLogger` 直接 `std::vformat` 为 `std::string`；公开无宏同步使用有界 `vformat_to` 探测，超限回退 `std::vformat` → 同样存在长消息回退分配；
  - Step 09/0.2 基线中 8KiB/64KiB 同步场景 old/public 均 1 alloc/msg，属于已接受既有行为，不是新回归；
  - 异步路径常规消息稳态 0 alloc/msg（参数快照写入 SPSC，后端复用缓冲）；超大参数/字符串仍按帧写入队列，帧大小受 `queue_capacity` 限制；超过容量：`Overflow::block` 抛 `std::length_error`（不可容纳帧不无限等待），`Overflow::drop` 计数丢弃并由后端报告；输出仍按上述 1024B 规则截断。

### 3.11 公开 API 性能、编译与二进制体积

公开 API 相对旧模板 API（0.2.0 最终验收沿用 Step09/0.2-2 两轮原始日志；宿主 powersave 调度波动大，以同输出字节同轮范围为准）：

- **运行时延迟/开销**：公开包装相对旧 API 典型每条约 **+8–20ns** 前端/同步包装开销；稳态异步/同步常规消息 **0 alloc/msg**；Runtime 创建约 16–17µs/次、11 次一次性分配；Logger 复制约 60ns、0 alloc；控制路径 `sync()` 多约 1–2µs 级。Debug 流程/测试中公开 Logger 复制曾测 20–50ns，量级一致。旧 API 仍可用于极端低延迟/极小体积路径。
- **D1 TLS MRU 快速槽**（默认开启 `INK_LOG_ENABLE_TLS_MRU_FASTPATH=1`）：
  - 每生产者线程每模板实例化新增约 16B 静态 TLS 快速槽 `(last_core_id, last_ctx)`；不增加堆分配/锁/shared_ptr，不改变 `ThreadContext` 所有权与线程退出释放行为；
  - 单调 `core_id`+非空 ctx 双重检查，Core 析构后旧槽不会误命中新 Core；
  - 长命线程顺序使用 1/4/16/64/256 个短 Runtime 后，N=256 的后续 front p50 从约 123–125ns 降至约 28ns（约 -77%），N=64 从约 39–42ns 降至约 28–30ns；N<=16 无回退；drain/交付/内存不变；
  - 回滚 `INK_LOG_ENABLE_TLS_MRU_FASTPATH=0` 恢复原 thread_local vector 线性扫描。
- **A2 Universal Public Bridge 编译/二进制收益与剩余成本**（`INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=1` 默认；`g++ -std=c++23 -O2 -c` 交替多轮探针，原始日志见 0.2-2/0.2-4 结果）：

| TU | Universal 开启 (8 变体) | 回滚关闭 (24 变体) | 相对单旧 API 开启后 |
| --- | --- | --- | --- |
| public_async | 编译约 4.8–5.5s；`.o` 598,632B；最小可执行 340,296B；bridge 符号 127 / RuntimeState 15 | 编译约 7.8–8.0s；`.o` 1,804,472B；最小可执行 818,376B；bridge 454 / RuntimeState 91 | 旧 async 约 3.5–3.7s、303,104B、197,944B（仍约 1.4× 编译、2.0× 对象、1.7× 可执行） |
| public_sync | 编译约 4.8–5.2s；`.o` 546,240B；最小可执行 313,272B；bridge 符号 83 / RuntimeState 14 | 编译约 7.2–8.3s；`.o` 1,663,032B；最小可执行 753,208B；bridge 320 / RuntimeState 88 | 旧 sync 约 3.1–3.7s、249,144B、167,320B（仍约 1.5× 编译、2.2× 对象、1.9× 可执行） |

  - 相对 0.1.0/24 变体，公开异步对象/最小可执行约 **-67% / -58%**、公开同步约 **-67% / -58%**，编译 wall 约下降 **31–42%**；
  - 上述体积/编译成本来自保留公开 Runtime 生命周期、Sink 所有权、不可变 DispatchPlan、三种 Sink 组合语义与元数据按需；回滚宏 0 会恢复 24 变体规模（public_async 1,804,472B/818,376B，public_sync 1,663,032B/753,208B）；
  - 只使用旧模板 API 可保持更小体积/更低编译成本（old_sync 对象 249,144B，old_async 303,104B；无 Public Bridge/RuntimeState 符号）。

### 3.12 平台与验证边界

- **Step16A 真实 CI 基线（历史，旧提交）**：run `51493027176`（提交 `00cf824`）：Ubuntu GCC/Clang/sanitizers 与 Windows MSVC 映射探针、Release/Debug 各 **45/45 CTest**、示例/消费者/库-only 通过；原 Windows 31 映射失败修复；macOS arm64 与 Clang+libc++ 仅映射探针通过（整库因缺 chrono tzdb code=22 未验证）。见 `docs/STEP16A-WINDOWS-SPSC-RESULT.md`。
- **Step16B 最终真实 CI 已验证（run `51709506062`，提交 `3bcbaa1`）**：六 job 全绿——`ubuntu-gcc`（g++ 15.2.0）、`ubuntu-clang`（clang 21.1.8）与 `ubuntu-clang-libcxx`（clang 21.1.8 `-stdlib=libc++`）Release/Debug 各 **46/46 CTest**（旧 45 目标保留 + `45_posix_time_backend_test`）、示例 13–22、3 份安装消费者校验、库-only、平台探针通过；`ubuntu-gcc-sanitizers` ASan+UBSan/TSan 各 46/46；`windows-msvc`（MSVC 19.52.37032 x64）Release/Debug 各 46/46、示例/消费者/库-only 通过、后端 `chrono-tzdb`、映射 page=4096/gran=65536；`macos-appleclang`（Apple clang 21.0.0 arm64）Release/Debug 各 46/46、示例/消费者/库-only、后端 `posix-localtime_r`、映射 page=16384；`ubuntu-clang-libcxx` 后端 `posix-localtime_r`，不再跳过。三端 `test44` 诊断期 `bad_alloc` 清理回归均在真实 runner 通过。日志见 `build/step16b_work/ci_run_51709506062/` 与 `docs/STEP16B-PLATFORM-RC-RESULT.md`。
- **Step16B 本地补充实测**：Linux x86_64 GCC 16.2.1 / Clang 23.1.7 + libstdc++：`verify_release.sh` Release/Debug/ASan+UBSan/TSan 各 **46/46 CTest**、示例 13–22、模块化头、单头文件 **417,784 B** SHA-256 `d5fca65c95023559bcf5bc9f2c4dcf9006bc102c2cdacf3dc1b9677fd68ae600`、安装/导出/消费者（单配置实际 `CMAKE_BUILD_TYPE`、`ink_log_DIR`、编译命令与运行探针，含 `Ninja Multi-Config` 正/负例）、库-only、独立映射探针与负向别名对照、测试钩子符号 0（含 `ink_log_mapping_test_hook`/`ink_log_rotating_test_hook`/`ink_log_time_test_hook`）、`39`/`40`/`42`/`43`/`44` 各 50 轮与 17 100 轮通过；本地 libc++ 23.1.7 `ci_check.sh` 也通过 Release/Debug 46/46、示例和消费者（`backend=posix-localtime_r`）。test34 新增轮转失败空流/日期失败回归（7281 assertions/15 cases）、test44 新增三端适用诊断期 `bad_alloc` 清理回归（259/4）、test45 强制 POSIX 固定时区/夏令时/负时间戳/轮转日期回归（45/4）；能力探针错误分类与消费者漏/错 build type 负向门禁均按预期失败；见 `docs/STEP16B-PLATFORM-RC-RESULT.md` 与 `build/step16b_work/{final2_verify_*,local_libcxx,consumer_checks,gates,probes}`。0.3-4 历史基线见 `docs/STEP11-0.2-4-RESULT.md`/`docs/STEP15-0.3-4-RESULT.md`。
- **TSan / 惰性物化测试**：`17_pipeline_test` 使用仅在 `INK_LOG_ASYNC_TEST_HOOKS` 下启用的 `on_backend_thread_start` 钩子统计真正启动的后台线程（物化前 0、首次使用后 1），不再读取 `/proc/self/task` 绝对线程数；Step16B 本地 Linux GCC/Clang TSan 46/46 与最终 CI run 51709506062 的 `ubuntu-gcc-sanitizers` TSan 46/46（含 17）均通过，不排除该测试。
- **SPSC 原生双镜像与支持条件**：所有成功初始化的异步队列必须有真实双镜像；Linux 使用 `shm_open`+`mmap(MAP_SHARED|MAP_FIXED)`，Windows 使用 `VirtualAlloc2`+`MEM_RESERVE_PLACEHOLDER`+`MEM_PRESERVE_PLACEHOLDER`+`MapViewOfFile3`+`UnmapViewOfFileEx`（Windows 10 1803+ 动态解析，缺失时异步初始化明确失败），macOS 使用 `mach_vm_allocate`+`mach_vm_remap`（目标 `base+M`、`VM_FLAGS_FIXED|VM_FLAGS_OVERWRITE`、`copy=FALSE`）；池化失败不切换到普通缓冲区/堆/跳尾填充。逻辑容量 `Q`（`capacity()`）与视图长度 `M`（`view_length()`）分离，`M=max(Q,平台粒度)`，后备/虚拟成本为 `M`/`2*M`（Windows 粒度常见 64KiB、macOS 页常见 16KiB、Linux 页 4KiB；虚拟地址数不等同常驻物理内存）；不支持异步的其它 Unix 平台会抛明确错误，但同步日志仍可编译使用。
- **Step16B 时间后端与平台边界**：Linux libstdc++ 与 Windows MSVC 保留 `std::chrono` tzdb；macOS AppleClang + libc++ 与 Linux Clang + libc++ 按 `<version>`/标准库 `_LIBCPP_VERSION` 编译期选择 POSIX `localtime_r`（不依赖 libc++ 私有 tzdb 宏、不检查 `__clang__` 单独判断），`TimeFormatter` 失败输出定长 23 字节 `INVALID-TIME-VALUE-0000`，Rotating 日期转换失败抛 `LogError` 并保持原文件；POSIX 后端按进程 `TZ`/`tzset()` 语义，可能与 libstdc++ `current_zone()` 不同，不宣称任意 TZ 等价。**真实 runner 已实测**：run `51709506062` 中 macOS AppleClang 21.0.0 arm64 与 Ubuntu Clang 21.1.8 + libc++ 均 `time_backend=posix-localtime_r` 且整库 46/46 通过；Windows MSVC 与 Ubuntu libstdc++ 为 `chrono-tzdb`。剩余未实测：Intel macOS 4K 页、Linux ARM64/其他架构、其他非 Linux/macOS Unix 异步（显式不支持，同步日志仍可编译）；本地 test45 为强制 POSIX 固定输入测试，不能单独替代宿主 libc++ 实测，但本地 libc++ 23.1.7 整库 ci_check 与真实 libc++/macOS runner 已补充证据。
- **Windows/MSVC 真实 runner 已验证（Step16B 最终）**：MSVC 19.52.37032 x64 通过映射探针（page=4096/gran=65536）、Release/Debug 各 46/46 CTest、示例 13–22、安装/消费者、库-only、平台探针；`time_backend=chrono-tzdb`；Windows 消费者使用 CMake 生成的 `-std:c++23` 通过校验。Step16B 的 Rotating 失败修复、RAII 守卫、`test44` 与 `test34` 回归均在 Windows runner 实际通过；`45_posix_time_backend_test` 在非 POSIX 平台仅运行跳过用例。Windows 新映射仍要求 Windows 10 1803+ 动态 API，不保留普通缓冲回退。
- **未实测平台的具体限制**：Windows 控制台 ANSI 颜色需要终端支持，`SetThreadDescription` 需 Windows 10 1607+ 且动态解析失败时仅保留 TLS 线程名；Windows 原生双镜像需要 Windows 10 1803+ 的 `VirtualAlloc2`/`MapViewOfFile3`/`UnmapViewOfFileEx`，缺失时明确失败；POSIX `pthread_setname_np` 仅 Linux 分支调用；无 `fsync`/`_commit` 的平台 `sync()` 仅完成 flush 并返回；详见 `docs/COMPATIBILITY.md`。

---

## 4. 核心限制与未实现功能

**已实现并测试（0.2.0）**：

- 旧模板/管道 API 与公开 `Runtime`/`Logger`/工厂 API；
- 五级等级、编译期裁剪、运行时级别/过滤、flush 阈值/周期；
- raw-only/rendered-only/mixed、raw-only 安全 skip 与不安全回退（A2 Universal Bridge 下仍保持 `pattern_calls()==0`）、事件元数据、Json legacy/event；
- **A2 Universal Public Bridge**：公开 Runtime 内部 8 EngineVariant，`INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE` 默认 1，宏 0 回滚 24 变体；
- **D1 TLS MRU 快速槽**：`INK_LOG_ENABLE_TLS_MRU_FASTPATH` 默认 1，宏 0 回滚线性扫描；
- SinkConfig 所有权/唯一 Runtime 绑定、事务回滚、Runtime 生命周期线性化/显式 stop/幂等停止；
- ManualPump、`flush()`/`sync()`/`stop()` 语义、安装/导出与公开头编译测试；
- `RotatingFileSink::Config::flush_interval == 0` 每次 write 后自动 flush、`>0` 按时间间隔自动 flush（同步/异步/ManualPump/轮转/异常恢复测试覆盖）；
- 单头文件可复现生成；正式生产预处理无任何测试钩子符号。

**尚未实现（明确未承诺）**：

- `LogRecordView.raw_message` / native raw 语义 / 任意 Pattern 的 Pattern-free raw（当前 raw-only skip 仅安全 Pattern + legacy body 兼容）；
- 运行中动态增删/替换 Sink 或版本化 DispatchPlan（需新建 Runtime）；
- 新复杂批处理 DSL、跨进程日志消费者、Intel macOS 4K 页/ARM Linux 等其他架构实测；macOS arm64、Clang+libc++ 与 Windows Step16B 已由真实 CI 验证；
- 长消息独立拥有路径/可增长公开输出语义（当前保持 1024B 截断 + marker；同步长消息 >1024B 仍可能存在既有分配和二次格式化）；
- `writev`/`std::ofstream`/`std::println(FILE*,...)` 生产替代（无稳定全面收益与语义证据，不采用）。

**未来可选工作（0.2 仅记录/设计，未改生产实现）**：

- `RotatingFileSink` 日期/时区边界缓存（当前每条转换；涉及时区/DST/轮转跨平台语义，0.2 不实现）；
- 同步长消息探测+回退重复格式化/分配优化（当前保留既有行为，避免改变异常/截断语义）；
- 长命线程跨多 Core/Runtime 的 TLS 缓存淘汰/上限策略（D1 已解决主要延迟；D2 仅保留设计）；
- 清理/隔离 `INK_LOG_ASYNC_FORMAT_MODE` 实验分支与 benchmark-only 代码；
- 跨平台完整 CI 已覆盖 Linux GCC/Clang/libc++、sanitizers、Windows MSVC、macOS arm64；剩余 ARM 其他架构与固定硬件/频率的最终发布基线复测（Step16A 历史基准仍需按最终代码复测）；
- 0.2-3 可选设计项（C 跨平台时区证明、B 自定义 formatter 语义政策决策、`flush_interval` 之外行为整理等）未进入 0.2 生产实现。

---

## 5. 贡献与发布验证

- 发布检查入口：`scripts/verify_release.sh`（所有路径由脚本所在项目根目录推导，不依赖项目外绝对路径；默认构建到 `build/step11-release-check`，可用 `INK_LOG_BUILD_ROOT` 覆盖）。它执行：
  - 单头文件只读生成两次比较 + 仓库 `log.hpp` 逐字节一致性 + SHA-256（过期头负向测试见 0.3-4 记录）；
  - 正式预处理结果测试钩子符号 0 检查（含 `ink_log_mapping_test_hook`/`ink_log_rotating_test_hook`/`ink_log_time_test_hook`）；
  - 0.2.0 版本检查、A2/D1 默认宏状态检查（默认开启、8 变体）及两个回滚宏构建检查（24 变体/D1 线性扫描）；
  - 能力探针（基础程序→`std::format`→实际时间后端，保存各阶段编译/运行日志；POSIX 后端的 chrono tzdb 仅信息记录）；`ci_check.sh`/`verify_release.sh`/`platform_probe.sh`/workflow 对必须能力失败直接失败，不跳过；
  - 独立原生 SPSC 映射探针（`scripts/mapping_probe.sh`，直接编译 `src/memory.hpp`，不依赖 chrono tzdb/std::format/Catch2）+ 负向别名对照（本地记录）；
  - Release/Debug/ASan+UBSan/TSan 全量 CTest（46 个目标，含 17_pipeline_test、44_mapping_failure_test 与新增 45_posix_time_backend_test；非 POSIX 平台 test45 仅跳过 POSIX 用例，不排除）；
  - Release 示例构建（含 21_rotating_flush_interval）与运行；
  - 模块化头独立 TU 编译/运行；
  - `RotatingFileSink flush_interval=0` 语义测试（test34）显式检查；
  - `cmake --install` 暂存安装 + 安装后 `<ink_log/log.hpp>` 公开探针 + `find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者构建/运行与版本探针；`scripts/check_consumer_build.py` 校验实际 `CMAKE_BUILD_TYPE`/多配置 `--config` 产物、`ink_log_DIR` 位于安装前缀、编译命令使用安装 include 与 C++23 标准标志、运行输出 `PLATFORM_PROBE_OK`/`mapping_mirrored=1`/与能力探针一致的 `time_backend=`；
  - 测试 39 enabled/disabled、40、42、43、44 映射失败/清理各连续 50 轮（含回滚目标）；`17_pipeline_test` 连续 100 轮；
  - 若可用则 Clang 公开头编译/运行探针；libc++ 已由本地 23.1.7 与真实 runner 21.1.8/macOS AppleClang 21 整库验证（本地强制 POSIX test45 仅作固定输入测试，自动后端由 capability/示例/消费者证实）。
- 单头文件生成：`python3 amalgamate.py src/log.hpp -o log.hpp --force`（字节可复现，无时间戳）。
- 许可：MIT，见 [LICENSE](LICENSE)。版本变更：[CHANGELOG.md](CHANGELOG.md)。版本/兼容策略：[docs/COMPATIBILITY.md](docs/COMPATIBILITY.md)。0.2 最终结果：[docs/STEP11-0.2-4-RESULT.md](docs/STEP11-0.2-4-RESULT.md)。
- 历史设计笔记归档：[docs/LEGACY-DESIGN-NOTES.md](docs/LEGACY-DESIGN-NOTES.md)（部分内容已被当前实现替代，以本 README/COMPATIBILITY 为准）。
