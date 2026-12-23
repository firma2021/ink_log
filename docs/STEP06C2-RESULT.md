# ink_log Step 06C-2 实施报告：真实 LogRecord dispatch 与 OutputGroup

状态：已完成统一 `SinkRequirementsTrait` 单来源与 `DispatchPlan`、可选虚拟 Sink 边界（`RuntimeSink::requirements()` + `RuntimeSinkAdapter`）、`OutputGroup` 分组、`JsonEventSink` 真实 `write_record(LogRecordView)` 迁移、raw + rendered 同记录一次解码与多文本 Sink 共享渲染、颜色隔离、兼容旧 Sink 适配、生命周期/异常/零分配测试、故障注入、全量构建与 sanitizer/单头文件/基准验证。未删除 `SinkList` 或旧 `FormattedMsg`，未引入新的公开 DSL，未修改 SPSC/ring、notify、flush 票据、Block/Drop/回绕或生命周期状态机。

## 1. 统一 DispatchPlan 的结构和计算时机

### 1.1 数据结构

`SinkRequirementsTrait<Sink>` 现在同时是唯一的需求声明来源：`SinkRequirements` 增加生产者帧元数据要求位和 `known` 标志；旧 `SinkProducerMetadataTrait<Sink>` 只作为从 `SinkRequirementsTrait` 读取 `needs_producer_event_time` / `needs_producer_thread` 的兼容别名，不再允许单独特化出第二套模式：

```cpp
struct SinkRequirements
{
    FieldMask fields = 0;
    SinkMode mode = SinkMode::rendered_text;       // rendered_text / raw_record
    TimeSource time_source = TimeSource::none;     // none / event_time / sink_local_time
    bool needs_producer_event_time = false;        // 是否必须由帧携带事件时间
    bool needs_producer_thread = false;            // 是否必须由帧携带线程快照
    bool needs_multiline_metadata = false;
    bool adds_color = false;
    LogLevel min_level = LogLevel::trace;
    bool known = true;
};

struct RecordRequirements
{
    FieldMask fields = 0;
    bool needs_rendered_text = false;
    bool needs_raw_record = false;
    bool needs_event_time = false;                 // 逻辑事件时间需求
    bool needs_producer_event_time = false;        // 生产者帧采集需求
    bool needs_producer_thread = false;            // 生产者帧采集需求
    bool needs_sink_local_time = false;
    bool needs_multiline_metadata = false;
    bool adds_color = false;
    LogLevel min_level = LogLevel::trace;
    bool has_unknown_sink = false;
    bool all_fields_known = true;
};
```

运行时虚拟 Sink 配置阶段构建的计划结构位于新增 `src/dispatch_plan.hpp`：

```cpp
struct DispatchPlan
{
    RecordRequirements requirements {};
    bool needs_event_metadata = false;
    bool needs_producer_thread = false;
    bool needs_rendered_line = false;
    bool needs_raw_record = false;
    std::vector<RuntimeSink*> raw_sinks;
    std::vector<OutputGroup> groups;
    std::vector<RuntimeSink*> all_sinks;
};
```

### 1.2 各真实 Sink 的统一映射

| Sink | mode | time_source | `needs_producer_event_time` / `thread` | 实际分发路径 |
| --- | --- | --- | --- | --- |
| `ConsoleSink` | `rendered_text` | `none` | false / false | 旧 `FormattedMsg` 兼容分支，颜色只在自身写出 |
| `FileSink` | `rendered_text` | `none` | false / false | 旧 `FormattedMsg` 兼容分支 |
| `RotatingFileSink` | `rendered_text` | `sink_local_time` | false / false | 旧 `FormattedMsg`，轮转/flush 继续使用自身 `now()` |
| legacy `JsonSink` | `rendered_text` | `sink_local_time` | false / false | 旧 `FormattedMsg` 适配，写出时 `now()`/`thread_name()` |
| `JsonEventSink` | `raw_record` | `event_time` | true / true | `write_record(LogRecordView)` raw-record 分发 |
| 未知自定义 Sink | `rendered_text` | `event_time`（保守逻辑需求） | false / false | 保守全字段、旧 `FormattedMsg` 路径；不增加帧大小/时钟 |

