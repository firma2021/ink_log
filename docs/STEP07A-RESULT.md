# ink_log Step 07A 实施报告：公开 Runtime、Logger 与 Sink API

状态：已完成第一版非模板优先的公开入口 `ink_log::Runtime`、`ink_log::Logger`、`ink_log::async()` / `sync()`、`ink_log::console()` / `file()` / `rotating_file()` / `json()` / `json_event()` 与 `SinkConfig`/选项类型；接入统一 `DispatchPlan`/`RuntimeSink`/`RuntimeSinkAdapter` 与现有 `AsyncLoggerCore`/`AsyncLogger`/`SyncLogger` 提交、SPSC、后台线程、flush/stop/error 路径；新增同步/异步/生命周期/并发/差分/零分配测试、公开 API 基准、故障注入，以及 Release/Debug/ASan+UBSan/TSan/CTest/示例/单头文件/模块化验证。未创建第二套日志引擎，未删除或改写旧 `sync_logger<>`/`async_logger<>`/`LoggerPipe`/旧 Sink concept/`FormattedMsg`，未改变 SPSC、帧布局、事件时间、文本 Pattern 默认语义和现有 JsonSink 输出。

## 1. 现有行为审计与目标 API 差异

| 现有组件 | 现状 | 与目标 API 的差异 / Step 07A 决策 |
| --- | --- | --- |
| `SharedBackend<SinkList<...>>` | 编译期固定 Sink 类型绑定，多个 `AsyncLogger` 共享 Core；析构只 flush，无公开 `stop()`/`sync()`、无 Runtime 生命周期锁 | 保留旧 API；新增 `RuntimeState` 通过同一 `AsyncLoggerCore` 驱动运行时桥接 Sink；Runtime 拥有共享状态/Backend，显式 `stop()` 幂等、`flush()`/`sync()` 语义分开 |
| `LoggerPipe<...>` | 惰性物化、模板类型随 Sink/Pattern 累积；保留旧 DSL | 完全保留，不扩展新惰性模板能力；公开 `Logger` 不再依赖管道模板 |
| `AsyncLogger<...>` | 编译期 `SinkList`、`BufferCapacity`/`FullPolicy`；析构自动 flush，无公开 `stop/sync` | 增加默认关闭的 `RuntimeConfigurable` 模板参数以支持公开 Runtime 的队列容量/Block/Drop 运行时配置；增加 `stop()`/`sync()` 转发；旧模板参数/路径保持 |
| `SyncLogger<...>` | 模板 `ThreadSafety`；有 `flush`，无 `stop/sync` | 增加 `sync()`（flush + Sink::sync）与幂等 `stop()`（同步引擎等价 flush）；旧行为不变 |
| `RuntimeSink`/`DispatchPlan` | 内部虚拟 Sink 边界、配置阶段计划、`RuntimeSinkAdapter` | 公开工厂通过 `OwningRuntimeSink` 拥有旧 Sink；`RuntimeSink::sync()` 默认退化为 flush；桥接 Sink 复用既有 `SinkList` 分发和 `dispatch_runtime_plan_*` |
| `LogRecordView`/`RenderedLine` | 单次分发非拥有视图 | 公开 `RuntimeSink` 契约明确禁止保存；`Logger` 句柄只保存共享状态指针与名称标签 |

## 2. 新公开 API 示例与类型职责

### 2.1 最小同步/异步示例

```cpp
#include <ink_log/log.hpp> // 等价单头文件 log.hpp

// 同步：RuntimeState 拥有 SyncLogger + 不可变 DispatchPlan/Sink
auto sync_log = ink_log::sync(
    "sync_app",
    {ink_log::file("app.log"), ink_log::console()},
    {.level = LogLevel::info,
     .pattern = ink_log::PatternPreset::minimal_pattern});
sync_log.info("hello {}", 1);       // 无宏接口
LOG_INFO(sync_log, "warn {}", 2);   // 旧宏接口同样可用
sync_log.flush();                   // 刷新用户态 Sink 缓冲
sync_log.sync();                    // flush + Sink::sync（文件 Sink 为 fsync/_commit）

// 异步：默认后台线程，RuntimeState 拥有 AsyncLoggerCore
auto async_log = ink_log::async(
    "app",
    {ink_log::console(), ink_log::file("app.log")},
    {.queue_capacity = 512 * 1024,
     .overflow = ink_log::Overflow::block,
     .polling = ink_log::Polling::balanced,
     .level = LogLevel::info});
async_log.info("User {} logged in", user_id);
async_log.warn("Queue usage {}%", usage);
async_log.flush();
async_log.sync();
```

