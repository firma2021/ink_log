# ink_log Step 06B 实施报告：SinkRequirements 与 LogRecordView 边界原型

状态：已完成 Sink/Field/时间语义审计、内部 `SinkMode`/`TimeSource`/`SinkRequirements`/`RecordRequirements`/`LogRecordView` 与配置阶段需求合并原型、测试用 raw-record/rendered-line Sink 与测试分发器、静态与运行时测试、两方向故障注入、全量构建验证。本阶段未替换现有 Sink concept/SinkList 分发，未修改任何现有 Sink、`FormattedMsg`、SPSC 帧布局或公开 API；JsonSink/RotatingFileSink 的实际输出时间语义保持原样，迁移项明确留给 Step 06C。

## 1. 当前 Sink 字段与时间语义审计表

| Sink | 当前实际读取的 `FormattedMsg`/外部数据 | 模式映射 | `fields` 映射 | `time_source` 映射 | 多行元数据映射 | `adds_color` 映射 | 当前实际行为 / 与目标契约的差距 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `ConsoleSink` | `buf`/`total_len`；`header_len`、`header_view()`、`body_view()` 用于多行重放；`level` 用于颜色和 stdout/stderr 选流 | `rendered_text` | `0`（消费 Pattern 已渲染文本） | `none` | `true` | `true` | 颜色只在写出阶段写入自己的 `FILE*`，共享文本不含 ANSI；与映射一致，未改行为。 |
| `FileSink` | `buf`/`total_len`；`header_view()`/`body_view()` 和 `body_has_newline` 做多行重放；`write_stream_unlocked` | `rendered_text` | `0` | `none` | `true` | `false` | 与映射一致；未改行为。 |
| `RotatingFileSink` | 仅 `buf`/`total_len`；**每次 `write_impl` 自行 `system_clock::now()`** 用于本地日期轮转、文件大小判断与 `flush_interval` 周期 flush；`init/open_file` 也用 now 初始化 `log_day/last_flush`；不读取 `header_view()`，不做多行 header 重放 | `rendered_text` | `0` | `sink_local_time` | `false` | `false` | 时间语义是 Sink 本地维护时间（轮转/flush 节奏），不是日志事件时间；当前在异步场景使用后端消费时刻，保留原行为；Step 06C 需决定是否保持/新增事件时间轮转，不得静默混用。 |
| `JsonSink` | 读取 `msg.level` 和 `msg.body_view()`（依赖 `header_len` 去掉 Pattern header，去掉末尾单换行）；**每次写入自行 `system_clock::now()`** 写入 JSON `"time"`；**每次写入自行 `ink_log::thread_name()`** 写入 JSON `"thread"`；线程局部 `std::string` 输出缓冲 | `raw_record`（目标契约） | `time \| message \| thread_name` | `event_time` | `false` | `false` | **当前实现与目标契约存在差距**：当前 `"time"` 是写入时/消费端时刻（异步下不是生产者事件时间），`"thread"` 是后端消费线程名而非生产者线程名；当前仍从 `FormattedMsg` 的 `body_view()` 取消息而非 `LogRecordView.message`。本阶段不改其实际输出，列作 06C 迁移项（见第 6 节）。 |
| 未知自定义 Sink（无 trait 特化） | 继续使用旧 `FormattedMsg` 路径；具体读取字段未知 | `rendered_text`（保守保留旧路径） | `all_fields_mask`（全部 7 位，保守） | `event_time`（保守保留事件时间需求） | `true`（保守） | `true`（保守；仅标记可能着色，不向共享文本注入 ANSI） | `SinkRequirementsTrait` 默认 `known = false`；不因无法识别而省略任何字段/时间；现有 `FormattedMsg` 分发路径不变。 |

补充：

- `LogLevelField`/`level` 不在 `LogField` 位掩码中（沿用 Step 06A 设计）：级别由帧模板参数/`FormattedMsg.level` 始终携带；`LogRecordView` 也始终包含 `level`。
- `TimeFmt` 仍自行取时（Step 06A 已记录）；`Time` 仍使用共享批次时间（异步下为后端批次时刻），这些属于格式化字段层面，不是 Json/Rotating 的 Sink 本地时间。
- 若 Sink 需要 `sink_local_time`，合并计划只设置 `needs_sink_local_time` 标志，不会把本地时间塞进事件记录/SPSC 帧，也不会强迫 Pattern 采集事件时间。