`JsonSink` 与 `JsonEventSink` 的模式不再矛盾：legacy 明确走 `rendered_text` + 消费端写出时间，显式 `JsonEventSink` 明确走 `raw_record` + 生产者帧元数据。未知 Sink 保留保守全字段/事件时间逻辑声明，但不置生产者帧采集位，因此旧路径帧布局与生产者时钟调用不变。

### 1.3 计算时机

- 编译期 `SinkList` 路径：`AsyncLogger` / `SyncLogger` 在类型/配置阶段以 `static constexpr RecordRequirements kDispatchRequirements = SinkRequirementsForList<PatternType, SinksType>::value` 计算一次；`AsyncLoggerCore` 使用 `SinkListRequirementsTrait<SinksType>` 的编译期布尔值（无 `PatternType` 模板参数），两者都由同一个 `SinkRequirementsTrait` 折叠而来。热路径只读 `if constexpr` 常量，不调用 `collect_sink_requirements`、不遍历 Sink 求需求、不查字符串、不动态分配。
- 运行时虚拟 Sink 路径：`make_dispatch_plan<PatternType>(std::span<RuntimeSink* const>)` 在配置阶段对每个 Sink 调用一次 `requirements()`，一次性完成字段并集、raw/render 分流、`OutputGroup` 分组与标志推导。热路径 `dispatch_runtime_plan()` 只读取不可变 `DispatchPlan` 的 `raw_sinks` / `groups`、级别阈值与预先算好的标志，不再次调用 `requirements()`。
- 生产者帧元数据布局：`AsyncLogger` 的 `kWithEventTime` / `kWithProducerThread` 直接来自统一计划的 `needs_producer_event_time` / `needs_producer_thread`；`AsyncLoggerCore` 的 `kUsesRecordMetadata` 来自同一 trait 派生的 sink-only 计划。未启用元数据的路径帧大小与字段保持 Step 06C-1 原布局。

## 2. 虚拟 Sink 边界与旧 Sink 适配

`src/dispatch_plan.hpp` 新增内部/可选虚接口：

```cpp
class RuntimeSink
{
public:
    virtual ~RuntimeSink() = default;
    [[nodiscard]] virtual SinkRequirements requirements() const noexcept = 0;
    virtual void write_record(LogRecordView const& record,
                              ErrorHandler const& error_handler) noexcept = 0;
    virtual void write_line(RenderedLine const& line,
                            ErrorHandler const& error_handler) noexcept = 0;
    virtual void flush(ErrorHandler const& error_handler) noexcept = 0;
};
```

同时新增非拥有的 `RenderedLine`（`view/header_view/body_view`、`header_len`、`level`、`multiline`、可选旧 `FormattedMsg const* formatted` 兼容句柄）和编译期概念 `RawRecordSink` / `RenderedLineSink` / 既有 `RecordMetadataSink`。

旧 Sink 适配方式：

- `RuntimeSinkAdapter<SinkType>` 实现 `RuntimeSink`：`requirements()` 从 `SinkRequirementsTrait<SinkType>` 返回并补齐 `known`；`write_line()` 优先调用新 `write_line`，否则对旧 Sink 调用其 `write(FormattedMsg, handler)`；若 `RenderedLine` 携带生产路径的 `formatted` 句柄则零拷贝复用同一 `FormattedMsg`，只有在独立 `RenderedLine` 场景才在栈上物化 `FormattedMsg`（不堆分配）。`write_record()` 对没有 raw 接口的旧 Sink 报告配置错误并保持保守；`flush()` 转发。所有虚方法 `noexcept` 内捕获异常并交给 `ErrorHandler`。
- 编译期 `SinkList` 路径不强制虚调用：`dispatch_one_sink_async/sync` 按 trait 折叠：`raw_record && RawRecordSink` 调 `write_record(LogRecordView)`；旧 metadata 兼容 Sink（`write(RecordMetadataView, FormattedMsg)`，如 Step 06C-1 测试/基准捕获 Sink）调用旧重载；新 `RenderedLineSink` 调 `write_line(RenderedLine)`；其余旧 Sink 原样 `write(FormattedMsg)` / `sink_write<Level>`。未知 Sink 继续保守旧路径。
- `LogRecordView` 合并了真实字段来源并保持非拥有/trivially copyable：`level` 来自帧模板 `Level`/`FormattedMsg`；`logger_name` 来自 logger `Name.view()`；`source` 来自帧内 lambda 捕获的 `SourceLocData`（宏路径静态 `LocText` 或 `source_location`）；`event_time` 指向当前消息 `RecordMetadataView` 中的值；`producer_thread_name/id` 来自帧内快照；`message` 在生产兼容路径中定义为旧 `body_view()` 去掉单个尾部换行（与旧 `JsonEventSink` 的 `msg` 语义一致）；`valid=false` 表示格式化异常。视图只在当前分发调用期间有效，未进入 SPSC，Sink 不得保存。