### 2.2 显式 Runtime（共享 Backend）

```cpp
ink_log::Runtime runtime({.queue_capacity = 4 * 1024 * 1024,
                          .overflow = ink_log::Overflow::block});
auto db = runtime.async_logger("db", {ink_log::file("db.log")});
auto http = runtime.async_logger("http"); // 共享同一 Runtime/Backend/Sink 集合
LOG_INFO(db, "query {}", 42);
LOG_INFO(http, "request {}", "/");
runtime.flush();
runtime.sync();
runtime.stop();

// 也可在 Runtime 构造时一次配置 Sink 集合：
ink_log::Runtime rt2({.queue_capacity = 256 * 1024},
                     {ink_log::console(), ink_log::file("all.log")});
auto audit = rt2.async_logger("audit");
```

### 2.3 工厂与类型职责

| 类型/函数 | 职责 |
| --- | --- |
| `ink_log::Logger` | 非模板轻量句柄：`shared_ptr<detail::RuntimeState>` + 名称标签；可复制、可移动、可保存为类成员；提供 `info/debug/...` 继承自旧 `::Logger` CRTP、旧 `LOG_*` 宏兼容（`log_macro`）、`flush()`、`sync()`、`poll()`、`stop()`、`set_level()`、`set_flush_on/every()`、`set_filters()`、`set_error_handler()`、`name()`、`valid()` |
| `ink_log::Runtime` | 拥有一个异步共享 `RuntimeState`（Core/线程/Sink/计划）；不可复制/移动；`async_logger(name[, sinks])` 创建共享句柄；`flush/sync/poll/stop` 控制整个 Runtime；析构调用 `stop()` |
| `ink_log::SinkConfig` | 拥有型值类型（`shared_ptr<RuntimeSink>`）；复制共享同一 Sink 实例，移动转移，空指针构造抛 `LogError` |
| `ink_log::console(...)` | 包装 `ConsoleSink`（默认 `ColorMode::Auto` / `ColorStyle::HeaderOnly`，颜色只在写出层） |
| `ink_log::file(path[, mode])` | 包装 `FileSink`（默认 `Mode::Append`，打开失败抛 `LogError`） |
| `ink_log::rotating_file(path[, config])` | 包装 `RotatingFileSink`（默认大小为 100MB / 10 备份 / 3s flush，保持 `sink_local_time`） |
| `ink_log::json(path[, mode])` | 默认 legacy `JsonSink`（消费者写出时时间/线程名） |
| `ink_log::json_event(path[, mode])` | 显式 `JsonEventSink`（raw-record、生产者事件时间/线程快照） |
| `ink_log::sink(old_sink)` | 旧 Sink concept 值通过 `OwningRuntimeSink`/`RuntimeSinkAdapter` 接入，保持旧 `FormattedMsg` 语义 |
| `ink_log::runtime_sink(shared_ptr<RuntimeSink>)` / `SinkConfig{shared}` | 自定义 `RuntimeSink` 接入 |
| `ink_log::AsyncOptions` / `RuntimeOptions` | 异步配置：默认见第 4 节 |
| `ink_log::SyncOptions` | 同步配置：默认 `level=info`、`pattern=default_pattern` |
| `ink_log::Overflow` / `Polling` / `PatternPreset` / `JsonMetadataMode` | 公开枚举（`Overflow::{drop,block}`；`Polling::{balanced,low_latency,power_saving}`；`PatternPreset::{default_pattern,minimal_pattern}`；`JsonMetadataMode` 别名） |
| `ink_log::RuntimeSink` | 公开内部实验边界别名（全局 `RuntimeSink`）：`requirements()`、`write_record()`、`write_line()`、`flush()`、`sync()`（默认退化为 flush）；`requirements()` 只允许配置阶段调用 |