## 2. SinkRequirements、LogRecordView 与合并规则

实现位于新增内部头文件 `src/sink_requirements.hpp`（通过 `src/log.hpp` 纳入单头文件；不改变现有 Sink concept 或调用路径）：

```cpp
enum class SinkMode { rendered_text, raw_record };
enum class TimeSource { none, event_time, sink_local_time };

struct SinkRequirements
{
    FieldMask fields = 0;
    SinkMode mode = SinkMode::rendered_text;
    TimeSource time_source = TimeSource::none;
    bool needs_multiline_metadata = false;
    bool adds_color = false;
    LogLevel min_level = LogLevel::trace;
};

struct RecordRequirements
{
    FieldMask fields = 0;
    bool needs_rendered_text = false;
    bool needs_raw_record = false;
    bool needs_event_time = false;
    bool needs_sink_local_time = false;
    bool needs_multiline_metadata = false;
    bool adds_color = false;
    LogLevel min_level = LogLevel::trace;
    bool has_unknown_sink = false;
    bool all_fields_known = true;
};

struct LogRecordView
{
    LogLevel level = LogLevel::trace;
    std::string_view message {};
    SourceLocData source {std::string_view {}};
    std::string_view logger_name {};
    std::chrono::system_clock::time_point const* event_time = nullptr;
    std::string_view producer_thread_name {};
    std::uint64_t producer_thread_id = 0;
};
```

- **每 Sink 需求**：`template <typename Sink> struct SinkRequirementsTrait`，默认未知 Sink 为保守值 `fields = all_fields_mask`、`mode = rendered_text`、`time_source = event_time`、`needs_multiline_metadata = true`、`adds_color = true`、`known = false`。内置特化：`ConsoleSink`、`FileSink`、`RotatingFileSink`、`JsonSink`（值见第 1 节表）；未知 Sink 无特化自动保守。
- **合并函数**：`constexpr RecordRequirements merge_sink_requirements(RecordRequirements plan, const SinkRequirements& req)` 与 `template <typename PatternType, typename... SinkTypes> constexpr RecordRequirements collect_sink_requirements()`；另有 `SinkRequirementsForList<PatternType, SinkList<Sinks...>>::value` 便于在 `SinkList` 配置阶段直接取计划。
- **合并规则**（全部 `constexpr`/编译期折叠）：
  - `fields` 为 `pattern_fields_v<PatternType>` 与所有 Sink `fields` 的按位或；只要 `needs_event_time` 为真则加入 `LogField::time` 位。
  - `needs_event_time = pattern_needs_shared_time_v<PatternType> || (任一 Sink time_source == event_time)`。
  - `needs_sink_local_time = (任一 Sink time_source == sink_local_time)`，与 `needs_event_time` 相互独立；`sink_local_time` 不置位事件时间、不强迫生产者/帧携带时间。
  - `needs_rendered_text` / `needs_raw_record` 分别按模式 OR，因此 raw-record 与 rendered-text Sink 可以同时存在（`RecordRequirements` 用两个布尔表示并存；单 Sink 的 `SinkRequirements.mode` 仍是单一枚举）。
  - `needs_multiline_metadata`、`adds_color` 按 OR；`adds_color` 只表示“可能有 Sink 在自身写出阶段着色”，不向共享渲染文本注入 ANSI 字节。
  - `min_level` 取各 Sink `min_level` 的较宽松（枚举序号较小）值；无 Sink 时回退 `trace`；当前已有单测覆盖 `warn` vs `info` 合并为 `info`。
  - `all_fields_known = pattern_fields_known_v<PatternType> && 所有 Sink known`；`has_unknown_sink = 任一 Sink !known`。未知 Pattern Field 或未知 Sink 都保留保守全字段/事件时间，不省略数据。
- `compute` 阶段：`collect_sink_requirements` 是 `constexpr` 函数，测试中全部以 `static_assert` 检查；原型分发器把计划作为 `static constexpr RecordRequirements plan` 存在于类型/配置层，逐消息热路径只读编译期常量（`if constexpr (plan.needs_rendered_text)`），不调用 collect、不遍历 Sink 计算需求、不查字符串、不动态分配。生产现有 `SinkList` logger 本阶段未接入该计划（保持旧 dispatch 与 Step 06A Pattern 时间开关）；接入点在 Step 06C 的 logger/runtime 配置对象构造时调用一次 `collect_sink_requirements`/`SinkRequirementsForList`，热路径只传计划结果。
- 典型编译期计划（测试断言）：

