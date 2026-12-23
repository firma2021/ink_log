# ink_log Step 06C-1 实施报告：生产者事件元数据与 JsonSink 差分迁移准备

状态：已完成时间/线程来源决策、异步帧可选元数据（事件时间 + 生产者线程快照）、生产者/后端按需启用路径、JsonSink 显式 legacy/event 模式与差分测试、RotatingFileSink 本地时间保持验证、Block/Drop/回绕/线程退出/stop/ManualPump 测试、故障注入、两轮基准和全量构建验证。未实现虚拟 Sink 容器、OutputGroup 或完整 `LogRecord` dispatch；默认文本 Pattern 与 legacy JsonSink 正常输出保持兼容，未启用元数据的路径帧大小与生产者时钟调用不变。

## 1. 时间与线程信息来源决策

### 1.1 三种时间语义

| 名称 | 含义 | 采集位置 | 本阶段实现 |
| --- | --- | --- | --- |
| `event_time` | 日志提交/事件发生时刻 | 生产者 `post`/`post_formatted`，只有需求计划启用时每消息采集一次 `system_clock::now()` | 存入帧可选元数据 8B；用于 `JsonEventSink` 的 JSON `"time"`；不受后端积压影响 |
| `pattern_time` | 现有文本 Pattern 的 `Time` 字段时间 | 后端批次共享 `shared_time`（Step 06A）或时间字段自身 `now()` | 语义完全保持；不因新增事件元数据改变 Default/Full/Threaded 输出 |
| `sink_local_time` | 轮转、周期 flush 等 Sink 维护时钟 | Sink 写出线程调用 `system_clock::now()` | `RotatingFileSink` 保持原实现与语义；legacy `JsonSink` 保持写出时 now/thread 的旧语义 |

选择 `event_time` 为**每条消息一次**生产者采集，而不是线程上下文批次时间：日志事件时刻必须对应提交时刻；仅当编译期 `SinkProducerMetadataTrait` 要求（当前仅显式 `JsonEventSink`）时才调用，时钟读取在 `post` 获取写 span 之前进入局部值，保留提交时刻；`MinimalPattern + FileSink/ConsoleSink/RotatingFileSink/legacy JsonSink` 等未启用路径完全不调用该时钟、不新增帧字段。

### 1.2 生产者线程信息来源：方案 A vs 方案 B

| 方案 | 做法 | 帧成本/消息 | 生命周期/语义分析 | 结论 |
| --- | --- | --- | --- | --- |
| A 保存 ThreadContext 指针 | 帧保存 `ThreadContext*`，消费端读取上下文预先缓存的线程 ID/名称 | 8B 指针；线程名不逐消息复制 | 当前 `AsyncLoggerCore::contexts` 用 `unique_ptr` 持有到 Core 析构，`stop()` join/排空后销毁；但 `get_snapshot()` 已有 `std::erase_if(contexts, !active)` 的移除路径（当前 `active` 默认 true 且未置 false），且 Core 与 frame 生命周期耦合；指针无法为提交时线程名变更提供按消息快照（消费时读到的是当前缓存名）；未来线程注销/复用会引入悬空风险 | 未采用；不把上下文生命周期作为 frame 的隐含契约 |
| B 帧保存线程 ID/名称快照 | 帧内固定块写 `uint64_t` 数值线程 ID（每线程缓存 gettid/hash）+ 32B 零填充线程名快照（提交时 `ink_log::thread_name()` 复制），可选事件时间 8B | 8B event_time + 8B thread_id + 32B name = **48B/消息**；仅启用元数据的 Sink 路径 | 帧自包含、不借用任何生产者 TLS/字符串/上下文；生产者线程退出、析构、ManualPump 延迟消费、stop/flush 下消费端读取的只是帧字节，无悬空视图；线程名按提交时刻快照（每次 post 捕获当前名称） | **采用** |

`JsonSink` 旧兼容模式不需要生产者元数据，因此 `SinkProducerMetadataTrait<JsonSink>` 为 false；只有显式 `JsonEventSink` 类型启用两条元数据（event_time + producer thread），未使用未知 Sink 默认也不启用（避免给旧 legacy 路径增加隐藏成本；保守需求仍留在 Step 06B `SinkRequirementsTrait` 原型中，06C-2 统一策略时再收口）。

## 2. 帧布局变化、每条成本与生命周期证明

### 2.1 帧布局

旧帧布局（未启用元数据时逐字节保持）：

```text
[DispatchFunction fptr (8B)] [uint32_t frame_size (4B)] [padding to alignof(FormatterFunc)]
[FormatterFunc lambda] [variable_length_data...]
```

启用元数据（编译期 `WithEventTime` / `WithProducerThread` 由 `SinksType` 的 `SinkListProducerMetadataTrait` 决定）：

```text
[DispatchFunction fptr] [uint32_t frame_size]
[pad to 8B: metadata_offset = align_up(header, 8)]
[optional event_time: system_clock::time_point (8B)]
[optional producer_thread_id: uint64_t (8B)]
[optional producer_thread_name: char[32] 零填充]
[pad to alignof(FormatterFunc)] [FormatterFunc lambda] [variable_length_data...]
```