## 3. 所有权、线程安全与生命周期契约

### 3.1 所有权

- `RuntimeState`（由 `Runtime`/`Logger` 共享持有）拥有 `dispatch_`（`vector<shared_ptr<RuntimeSink>>` + 构建后不可变的 `DispatchPlan`）与 `engine_`（既有 `SyncLogger`/`AsyncLogger` 引擎变体）。`Runtime` 与 `Logger` 句柄均持有 `shared_ptr<RuntimeState>`；`SinkConfig`、`RuntimeState`、`Logger` 的引用计数决定生命周期。
- `Runtime` 拥有 Backend（异步引擎 Core 与后台线程）和 Sink；同一 `Runtime` 创建的多个 `Logger` 共享同一 `RuntimeState`、同一 Core/队列/Sink 集合/不可变计划；不同 `Runtime` 各自拥有独立 Backend，不产生隐式全局线程。
- `Logger` 是轻量共享句柄：复制只增加 `shared_ptr` 引用并不复制引擎/队列；移动转移句柄，移动后源句柄 `valid()==false` 且所有操作为安全 no-op；`Logger` 析构只释放引用，不停止仍有其他持有者的共享 Runtime。
- 独立 `ink_log::async()/sync()` 没有显式 Runtime 持有者时，最后一个 Logger 句柄释放后 `RuntimeState` 析构按顺序 `stop()/flush` 再销毁 Sink；有显式 Runtime 时，Runtime 析构调用 `stop()` 停止/排空/刷新，即使仍有 Logger 句柄存活也标记不再接受新日志；Sink 的实际析构发生在最后一个持有者释放时（避免 use-after-free），此前 Sink 已被停止/刷新。
- Runtime 构造/首次 `async_logger(name, sinks)` 配置 Sink 并构建 `DispatchPlan`；此后 Sink 集合和计划不可变。首次配置后再次给 `async_logger` 传非空 Sink 会抛 `LogError`（明确禁止运行中增删 Sink）；不传 Sink 的 `async_logger(name)` 共享现有集合。
- `Logger` 的 `name()` 是运行时句柄标签；Step 07A 不改变帧布局，默认 Pattern/记录 `logger_name` 沿用引擎固定名 `"runtime"`（见第 8 节限制）。

### 3.2 线程、flush、sync、poll、stop 语义

| 操作 | 语义 |
| --- | --- |
| `Logger::flush()` / `Runtime::flush()` | 等待调用前提交的目标消息被消费并刷新所有 Sink 的用户态缓冲；异步后台模式使用既有 flush ticket/写位置边界，不宣称 fsync 落盘保证；ManualPump 模式在当前线程先消费可见消息再刷新；sync 引擎在互斥区刷新 |
| `Logger::sync()` / `Runtime::sync()` | 在 flush 语义之上执行 `Sink::sync()`：文件类内置 Sink（`FileSink`/`RotatingFileSink`/`JsonSink` legacy/event）执行 flush + `fsync`（Windows `_commit`）；Console/未知旧 Sink 无 `sync` 时由 `RuntimeSinkAdapter` 退化为 flush；后台异步模式通过新增 Core sync ticket 在后端消费线程执行，ManualPump/已停止状态在 `consumer_mutex` 下执行，避免与 Sink 单写者并发竞争 |
| `Logger::poll()` / `Runtime::poll()` | 仅 ManualPump 异步模式消费当前可见消息，返回是否有数据；不刷新 Sink、不落盘；后台线程/同步引擎返回 `false` |
| `Logger::stop()` / `Runtime::stop()` | 幂等、并发安全：设置 accepting=false，等待其他并发 stop 完成后返回；异步 Core 停止后台线程、排空/刷新、结算 flush 票据并处理待处理 sync 请求；同步引擎等价刷新；stop 后新提交日志为 no-op，`flush()/sync()` 仍可安全检查/完成；析构按 stop→排空/刷新→释放 Sink 顺序 |
| `Logger::set_level/flush_on/flush_every/filters/error_handler` | 转发到共享引擎，作用于同一 Runtime 的所有 Logger 句柄；并发语义沿用既有 Core/SyncLogger |
| 并发调用 | `Logger` 复制/析构共享引用计数线程安全；多线程提交沿用每线程 SPSC；后台 flush/sync/stop 通过既有 Core 控制锁/票据与新增 sync 票据串行化；SyncLogger 保持 `ThreadSafe::True` 内部互斥 |

