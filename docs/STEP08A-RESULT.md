# ink_log Step 08A 实施报告：raw-only 消息解码语义与性能设计验证

状态：已完成当前 raw 路径审计、`LogRecordView.message` 候选语义比较、Pattern 边界逐项验证、测试专用语义/性能原型、同步与异步语义审计、长消息/截断策略决策、`bench/15_raw_only_design.cpp` 两轮基准和 `test/38_raw_only_design_test.cpp` 测试。**未修改任何生产代码、SPSC 帧布局、JsonEventSink 输出、事件时间或文本 Pattern 默认语义；未实现 Step 08B 优化。**

## 1. 当前 raw 路径实际完成的工作（审计结论）

### 1.1 异步路径（当前生产实现）

```text
生产者 AsyncLogger::post:
  捕获 loc_data、格式串 string_view、参数快照（string/string_view 内容写 SPSC 变长区；
  非字符串按值进闭包），按需写事件时间/线程快照元数据；不格式化
消费者 AsyncLoggerCore::poll_once/flush_all_locked:
  fptr -> trampoline<PatternType,...>:
    1) 读取 frame_size/元数据
    2) 调用闭包: restore_arg 解码变长字符串，std::vformat_to 格式化参数到
       FormattedMsg::BUFFER_SIZE(1024) 的 msg_buf（mode 2 用 BoundedCharOutput；
       内置字段截到 1024 视图，自定义 Field 回退 thread_local string 完整格式）
    3) 以 FormatContext 执行 format_pattern 完整 Pattern -> FormattedMsg.buf
    4) 若使用 raw Sink: LogRecordView.message = msg.body_view() 去掉单个尾部换行
       （受 Pattern 的 header_len/Message 位置/Message 截断预算影响）
    5) dispatch_all_sinks_async: raw sink 走 write_record(LogRecordView)；
       rendered sink 走 write_line(RenderedLine)
```

因此当前 raw-only 虽然不构造 RenderedLine（`kNeedsRenderedLine=false`），但仍执行完整 Pattern 渲染（`format_pattern`）并把结果写入 `FormattedMsg`，随后才从 `body_view()` 生成 raw message。

### 1.2 同步路径（当前生产实现）

- 宏路径：`log_dispatch` -> `dispatch_sync_format` 在调用线程先用 `std::format_to_n` 格式化到栈上 1024B 缓冲；消息 <=1024B 时传 `string_view` 给 `SyncLogger::impl_view`；>1024B 时回退 `std::format` 生成完整 `std::string`（堆分配，实测 8KiB/64KiB 每条约 1 次分配），再 `impl_view`。
- `SyncLogger::impl_view` 在锁内构造 `FormattedMsg`，`FormatContext.msg` 指向调用方消息视图，执行**完整 `format_pattern`**，必要时构造 `RenderedLine`/`LogRecordView`，`LogRecordView.message = rendered_body_without_trailing_newline(fmt_msg)` 后分发。
- 无宏路径：`SyncLogger::log_impl` 先用 `std::vformat` 生成完整 `std::string`，再 `impl_view`；长消息同样存在完整字符串分配。
- `SyncLogger` raw-only 同样执行完整 Pattern 渲染，且长消息同步宏回退路径有整数倍/整串格式化及堆分配开销（Step 08A 基准实测确认）。

### 1.3 JsonEventSink 当前语义

`JsonEventSink` trait 为 `raw_record` + `event_time` + 生产者线程元数据；`write_record` 直接读取 `LogRecordView.event_time/producer_thread_name/level/message`，JSON 键顺序固定 `time/level/thread/msg`，消息转义与现有 legacy 一致。当前 `message` 是 `FormattedMsg.body_view()` 去掉单个尾部换行：
- `MinimalPattern` 短消息为参数格式化正文；
- Default/带 Literal header Pattern 为 header 之后的 body；
- 无 Message Pattern 为完整 Pattern 渲染 body（如 `"INFO"`）；
- 长消息受 Pattern header 长度与 Message 1024B 预算影响（`MinimalPattern info` 为 1016B 含 `...<truncated>`；Default info 为 989B）。
Step 08A 未改变该语义，`test/38` 以完整期望字符串逐字节校验当前 JsonEventSink 输出（时间/线程字段、引号/反斜杠/制表/控制字符/换行转义、键顺序）。