| Pattern + Sinks | `fields` | raw / rendered | event_time / local_time | multiline | color | unknown / known |
| --- | --- | --- | --- | --- | --- | --- |
| `Minimal + ConsoleSink + FileSink` | `message` | false / true | false / false | true | true | false / true |
| `Default + FileSink` | `time \| message` | false / true | true / false | true | false | false / true |
| `Minimal + JsonSink` | `time \| message \| thread_name` | true / false | true / false | false | false | false / true |
| `Minimal + RotatingFileSink` | `message` | false / true | **false** / true | false | false | false / true |
| `Minimal + JsonSink + RotatingFileSink` | `time \| message \| thread_name` | true / true | true / true | false | false | false / true |
| `Minimal + UnknownLegacySink` | `all_fields_mask` | false / true | true / false | true | true | **true / false** |
| `CountingUnknownPattern + FileSink` | `all_fields_mask` | false / true | true / false | true | false | false / false |

## 3. 需求生命周期与视图生命周期证明

### 3.1 需求计划生命周期

- `SinkRequirements`/`RecordRequirements` 均为 trivially copyable 值类型（`static_assert`）；`collect_sink_requirements` 在编译期完成折叠，不依赖运行期 `std::type_index`/字符串/哈希表/容器。
- 测试用原型分发器 `ProtoRecordDispatcher<PatternType, Sinks...>` 在**类型/配置阶段**定义：
  ```cpp
  static constexpr RecordRequirements plan = collect_sink_requirements<PatternType, Sinks...>();
  ```
  `dispatch()` 热路径不再调用 `collect_sink_requirements`，也不按 Sink 循环求需求；仅用 `plan.needs_rendered_text`/`plan.needs_event_time` 决定是否在栈上渲染 `FormattedMsg`、是否把 `event_time` 放入视图。测试中 `raw-only plan` 使用未知 Field 计数 Pattern，验证 `g_custom_field_calls == 0`（不需要 rendered_text 时完全不渲染 Pattern），而 raw+rendered 同时存在时渲染次数恰好为 1（同一记录只解码/渲染一次）。
- 无动态分配：原型分发器 `dispatch()` 在测试全局 `operator new/new[]` 计数窗口内分配数 `0`；所有对象均为栈上 `LogRecordView`、`FormattedMsg` 和已存在的 Sink 实例；不保存视图或计划副本。
- 当前生产 `AsyncLogger`/`SinkList` 未改变 dispatch；计划与 `LogRecordView` 是 Step 06C 真实 dispatch 的契约准备，未产生“每消息遍历 Sink 求需求”的代码路径。

### 3.2 `LogRecordView` 非拥有视图生命周期

- 字段全部是非拥有视图/指针/标量：`std::string_view message/logger_name/producer_thread_name`、`SourceLocData`（静态 `preformatted` 视图或 `source_location` 值）、`event_time` 指针、`producer_thread_id`。没有 `std::string`/容器/析构逻辑；`static_assert(std::is_trivially_copyable_v<LogRecordView>)`、`static_assert(std::is_trivially_destructible_v<LogRecordView>)`。
- 视图在 `ProtoRecordDispatcher::dispatch()` 栈上构造，只在本次 `std::apply` 分发到 Sink 的调用期间有效；`dispatch()` 返回后不保存，未放入 SPSC 帧，未改变 `serialize.hpp` 任何字节。Sink 契约明确禁止把 `LogRecordView` 或其 `string_view` 存入成员/队列/异步任务。
- 测试证明：raw-record Sink 捕获的 `capture.message_ptr == message.data()`（没有复制/拥有消息），`event_time_ptr == &event_time`；在源 `std::string` 原地改写后，保存的非拥有指针观察到变化，证明视图不拥有源内存（因此生命周期必须由调用分发栈保证）。合规测试 Sink 在 `write()` 内把字节复制到自己的输出缓冲，`dispatch()` 返回后其输出仍完整有效。
- 视图可选字段：`plan.needs_event_time == false` 时 `view.event_time = nullptr`；未知/需要时间的 Pattern 或 Json/raw 测试 Sink 计划为 true 时传入 `&event_time`。测试 `Minimal + Console/File` 计划 `needs_event_time=false`，`raw-only plan` 在 raw Sink trait 需要 event_time 时仍 `needs_event_time=true`（OR 合并）。
- 异常：原型分发器在调用单个 Sink 时捕获 `std::exception`/未知异常，调用 `ErrorHandler` 并继续同记录其他 Sink；`FormattedMsg`/`LogRecordView` 在调用 Sink 前已完整构造，因此格式化/视图构建不会产生半条消息；Sink 抛出前不写出半条测试数据；后续消息正常分发（测试用例 7）。已有生产 `trampoline`/异步格式化异常测试继续覆盖真实日志路径。