## 4. 默认值与兼容策略

| 配置 | 默认值 | 说明/测试 |
| --- | --- | --- |
| 同步/异步模式 | 显式 `sync()` / `async()`；`Runtime` 为异步共享 Backend | 不提供隐式全局默认 logger；旧的全局 `LOG_INFO("...")` console() 仍保留 |
| 默认日志级别 | `LogLevel::info` | `AsyncOptions`/`SyncOptions` 默认，静态与运行期断言覆盖 |
| 默认 Sink | `ink_log::console()`（`ConsoleSink` Auto/HeaderOnly） | 空 Sink 列表自动补默认 Console；`capture_stdout` 测试验证输出含 `[INFO] ...` |
| 异步队列容量 | `256 * 1024` 字节 | `AsyncOptions::queue_capacity` 默认/`Runtime::queue_capacity()` 测试；`AsyncLoggerCore` 每线程 ring |
| 满队列策略 | `Overflow::drop`（默认）/`Overflow::block` | 映射到既有 `QueueFullPolicy`；公开 Drop/Block 行为测试（小 ring Drop 丢帧可观察、Block 完整交付） |
| Polling | `Polling::balanced` 为唯一实现 | `low_latency`/`power_saving` 构造时明确抛 `LogError`（不伪装已实现） |
| Pattern | 默认 `DefaultPattern`（`[time] [level] msg`，与旧默认一致）；可选 `PatternPreset::minimal_pattern` | 不改变默认文本语义；minimal 用于新旧 API 字节差分和需要无时间戳场景 |
| Json 模式 | `ink_log::json()` 为 legacy `JsonSink`；`ink_log::json_event()` 显式事件模式 | legacy 消费者时间/线程、event 生产者事件时间/线程；新旧工厂差分测试与既有 20/34 测试通过 |
| Runtime Backend 共享 | 同一 Runtime 的多个 Logger 共享一个 Backend/Core；多个 Runtime 各自独立 | `test36` 多句柄一次 flush 消费全部消息；`Runtime` 非拷贝/非移动 |
| 默认线程数/命名 | 每个异步 Runtime 1 个后台线程（`manual_pump=true` 时 0 个）；线程名沿用现有 Core 默认未命名行为；同步引擎无线程 | 未额外创建全局线程；`Logger`/`Runtime` 不修改现有线程命名 API |
| 同步线程安全 | `SyncLogger<..., ThreadSafe::True>` 固定开启 | 公开 `sync()` 并发提交/刷新安全，未新增模板参数 |
| 旧 API 兼容 | `sync_logger<>`, `async_logger<>`, `LoggerPipe`, `Sink` concept, `FormattedMsg`, `SharedBackend` 保留 | 旧全部 01–35 CTest 通过；旧 API 基准与修改前同量级 |

新增公开入口全部包装现有引擎：
- 公开异步引擎类型为既有 `AsyncLogger<Pattern, PublicSinks, "runtime", ..., RuntimeConfigurable=true>`，仅增加运行时容量/满队列策略分支（旧模板 `RuntimeConfigurable=false` 代码路径完全消除）；
- 公开同步引擎为既有 `SyncLogger<Pattern, PublicSinks, ThreadSafe::True, "runtime">`；
- 公开 `SinkConfig` 使用新增 `OwningRuntimeSink` 持有旧 Sink 并内部委托既有 `RuntimeSinkAdapter`；渲染/raw/计划分发仍走 `DispatchPlan`/`dispatch_runtime_plan_*`；
- `core::sync_sinks()` 只增加独立 sync 控制票据/后端服务点，不触碰现有 `flush_request/flush_done`、SPSC/ring/trampoline 帧布局或生命周期状态机。

## 5. RuntimeSink::requirements 查询次数证据