## 2. `LogRecordView.message` 候选语义比较与最终决策

| 候选 | 定义 | 优点 | 风险/问题 | 结论 |
| --- | --- | --- | --- | --- |
| A 当前 body 语义 | 完整 Pattern 渲染后 `body_view()` 去掉尾部换行 | 与历史 raw Sink/JsonEventSink 逐字节兼容 | 依赖 Pattern/header_len/Message 位置，无法对无 Message/多 Message/custom Pattern 跳过 Pattern | **保留为现有 `LogRecordView.message` 语义，不改变** |
| B 仅格式化用户格式串+参数 | 不执行 Pattern，直接输出参数格式化结果 | 对任意 Pattern 可跳过 Pattern；语义简单 | 会静默改变无 Message（当前 `"INFO"` 变参数文本）、Message 后 Literal、多种 Message、长消息截断长度等输出 | **不能直接替换现有 message** |
| C `message + raw_message` 双字段 | `message` 保持 A；新增 `raw_message` 为 B | 同时支持 legacy raw Sink 与新显式 native raw Sink；混合场景可共存 | 需要给 `LogRecordView` 增加非拥有 `std::string_view raw_message` 并在 `SinkRequirements` 增加显式 opt-in 标志；需明确新 Sink 才读取 | **推荐作为未来需要任意 Pattern native raw 时的设计** |
| D 仅新显式 Sink 使用新语义 | 旧 raw Sink 继续 A；新显式 native Sink 读取 B（配合 C 字段/标志） | 旧 JsonEventSink 字节不变；新用户显式选择新语义；避免静默切换 | 需要新标志/字段（不一定需要新虚接口） | **最终语义策略：现有 `message` 保持 A；要完整 B 必须走显式 native raw 字段/标志** |

**Step 08A 决策：**

1. `LogRecordView.message` 对现有 raw Sink（含 `JsonEventSink`）保持当前 A 语义，逐字节兼容；不新增或改变无法静默切换的行为。
2. 对现有 raw Sink 可提供 **legacy-compatible raw-only 跳过 Pattern** 优化：仅对 Pattern 安全条件满足且 header 预算可精确计算的 Pattern，跳过 `format_pattern` 仍生成与 A 完全相同的 `message`（`MinimalPattern`/`DefaultPattern` 等）；不安全的 Pattern 必须回退完整 Pattern。
3. 若未来（Step 08B 或后续）需要让任意 Pattern（无 Message、多 Message、Message 后 Literal、自定义 Field 等）raw-only 完全不执行 Pattern，需要扩展 `LogRecordView` 增加 `raw_message`（非拥有视图）并在 `SinkRequirements` 增加显式 opt-in 标志（如 `pattern_free_raw_message = true`）或新增显式 native Sink 类型；**不改变 `write_record(LogRecordView)` 虚接口本身**，现有 `RuntimeSink`/`write_record` 可直接读取新字段。本阶段只在测试原型中验证候选 B，不写生产 API。
4. `JsonEventSink` 保持 A + 现有元数据语义，不切换为 B。

## 3. Pattern 边界与回退条件（实测/静态分类）

测试原型 `test/raw_only_prototype.hpp` 的分类器与 `test/38_raw_only_design_test.cpp` 编译期/运行期验证：