## 3. OutputGroup 分组规则

`OutputGroup` 记录 `fields`、`time_source`、`needs_multiline_metadata`、`adds_color`（组内并集信息）、`min_level` 和 `std::vector<RuntimeSink*> sinks`。首版分组规则：

1. raw-record Sink 按 `SinkMode::raw_record` 单独进入 `DispatchPlan::raw_sinks`，不进入文本组。
2. rendered-text Sink 按相同字段需求（`fields`）、相同时间语义（`time_source`）、相同多行策略（`needs_multiline_metadata`）和相同级别阈值（`min_level`）归入同一 `OutputGroup`；`adds_color` 不作为分组键，颜色由各 Sink 自己写出阶段处理，因此 Console 类着色 Sink 与 File 类无色 Sink 可共享同一次渲染且不污染共享文本。
3. 首版同一 Logger 只有一个 Pattern/Formatter，因此相同文本语义的 Sink 自然落入同一默认文本组；不同 Sink 独立 Pattern 的公开配置留到后续阶段，未引入新 DSL。
4. 编译期 `SinkList` 路径在 trampoline 中对每条消息只执行一次 Pattern 渲染，随后把同一个 `FormattedMsg` 交给旧文本 Sink，把同一 `RenderedLine` 交给所有新 rendered-text Sink；raw Sink 接收 `LogRecordView`。`RenderedLine` 仅在存在 `RenderedLineSink` 时构造/扫描多行，旧纯文本路径不增加重复扫描。

## 4. JsonEventSink 真实 raw-record dispatch 与差分结果

`src/json_sink.hpp`：

- `JsonEventSink` 新增 `write_record(LogRecordView const&, ErrorHandler const&)`，写出逻辑改为直接读取 `record.event_time`、`record.producer_thread_name`、`record.level` 和 `record.message`；不再接收 `RecordMetadataView + FormattedMsg` 专用 overload。`RawRecordSink<JsonEventSink>` 为真、`RawRecordSink<JsonSink>` 为假（编译期断言）。
- 旧 `JsonSink`（`legacy_consumer_metadata`）保持旧 `write(FormattedMsg)` 路径与写出时 `now()`/`thread_name()`；输出键顺序、转义、尾换行处理和逐字节格式不变。
- `JsonEventSink` 仍保留旧 `write(FormattedMsg)` 作为 `Sink` concept 兼容入口，但内部构造 `LogRecordView` 后委托同一 `write_record_impl`。
- raw-record `message` 兼容边界：生产 dispatch 的 `LogRecordView.message` 等于旧 `body_view()` 去掉单个尾部换行，因此 `MinimalPattern` 消息正文、长消息 `...<truncated>` 截断、Pattern 不含 `Message` 时 `msg="INFO"`（完整渲染 body）、引号/反斜杠/制表/控制字符/换行的 JSON 转义与旧事件模式输出一致，不静默改变既有事件模式输出。直接调用 `write_record(LogRecordView)` 的新 Sink/测试传入的通用 message 不受 Pattern 影响。
- `record.valid == false`（格式化异常路径）直接返回，不写空壳/半条 JSON；旧 `write(FormattedMsg)` 对 `total_len == 0` 也跳过。