- 配置阶段：`RuntimeState` 构造/首次配置调用 `make_dispatch_plan<Pattern>()`，每个 `RuntimeSink::requirements()` 恰好调用一次；之后 `dispatch_runtime_plan_*`/`flush_runtime_plan`/`sync_runtime_plan` 均只遍历已构建计划，不调用 `requirements()`。
- `test/36_public_api_test.cpp`（17 cases / 136 assertions）：
  - Runtime 构造 + 多 Logger 共享 + 5 条日志 + flush/sync/flush：自定义 `CaptureRuntimeSink` 的 `requirements_calls == 1`，`line_calls/record_calls` 正确；holistic 多 Sink（plain/color/raw/legacy File）各自 `requirements_calls == 1`。
  - 复制/移动 Logger、类成员保存、同一 Runtime 多个 Logger 句柄继续写日志后，`requirements_calls` 仍为 1。
  - raw RuntimeSink（生产者事件元数据）在生产者线程退出 + ManualPump 延迟消费后仍为 1，且 `LogRecordView` 的 message/logger/source/thread/thread_id/event_time 捕获正确。
- 故障注入：临时在 `PublicLineBridge::write_line` 热路径额外调用 `all_sinks.front()->requirements()`，`test36` 立即失败（`6 == 1`、`2 == 1`），退出码 42，证明测试对热路径重复查询敏感。

## 6. 新旧 API 差分、生命周期/并发/异常测试

### 6.1 新旧 API 输出差分

| 场景（`test36`） | 结果 |
| --- | --- |
| 同步 MinimalPattern 多行/引号/多消息 旧 `sync_logger<>() | MinimalPattern{} | FileSink` vs 新 `ink_log::sync(..., {.pattern=minimal})` | 文件字节完全相等 |
| 异步 ManualPump MinimalPattern 旧 `async_logger<>() | ManualPump{} | MinimalPattern{} | FileSink` vs 新 `ink_log::async(..., {.pattern=minimal,.manual_pump=true,.overflow=block})` | 文件字节完全相等 |
| JSON legacy 旧 `JsonSink` vs 新 `ink_log::json()` | `time`/`thread` normalize 后逐字节相等；`msg` 引号/反斜杠/制表/控制字符/换行转义字段完全相等；`thread` 为当前线程名 |
| JSON event 旧 `JsonEventSink` vs 新 `ink_log::json_event()` | normalize 后逐字节相等；`msg`/`level` 完全相等；生产者线程名相同；time 为 23 字符有效事件时间 |
| 既有测试 20/33/34/35 | legacy/event 兼容、Sink 需求与 raw dispatch 继续通过 |

### 6.2 生命周期/析构/异常/并发

`test/36_public_api_test.cpp` 覆盖：

- **默认值与构造异常**：`AsyncOptions`/`SyncOptions` 默认静态与运行期断言；`queue_capacity=0`、`Polling::low_latency/power_saving`、缺失目录 FileSink、空 `SinkConfig` 均抛 `LogError`；失败构造不泄漏线程，随后正常构造仍工作。
- **Logger 复制/移动/类成员**：复制句柄共享状态依次提交；移动构造/移动赋值后源 `valid()==false` 且 no-op；`Holder` 类成员保存后继续写；移动/赋值后目标正常 flush。
- **Logger 析构不停止共享 Runtime**：作用域内 Logger 析构后未触发 flush（消息仍在队列），Runtime 继续创建后续 Logger 并一次 flush 交付两条消息。
- **独立句柄/Runtime 析构**：无显式 Runtime 时最后句柄释放按 stop/flush 排空（未显式 flush 也写出）；显式 Runtime 析构先停止/排空/刷新，外部存活 Logger 新日志为 no-op，`flush/sync/stop` 安全且不追加输出；最后句柄释放后 Sink 析构（weak_ptr 过期）。
- **Sink 所有权/视图生命周期**：Runtime 持有自定义 RuntimeSink 后外部 shared_ptr reset 仍可写出；Logger 句柄存活期间保持 Sink 存活；生产者线程退出 + ManualPump 延迟 flush 后 raw `LogRecordView` 捕获内容有效；Sink 仅在回调内复制视图，不保存 `string_view`；`SinkConfig` 复制/移动共享所有权且 requirements 只配置一次。
- **旧 Sink 适配异常恢复**：旧 `ThrowLegacySink` 在 `RuntimeSinkAdapter` 中抛 `runtime_error` 被捕获并通过 ErrorHandler 上报，不产生半条输出；下一条消息恢复输出（修复了 `RuntimeSinkAdapter::call_legacy` 误标 `noexcept` 导致 terminate 的缺陷）。
- **poll/flush/sync 语义分离**：ManualPump `poll()` 消费并写 Sink 但 `flush_calls==0`、第二次 `poll()==false`；`flush()` 消费剩余消息并刷新 Sink；`sync()` 额外调用 `Sink::sync()`。
- **并发 flush/sync/stop + 提交**：4 个生产者线程各 100 条 + 初始 10 条已 flush 消息；并发 40 次 flush、15 次 sync、多个并发 `stop()`；join 后所有输出行完整可解析、无半条，stop 后新日志被忽略且不增长，sync 回调至少一次。
- **队列选项**：Drop 小 ring/ManualPump 不消费导致确定性丢帧且错误含 dropped；Block 小 ring/后台线程 300 条全部交付。
- **零分配热路径**：公开异步 ManualPump 预热后 50 条 `LOG_INFO` + flush 在全局 `operator new/new[]` 窗口分配 0 次；bench14 新旧 API 稳态 `allocs_per_msg=0.0000`。