- 仅启用 event_time：元数据 +8B；仅启用 producer thread：+40B；两者启用：+48B。当前唯一需求组合 `JsonEventSink` 为 +48B。
- 无元数据路径使用旧 `func_offset = align_up(header, alignof(FormatterFunc))` 公式；`FrameMetadataLayout<false,false>::size == 0`，运行时帧大小与旧版相同（测试实测基线 64B / legacy JsonSink 64B / event JsonSink 112B，delta 48B）。
- 不需要且不引入版本/flag 字段：帧头保存的 `fptr` 指向以编译期布尔实例化的 `trampoline<..., WithEventTime, WithProducerThread>`，消费端通过函数指针类型选择相同布局；同一 `AsyncLoggerCore<SinksType>` 管理的所有 frame 共享同一 `SinksType`（SharedBackend 也要求同一 SinksType），不会混用布局；SPSC 内存是每进程匿名共享内存，不跨进程/版本兼容。
- 生产者 `post`/`post_formatted` 按编译期分支构建同一布局并写元数据，`commit()` release store 发布，消费者 `read_span()` acquire 读取后由 trampoline 从帧内读取，与其他帧数据同步机制一致。
- 失败/超长帧路径：`compute_frame_size` 已含元数据 fixed_end；`reject_frame`（Block 长度异常/Drop 计数）、容量检查、回绕 `acquire_write_span`、普通映射/镜像映射路径均沿用原逻辑；Drop 帧 reject 时不写入元数据/不 commit。
- `DispatchFunction` 内部函数指针签名增加 `RecordMetadataView*` 输出参数（指针大小不变），`serialize.hpp` 调用约定更新；`AsyncLoggerCore` 仅在 `TupleHasRecordMetadataSink` 编译期为真时创建/复位本地 `RecordMetadataView`，否则编译期走旧 `write_all_sinks_runtime` 路径，不产生每帧额外写。

### 2.2 每条成本

- 生产者 front（`FRONT` 基准，ManualPump 20k 条稳态 P50；Run1/Run2）：
  - 无元数据 PlainNullSink：38.10 / 26.60 ns/msg，帧 64B；
  - 启用元数据 MetaNullSink：71.76 / 55.89 ns/msg，帧 112B（+48B），增加约 **29–34ns/msg**（每次 `post` 一次 `system_clock::now()` 约 20ns 量级 + 线程名 32B 快照/线程 ID 缓存读取 + 多写 48B）。
  - JsonSink legacy front：28.50 / 26.64 ns/msg，帧 64B；JsonEventSink：54.58 / 55.60 ns/msg，帧 112B，增加约 **26–29ns/msg**。
- 后端 drain/JSON 文件写出为主时（`E2E` 20k 条）：PlainNullSink 总 P50 113.53/115.08 ns，MetaNullSink 124.99/144.94 ns（+10–30ns/msg，取决于 host 调度）；Json legacy 200.07/199.69 ns vs event 188.15/184.97 ns（文件写入占主导，差异在噪声内；生产者 front 仍增加约 40–46ns）。
- 稳态分配：全部 `FRONT`/`E2E` 场景 `allocs_per_msg=0.0000`；帧元数据是帧内固定字节，无每消息堆分配。冷启动/稳态分开（`cold_total_ns`/`cold_front_ns` 不混入 P50/P99）；`samples=7`、`calls=180000`、全部 `delivered_ok=1`、JSON 场景 `lines_ok=1`。
- 不启用元数据路径：`FRONT plain`、`JsonSink legacy` 帧 64B，生产者时钟 hook 计数 0；`MinimalPattern`/File/Console/Rotating 等不受影响。

### 2.3 生命周期证明

- 生产者线程信息全部复制到帧字节：`producer_thread_id` 值（`thread_numeric_id()` 每线程首次 gettid/hash 缓存）、`producer_thread_name` 32B 零填充快照（`snapshot_producer_thread_name` 在 `post` 起点复制 `thread_name()`）；不存 `ThreadContext*`、不存 `const char*`/TLS 引用。
- 消费者 trampoline 在格式化前从帧内 `memcpy`/扫描读取到局部 `RecordMetadataView`：`event_time` 值 + `has_event_time` + `thread_id` 值 + `producer_thread_name` 的 `string_view` 指向**当前帧内 32B 块**；该视图只在本次 `poll_once`/`flush_all_locked` 的 `write_all_sinks_runtime` 调用期间使用，帧直到 Sink 写完才推进/`consume`，因此视图有效；Sink 契约与 `LogRecordView` 一致不得保存视图。
- 生产者线程退出后帧字节仍在 ring 中，元数据不依赖线程 TLS 存活：`ManualPump` 测试在 `producer.join()` 后才 `flush()`，全部记录保留正确 name/tid/event_time；后台 `flush`/析构 `stop` 同样通过；ManualPump 析构时仍有未消费消息经 `flush_all_locked` 排空；Block 下小 ring 2000 条回绕多次仍全部交付；Drop 小 ring 确定性丢帧时剩余帧元数据完整。
- 线程名快照时机明确为每次 `post`/`post_formatted` 调用时刻；`set_thread_name` 后下一条消息使用新名称；同线程修改名称不会追溯改旧帧（测试未覆盖改名逐消息但实现为逐消息复制）。

## 3. 修改文件与未修改范围

### 3.1 修改 / 新增文件