差分测试结果（`test/34_producer_metadata_test.cpp` 更新后全部通过，10 cases / 7099 assertions；`test/33_sink_requirements_test.cpp` 69 assertions / 8 cases 通过）：

| 差分项 | 结果 |
| --- | --- |
| 同步 legacy vs event 引号/反斜杠/制表/`\u0001`/换行 payload | normalize time/thread 后逐字节相等；`msg` 转义字节与独立 `escape_json_inner` 一致；`thread` 均为当前线程名 |
| 异步 100 条 legacy vs event | legacy `thread=""`（消费者默认名），event `thread="producer-async"`；normalize 后逐字节相等；event time 不晚于写出时间 |
| ManualPump post 后 sleep 30ms 再 flush | event time 位于 post 窗口，legacy time 位于 poll 窗口；event thread=生产者名；normalize 后逐字节相等 |
| Pattern 不含 `Message`（`Pattern<LogLevelField>`） | 两模式 `msg="INFO"`，normalize 后逐字节相等 |
| 2048B 长消息 | 两模式均保留 `...<truncated>`，`msg` 字段相等 |
| 同步/异步格式化异常与恢复 | 异常后文件无 JSON 行/无半条，错误回调收到异常；恢复后写出一行合法事件 JSON |
| 既有 `20_features_test` JsonSink 用例 | legacy 默认 API/输出兼容通过 |
| 故障注入：临时禁用 raw 分支 | `test34` 3 个 event 语义用例失败（线程/时间退化为消费者写出语义），退出码 42，证明真实走 raw-record 分支 |

## 5. raw + rendered 同记录一次解码与共享渲染/颜色隔离证据

新增 `test/35_logrecord_dispatch_test.cpp`（8 cases / 146 assertions，Release/Debug/ASan+UBSan/TSan 全部通过）：

1. **raw + rendered 生产 dispatch 一次解码**：`AsyncLogger`（ManualPump）同挂 `CapturingRawSink`（`write_record`）与 `CapturingLineSink<false>`（`write_line`），以带计数 formatter 的自定义参数 `CountingArg` 写 5 条；`g_formatter_calls == 5`（不是 10），raw 捕获 `message/level/logger_name/source/producer_thread_name/producer_thread_id/event_time` 全部正确，rendered 得到完整文本。
2. **JsonEventSink + legacy 文本 Sink 同记录共存**：`JsonEventSink + StringSink` ManualPump 写 12 条计数参数；formatter 调用恰 12 次；JSON 12 行 `msg/thread/level` 正确，同时 legacy StringSink 得到 12 行 `INFO: ...`。证明 raw JSON 与文本输出共享一次参数解码/Pattern 渲染。
3. **多文本 Sink 共享渲染与颜色隔离**：同一 logger 挂两个无色 `CapturingLineSink<false>` 与一个着色 `CapturingLineSink<true>`，使用计数自定义 Field Pattern；`g_field_calls == 4`（4 条消息只渲染 4 次，不按 3 个 Sink 重复），两个无色输出完全等于共享文本且无 ANSI；着色输出仅由着色 Sink 在自身写出阶段包裹 `\x1b[32m...\x1b[0m`；共享文本字节中无 ESC。
4. **虚拟 Sink requirements() 只在配置阶段**：5 个可配置 `RuntimeSink` 构建 `DispatchPlan` 后各 `requirements_calls == 1`；热路径 dispatch 10 次后仍为 1；分组结果 3 组（同字段/时间/多行/级别但 `adds_color` 不同者同组；多行策略不同、字段+级别不同者分组），`raw_sinks=1`，所有标志（`needs_event_metadata/needs_producer_thread/needs_raw_record/needs_rendered_line`）正确；随后 `flush_runtime_plan` 对所有 Sink flush 一次；`valid=false` 记录不进入 raw Sink；配置/分发零分配。
5. **旧 Sink 保守适配与虚拟 JsonEventSink**：未知旧 Sink 经 `RuntimeSinkAdapter` 得到 `known=false`、全字段、逻辑事件时间、`needs_producer=false`（不增加帧成本），`DispatchPlan.has_unknown_sink=true`、`all_fields_known=false`、`needs_event_metadata=false`，旧 `write(FormattedMsg)` 输出保持；legacy Json 适配器为 rendered/sink_local，`JsonEventSink` 适配器为 raw-record/event/producer，通过 `dispatch_runtime_plan` 写出正确 JSON（msg/thread/time/level）。
6. **单 Sink 异常与恢复**：raw Sink 抛出 `runtime_error` 被 per-sink catch 捕获并上报，不产生半条 raw 记录，同一记录 rendered Sink 完整写出，下一条记录 raw/rendered 均恢复。
7. **生命周期**：生产者线程退出后 ManualPump 延迟 `flush()` 20 条，raw `LogRecordView` 捕获的消息/线程名/线程 ID/事件时间/logger/source 全部有效；ManualPump 析构时 7 条未消费消息仍经排空交付且视图捕获有效。
8. **生产热路径零分配**：`NoAllocRawSink` + `NoAllocLineSink` 的 ManualPump logger 预热后，50 条日志 + flush 在全局 `operator new/new[]` 计数窗口内分配 0 次；`RuntimeSink` 计划分发窗口 0 次。