## 4. 修改文件与未修改范围

### 4.1 修改 / 新增文件

- `src/sink_requirements.hpp`（新增）：`SinkMode`、`TimeSource`、`SinkRequirements`、`RecordRequirements`、`LogRecordView`、`SinkRequirementsTrait` 默认保守与内置 Sink 特化、`merge_sink_requirements`、`collect_sink_requirements`、`SinkRequirementsForList`。
- `src/log.hpp`：在 `json_sink.hpp` 后加入 `sink_requirements.hpp`（使其在单头文件/模块中包含内置 Sink 完整类型）。
- `log.hpp`：通过 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 重新生成，**未手工修改**。结果：26 个文件，238750 字节，sha256 `0b5e6e3f204fc7e329d7dba1d29455b0ae7231286dde5f2f310afa8f851da4de`；再次生成逐字节一致。
- `test/33_sink_requirements_test.cpp`（新增）：测试用 `TestRawRecordSink`、`TestRenderedSink<false/true>`、`UnknownLegacySink`、未知自定义 Field Pattern、原型 `ProtoRecordDispatcher`、8 个 test case / 63 assertions（详见第 5 节）。
- `test/CMakeLists.txt`：加入 `33_sink_requirements_test`，加入后 CTest 共 31 个目标。
- `docs/STEP06B-RESULT.md`（本报告）。

### 4.2 未修改范围

- 未修改 `src/console_sink.hpp`、`src/file_sink.hpp`、`src/json_sink.hpp`、`src/rotating_file_sink.hpp`；未改变现有 `SinkList`/`sink_write`/`write_all_sinks`/`write_all_sinks_runtime` 或 `Sink` concept。
- 未修改 `FormattedMsg`、`Pattern`/`Message`/`format.hpp` 的格式字段与 `Step06A` 的 `LogField`/`PatternRequirements` 语义（除 Step06A 已有类型外本阶段只新增 `sink_requirements.hpp`）；未改 `async_core.hpp`、`async_logger.hpp`、`shared_backend.hpp`、`serialize.hpp`、SPSC/ring/Trampoline、notify、flush/stop/ManualPump、Block/Drop/票据语义。
- 未实现 OutputGroup、运行时 `std::vector<std::unique_ptr<Sink>>`、虚函数 `Sink::requirements()`、真实 LogRecord dispatch；未改 JsonSink/RotatingFileSink/Time/TimeFmt 的实际时间输出语义，也未将其行为伪装为已完成事件时间统一。

## 5. 测试、故障注入与构建结果

### 5.1 `test/33_sink_requirements_test.cpp`（8 cases / 63 assertions）

```text
All tests passed (63 assertions in 8 test cases)
```

覆盖：