- `src/record_metadata.hpp`（新增）：`RecordMetadataView`、`kRecordProducerThreadNameCapacity=32`、`FrameMetadataLayout<WithEventTime, WithProducerThread>`（编译期字节数/偏移/对齐 static_assert）。
- `src/time.hpp`：新增 `thread_numeric_id()`（每线程缓存 gettid/hash）。
- `src/serialize.hpp`：`DispatchFunction` 签名增加 `RecordMetadataView*` 输出参数（函数指针大小不变）。
- `src/sink_requirements.hpp`：新增 `SinkProducerMetadataTrait`（默认 false；仅 `JsonEventSink` opt-in event_time + producer_thread）与 `SinkListProducerMetadataTrait<SinkList<...>>`；新增 `SinkRequirementsTrait<JsonEventSink>`（`JsonSink` 的 06B 原型映射保持不变）。
- `src/sink_list.hpp`：新增 `RecordMetadataSink` concept、`TupleHasRecordMetadataSink`、`sink_write_runtime_meta` 与带 `RecordMetadataView` 的 `write_all_sinks_runtime` 重载；旧 `write_all_sinks_runtime(Tuple&, msg, handler)` 与 `Sink` concept/现有 Sink 调用方式保留。
- `src/trampoline.hpp`：模板增加 `WithEventTime`/`WithProducerThread` 布尔，按编译期元数据布局计算 `formatter_offset`，读取帧元数据到 `RecordMetadataView`，异常/闭包析构逻辑不变。
- `src/async_logger.hpp`：`kWithEventTime`/`kWithProducerThread`（来自 `SinkListProducerMetadataTrait<SinksType>`）；`post`/`post_formatted` 仅在需要时采集生产者事件时间/线程快照、写入帧元数据并使用带 flags 的 trampoline；`capture_producer_event_time` 在测试宏下触发 `on_producer_event_time_collect`；未启用分支 `if constexpr` 消除，无时钟/无元数据字节。
- `src/async_core.hpp`：`kUsesRecordMetadata` 编译期判断；`poll_once` 与 `flush_all_locked` 仅在元数据 Sink 存在时构造/复位 `RecordMetadataView`，传指针给 fptr 并调用元数据版 `write_all_sinks_runtime`；否则走旧调用；其余队列/票据/生命周期逻辑未改。
- `src/json_sink.hpp`：新增 `JsonMetadataMode`、`JsonSinkT<MetadataMode>` 模板与别名 `JsonSink`（`legacy_consumer_metadata`，默认）/`JsonEventSink`（`event_metadata`）；保留旧构造函数/`Mode`/write API；legacy 路径输出格式/键顺序/转义逐字节保持；显式 event 模式支持 `write(RecordMetadataView, FormattedMsg, handler)` 重载（仅 event 类型存在）并使用事件时间/生产者线程名；同步/直接调用 event 模式用当前线程/当前时刻生成元数据；格式化异常 `total_len==0` 时提前返回不写空壳/半条 JSON 记录（正常日志仍至少含换行，legacy 正常输出不变）。
- `src/memory.hpp`：`INK_LOG_ASYNC_TEST_HOOKS` 下新增 `on_producer_event_time_collect` 钩子。
- `src/log.hpp`：包含 `record_metadata.hpp`（以及之前已有 `sink_requirements.hpp`）。
- `log.hpp`：通过 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 重新生成，**未手工修改**；27 个文件，254709 字节，sha256 `fe7cc3c98067f5dd4479d96fa4a16c94b9007fd87c59d1200a62a28928b5135a`；再次生成逐字节一致。
- `test/34_producer_metadata_test.cpp`（新增，10 cases / 7099 assertions；启用 `INK_LOG_ASYNC_TEST_HOOKS`）。
- `test/CMakeLists.txt`：加入 34 号测试（共 32 个 CTest 目标）。
- `bench/13_producer_metadata.cpp`（新增）、`bench/CMakeLists.txt`、`bench/README.md` 登记 13 号基准。
- `docs/STEP06C1-RESULT.md`（本报告）。

### 3.2 未修改范围

- 未修改 `src/rotating_file_sink.hpp`（继续使用本地 `system_clock::now()` 做轮转/周期 flush）；未修改 `src/console_sink.hpp`、`src/file_sink.hpp` 写出逻辑；未实现虚拟 Sink 容器/OutputGroup/完整 LogRecord dispatch。
- 未修改 `src/format.hpp` 的 `Time`/`ThreadId`/`ThreadName` 等字段语义、Step 06A `PatternRequirements`/共享批次时间规则、Step 05A/05B 格式化路径、SPSC/ring 内存布局/notify/flush 票据/Block/Drop/生命周期状态机（仅 frame payload 增加可选元数据块，`skip_marker_size`/ring 结构不变）。
- 未修改 Step 06B 的 `SinkRequirementsTrait<JsonSink>` 原型映射与 `LogRecordView`；06C-2 将把 `RecordMetadataView` 接入真实 `LogRecordView` 与虚拟 Sink 需求。

## 4. JsonSink legacy / event 模式差分结果