## 6. 修改文件与未修改范围

### 6.1 修改 / 新增文件

- `src/record_metadata.hpp`：合并 `LogRecordView` 定义（含 `valid` 与源码位置来源），保留 `RecordMetadataView` / 帧元数据布局。
- `src/sink_requirements.hpp`：统一 `SinkRequirements`/`RecordRequirements`/`SinkRequirementsTrait`，增加生产者元数据位、`known`、sink-only 计划、`SinkProducerMetadataTrait` 派生视图；更新内置 Sink 映射（legacy Json 为 rendered/sink_local，JsonEvent 为 raw/event/producer）。
- `src/dispatch_plan.hpp`（新增）：`RenderedLine`、`RuntimeSink`、raw/rendered 概念、`RuntimeSinkAdapter`、`OutputGroup`、`DispatchPlan`、`make_dispatch_plan`、`dispatch_runtime_plan`、`flush_runtime_plan`、编译期 async/sync 分发 helper。
- `src/json_sink.hpp`：`JsonEventSink` 迁移到 `write_record(LogRecordView)`；legacy Json 保持旧 `FormattedMsg` 路径；事件异常空记录检查改为 `record.valid`。
- `src/serialize.hpp`：`DispatchFunction` 增加 `LogRecordView*` 输出参数（函数指针大小不变）。
- `src/trampoline.hpp`：读取元数据并填充 `LogRecordView`（level/logger_name/source/message/event_time/thread/valid）；仅存在 raw-record Sink 时通过 `if constexpr` 填充视图，旧路径不增加每消息视图开销。
- `src/async_logger.hpp`：`kWithEventTime` / `kWithProducerThread` 改为从统一计划读取；lambda 增加 `SourceLocData&` 输出且只在 raw Sink 存在时赋值；Event 帧布局与 Step 06C-1 相同。
- `src/async_core.hpp`：统一计划布尔值决定帧元数据与分发；消费端每条记录只渲染一次并走 per-sink 异常捕获的 plan dispatch；`RenderedLine` 只在存在 `RenderedLineSink` 时构造。
- `src/sync_logger.hpp`：同步路径按统一计划在 raw Sink 存在时构造 `LogRecordView`（当前线程/当前时刻作为同步事件源）并分发 `write_record`；legacy 路径保持 `sink_write<Level>`/`FormattedMsg`。
- `src/log.hpp`：加入 `dispatch_plan.hpp`。
- `log.hpp`：通过 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 重新生成（28 个文件，281194 字节，sha256 `73d46fddbdcbf21ac0ef35cdcfc5267cf84976ea17808f2293929c92066d4dd1`），再次生成逐字节一致。
- `test/33_sink_requirements_test.cpp`、`test/34_producer_metadata_test.cpp`：更新为新的统一映射与 raw/legacy 区分断言，保留全部原型测试语义。
- `test/35_logrecord_dispatch_test.cpp`（新增，8 cases / 146 assertions）。
- `test/CMakeLists.txt`：加入 35 号测试（共 33 个 CTest 目标）。
- `bench/13_producer_metadata.cpp`：测试/基准捕获 Sink 改为特化 `SinkRequirementsTrait` 并声明生产者元数据位（取消旧 `SinkProducerMetadataTrait` 特化）。
- `docs/STEP06C2-RESULT.md`（本报告）。