故障注入（临时副本 `/tmp/ink07a/fault*`，未改项目源码）：
1. 临时移除 `Runtime::async_logger` 的不可变 Sink 检查 → `test36` 在 `REQUIRE_THROWS_AS(runtime.async_logger("c",{console()}), LogError)` 失败，退出码 42；日志 `fault1_run.log`。
2. 临时在 `PublicLineBridge::write_line` 热路径重查 `requirements()` → `test36` requirements 计数断言失败（`6 == 1` / `2 == 1`），退出码 42；日志 `fault2_run.log`。

## 7. 性能与分配对比

基准 `bench/14_public_api.cpp`（CMake 目标 `bench_public_api`，20000 条 × 7 轮 + 冷启动 + 稳态分配窗口 + 交付校验；taskset CPU4-7；MinimalPattern + 旧 NullSink 确保相同 Sink 语义）。两轮原始结果：

```text
Run1
SYNC api=old p50_ns=61.69 p99_ns=63.46 cold_ns=62.92 allocs_per_msg=0.0000 delivered_ok=1
SYNC api=new p50_ns=81.93 p99_ns=82.11 cold_ns=78.46 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_FRONT api=old p50_ns=18.41 p99_ns=18.59 cold_ns=982.58 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_FRONT api=new p50_ns=29.65 p99_ns=29.79 cold_ns=992.09 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_E2E api=old p50_ns=130.38 p99_ns=131.63 cold_ns=134.76 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_E2E api=new p50_ns=138.63 p99_ns=142.12 cold_ns=140.01 allocs_per_msg=0.0000 delivered_ok=1
Run2
SYNC api=old p50_ns=62.47 p99_ns=63.05 cold_ns=62.91 allocs_per_msg=0.0000 delivered_ok=1
SYNC api=new p50_ns=78.21 p99_ns=78.46 cold_ns=78.20 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_FRONT api=old p50_ns=18.42 p99_ns=18.46 cold_ns=927.98 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_FRONT api=new p50_ns=28.40 p99_ns=28.51 cold_ns=992.80 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_E2E api=old p50_ns=107.85 p99_ns=119.33 cold_ns=136.07 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_E2E api=new p50_ns=121.48 p99_ns=139.32 cold_ns=144.51 allocs_per_msg=0.0000 delivered_ok=1
```