方式：`JsonSink` 保持默认 legacy 类型（`JsonSinkT<legacy_consumer_metadata>`），事件模式显式使用 `JsonEventSink`（`JsonSinkT<event_metadata>`），不静默改变旧程序 JSON 的 `"time"`/`"thread"` 语义。两模式保持相同 JSON 键/顺序/转义：`{"time":"...","level":"...","thread":"...","msg":"..."}\n`。

| 测试（`test/34_producer_metadata_test.cpp`） | 覆盖内容 | 结果 |
| --- | --- | --- |
| `JsonSink legacy and event modes are byte-compatible apart from time/thread` | 同步 legacy/event；独立 `escape_json_inner` 校对 `msg` 字段转义；normalize time/thread 后逐字节相等；按解析出的 time/thread 构造完整期望行比较：`{"time":"<time>","level":"INFO","thread":"producer-diff","msg":"<escaped>"}`，覆盖引号/反斜杠/制表/控制字符 `\u0001`/换行 | 通过（1 case） |
| `async JsonSink event mode uses producer thread and submission time` | 后台异步 100 条：legacy `"thread":""`（消费者/后端默认名），event `"thread":"producer-async"`；每行 normalize 后与 legacy 逐字节相等；event time 不晚于 legacy time；行数 100 | 通过 |
| `ManualPump event time is captured at post not at poll` | ManualPump post 后 sleep 30ms 再 flush：event time 在 post 前后窗口内，legacy time 在 poll 前后窗口内且 event < legacy；thread 为生产者名；normalize 后逐字节相等 | 通过 |
| `JsonSink handles no-Message Pattern, long truncation and escaping in both modes` | `Pattern<LogLevelField>`（不含 Message）两模式 `msg:"INFO"` 且 normalize 相等；2048B 长消息均保留 `...<truncated>` 且 `msg` 字段相等；转义用前一用例覆盖 | 通过 |
| `JsonSink formatter exception leaves no partial JSON and recovers` | ManualPump 与后台异步：自定义 formatter 抛异常 → 错误回调收到，文件无任何 JSON 行（不写空壳/半条）；恢复后写入一行合法 JSON（event time/thread 正确）；正常 legacy 不受 `total_len==0` 提前返回影响 | 通过 |
| 既有 `20_features_test` JsonSink 用例（同步/异步/转义/`Mode::Trunc`） | legacy 默认 API 兼容 | 通过 |

说明：`SinkRequirementsTrait<JsonSink>` 仍保留 Step 06B 的目标 raw_record/event_time 映射（test33 断言），但 06C-1 实际启用生产者元数据由独立 `SinkProducerMetadataTrait` 决定，只有 `JsonEventSink` opt-in；`JsonSink` 别名默认不启用元数据、帧大小与旧版相同。该双轨是原型到实际迁移的过渡，报告在风险中列出，06C-2 需统一为实例/类型的单一 requirements 来源。

## 5. RotatingFileSink 本地时间保持测试

- `src/rotating_file_sink.hpp` 未改；`SinkProducerMetadataTrait<RotatingFileSink>` 编译期断言 `needs_event_time==false`、`needs_producer_thread==false`。
- `producer clock hook shows metadata only for opted-in sinks`：RotatingFileSink-only logger 5 条消息后生产者事件时钟 hook 计数为 0。
- `RotatingFileSink keeps its own sink_local_time under event metadata logging`：同一 logger 同时挂 `JsonEventSink`（帧 +48B 元数据，生产者事件时钟启用）与 `RotatingFileSink{max_file_size=800, max_backup_files=100}`；`ManualPump` 写 100 条 50B 消息；结果 JSON 文件 100 行有效记录，Rotating 文件总行数 100、轮转生成多个备份文件、每行以 `INFO: ` 开头且无 `"time"` 等 JSON 字段，未把事件时间用于轮转/周期 flush。原有 `16_sink_advanced_test` Rotating 测试全部通过。
- 未实现“按事件日期轮转”新配置；继续 `sink_local_time`。

## 6. Block、Drop、回绕、线程退出、flush、stop、ManualPump 测试结果

| 场景（test34） | 结果 |
| --- | --- |
| `producer thread exit/flush/stop/ManualPump keeps snapshot metadata valid` | 线程退出后 ManualPump `flush()` 20 条元数据完整（name/tid/event_time）；ManualPump 析构仍有 10 条 pending 经 `flush_all_locked` 排空且元数据有效；后台日志生产者线程退出后 `flush` + 析构 `stop` 50 条 JSON 行全部 thread="gone-bg"、time 23 字符有效。 |
| `metadata frames handle Block, Drop and SPSC wrap` | Drop + ManualPump 4KB ring 100 条 256B 消息：确定性丢弃，`errors` 含 dropped，剩余记录事件时间/线程元数据完整（非空且 <100）。Block + 后台 4KB ring 2000 条：多次回绕、阻塞等待空间但全部 2000 条交付，元数据完整。既有 `26_overflow_policy_test` 的 Block/Drop 仍通过。 |
| `Step06C1 producer metadata layout and opt-in are compile-time constrained` | 帧大小运行时测量：Null/String/legacy Json = 64B，JsonEvent =112B（delta 48B）；`FrameMetadataLayout` static_assert 0/8/40/48B、偏移 8/16；`RecordMetadataSink` concept 仅 event Json 为真；旧 `Sink` concept 仍满足。 |
| `Step06C1 Producer clock hook...` | Minimal+StringSink / legacy JsonSink / RotatingFileSink 5 条消息 producer event clock 计数 0；JsonEventSink 5 条消息提交后计数立即为 5（逐消息采集），flush 后仍为 5。 |
| 全量 CTest | 既有 `24_async_flush_test`（flush_async/flush_on/flush_every）、`27_async_lifecycle_test`（stop/ManualPump/并发）、`22_manual_pump_test`、`25_spsc_wrap_test`、`26_overflow_policy_test`、`28/29/30/31/32/33` 等全部通过。 |