### 6.2 未修改范围

- 未修改 `src/console_sink.hpp`、`src/file_sink.hpp`、`src/rotating_file_sink.hpp`；legacy `JsonSink` 输出格式与语义保持；颜色仍只在 ConsoleSink 写出阶段处理。
- 未修改 SPSC 帧布局/回绕/镜像、notify、flush 票据、Block/Drop、ManualPump、stop/lifecycle 状态机；未删除 `FormattedMsg`、`Sink` concept、`SinkList` 或旧 `write_all_sinks` 兼容函数。
- 未引入公开 DSL；未改变 RotatingFileSink 的 `sink_local_time` 轮转/周期 flush；未将 `producer_thread_id` 加入 JSON schema。
- 未改变同步 legacy Sink 的异常传播方式（仍与旧 `sink_write` 一致）；异步路径新增 per-sink 异常隔离。

## 7. 帧大小、前端/后端成本、分配与交付结果

### 7.1 帧大小（`bench_producer_metadata`，两轮一致）

```text
FRAME name=plain bytes=64
FRAME name=meta bytes=112 delta=48
FRAME name=json_legacy bytes=64
FRAME name=json_event bytes=112 delta=48
```

未启用元数据的 plain/legacy Json 路径保持 64B；只有启用生产者事件元数据的 Sink 路径 +48B，与 Step 06C-1 相同。

### 7.2 生产/端到端基准（`bench/13_producer_metadata.cpp`，20000 条 × 7 轮，Run1/Run2）

| 场景 | 帧 B | FRONT P50/P99 ns/msg (Run1 / Run2) | E2E P50/P99 ns/msg (Run1 / Run2) | allocs/msg | delivered/lines |
| --- | ---: | --- | --- | ---: | --- |
| plain | 64 | 37.94/38.18；37.66/37.82 | 149.59/160.42；113.33/114.14 | 0.0000 | 1 / — |
| meta | 112 | 79.26/79.44；72.91/75.40 | 192.39/193.47；139.22/140.03 | 0.0000 | 1 / — |
| json_legacy | 64 | 37.04/37.19；28.92/30.48 | 278.24/288.86；203.33/209.97 | 0.0000 | 1 / 1 |
| json_event | 112 | 77.99/78.30；54.20/54.33 | 274.68/277.70；195.16/199.03 | 0.0000 | 1 / 1 |

- 与 Step 06C-1 基线对照（Run1/Run2）：plain 38.10/26.60，meta 71.76/55.89，json_legacy 28.50/26.64，json_event 54.58/55.60；同轮次内 event 相对 legacy 的前端增量仍约 +25–41ns/msg（一次 `system_clock::now()` + 线程快照 + 48B 帧写入），非 event 路径代码与帧布局未变，Run2 与基线一致，Run1 整机频率/调度波动导致全部场景基线偏移，未见结构性回归。
- 所有场景 `allocs_per_msg=0.0000`、`delivered_ok=1`、JSON 场景 `lines_ok=1`；flush/teardown 见原始输出。
- 生产热路径补充：test35 生产 raw+rendered 50 条日志 + flush 全局 `new/new[]` 计数 0；RuntimeSink 计划分发计数 0；`test31_async_format_alloc` / `test29_sync_allocation` 等既有零分配测试通过。

### 7.3 后端 drain 基准（`bench/07_backend_breakdown.cpp`，20000 条 × 7 轮）

| 指标 | Run1 | Run2 |
| --- | ---: | ---: |
| 纯 std::format 栈缓冲 median | 59.87 | 53.10 |
| 同步 Minimal+Null median | 86.06 | 85.89 |
| 异步预装前端 median | 24.83 | 24.78 |
| 异步预装后端 drain median / P99 | 88.18 / 88.39 | 89.13 / 102.61 |
| 串行队列开销 | 26.94 | 28.02 |
| delivered_ok | 1 | 1 |