| Pattern 场景 | 例 | legacy 可跳过 Pattern？ | 原因/处理 |
| --- | --- | --- | --- |
| DefaultPattern | `[Literal<"[">, Time, Literal<"] [">, LogLevelField, Literal<"] ">, Message]` | **可（legacy-compatible）** | 唯一 Message 位于最后；前置字段均为已知长度 header-safe（Literal/Time/LogLevelField），header_len=33 可在 header 预算内重建；短/长消息 body 与当前逐字节一致；`Time` 长度固定 23，跳过渲染不再需要为该 header 采集/格式化时间（只影响无输出 header，需在 Step 08B 一并收窄共享时间需求） |
| MinimalPattern | `[LogLevelField, Literal<": ">, Message]` | **可（legacy-compatible）** | 唯一末尾 Message；header_len=6；`message` 短/多行/长截断（1016B）与当前逐字节一致 |
| Message 出现一次且在末尾 + 前置 Literal/LogLevelField/Time | `LiteralBeforePattern` | **可** | 满足安全集合；header_len 可编译期计算 |
| Message 出现多次 | `Pattern<Message,Literal<": ">,Message>` | **不可，回退完整 Pattern** | header_len 指向最后一个 Message；截断与前面 Message 耦合；当前 body 依赖完整 Pattern |
| Pattern 无 Message | `Pattern<LogLevelField>` | **不可，回退完整 Pattern** | 当前 body 是完整 Pattern 去掉末尾换行（如 `"INFO"`）；B 语义是参数文本（如 `"ignored 42"`），不能静默改 |
| Message 后有 Literal | `Pattern<Message, Literal<" tail">>` | **不可，回退完整 Pattern** | 当前 body 包含 suffix（`"msg tail"`）；B 语义缺少 suffix |
| Message 前有 Literal/LogLevelField | `LiteralBeforePattern` | **可** | 属 header，body 从 Message 开始，header_len 可算 |
| 自定义 Field 读取 `ctx.msg` | `MsgReaderPattern` | **不可，回退完整 Pattern** | 自定义 Field 可读取完整消息/影响 header；跳过会改变语义/副作用；分类保守 unknown=false |
| 自定义 Pattern 依赖 `header_len` | `HeaderLenPattern` | **不可，回退完整 Pattern** | header_len 由完整 Pattern 前序字段执行决定；跳过会改变可观察行为 |
| `TimeFmt<Format>` | — | **不可，回退** | 变长格式且自行调用时钟；长度/副作用未知 |
| `SourceLocation/SourceLocationFull/ThreadId/ThreadName/ProcessId/LoggerName` 等变量字段 | — | **不可，回退（保守）** | 渲染长度/线程/位置语义依赖运行时；header_len 不能静态确定 |
| Literal header 使 header_len >= 1024 | `legacy_header_fits(1024)==false` | **不可，回退** | header 预算溢出时 Message 无空间；原型要求 `header_len <= 1023` 才跳过 |
| 多行消息 | `"line1\nline2"` | **可（若 Pattern 安全）** | Message 正文保留用户换行；当前/legacy-safe/native 均保留；末尾换行规则一致 |
| 超过 1024B 长消息 | 2048/8KiB/64KiB | **可（若 Pattern 安全）** | legacy-compatible 使用与 Message::format_to 相同的 header_len 相关截断公式和 `...<truncated>`；native 语义使用独立容量 1023 + 同 marker；不静默截断/改变语义 |
| 新显式 native raw Sink | 任意 Pattern（含无 Message/多 Message/custom） | **可跳过完整 Pattern（条件：显式 opt-in）** | 只格式化用户格式串+参数得到 `raw_message`；不执行 Pattern 字段（含自定义 Field 副作用）；旧 `message` 不变；需要 `raw_message` 字段/flag |

静态断言覆盖：`MinimalPattern`/`DefaultPattern`/`LiteralBeforePattern` 可跳过；`NoMessagePattern`/`MultipleMessagePattern`/`LiteralAfterPattern`/`CountingPattern`/`MsgReaderPattern`/`HeaderLenPattern`/`TimeFmt`/`ThreadName`/`SourceLocation` 均回退；`header_len` 6/33/7 与 `legacy_header_fits(1023/1024)` 验证。运行期测试确认自定义 Field 在完整路径计数 1，native 原型不调用 Pattern 时计数保持 0。

## 4. 混合 Sink 设计与证据

### 4.1 设计

- 配置阶段由 `SinkRequirements` + `PatternType` 决定：
  - `has_rendered_text_sink`（现有 rendered Sink 组）→ 必须执行一次 Pattern；
  - `has_legacy_raw_sink`（现有 raw Sink，读取 `message` A 语义）：
    - Pattern 满足 legacy-safe 且 header 可容纳 → 可跳过 Pattern，只从一次消息格式化结果 + header_len 截断公式构造 `message`；
    - 否则 → 必须执行一次完整 Pattern；
  - `has_native_raw_sink`（未来显式 opt-in `raw_message`）→ 不需要 Pattern；但与其他 raw/rendered 共存时共享一次参数解码/消息格式化；
  - `raw-only` 且无可跳过条件（unsafe Pattern 且 legacy raw）→ 回退完整 Pattern（当前语义不变）。