## 7. 基准结果与命令

基准 `bench/13_producer_metadata.cpp`（CMake 目标 `bench_producer_metadata`）使用真实 `AsyncLogger`/`SharedBackend`/SPSC 帧；`FRONT` 为 ManualPump 生产者入队（20000 条 × 7 稳态轮，冷启动单独），`E2E` 为后台 producer+backend 并发完整交付（20000 条 × 7 轮），`FRAME` 用 `SharedBackend` manual core 读取 ring 写位置差测量实际帧字节。分配计数使用全局 `operator new/new[]` 窗口。运行命令：

```bash
cmake -S /home/firma/Documents/my_cpp_projects/ink_log \
  -B /tmp/opencode/step06c1/bench_build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DINK_LOG_BUILD_TEST=OFF \
  -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=ON
cmake --build /tmp/opencode/step06c1/bench_build --target bench_producer_metadata --parallel 4
for r in 1 2; do
  taskset -c 4,5,6,7 /tmp/opencode/step06c1/bench_build/bench/bench_producer_metadata \
    --messages 20000 --e2e-messages 20000 --rounds 7 --run $r --json-dir /tmp \
    > /home/firma/ink_log_step06c1_work/metadata_bench_run${r}.txt
done
```

两轮原始行见第 9 节。关键结果：

- **帧大小**：`plain` 64B、`meta` 112B（delta 48B）、`json_legacy` 64B、`json_event` 112B（delta 48B）。未启用事件元数据的 Minimal/File/legacy Json 路径帧大小与旧版一致。
- **生产者 front（稳态 P50/P99 ns/msg，Run1/Run2）**：
  - PlainNullSink：38.10/38.22、26.60/26.81；MetaNullSink：71.76/74.20、55.89/56.09（+29–34ns，约 +88%–110% 生产者入队成本）。
  - JsonSink legacy：28.50/29.97、26.64/26.94；JsonEventSink：54.58/55.71、55.60/56.25（+26–29ns）。
- **后台 E2E（P50/P99 ns/msg）**：
  - PlainNullSink：113.53/114.12、115.08/116.82；MetaNullSink：124.99/126.05、144.94/146.13（+10–30ns/msg）。
  - JsonSink legacy：200.07/210.31、199.69/203.43；JsonEventSink：188.15/199.50、184.97/192.24（文件写入/重叠主导，差异在噪声内；生产者 front 从 ~40 增至 ~86ns 被后端文件写出覆盖）。
- **flush/teardown**：`FRONT` Json flush P50 约 2.1–4.0ms（20k 条 JSON 文件写出）；`E2E` flush P50 3–10µs（已交付后的刷新）；teardown 3–6ms（线程 join/stop）；各场景同量级，事件元数据未改变 flush/stop 语义。
- **分配**：所有场景 `allocs_per_msg=0.0000`；事件元数据为帧内固定块，无每消息动态分配。
- **交付**：`FRONT`/`E2E` 全部 `delivered_ok=1`、`lines_ok=1`（JSON 文件行数等于消息数×(rounds+2)：cold+7 steady+分配窗口轮）、`samples=7`、`calls=180000`。

## 8. 故障注入与全量验证

### 8.1 故障注入（临时副本，未改项目源码）

1. **忘记 JsonEventSink opt-in**：临时将 `SinkProducerMetadataTrait<JsonEventSink>` 的 `needs_event_time/needs_producer_thread` 置 false → 编译 `test34` 在 `static_assert(...needs_event_time)` / `needs_any_metadata` 处失败，退出码 1；日志 `fault_trait_off_compile.log`。证明需求/帧大小/时钟启用由编译期 opt-in 守护。
2. **异常写空壳 JSON**：临时删除 `JsonSink` 的 `if (msg.total_len == 0) return;` → `test34` 错误恢复用例 `read_lines(path).empty()` 失败，退出码 42；日志 `fault_json_empty_record.log`。证明异常不写半条/空壳记录的测试有效。

### 8.2 全量构建与测试