- 结果解读：旧 API 代码路径保持原样；新公开 API 因非模板 `Logger` 状态访问/引擎变体分支和旧 Sink 经 `RuntimeSinkAdapter` 虚拟边界分发，同轮次每分钟级开销：同步约 +16–20ns/msg、异步前端约 +10–11ns/msg、异步端到端约 +8–14ns/msg（不同主机频率下绝对 P50 变化明显，故以同轮次 old/new 对照为准）；所有场景 `allocs_per_msg=0.0000`、`delivered_ok=1`。`ASYNC_FRONT cold_ns` 含首次线程/上下文创建成本（约 0.9–1.0µs/msg 批量摊分），稳态 P50/P99 单独报告。
- 旧 API 全量基准/测试分析：既有 `21_allocation_test`、`29_sync_allocation`、`31_async_format_alloc`、`35_logrecord_dispatch` 等零分配/生命周期测试全通过；旧 API 未产生新的动态分配或全局线程。

## 8. 修改文件与验证结果

### 8.1 修改/新增文件

- `src/public_api.hpp`（新增）：公开 `Runtime`、`Logger`、`SinkConfig`、选项/枚举、`console/file/rotating_file/json/json_event/sink/runtime_sink` 工厂、桥接 Sink、`RuntimeState`/引擎变体与生命周期/并发实现。
- `src/async_core.hpp`：新增独立 sync 请求/完成票据、后端消费线程 `service_pending_sink_sync()`、stop 期间结算 sync 请求；既有 flush ticket/SPSC/ring/trampoline/状态机未改。
- `src/async_logger.hpp`：增加默认关闭 `RuntimeConfigurable` 模板参数（运行时容量/满队列策略）、`set_runtime_queue_config()`、`stop()`、`sync()`；旧模板路径不变。
- `src/sync_logger.hpp`：增加 `sync()`（互斥区 Sink::sync）与幂等 `stop()`。
- `src/dispatch_plan.hpp`：`RuntimeSink::sync()` 默认退化 flush；拆分 `dispatch_runtime_plan_raw/rendered`、`sync_runtime_plan`；修复 `RuntimeSinkAdapter::call_legacy` 误标 `noexcept` 导致旧 Sink 异常无法捕获。
- `src/sink_list.hpp`：新增 `sink_sync()`/`sync_all_sinks()`（无 sync 方法的旧 Sink 退化 flush）。
- `src/stream_io.hpp`：新增 `sync_file_stream()`（Linux/Unix `fsync`，Windows `_commit`，其他平台省略）。
- `src/file_sink.hpp`、`src/rotating_file_sink.hpp`、`src/json_sink.hpp`：新增 `sync()` = flush + 持久化；不改变 write/flush/输出格式/时间语义。
- `src/macros.hpp`：`log_dispatch` 优先检测公开 `Logger::log_macro`，保留同步编译期格式栈缓冲、异步延迟格式化；旧引擎分支不变。
- `src/log.hpp`：加入 `public_api.hpp`。
- `log.hpp`：`python3 amalgamate.py src/log.hpp -o log.hpp --force` 重新生成（29 个文件，327183 字节，sha256 `a40491978aaa77e8c80c453950c3468e0fb7f1568af74de885913e8c59b814cf`），再次生成逐字节一致。
- `test/36_public_api_test.cpp`（新增，17 cases / 136 assertions）。
- `test/CMakeLists.txt`：加入 36 号测试（共 34 个 CTest 目标）。
- `test/34_producer_metadata_test.cpp`：仅修正 TSan 下暴露的既有跨队列时间断言竞态（将 `legacy_time`/`event_time` 全序假设改为检查 event_time 落在生产者提交窗口内；不改变库语义/输出）。
- `bench/14_public_api.cpp`（新增）、`bench/CMakeLists.txt`：登记新旧 API 基准（目标 `bench_public_api`）。
- `docs/STEP07A-RESULT.md`（本报告）。

### 8.2 全量测试与 sanitizer

```bash
# Release
100% tests passed out of 34   Total Test time = 0.38 sec
# Debug
100% tests passed out of 34   Total Test time = 4.30 sec
# ASan + UBSan (RelWithDebInfo, -fsanitize=address,undefined -fno-sanitize-recover=all,
#   ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1)
100% tests passed out of 34   Total Test time = 1.02 sec
# TSan (RelWithDebInfo, -fsanitize=thread -g, TSAN_OPTIONS=halt_on_error=1)
33/34 passed；唯一失败为既有 17_pipeline_test 绝对线程数断言（3 == 2）
TSAN_OPTIONS=halt_on_error=1 ctest -E "ink_log.17_pipeline_test"
=> 33/33 passed (1.32 sec)，无 ThreadSanitizer 数据竞争报告
```