- 单次参数解码/格式化：每个帧只解码/格式化一次消息到消费端 scratch（见第 5 节缓冲策略）；多个 raw Sink 共享同一个 `LogRecordView`/message 视图，多个同 Pattern rendered Sink 共享同一个 `RenderedLine`（现有 Step06C2 行为）。
- `raw+rendered` 混合：消息只格式化一次；Pattern 最多执行一次；raw 与 rendered 不互相重复解码/输出；raw Sink 异常按现有逐 Sink try/catch 隔离，下一条记录继续；颜色仍在 Console 类 rendered Sink 写出阶段隔离。
- 原型分类器/helper/测试证据：`test/38` 中生产异步 logger 挂 2 个 `RawCaptureSink` + 1 个 `RenderedCaptureSink`，6 条 `CountingArg`：
  - `g_formatter_calls == 6`（不是 12 或 18）；
  - `g_field_calls == 6`（Pattern 只执行一次，不随 Sink 数重复）；
  - 两个 raw Sink 看到相同 `message_data` 指针、相同 message 内容；
  - rendered 输出逐字节正确；raw Sink 抛异常后同一记录其他 Sink 仍写出，下一条 raw/rendered 恢复。
- 基准混合场景 `RAW_PLUS_RENDERED` 单独报告（Sink 输出字节与 raw-only 不同：例如 128B payload 时 raw-only sink 128B/msg、rendered 135B/msg、mixed 两路共 263B/msg；不与 raw-only 混为同一输出语义结论）。Pattern Field 调用次数：raw current 100/100、mixed current 100/100、native raw 原型 0/100；legacy-safe skip 的 MinimalPattern 无自定义 Field，结构性 `format_pattern` 调用为 0。

## 5. 同步/异步语义与缓冲策略

### 5.1 生命周期审计

- **异步**：帧闭包由 `trampoline` 在消费端从帧字节 decode；闭包守卫确保格式化异常也析构捕获的字符串；`FormattedMsg`、`RecordMetadataView`、`LogRecordView`、`RenderedLine` 均为 `AsyncLoggerCore::poll_once/flush_all_locked` 内局部对象，跨一条消息分发生效，下一帧复用；现有 `LogRecordView.message` 指向 `FormattedMsg.buf` 的 body，`event_time` 指向局部 `RecordMetadataView`，`producer_thread_name` 指向当前帧字节，`source` 来自 lambda 捕获的 `SourceLocData`（宏静态 LocText / 无宏 source_location），`logger_name` 来自 trampoline 模板 Name。
- **同步**：`SyncLogger::impl_view` 内 `FormattedMsg` 栈对象在互斥区/写调用期间有效；`LogRecordView.event_time` 指向局部 `sync_event_time`（按需 now），线程名指向 TLS 当前线程缓冲，`source/logger_name` 来自调用参数/模板 Name；Sink 仅能在当前调用期间借用视图。
- **JsonEventSink**：仅读取 `LogRecordView` 的 event_time/thread_name/level/message；当前 A 语义、键顺序和转义在 `test38` 逐字节固定；不依赖 `RenderedLine`。
- **事件时间/线程/source**：`test38` 生产者线程退出后 ManualPump flush 验证 raw view 的 `event_time` 非空、`producer_thread_name`/`thread_id` 为生产者快照、`source` 含 `38_raw_only_design_test.cpp`、`logger_name` 正确；视图只在回调内复制使用，不保存 `string_view`/指针，回调后复制内容仍有效。

### 5.2 计划采用的消息缓冲策略（Step 08B 设计）