```bash
cmake -S . -B /tmp/opencode/step06c1/verify_tests/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build /tmp/opencode/step06c1/verify_tests/release --parallel 6
ctest --test-dir /tmp/opencode/step06c1/verify_tests/release --timeout 60 --output-on-failure
# => 32/32 passed (0.19s)
# Debug => 32/32 passed (0.33s)
# ASan+UBSan (RelWithDebInfo, -fsanitize=address,undefined -fno-sanitize-recover=all) => 32/32 passed (0.82s)
# TSan (RelWithDebInfo, -fsanitize=thread -g, TSAN_OPTIONS=halt_on_error=1)
#   第一次完整运行 32/32 passed；最终测试文件重建后完整运行 31/32（仅既有 17_pipeline_test
#   绝对 /proc/self/task 线程数断言失败），排除该用例 31/31 passed；无 ThreadSanitizer 数据竞争报告
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir /tmp/opencode/step06c1/verify_tests/tsan \
  -E "ink_log.17_pipeline_test" --timeout 180 --output-on-failure
# => 31/31 passed
# 单头文件/模块化
python3 amalgamate.py src/log.hpp -o log.hpp --force
# => 27 文件，254709 字节，sha256 fe7cc3c98067f5dd4479d96fa4a16c94b9007fd87c59d1200a62a28928b5135a
cmp log.hpp <重新生成输出>  # 逐字节一致
# 独立 TU：src/log.hpp、log.hpp、src/record_metadata.hpp+json_sink.hpp 均编译运行通过
# 正式预处理 log.hpp 中 on_shared_time_collect/on_producer_event_time_collect 计数 0（钩子仅测试宏下）
```

- 32 个 CTest 目标包含新增 `34_producer_metadata_test`（10 cases / 7099 assertions）与既有 01–33 测试；ASan/UBSan 无报告。
- **保留 TSan 说明**：`17_pipeline_test` 的「异步物化后 `/proc/self/task` 线程数恰为 `before+1`」是既有绝对线程计数断言；Step 05A 已确认 TSan 内部线程可能使其失败（最小复现 `start=1/with_thread=3`）。本次 TSan 现象仍为该既有断言，与本次帧元数据/Json 改动无关，无数据竞争报告；排除后 31/31 全通过。

## 9. 生产收益、兼容性影响、风险与未覆盖平台

### 9.1 收益

- `JsonSink` 现在有可回退的显式事件模式：`JsonEventSink` 的 `"time"` 来自生产者提交时刻、`"thread"` 来自生产者线程快照，异步积压/线程切换下语义正确；legacy `JsonSink` 保持旧消费者时间/线程语义与完整构造函数/类型/输出格式兼容。
- 事件元数据只在 `JsonEventSink` 等显式 opt-in Sink 上产生：+48B/帧、+26–34ns/生产者消息（front），稳态 0 分配；Minimal/File/Console/Rotating/legacy Json 帧大小与时钟读取不增加；Block/Drop/回绕/stop/ManualPump/flush/异常测试通过。
- 采用帧内线程 ID/名称快照（方案 B），消除生产者线程退出/延迟消费/析构后的悬空风险；逐消息事件时间不依赖后端批次时间。

### 9.2 兼容性影响

- `JsonSink` 默认类型 legacy：输出键、顺序、转义、消费者时间/线程名语义与原实现一致；唯一新增行为是格式化异常 `msg.total_len==0` 时不再写出空壳 JSON 行（修复“不写半条消息”边角；正常日志 `total_len>=1` 不受影响）。同步/异步/手动 legacy 旧测试全部通过。
- 新 `JsonEventSink` 类型是显式 opt-in；JSON schema 不新增/删除键，`"time"`/`"thread"` 值语义切换为生产者事件/线程。`JsonSinkT<legacy>` 仍保留旧 `write(FormattedMsg,handler)` 路径；`JsonEventSink` 同步/直接调用用当前调用线程/时刻作为事件元数据。
- 帧布局：无元数据路径旧布局不变（64B 等）；有元数据路径 +48B；不跨进程共享 SPSC（进程内匿名共享内存），无需旧帧/新帧版本字段。`DispatchFunction` 内部签名变化仅影响库内实现，不影响公共 API。
- 文本 Pattern 的 `Time`/`ThreadId`/`ThreadName` 仍保持原后端/消费线程语义（Step 06A/现有测试）；未静默改现有文本日志。Pattern Time 仍为 `pattern_time`，与 event_time 分离。
- RotatingFileSink 仍使用 `sink_local_time`，无事件日期轮转配置/行为变化。

### 9.3 风险与限制

- 事件时间/线程元数据在生产者每消息一次采集副本：`FRONT` 显示生产者入队成本约 +26–34ns/msg（+88–110%）和 +48B/帧，仅在 opt-in `JsonEventSink` 生效；高吞吐纯文本/File 路径无此成本，但 `JsonEventSink` 生产者侧需承担该成本，基准 `FRONT` 已量化。若 20k 批量下后端文件写出掩盖前端成本（E2E 差异 0–30ns/噪声），低延迟逐条场景生产者成本可见。
- `thread_name` 快照 32B 固定复制；线程名长度上限 31 字符与现有 `kThreadNameCapacity=32` 一致；名称变更按 post 时刻逐消息生效；`thread_id` 使用 Linux gettid 或非 Linux `std::hash<thread::id>`，跨平台 `thread_id()` 原字符串与数值 ID 形态不同（供未来 LogRecordView 使用，不改变现有 ThreadId 字段字符串）。
- `SinkProducerMetadataTrait` 与 Step 06B `SinkRequirementsTrait` 仍是两套原型映射：`JsonSink` 的 `SinkRequirementsTrait` 保留目标 raw_record/event_time，而实际帧元数据只对 `JsonEventSink` opt-in；未知 Sink 保守需求也未自动启用生产者元数据。06C-2 必须统一（例如运行时 Sink 需求/实例模式决定计划）以免未来混淆。
- `JsonEventSink` 未把 `producer_thread_id` 写入 JSON schema（保持与 legacy 相同键；仅 `"thread"` 使用生产者线程名）；`RecordMetadataView.producer_thread_id` 已在帧/测试 capture Sink 中验证，若 06C-2 需要 JSON 输出 thread ID 需明确 schema 迁移。
- `RecordMetadataView` 与 `LogRecordView` 尚未合一；当前 JsonEventSink 仍消费 `FormattedMsg`（body_view），不是真正 raw_record `message` 视图；Pattern 不含 Message/截断等已差分验证保留旧 body 行为，但 06C-2 真正 LogRecord dispatch 仍需把 event_time/thread 元数据映射进 `LogRecordView` 并统一 sink requirements/OutputGroup。
- 未覆盖 Windows/Clang/libc++/ARM 平台；Windows 线程 ID 数值为 `std::hash` 值，非 OS tid；`FrameMetadataLayout` static_assert 要求 `sizeof(system_clock::time_point)<=8` 且 trivially copyable（当前 libstdc++/Linux 满足），其他标准库需重新确认；基准 pin CPU4-7 + taskset 未控制 Sink/后端亲和性，存在 host 噪声（已两次运行）；未测事件元数据的动态线程名超长/捕获失败、极端回绕下超大帧（仅 4KB ring 回绕测试）、Drop 与事件模式并发高压长稳。