1. **requirement mappings and merge are compile-time testable**：内置 Sink trait 值、`Minimal+Console+File`、`Default+File`、`Minimal+Json`（event_time true）、`Minimal+Rotating`（local_time only）、`Json+Rotating`（两种时间与两种模式并存）、未知 Sink/未知 Field 保守、空 SinkList、`min_level` 合并、`SinkRequirementsForList`、trivially copyable 的编译期断言与运行时复核。
2. **raw-record and rendered-line sinks share one decoded record**：同一 `MinimalPattern` 记录同时分发给 `TestRawRecordSink` 与 `TestRenderedSink<false>`；raw 捕获 message/level/logger/thread/id/source/event_time 指针，rendered 得到 `INFO: ...\n`；raw `message_ptr == message.data()` 证明零复制非拥有视图；计划 raw/rendered 同时为真。
3. **color is isolated to colored rendered sink and shared text stays clean**：`TestRenderedSink<true>` 输出 `\x1b[32mINFO: ...\n\x1b[0m`；`TestRenderedSink<false>` 与 raw view 无 ESC/ANSI；计划 `adds_color=true`，颜色只在 Sink 自身输出层。
4. **unknown Sink uses conservative legacy rendered path without losing fields**：未特化 `UnknownLegacySink` 继续接收旧 `FormattedMsg`，输出与普通 rendered 一致；计划 `all_fields_mask`、`has_unknown_sink=true`、`all_fields_known=false`、`needs_event_time=true`、`adds_color=true`。
5. **custom unknown Field stays conservative and renders once**：`CountingUnknownField` 未知自定义 Field → 计划全字段/事件时间/`all_fields_known=false`；2048B 消息同时分发 raw+rendered：自定义 Field 格式化计数恰好 1（不按 Sink 重复解码），raw 视图保留完整 2048B，rendered 行带 `...<truncated>`；`event_time` 指针有效。
6. **raw-only plan skips rendered formatting and LogRecordView is non-owning**：`TestRawRecordSink` 独有计划的 `needs_rendered_text=false`，未知 Field 格式化计数为 0；视图指针相等与源 buffer 原地修改可见性证明非拥有；`LogRecordView` trivially copyable/destructible；不放入 SPSC 的契约在注释/测试中明确。
7. **sink exception does not emit half message and next message recovers**：raw Sink 在写出前抛 `std::runtime_error`，错误计数 +1、raw 无记录、同记录 rendered Sink 仍完整；下一条消息 raw/rendered 均恢复，无半条消息。
8. **requirement plan and dispatch hot path perform no heap allocation**：`NoAllocRawSink` + `NoAllocRenderedSink` 预热后 dispatch 的全局 `operator new/new[]` 计数为 0；`RecordRequirements` 编译器可 trivial copy；ASan 下按既有惯例跳过分配计数断言但测试仍可运行。

### 5.2 全量构建与测试

```bash
cmake -S . -B /tmp/opencode/step06b/verify_tests/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build /tmp/opencode/step06b/verify_tests/release --parallel 6
ctest --test-dir /tmp/opencode/step06b/verify_tests/release --timeout 60 --output-on-failure
# => 31/31 passed (0.17s)
# Debug => 31/31 passed (0.29s)
# ASan+UBSan（RelWithDebInfo, -fsanitize=address,undefined -fno-sanitize-recover=all,
#   ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1）
# => 31/31 passed (0.73s)，无 sanitizer 报告
# TSan（RelWithDebInfo, -fsanitize=thread -g, TSAN_OPTIONS=halt_on_error=1）
# => 31/31 passed (0.54s)，无 ThreadSanitizer 数据竞争报告
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir /tmp/opencode/step06b/verify_tests/tsan \
  -E "ink_log.17_pipeline_test" --timeout 180 --output-on-failure
# => 30/30 passed
```

- 既有 30 个 CTest 目标（含 Step 05A/05B/06A 测试、Console 颜色/多行、File/Rotating/Json 相关测试、ManualPump/Flush/Overflow/Lifecycle）全部通过；加入 `33_sink_requirements_test` 后共 31 个 CTest 目标全部通过 Release/Debug/ASan+UBSan/TSan。
- 保留 **TSan `17_pipeline_test` 绝对线程计数说明**：该断言依赖 `/proc/self/task` 线程数，TSan 运行时内部线程可能使其时序失败（Step 05A 已给最小复现）；本次 TSan 全量 31/31 通过，同时给出排除该用例的 30/30 结果；无数据竞争报告，不视为本次改动的并发问题。
- 单头文件/模块化：
  - `python3 amalgamate.py src/log.hpp -o log.hpp --force`（26 文件，238750 字节，sha256 `0b5e6e3f204fc7e329d7dba1d29455b0ae7231286dde5f2f310afa8f851da4de`），再次生成 `cmp` 一致；
  - 独立 TU 包含 `src/log.hpp`、`log.hpp` 以及单独包含 `src/sink_requirements.hpp` 均编译/运行通过；
  - 正式预处理 `log.hpp` 中 `on_shared_time_collect` 符号计数为 0（Step 06A 测试钩子仍只在测试宏下）。

### 5.3 故障注入（临时副本，未改项目源码）