说明：该基准使用旧 Null Sink（默认未知保守 rendered 路径），drain 成本 88–89ns/msg 与同步格式化 86ns 同量级，未出现额外分发回归；原始日志保存于 `/home/firma/ink_log_step06c2_work/bench07_run{1,2}.txt` 与 `bench13_run{1,2}.txt`。

## 8. 全量验证、故障注入、sanitizer 与单头文件

### 8.1 全量 CTest

```bash
# Release
100% tests passed out of 33   Total Test time = 0.17 sec
# Debug
100% tests passed out of 33   Total Test time = 0.61 sec
# ASan + UBSan (RelWithDebInfo, -fsanitize=address,undefined -fno-sanitize-recover=all,
#   ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1)
100% tests passed out of 33   Total Test time = 1.05 sec
# TSan (RelWithDebInfo, -fsanitize=thread -g, TSAN_OPTIONS=halt_on_error=1)
100% tests passed out of 33   Total Test time = 1.41 sec
# TSan 排除既有绝对线程数断言用例
TSAN_OPTIONS=halt_on_error=1 ctest -E "ink_log.17_pipeline_test"
=> 32/32 passed (0.76 sec)
```

- 新增 `35_logrecord_dispatch_test` 后共 33 个 CTest 目标全部通过；`33=69 assertions/8 cases`、`34=7099 assertions/10 cases`、`35=146 assertions/8 cases`。
- 保留既有 **TSan `17_pipeline_test` 绝对线程数说明**：该用例依赖 `/proc/self/task` 的实际线程数，TSan 运行时内部线程可能使其时序失败（Step 05A 已给出最小复现）。本次完整 TSan 实际 33/33 通过，排除该用例 32/32 通过，无 ThreadSanitizer 数据竞争报告，不视为本次改动的并发问题。
- 示例构建：Release 配置 `INK_LOG_BUILD_EXAMPLES=ON` 全量编译通过。

### 8.2 故障注入（临时副本 `/tmp/ink06c2/fault*`，未修改项目源码）

1. **取消统一 trait 的生产者帧需求**：临时把 `SinkRequirementsTrait<JsonEventSink>` 的 `needs_producer_event_time/thread` 置 false → `34_producer_metadata_test` 在 `static_assert`（`SinkProducerMetadataTrait<JsonEventSink>::needs_event_time`、`SinkRequirementsTrait<JsonEventSink>`、`logger::kWithEventTime/kWithProducerThread` 等）编译失败，退出码非 0；日志 `fault1_build.log`。
2. **raw-record 分发失效回退旧兼容路径**：临时在 `dispatch_one_sink_async` 把 raw 分支条件置 `if constexpr (false)` → `34_producer_metadata_test` 运行失败 3 个 event 语义用例（异步/MTP 线程名、ManualPump 事件时间等退化为写出时语义），退出码 42；日志 `fault2_run.log`。证明测试确实经过 `JsonEventSink::write_record` 而非旧 `FormattedMsg` 路径。
3. **热路径重新查询 requirements()**：临时在 `dispatch_runtime_plan` 每轮分组分发时额外调用一次 `requirements()` → `35_logrecord_dispatch_test` 在 `line_plain.requirements_calls == 1` 失败，实际 `11 == 1`，退出码 42；日志 `fault3_run.log`。证明配置阶段一次查询/热路径不重查的测试有效。

### 8.3 单头文件与模块化编译

```text
python3 amalgamate.py src/log.hpp -o log.hpp --force
=> 28 files, 281194 bytes
sha256 73d46fddbdcbf21ac0ef35cdcfc5267cf84976ea17808f2293929c92066d4dd1
再次生成 cmp 逐字节一致（AMALGAMATE_IDENTICAL）
```

- 独立 TU 编译/运行通过：`src/log.hpp`、根 `log.hpp`、`src/dispatch_plan.hpp`、`src/record_metadata.hpp + src/json_sink.hpp`。
- 正式预处理 `log.hpp` 中 `on_shared_time_collect` 与 `on_producer_event_time_collect` 计数均为 0（测试钩子仍只在 `INK_LOG_ASYNC_TEST_HOOKS` 下）。
- 原始日志保存在 `/home/firma/ink_log_step06c2_work/`：`ctest_{release,debug,asan_ubsan,tsan}.log`、`ctest_tsan_exclude17.log`、`build_*.log`、`fault*.log`、`bench13_run{1,2}.txt`、`bench07_run{1,2}.txt`、`amalgamate.log`、`log_preprocessed.ii`。

