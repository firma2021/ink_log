# Step 08A 给 DeepSeek 的提示词

你现在处理 `/home/firma/Documents/my_cpp_projects/ink_log` 的 Step 08A。请先阅读：

- `docs/STEP07B-RESULT.md`
- `docs/INK_LOG-DESIGN-ROADMAP.md`
- `src/dispatch_plan.hpp`
- `src/record_metadata.hpp`
- `src/trampoline.hpp`
- `src/async_core.hpp`
- `src/async_logger.hpp`
- `src/async_format.hpp`
- `src/sync_logger.hpp`
- `src/json_sink.hpp`
- `test/35_logrecord_dispatch_test.cpp`
- `test/36_public_api_test.cpp`
- `test/37_runtime_ownership_test.cpp`

本阶段只做 raw-only 消息解码的语义审计、设计原型和可重复基准；除非为了测试计数，不修改生产代码。不要实现运行中动态增删 Sink，不改变 SPSC/帧布局、事件时间、文本 Pattern 默认语义、JsonEventSink 输出，也不要开始 Step 08B 的实现。

## 必须回答/验证

1. 当前 raw 路径真实执行的工作：trampoline 闭包解码、参数/消息格式化、完整 Pattern 执行、FormattedMsg 写入、body_view 到 LogRecordView.message；同步与异步分别审计。
2. 比较 raw-only 的 `LogRecordView.message` 候选语义：当前 body 语义、只格式化用户格式串+参数、`message + raw_message` 双字段、仅新显式 Sink 使用新语义；明确兼容边界与旧 JsonEventSink 保持逐字节不变。
3. Pattern 边界逐项核对：Default/Minimal/单 Message/多 Message/无 Message/Message 前后 Literal/自定义 Field 读取 ctx.msg/自定义 Pattern 依赖 header_len/多行/超过 1024B 长消息；明确哪些可跳过 Pattern、哪些必须回退完整路径。
4. 混合 Sink 设计与原型测量：raw-only、rendered-only、raw+rendered、多个 raw Sink、多个同 Pattern rendered Sink；目标为 raw-only 不执行 Pattern、多 raw 共享一次消息格式化、混合只解码一次消息且只执行一次必要 Pattern、不重复解码/不改变输出和异常语义。
5. 长消息/截断决策：保持 1024B 限制还是独立 raw 上限、截断 marker 一致性、是否允许 TLS/堆完整缓冲、超限时 valid/message 长度/错误行为；不得为了零分配静默改变内容。
6. 新增 `bench/15_raw_only_design.cpp` 测量 async rendered-only、async raw-only 当前实现、async raw-only 设计原型、async raw+rendered、sync rendered-only、sync raw-only；128B/1KiB/8KiB/64KiB；前端提交、后端 drain、端到端交付、稳态分配、Pattern 调用计数或等价可观测；同级别/队列容量/Sink 工作量/flush 方式，区分冷启动与稳态，至少两轮原始结果；不把不同输出语义的场景直接比较成结论。
7. 增加必要测试（建议 38）：当前 JsonEventSink 输出逐字节保持、raw 语义差异样例、自定义 Pattern 回退条件、混合 raw/rendered 不重复写出、多个 raw Sink 相同 message、长消息截断/换行、事件时间/生产者线程/source、Sink 异常恢复、非拥有视图不保存。

## 交付物

生成 `docs/STEP08A-RAW-ONLY-PLAN.md`、`docs/STEP08A-DEEPSEEK-PROMPT.md`、`docs/STEP08A-RESULT.md`、`bench/15_raw_only_design.cpp` 与必要测试/CMake 登记。报告必须明确：当前 raw 路径工作、实测与推断区分、`LogRecordView.message` 是否兼容、是否需要新字段/新 Sink 接口、计划采用的消息缓冲策略、生产者/消费者分工、Phase 08B 是否值得进入、最小改动范围和回滚点。

禁止：改现有 JsonEventSink 输出、改 SPSC 帧布局、完整参数对象保存到队列外、每条日志 shared_ptr/mutex/动态分配、运行中动态 Sink、把未经测量的“跳过 Pattern”写成已完成优化。