- `36_public_api_test`：17 cases / 136 assertions（Release/Debug/ASan+UBSan/TSan 全通过）；所有既有 01–35 测试继续通过。
- 保留 **TSan `17_pipeline_test` 绝对线程数说明**：依赖 `/proc/self/task` 实际线程数，TSan 内部线程会使其绝对线程数断言失败（Step 05A 最小复现 `start=1/with_thread=3`）。本次 TSan 仅此既有断言失败，排除后 33/33 通过，无数据竞争报告。
- 示例构建：Release `INK_LOG_BUILD_EXAMPLES=ON` 全量编译通过。
- 单头文件/模块化：`cmp` 逐字节一致；独立 TU 分别包含 `src/log.hpp`、根 `log.hpp`、`src/public_api.hpp` 均编译/运行通过；正式预处理 `log.hpp` 中测试钩子符号计数为 0。
- 原始日志保存于 `/home/firma/ink_log_step07a_work/`：`ctest_{release,debug,asan_ubsan,tsan,tsan_exclude17}.log`、`build_*.log`、`bench14_run{1,2}.txt`、`fault{1,2}_*.log`、`amalgamate.log`、`log_preprocessed.ii`。

## 9. 未覆盖项、兼容边界与后续限制

- **公开 Logger 名称标签**：`Logger::name()` 保存运行时名称，但 Step 07A 不改变帧布局/Pattern 默认语义，未把运行时名称注入记录/Pattern 的 `LoggerName` 字段；默认 Pattern 不包含 logger name，raw `LogRecordView.logger_name` 目前为内部固定 `"runtime"`。若后续需要按 Logger 名称输出，需要显式帧/记录名称字段设计并评估帧成本。
- **动态配置限制**：不支持运行中增删/替换 Sink、切换 Runtime Sink 集合或重新发布计划；首次配置后非空 Sink 再次传入抛 `LogError`。后续若支持，需版本化不可变 `DispatchPlan` 并保证旧计划引用下的 Sink 存活/回收顺序，以及生产者读取计划的内存序。
- **Polling 策略**：仅实现 `Polling::balanced`（沿用现有 Core notify/idle wait）；`low_latency`/`power_saving` 公开枚举但构造明确拒绝，不伪装已实现。
- **同步引擎线程安全**：公开 `sync()` 固定 `ThreadSafe::True`，未暴露单线程 `ThreadSafe::False` 选项（旧 `sync_logger<>` 仍可选择）；若需要公开选项，应在后续 API 阶段增加并测量锁消除收益。
- **异步公共包装开销**：旧 API 无额外虚调用/分配；新 API 通过 `RuntimeSink` 虚拟边界与引擎变体分发，bench14 同轮次显示每消息数纳秒到十余纳秒包装开销（已量化）；进一步优化可考虑按 Sink 组合做静态特化或减少引擎变体，但不得破坏不可变 `DispatchPlan`/非拥有视图契约。
- **sync 持久化平台差异**：内置文件 Sink 在 Unix 使用 `fsync`、Windows 使用 `_commit`；其他平台/第三方自定义 `RuntimeSink` 若未覆盖 `sync()` 默认退化为 flush，不能保证掉电持久性；`flush()` 始终只是用户态缓冲刷新。Console 无持久化语义。
- **视图生命周期契约**：`RuntimeSink::write_record/write_line` 收到的 `LogRecordView`/`RenderedLine` 只在当前回调期间有效（`message/source/producer_thread_name` 指向当前帧/局部缓冲）；Sink 若保存非拥有视图属于违约，测试用计数/复制捕获验证合规路径，未用类型系统强制。Sink 回调/虚方法 `noexcept`，旧 Sink 异常由适配器捕获上报。
- **未覆盖平台**：仅验证 Linux x86_64、GCC 16.2.1/libstdc++、C++23；未验证 Clang/libc++、Windows/MSVC、ARM；基准受主机频率/调度波动影响，已给出两轮原始结果。