- 不改变 SPSC 帧布局/生产者捕获格式：参数仍只保存快照，不在队列帧外保存完整参数对象。
- **Async**：消费者已有 `FormattedMsg msg` 栈对象（Core 局部，1024B）；raw-only legacy-safe/native 可直接将消息写入 `msg.buf` 并令 `LogRecordView.message`/`raw_message` 指向其中，`msg` 在 dispatch 完成前有效；`raw+rendered` 需要同时保留 raw message 与 rendered line 时，建议在 `AsyncLoggerCore::poll_once/flush_all_locked` 增加消费端局部 `RawMessageScratch`（如 1024B `char raw_buf[BUFFER_SIZE]`，栈对象，不是 SPSC 帧字段），通过内部 trampoline/lambda 调用参数传给闭包（内部函数签名调整不改变帧头 fptr 大小/帧布局），dispatch 完成后复用。不得用 lambda 局部缓冲（返回后悬空）或每消息分配。
- **Sync**：调用方已提供调用线程栈消息视图（宏路径栈 1024B 或在 >1024 时当前完整 string）；raw-only legacy-safe 可直接在 `SyncLogger::impl_view` 的栈 `FormattedMsg`/局部 scratch 按 header 预算生成兼容 message；raw+rendered 保留 `FormattedMsg` 渲染结果与原始 `msg` 视图；无需堆分配、无需 TLS 增长。原型 `ProtoSyncRawLogger` 用 `std::format_to_n` bounded + `...<truncated>` 规则在栈上完成且不分配，结果与当前长消息截断字节一致。
- 不新增每消息 `shared_ptr`、mutex 或动态分配；动态配置/版本化 DispatchPlan 不在本阶段。

## 6. 长消息与截断决策

| 项目 | 决策 |
| --- | --- |
| 现有文本/legacy raw 上限 | 保持 `FormattedMsg::BUFFER_SIZE=1024`（可用前缀/换行预算沿用现有 Message::format_to 规则），不改变现有 rendered/JsonEventSink 输出 |
| 新 native raw 上限 | 若 Step 08B 引入显式 native raw，采用独立固定容量 1023 字节；超长保留前缀（1009B）+ 同一 `...<truncated>` marker（14B）=1023B；不依赖 Pattern/header；有效内容 `valid=true`，不产生额外 error 回调（显式 marker 表示截断，不静默）；本阶段只作为测试原型语义，不写入生产 API |
| legacy-compatible raw-only 跳过 | 必须使用与当前 Message::format_to 完全相同的 header_len 预算公式（`space = 1023 - header_len`，预算 `space-1` 保留 marker），保证长消息与当前字节一致；header_len >1023 时回退完整 Pattern |
| 是否允许完整消息进 TLS/堆 | **Step 08A 不采用**默认增长 TLS/堆缓冲；保持栈上 1024B scratch/视图，避免为“零分配”引入每条日志分配或额外 TLS 容量；未来若需要完整 8/64KiB 原文，应作为显式配置/独立 raw 上限另行设计，不得静默改变日志内容 |
| 超限行为 | 轻量截断 + marker；raw Sink 看到 `valid=true` 与截断后的 message 长度（legacy 1016B for Minimal info / native 1023B）；格式化异常（如非法格式/抛出 formatter）仍使 `valid=false` 且不写半条记录，下一条恢复；换行保留用户在消息内的 `\n`，不把 Pattern 追加换行混入 legacy message |

## 7. 基准结果（`bench/15_raw_only_design.cpp`，两轮原始输出摘要）

测试条件：LogLevel::info、MinimalPattern、队列容量 16MiB、Block 策略、same no-op atomic Sink（每记录一次回调、计数字节）、相同 flush（ManualPump flush / 后台 flush ticket）；每轮消息数按大小：128B×10000、1KiB×2000、8KiB×200、64KiB×40；冷启动首轮与稳态 7 轮分开；所有场景 `delivered_ok=1`、异步稳态 `allocs_manual=0`/`allocs_e2e=0`。完整 28 行 × 2 轮原始输出见 `/home/firma/ink_log_step08a_work/bench15_run{1,2}.txt`。

### 7.1 Async（ns/msg，稳态 P50；Run1 / Run2）

| 场景 | 128B front / drain / e2e | 1KiB front / drain / e2e | 8KiB front / drain / e2e | 64KiB front / drain / e2e |
| --- | --- | --- | --- | --- |
| rendered current | 28.59/106.68/174.25；30.84/171.14/185.59 | 65.03/644.04/670.93；92.73/849.53/893.40 | 402.85/3725.12/6724.94；548.23/9416.32/9530.23 | 3739.50/27405.05/27534.00；4765.68/71894.75/72833.02 |
| raw-only current | 28.55/132.59/155.40；34.09/181.75/194.59 | 67.74/673.92/864.57；89.75/905.47/919.28 | 432.25/3559.71/6573.75；568.01/9256.67/8677.49 | 3841.40/27499.95/27580.88；5190.45/72470.10/73726.43 |
| raw-only proto legacy-skip | 29.96/117.78/126.65；37.95/170.38/194.65 | 69.63/603.54/765.29；104.63/842.19/801.84 | 410.07/3557.45/6533.32；674.57/9302.10/8952.65 | 3742.00/27555.80/27533.03；4876.62/70848.55/71339.48 |
| raw+rendered current | 28.68/148.05/152.81；33.81/222.77/238.64 | 57.47/566.77/710.62；95.99/896.11/865.69 | 413.77/3564.17/6579.11；547.88/9471.17/9410.16 | 3714.95/27433.83/43122.43；4698.55/70150.25/68915.20 |