1. **未知 Sink 保守策略失效**：临时把 `SinkRequirementsTrait` 默认未知分支改为 `fields = 0, time_source = none, adds_color = false, needs_multiline_metadata = false`，编译 `test33` 在 `static_assert(SinkRequirementsTrait<UnknownLegacySink>::value.fields == all_fields_mask)` 等断言处失败（`0 == 127`），退出码 1；日志 `fault_unknown_sink_compile.log`。
2. **同一记录重复渲染**：临时在 `ProtoRecordDispatcher::dispatch` 中把 `format_pattern` 调用两次，`test33` 在自定义未知 Field 用例失败 `REQUIRE(g_custom_field_calls == 1)`（展开 `2 == 1`），退出码 42；日志 `fault_double_render.log`。证明“同一记录只格式化一次”的测试有效。

## 6. JsonSink / RotatingFileSink 仍需迁移的具体问题

本阶段只建立映射与原型，**没有改变**两者实际输出语义；以下是 Step 06C 需要明确解决的具体问题：

1. **JsonSink 事件时间与本地时间混用**：当前 `JsonSink::write_impl` 每条日志在写入时调用 `TimeFormatter::format_to(buf, std::chrono::system_clock::now())`。同步 logger 下接近日志发生时刻；异步 logger 下是后端消费时刻，积压时可能偏离事件时间。原型映射 `JsonSink` 为 `raw_record + TimeSource::event_time`，但当前实现实际是 sink-local/consumer 时间；Step 06C 必须先定义事件时间由谁采集（生产者提交时捕获 vs 后端批次时间；若需要真实生产者事件时间则需要扩展记录/帧携带时间戳），不要把 Sink 获取的时间当作事件时间。
2. **JsonSink 线程名是消费者线程名**：当前 `append_escaped(line, ink_log::thread_name())` 在后端消费线程执行；异步时输出的是消费者线程名而非生产者线程名；当前 SPSC 帧没有生产者线程名/线程 ID 字段。`LogRecordView` 已预留 `producer_thread_name`/`producer_thread_id`，但生产异步路径暂时无法从帧填充；Step 06C 需决定捕获生产者线程信息的成本/帧布局迁移方案，或在文档中明确 JSON 线程字段仍为消费线程语义并调整映射。
3. **JsonSink 当前依赖 `body_view()`（Pattern header_len）**：原实现通过 `msg.body_view()` 去掉 Pattern 渲染 header，并去掉末尾换行后转义；切换到 `raw_record` 的 `LogRecordView.message` 后需要处理：Pattern 不含 `Message`、超长截断 `...<truncated>`、消息内含换行/控制字符、level/时间字段输出、JSON Lines 单行转义。必须以当前输出为基线做逐字节差分测试，不能直接静默切换。
4. **RotatingFileSink 的轮转/周期 flush 时间**：当前每次 `write_impl` 用 `system_clock::now()` 计算本地日期 `log_day`、比较 `flush_interval`、轮转时用于 `open_file` 初始化 `last_flush`；`init()` 也用 now 初始化。它是 Sink 本地维护时间（`TimeSource::sink_local_time`），不是日志事件时间，且当前异步下也取消费时刻。Step 06C 应保持其本地时间语义，如要支持“按事件日期轮转”必须显式新增配置/事件时间来源，不得复用 `sink_local_time` 或改变现有默认输出。
5. **Pattern 的 Time/ThreadId/ThreadName 字段语义**：当前 `Time` 使用共享批次时间（Step 06A 已按需采集，异步下为后端批次时刻，不是生产者提交时间）；`ThreadId`/`ThreadName` 在格式化时调用当前线程（异步下为后端线程）。若 Step 06C 真实 `LogRecordView` 要提供“生产者事件时间/生产者线程”，需同步决定是否改变这些 Pattern 字段的后端取值来源，并为宏/无宏、同步/异步输出建立回归测试；本阶段未改。
6. **虚拟 Sink 与运行时配置**：本阶段 `SinkRequirementsTrait`/`collect_sink_requirements` 仅编译期。Step 06C 若引入虚函数 `Sink::requirements()`/运行时 Sink 容器，应在 logger/runtime 配置阶段一次收集并合并到 `RecordRequirements`，热路径只传计划结果；未知虚拟 Sink 必须返回保守需求（all fields/event_time/legacy rendered），OutputGroup 需要合并同组内 raw/rendered/multiline/color/time_source 需求，避免错误省略字段。