## 10. 是否具备进入 Step 06C-2 的条件

**具备进入 Step 06C-2 的真实 `LogRecord` dispatch / OutputGroup 阶段，但建议先完成两项契约收口：**

1. 将 `RecordMetadataView` 的 `event_time`/`producer_thread_id`/`producer_thread_name` 合并进真实 `LogRecordView`（当前 Prototype 已有字段；帧字段来源已验证），并将 `SinkProducerMetadataTrait` 与 Step 06B `SinkRequirementsTrait` 统一为单一需求来源（按 Sink 类型/实例 mode；JsonSink legacy vs JsonEventSink event；未知 Sink 保守策略明确）。
2. 保持 legacy JsonSink/文本 Pattern/Rotating 本地时间兼容，按 06C-2 虚拟 Sink requirements/OutputGroup 设计实现配置阶段一次合并（不得在每条日志遍历 Sink/查字符串/分配）；继续用差分测试覆盖 JSON legacy/event、Pattern 无 Message/截断/转义/异常恢复和 Rotating 本地时间；若引入帧外字段/生产者提交协议，重新跑 Step06C-1/06A/05A/05B 基准与全套 sanitizer/单头文件检查。

本阶段原型小范围、无大规模 Sink 重写、无每消息动态分配、生命周期边界可证明；事件元数据可选启用且成本已基准量化，满足进入 06C-2 的契约来源条件。

## 11. 原始结果索引

位于 `/home/firma/ink_log_step06c1_work/`：

- 基准：`metadata_bench_run1.txt`、`metadata_bench_run2.txt`（完整原始行见下节）
- 测试/构建：`build_release.log`、`build_debug.log`、`build_asan_ubsan.log`、`build_tsan.log`、`cmake_*.log`、`ctest_release.log`（32/32）、`ctest_debug.log`（32/32）、`ctest_asan_ubsan.log`（32/32）、`ctest_tsan.log`（31/32，既有 17_pipeline_test 线程计数断言）、`ctest_tsan_exclude17.log`（31/31）、`test34_compact.txt`（`All tests passed (7099 assertions in 10 test cases)`）、`build_bench.log`、`cmake_bench.log`
- 故障注入：`fault_trait_off_compile.log`、`fault_json_empty_record.log`
- 单头文件/模块化：`amalgamate.log`、`modular.cpp`、`single.cpp`、`meta_header.cpp`；`log.hpp` sha256 `fe7cc3c98067f5dd4479d96fa4a16c94b9007fd87c59d1200a62a28928b5135a`

## 12. 基准原始输出（两轮）

### Run1