- 解释（实测）：`raw-only proto_legacy_skip` 与 `raw-only current` 在 MinimalPattern 下输出 `sink_bytes_per_msg` 完全一致（128B=128B，1KiB/8KiB/64KiB=1016B），成本可直接对照；前端提交成本三者基本相同（生产/原型均未改生产者帧路径，差异在噪声内）；后端 drain 与 E2E 在 128B/1KiB 场景原型较快（Run1 约 6–18% / Run2 0–13%，受 host 调度波动；大消息 8KiB/64KiB 以参数格式化/字符串扫描主导，跳过 Pattern 的额外收益接近 0（±1–3% 噪声）。schema 不同（rendered/mixed Sink 字节数分别为 135/263 等）的场景只作单独观测，不将差异归因于 raw 优化。
- Run1/Run2 主机频率/负载有明显差异（Run2 绝对时间整体约 1.4–2x），因此结论以同轮内部对照和量级为准，不跨轮比较绝对值。冷启动 `cold_front_ns` 约 0.6–0.9µs/msg（128/1KiB 首次 context/映射初始化摊分），`cold_e2e_ns` 约 0.7–1.0µs/msg（首次线程/context/格式缓存），冷热明显分离。

### 7.2 Sync（ns/msg，稳态 P50；Run1 / Run2）

| 场景 | 128B | 1KiB | 8KiB | 64KiB |
| --- | --- | --- | --- | --- |
| rendered current | 109.91（alloc 0）；100.35 | 109.08（0）；132.13 | 697.50（**1/msg**）；1301.03 | 5280.15（**1/msg**）；8944.73 |
| raw-only current | 110.69（0）；100.79 | 108.78（0）；136.78 | 713.93（**1/msg**）；1303.54 | 5427.90（**1/msg**）；9047.92 |
| raw-only proto legacy-skip | 66.60（0）；69.91 | 59.84（0）；88.20 | 538.96（0）；988.50 | 4325.60（0）；7458.95 |

- 解释（实测）：同步原型跳过 Pattern 后 128B/1KiB 约快 30–45%，8KiB/64KiB 约快 18–25%；当前同步宏在 >1024B 消息上回退完整 `std::format`（Run1/Run2 每消息 1 次堆分配），原型用 bounded `std::format_to_n` 栈缓冲 + 相同 marker/相同截断字节，长消息稳态分配降至 0。原型与当前 raw 长消息字节一致性由 `test38` 同步/异步差分用例验证（MinimalPattern 2048B 1016B+marker 完全一致）。

### 7.3 Pattern 调用次数（可观测计数）

```text
PATTERN_COUNT messages=100
  raw_current field_calls=100
  raw_proto_native_skip field_calls=0
  raw_plus_rendered_current field_calls=100
  (proto_legacy_skip MinimalPattern structural_pattern_calls=0)
```

- 当前 raw-only 每条消息执行 1 次 Pattern（自定义 Field 计数 100/100）；混合 raw+rendered 不重复渲染（100/100，而非 200）；native raw 原型不执行 Pattern（自定义 Field 0/100）；legacy-safe skip 对 MinimalPattern 不调用 `format_pattern`（结构性 0，原型 helper 验证）。

## 8. 测试与验证

### 8.1 新增/修改测试与原型文件（无生产代码改动）