## 7. 是否建议进入 Step 06C 的真实 LogRecord dispatch

**建议进入，但需先明确并解决第 6 节的事件时间/生产者线程来源与 JsonSink/RotatingFileSink 迁移，不要直接把原型映射当成已实现。**

- 原型已验证：需求类型与合并规则编译期可断言、未知 Sink/Field 保守、raw+rendered 同记录一次解码、颜色仅在 Sink 输出、非拥有视图生命周期与指针身份、异常恢复、热路径零动态分配、完整构建/sanitizer/单头文件检查通过；没有需要大规模重写现有 Sink 或引入每消息动态分配的阻碍（原型头文件/测试共约 1 个小头文件 + 1 个测试文件，未改现有 Sink）。
- 建议 Step 06C 顺序：先定义真实记录来源（生产者事件时间/线程 ID/名称是否进入帧或记录头，需说明帧布局变更及成本）→ 为 JsonSink 建立 raw_record 适配器差分测试（对齐现有输出）→ 确认 Rotating local time 保持/新增事件时间轮转配置 → 再实现虚拟/运行时 Sink requirements 与 OutputGroup，合并计划在配置阶段一次完成；仍保留现有 `SinkList`/FormattedMsg 路径兼容，未知 Sink 保守回退。
- 若 Step 06C 需要改 SPSC 帧布局以携带事件时间/生产者线程信息，必须作为显式设计项评估内存/复制/ABI 成本，并重新跑 Step 04/05A/05B/06A 基准确认无回归。

## 8. 未覆盖平台与风险

- 仅验证 Linux x86_64、GCC 16.2.1/libstdc++、C++23；`SinkRequirementsTrait`/`LogRecordView` 依赖标准库类型（`string_view`/`source_location`/`chrono`），未在 Clang/libc++、MSVC/Windows、ARM 上验证；测试用 Sink 与原型 dispatcher 只存在于测试文件，未参与生产编译。
- `LogRecordView` 生命周期由契约/测试/指针身份证明，不是类型系统强制（C++ view 可被恶意 Sink 复制保存）；Step 06C 如需更强约束可考虑只在分发调用作用域内暴露/调试哨兵，但本阶段保持低成本非拥有视图。
- 未知 Sink 的保守 `adds_color=true`/`needs_multiline_metadata=true`/`event_time=true` 可能比实际需要更宽；本阶段未将其接入现有异步 Core 的共享时间采集（避免对未知 legacy Sink 增加无谓采集并保持 Step06A Minimal 行为），06C 接入时需按真实需求收窄/确认。
- 原型 dispatcher 的 `min_level` 合并只验证编译期值（合成 Sink `warn`/`info`），未接入现有 logger 的全局 `min_level` 过滤；真实 OutputGroup 语义（不同 Sink 阈值）留待后续。
- 未对实际 Console/File/Rotating/Json Sink 做行为修改或新基准（Step 06B 是契约/生命周期原型）；既有 16/24/26/27/28/29/30/31/32 测试通过仅证明原路径未回归。
- 故障注入为临时副本且只覆盖保守未知 Sink 与重复渲染两个方向；未注入虚拟 Sink 运行时容器/帧时间字段（尚未实现）。测试分配计数在 ASan 下按既有惯例跳过，仅在 Release/Debug/TSan 做零分配断言。

## 9. 原始结果索引

位于 `/home/firma/ink_log_step06b_work/`：

- 测试：`test33_compact.txt`（`All tests passed (63 assertions in 8 test cases)`）、`ctest_release.log`（31/31）、`ctest_debug.log`（31/31）、`ctest_asan_ubsan.log`（31/31）、`ctest_tsan.log`（31/31）、`ctest_tsan_exclude17.log`（30/30）、`build_*.log`、`cmake_*.log`
- 故障注入：`fault_unknown_sink_compile.log`、`fault_double_render.log`
- 单头文件/模块化：`amalgamate.log`、`amalgamate2.log`、`modular.cpp`、`single.cpp`、`req_header.cpp`；`log.hpp` sha256 `0b5e6e3f204fc7e329d7dba1d29455b0ae7231286dde5f2f310afa8f851da4de`
- 说明：本阶段未新增性能基准（契约/生命周期原型，现有 Sink dispatch 未切换）；Step 06A 基准与原始输出仍位于 `/home/firma/ink_log_step06a_work/`。