```text
CONFIG tool=bench_producer_metadata messages=20000 e2e_messages=20000 rounds=7 run=1 cxx=202302 compiler=16.2.1 20261122
FRAME name=plain bytes=64
FRAME name=meta bytes=112 delta=48
FRAME name=json_legacy bytes=64
FRAME name=json_event bytes=112 delta=48
FRONT name=plain frame_bytes=64 messages=20000 rounds=7 cold_total_ns=1191.07 cold_front_ns=1191.07 p50_ns=38.10 p99_ns=38.22 max_ns=38.22 front_p50_ns=38.10 front_p99_ns=38.22 flush_p50_us=2150.16 samples=7 teardown_ms=5.617 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
FRONT name=meta frame_bytes=112 messages=20000 rounds=7 cold_total_ns=1140.84 cold_front_ns=1140.84 p50_ns=71.76 p99_ns=74.20 max_ns=74.20 front_p50_ns=71.76 front_p99_ns=74.20 flush_p50_us=2424.72 samples=7 teardown_ms=5.158 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
FRONT name=json_legacy frame_bytes=64 messages=20000 rounds=7 cold_total_ns=996.63 cold_front_ns=996.63 p50_ns=28.50 p99_ns=29.97 max_ns=29.97 front_p50_ns=28.50 front_p99_ns=29.97 flush_p50_us=4000.07 samples=7 teardown_ms=4.299 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
FRONT name=json_event frame_bytes=112 messages=20000 rounds=7 cold_total_ns=891.25 cold_front_ns=891.25 p50_ns=54.58 p99_ns=55.71 max_ns=55.71 front_p50_ns=54.58 front_p99_ns=55.71 flush_p50_us=3196.54 samples=7 teardown_ms=4.485 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
E2E name=plain frame_bytes=64 messages=20000 rounds=7 cold_total_ns=973.78 cold_front_ns=904.00 p50_ns=113.53 p99_ns=114.12 max_ns=114.12 front_p50_ns=65.40 front_p99_ns=65.71 flush_p50_us=15.68 samples=7 teardown_ms=4.625 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
E2E name=meta frame_bytes=112 messages=20000 rounds=7 cold_total_ns=1009.45 cold_front_ns=956.50 p50_ns=124.99 p99_ns=126.05 max_ns=126.05 front_p50_ns=103.71 front_p99_ns=104.82 flush_p50_us=6.46 samples=7 teardown_ms=4.263 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
E2E name=json_legacy frame_bytes=64 messages=20000 rounds=7 cold_total_ns=1060.20 cold_front_ns=882.99 p50_ns=200.07 p99_ns=210.31 max_ns=210.31 front_p50_ns=40.35 front_p99_ns=41.23 flush_p50_us=7.30 samples=7 teardown_ms=4.454 allocs_per_msg=0.0000 calls=180000 delivered_ok=1 lines_ok=1
E2E name=json_event frame_bytes=112 messages=20000 rounds=7 cold_total_ns=1049.54 cold_front_ns=939.06 p50_ns=188.15 p99_ns=199.50 max_ns=199.50 front_p50_ns=86.08 front_p99_ns=86.73 flush_p50_us=7.17 samples=7 teardown_ms=4.669 allocs_per_msg=0.0000 calls=180000 delivered_ok=1 lines_ok=1
```

### Run2

```text
CONFIG tool=bench_producer_metadata messages=20000 e2e_messages=20000 rounds=7 run=2 cxx=202302 compiler=16.2.1 20261122
FRAME name=plain bytes=64
FRAME name=meta bytes=112 delta=48
FRAME name=json_legacy bytes=64
FRAME name=json_event bytes=112 delta=48
FRONT name=plain frame_bytes=64 messages=20000 rounds=7 cold_total_ns=876.04 cold_front_ns=876.04 p50_ns=26.60 p99_ns=26.81 max_ns=26.81 front_p50_ns=26.60 front_p99_ns=26.81 flush_p50_us=1533.73 samples=7 teardown_ms=5.122 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
FRONT name=meta frame_bytes=112 messages=20000 rounds=7 cold_total_ns=899.36 cold_front_ns=899.36 p50_ns=55.89 p99_ns=56.09 max_ns=56.09 front_p50_ns=55.89 front_p99_ns=56.09 flush_p50_us=1930.18 samples=7 teardown_ms=4.794 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
FRONT name=json_legacy frame_bytes=64 messages=20000 rounds=7 cold_total_ns=875.88 cold_front_ns=875.88 p50_ns=26.64 p99_ns=26.94 max_ns=26.94 front_p50_ns=26.64 front_p99_ns=26.94 flush_p50_us=3718.82 samples=7 teardown_ms=5.023 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
FRONT name=json_event frame_bytes=112 messages=20000 rounds=7 cold_total_ns=907.87 cold_front_ns=907.87 p50_ns=55.60 p99_ns=56.25 max_ns=56.25 front_p50_ns=55.60 front_p99_ns=56.25 flush_p50_us=3131.82 samples=7 teardown_ms=4.954 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
E2E name=plain frame_bytes=64 messages=20000 rounds=7 cold_total_ns=1003.79 cold_front_ns=910.91 p50_ns=115.08 p99_ns=116.82 max_ns=116.82 front_p50_ns=66.25 front_p99_ns=66.94 flush_p50_us=6.71 samples=7 teardown_ms=4.475 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
E2E name=meta frame_bytes=112 messages=20000 rounds=7 cold_total_ns=1025.39 cold_front_ns=962.96 p50_ns=144.94 p99_ns=146.13 max_ns=146.13 front_p50_ns=127.40 front_p99_ns=128.23 flush_p50_us=4.57 samples=7 teardown_ms=4.651 allocs_per_msg=0.0000 calls=180000 delivered_ok=1
E2E name=json_legacy frame_bytes=64 messages=20000 rounds=7 cold_total_ns=1058.41 cold_front_ns=891.66 p50_ns=199.69 p99_ns=203.43 max_ns=203.43 front_p50_ns=39.77 front_p99_ns=40.06 flush_p50_us=5.99 samples=7 teardown_ms=4.346 allocs_per_msg=0.0000 calls=180000 delivered_ok=1 lines_ok=1
E2E name=json_event frame_bytes=112 messages=20000 rounds=7 cold_total_ns=1033.68 cold_front_ns=912.20 p50_ns=184.97 p99_ns=192.24 max_ns=192.24 front_p50_ns=81.53 front_p99_ns=82.10 flush_p50_us=9.87 samples=7 teardown_ms=5.322 allocs_per_msg=0.0000 calls=180000 delivered_ok=1 lines_ok=1
```