- `test/raw_only_prototype.hpp`（新增，仅测试/基准）：Pattern 分类器（hdr-safe set、末尾单 Message、header_len 计算、header 溢出判定）、`format_legacy_message`（与当前 Message 相同截断公式）、`format_legacy_message_format`（同步 bounded `std::format_to_n`）、`format_native_message`（独立 1023 容量 + 同 marker）、`classify_legacy_pattern` 枚举。
- `test/38_raw_only_design_test.cpp`（新增，4 cases / 67 assertions）：
  1. 当前 raw 语义与原型差异：Minimal 短消息/多行三方一致；Minimal 长消息当前/legacy 1016B 相等而 native 1023B 不同；Default 短/长 legacy 相等；无 Message 当前 `"INFO"` vs native `"ignored 42"`；Message 后 Literal `"msg tail"`、多 Message、自定义 Field 读取 `ctx.msg`/`header_len` 的回退分类与调用计数；同步/异步长消息当前 raw 字节一致。
  2. 当前 `JsonEventSink` 输出逐字节固定：固定键顺序、time 23 字符、thread、level、引号/反斜杠/制表/控制字符 `\u0001`/换行转义，整行逐字节等于期望字符串。
  3. 混合 raw/rendered + 多 raw Sink：CountingArg formatter 只调用 N 次、Pattern Field 只调用 N 次、两个 raw Sink `message_data` 指针相同/内容相同、rendered 输出完整、raw Sink 异常后同记录其他 Sink 与下一条记录恢复。
  4. 事件元数据/视图生命周期：生产者线程退出后 ManualPump flush 的 raw view 仍携带 event_time/生产者线程 name/thread_id/source/logger/level；Sink 回调内复制内容，不保存非拥有视图。
- `test/CMakeLists.txt`：加入 `38_raw_only_design_test`（共 36 个 CTest 目标）。
- `bench/15_raw_only_design.cpp`（新增）、`bench/CMakeLists.txt` 登记 `bench_raw_only_design`。
- `docs/STEP08A-RAW-ONLY-PLAN.md`、`docs/STEP08A-DEEPSEEK-PROMPT.md`、`docs/STEP08A-RESULT.md`。

### 8.2 全量验证

```bash
# Release / Debug / ASan+UBSan / TSan 全量 CTest
36/36 passed (Release 0.38s, Debug 0.66s, ASan+UBSan 0.97s, TSan 0.79s)
# TSan 排除既有 17_pipeline_test 绝对线程数断言
35/35 passed (0.74s)，无 ThreadSanitizer 数据竞争报告
```

- 既有 01–37 测试全部继续通过；`38_raw_only_design_test` 在 Release/Debug/ASan+UBSan/TSan 均通过。
- 保留 **TSan `17_pipeline_test` 历史说明**：其 `/proc/self/task` 绝对线程数断言可能被 TSan 内部线程影响；本次全量 36/36 通过，排除后 35/35 通过，无数据竞争报告。
- 生产源码未改动：`log.hpp` 重新生成后 `cmp` 逐字节一致（29 文件、336939 字节、sha256 `1a80f427f6205010640773e2cd0790eb6f84ea501a19eeb14b86b902d39c8b96`）；独立 `src/log.hpp` 模块化编译通过。原始结果保存于 `/home/firma/ink_log_step08a_work/`（`bench15_run{1,2}.txt`、`ctest_{release,debug,asan_ubsan,tsan,tsan_exclude17}.log`、`build_*.log`、`amalgamate.log`、`log.hpp`）。

## 9. 实测与推断的区分

- **实测**：`bench/15` 的 async/sync 前端/排空/端到端/冷启动/稳态分配与 Pattern Field 计数；`test/38` 的字节差分/截断/多行/混合一次解码/异常恢复/元数据/视图生命周期；`test/34/36/37` 与全量 CTest 回归。原型 async 使用现有 `AsyncLoggerCore`/SPSC/线程/队列，但为基准专用固定单 `string_view` 参数的自定义 frame/trampoline（未实现全部生产模板化参数编码）；sync 原型为基准专用 bounded `format_to_n` 调用线程互斥包装，非生产 SyncLogger 改造。
- **推断/设计分析**：对于任意 Pattern 下 native raw 语义与 `raw_message` 字段/flag 的建议、未来版本化计划/动态配置边界、以及对更多参数类型（string/整数/浮点/自定义 formatter）的性能，本阶段未直接测，不作为已完成优化宣称。未实现的代码路径（生产 raw-only skip、native `raw_message` 字段、动态 Sink）均只留设计边界。

## 10. 是否进入 Step 08B、最小改动范围与回滚点

