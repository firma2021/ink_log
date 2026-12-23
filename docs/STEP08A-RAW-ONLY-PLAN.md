# ink_log Step 08A 计划：raw-only 消息解码语义与性能设计验证

## 背景

Step 06C-2 后 raw Sink 可跳过 RenderedLine 构造，但当前 `AsyncLogger`/`SyncLogger` 的 trampoline 与格式化 lambda 仍执行完整 Pattern：

```text
frame 闭包 -> 参数解码 -> 消息正文格式化 -> format_pattern 完整 Pattern
           -> FormattedMsg -> body_view 去掉尾部换行 -> LogRecordView.message
```

因此 “raw-only 跳过 Pattern” 尚未成立。Step 08A 只做语义审计、测试专用原型和基准，不修改生产代码/帧布局/JsonEventSink 输出，不实现 Step 08B。

## 审计/验证步骤

1. **当前路径审计**：分别阅读异步 `AsyncLogger::post` lambda/trampoline/`AsyncLoggerCore::poll_once/flush_all_locked`、同步 `SyncLogger::impl_view`、`JsonEventSink::write_record_impl` 与 `LogRecordView/RenderedLine/RecordMetadataView` 生命周期；确认当前 message 来自 `FormattedMsg.body_view()` 去掉尾部换行，受 Pattern 的 header_len/Message 位置/截断预算影响。
2. **候选语义比较**：
   - A 当前 body 语义（legacy `message`）；
   - B 仅格式化用户格式串+参数的消息正文；
   - C `message + raw_message` 双字段；
   - D 仅新显式 raw/event Sink 使用新语义，旧 JsonEventSink 保持 A。
   在测试原型中实现 A/B 的格式化/截断 helper，验证差异样例；旧 JsonEventSink 输出保持逐字节兼容。
3. **Pattern 分类与回退条件**：原型分类器 `LegacySkipSafe` 仅允许“恰好一个 Message 且位于最后，其前所有字段为确定长度、无副作用的 header-safe 内建字段（Literal/LogLevelField/Time）且 header_len 可容纳”的 Pattern 走 legacy-compatible skip；其他（无 Message、多 Message、Message 后 Literal、自定义 Field、依赖 ctx.msg/header_len、TimeFmt/SourceLocation/ThreadName/ThreadId/ProcessId/LoggerName 等变量/副作用字段、header_len 溢出）必须回退完整 Pattern。新显式 native 语义可忽略 Pattern（不执行自定义 Field 副作用），但不改变旧 Sink。
4. **混合 Sink 设计**：`SinkRequirements`/`DispatchPlan` 增加能力标志（建议 `needs_pattern_render` / `wants_pattern_free_raw_message`），消息参数只解码/格式化一次；raw-only legacy-safe 跳过 Pattern；raw+rendered 保留一次 Pattern；多个 raw Sink 共享同一 `LogRecordView`/消息缓冲；每个 raw Sink 不重复解码；validation/fallback 保持现有异常/颜色/输出。
5. **长消息与缓冲策略**：保持 `FormattedMsg::BUFFER_SIZE=1024` 作为现有文本/legacy 上限；legacy 兼容 message 用原 Message 截断公式（依赖 header_len，原 marker `...<truncated>`）；若引入新 native raw 语义，建议独立上限 1023（同 marker、valid=true、不额外报错、无堆/TLS 增长）；不在本阶段引入增长 TLS/堆缓冲。异步消费端使用 Core 本地栈 scratch（非 SPSC 帧，不改变帧布局），同步使用调用栈 scratch/消息视图。
6. **同步/异步审计**：异步闭包在 trampoline 解码参数，`FormattedMsg` 位于 Core scratch；新设计需确保 raw 消息 scratch 在分发期间存活且不保存视图；同步由调用线程格式化，`impl_view` 内 `FormattedMsg` 在锁内生命周期到 dispatch；宏/无宏路径的堆回退行为需分别记录。生产者只保留参数快照/loc/事件时间/线程快照；消费者负责一次消息格式化、必要 Pattern 渲染和 Sink 分发。
7. **测试专用原型与测试**：新增 `test/raw_only_prototype.hpp`（非生产）实现 Pattern 分类、legacy-compatible/native message helper；新增 `test/38_raw_only_design_test.cpp` 覆盖语义差异、JsonEventSink 字节兼容、Pattern 回退、混合 raw/rendered 一次解码、多 raw 共享、长消息/换行、元数据/view 生命周期、异常恢复；不改生产源码。
8. **基准**：新增 `bench/15_raw_only_design.cpp`，用现有 AsyncLoggerCore/SPSC 自定义 raw-only trampoline 原型（仅跳过 Pattern、legacy-compatible 字节与当前 raw 一致）及自定义同步 raw 原型；对比现有 AsyncLogger/SyncLogger raw/rendered/mixed，128B/1KiB/8KiB/64KiB，测前端/排空/端到端/冷启动/稳态分配/Pattern Field 计数，两轮原始结果。
9. **决策与交付**：评估是否进入 Step 08B；若进入给出最小改动范围与回滚点；不实现动态配置/raw-only 生产优化。

## 预期通过标准

- 旧 JsonEventSink 输出逐字节不变；所有现有 CTest 通过。
- 明确 `LogRecordView.message` 兼容策略与是否需要新字段/接口；给出 Pattern 可跳过/必须回退的完整表格。
- 原型基准显示可重复的量化结果；不以不同输出语义直接下结论。
- 生产代码、SPSC 帧布局、事件时间、默认 Pattern 与 JsonSink 行为未被修改。