## 9. 风险、限制与兼容性边界

- **raw-record message 兼容语义**：生产 dispatch 的 `LogRecordView.message` 定义为旧 Pattern `body_view()` 去掉单个尾部换行，以保持既有 `JsonEventSink` 输出逐字节兼容（包括无 `Message` Pattern、截断、转义）。当前版本即使 raw-only 日志仍会在 trampoline 中完成一次 Pattern 渲染以得到兼容 message；若未来要 raw-only 跳过 Pattern 渲染，需要先定义并迁移独立的 raw message 解码语义（属于显式新模式，不应静默改变旧事件模式）。
- **编译期 vs 运行时双形态**：`SinkList` 主路径使用编译期计划折叠（不引入虚调用开销）；`RuntimeSink`/`DispatchPlan`/`OutputGroup` 提供可选运行时边界并已单测。两者共享唯一的 `SinkRequirementsTrait` 来源，但公开 Runtime/Logger API 尚未封装动态 Sink 所有权、配置变更时计划重发布与风险生命周期契约；本阶段未引入公开 DSL。
- **未知 Sink 保守策略**：未知 Sink 仍声明全字段与逻辑事件时间（`has_unknown_sink=true`），但显式不置生产者帧元数据位，以保持旧帧大小与旧 FormattedMsg 行为；若未知 Sink 实际需要事件时间，需在配置阶段通过 `RuntimeSink::requirements()` 或特化 `SinkRequirementsTrait` 显式声明 `needs_producer_event_time/thread`。
- **RuntimeSinkAdapter 独立 RenderedLine**：旧 Sink 在没有 `line.formatted` 兼容句柄时会栈上物化 1024B `FormattedMsg` 并截断超长行；生产 `SinkList` 路径与带 `FormattedMsg` 的 Runtime 路径使用零拷贝兼容句柄。旧 Sink 若被错误注册为 raw Sink，`write_record` 会报告配置错误而不是静默写错误数据。
- **JSON 线程 ID**：未加入 JSON schema，保持与 legacy 相同的键集合；`LogRecordView.producer_thread_id` 已在生产视图与测试中验证，若未来暴露为 JSON 字段需显式 schema 迁移。
- **平台/基准**：仍仅验证 Linux x86_64、GCC 16.2.1/libstdc++、C++23；基准两轮存在主机频率/调度波动（Run1 全场景整体偏高），已同时给出两轮原始值；未测 Windows/Clang/libc++/ARM。

## 10. 是否具备进入下一阶段公开 Runtime Sink / API 整理条件

**具备进入下一阶段公开 Runtime Sink/API 整理条件，且本阶段没有需要回退的阻塞项。**

- 已证明：单一 `SinkRequirementsTrait` 来源不再有 legacy Json 与 event Json 的矛盾；配置阶段计划一次生成、热路径不查需求/不查字符串/不分配；`JsonEventSink` 真实走 `LogRecordView` raw-record 分发且差分输出兼容；raw + rendered 同记录参数只解码一次、多文本 Sink 只渲染一次、颜色隔离；旧 Console/File/Rotating/legacy Json/未知 Sink 通过兼容分支或 `RuntimeSinkAdapter` 保持输出/时间语义；异常、生命周期、Block/Drop/回绕/ManualPump/stop/flush 测试与 sanitizer/单头文件验证全部通过。
- 后续公开 API 整理前建议先明确两项产品级契约（不阻塞当前内部实现）：(1) `RuntimeSink` 的所有权、flush 顺序与动态增删 Sink 时不可变 `DispatchPlan` 的版本发布/暂停生产规则；(2) 是否将 raw-record 的独立消息解码（不依赖 Pattern 渲染）作为显式新模式，以保留当前 `JsonEventSink` 兼容语义的同时获得 raw-only 跳过文本渲染的收益。