**建议进入 Step 08B，分两步收敛，先做无 API 变更的 legacy-compatible skip，再按需决定是否引入显式 native raw。**

1. **Step 08B-1（最小、零输出兼容风险）**：
   - `sink_requirements.hpp`/`dispatch_plan.hpp`：增加 `needs_pattern_render`/`needs_legacy_raw_message` 等计划标志；实现与 `raw_only_prototype.hpp` 等价的编译期 Pattern 安全分类（唯一末尾 Message + 前置安全长度字段 + header 预算可容纳），unsafe 回退完整 Pattern；
   - `async_logger.hpp`/`trampoline.hpp`/`async_core.hpp`：raw-only 且 Pattern safe 时跳过 `format_pattern`，用消息格式化 scratch + header_len 截断公式生成与当前逐字节相同的 `LogRecordView.message`；混合 raw+rendered 仍格式化消息一次并执行一次 Pattern；异步需要消费端局部 raw scratch（如 Core `poll_once` 栈上 1024B，通过内部调用参数传递，不改帧头布局）；
   - `sync_logger.hpp`：raw-only + safe Pattern 跳过 `format_pattern`，用栈上 bounded `format_to_n`/截断公式或消息视图，保持当前 macro/no-macro 语义（注意现有 >1024B 堆回退是独立优化点，需与 skip 分开验证）；
   - public Runtime 的 `PublicLineBridge` 当前使引擎编译期总带 rendered 路径；Step 08B 需按 `DispatchPlan.needs_rendered_text/needs_raw_record/needs_pattern_render` 选择 raw-only engine/SinksType 变体（仍复用现有 Core/SPSC，不加虚调用/分配）。
   - 保留 unsafe Pattern 的当前完整路径作为 fallback，不改变 `LogRecordView.message`、JsonEventSink、SPSC/trampoline 帧布局/flush/stop 语义。
2. **Step 08B-2（可选，任意 Pattern native raw）**：
   - 仅在需要无 Message/多 Message/Literal suffix/自定义 Field 的 raw-only 完全跳过 Pattern 时，扩展 `LogRecordView` 增加非拥有 `raw_message`，`SinkRequirements` 增加显式 opt-in 能力（例如 `wants_pattern_free_raw_message`/新显式 native Sink 类型），沿用现有 `RuntimeSink::write_record` 接口；旧 raw Sink 读 `message` A 语义不变；native raw 独立 1023B 上限/同 marker/valid=true 规则；同步/异步共用消费者 scratch；不执行 Pattern 自定义 Field 副作用写入文档和测试。
3. **回滚点**：
   - Step 08B-1 可用编译期常量/配置开关 `kEnableLegacyRawPatternSkip`（默认在验证后开启）一键关闭，关闭后所有路径回到当前完整 Pattern 渲染；不涉及帧布局/API/SPSC 变更，回滚只需恢复 lambda/trampoline/sync 分支。
   - Step 08B-2 的 `raw_message` 字段/flag 默认为 false/未使用，可保留旧 ABI/行为；若观测到兼容/性能回退，不启用 native 分支即可恢复 A 语义。

## 11. 未覆盖项与限制

- 本阶段未实现生产 raw-only skip；当前生产路径仍然完整 Pattern 渲染（结论和基准明确区分 current vs prototype）。
- 原型只覆盖固定 `"{}"` 单 string_view 参数格式/消息尺寸与少量数值参数测试；未覆盖全部复杂 `std::formatter`、异常 formatter、capture 类型组合的性能，也未覆盖多线程生产者竞争下的原型 skip（现有生产并发测试继续通过）。
- 未单独基准多 raw-only Sink 的 N 路分发成本（混合 raw+rendered 已测两路；多 raw 完全相同 message 与一次解码由 `test38` 验证）；未实测 native raw `raw_message` 全链路（仅测试 helper/分类与 Pattern 计数），其在 08B 实现后需重新跑全套基准。
- 未修改公共 API；`raw_message`/新 flag 仅为设计建议，尚不存在于生产 `LogRecordView`/`SinkRequirements`。`JsonEventSink` 不切换语义；运行中动态 Sink 仍不支持；仅验证 Linux x86_64、GCC 16.2.1/libstdc++、C++23；基准受 host 调度/频率波动影响，已保留两轮原始结果。
