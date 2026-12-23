# Step 06C-2 给 DeepSeek 的提示词

你现在处理 `/home/firma/Documents/my_cpp_projects/ink_log` 的 Step 06C-2。请先阅读：

- `docs/STEP06B-RESULT.md`
- `docs/STEP06C1-RESULT.md`
- `docs/STEP06C2-LOGRECORD-DISPATCH-PLAN.md`
- `docs/INK_LOG-DESIGN-ROADMAP.md`
- `src/sink_requirements.hpp`
- `src/record_metadata.hpp`
- `src/sink_list.hpp`
- `src/trampoline.hpp`
- `src/async_core.hpp`
- `src/async_logger.hpp`
- `src/json_sink.hpp`
- `src/console_sink.hpp`
- `src/file_sink.hpp`
- `src/rotating_file_sink.hpp`
- `test/33_sink_requirements_test.cpp`
- `test/34_producer_metadata_test.cpp`

这是普通 C++ 日志库的真实记录分发工作。不要扩展成网络、安全或无关审查。

## 任务目标

把 Step 06B 的 `LogRecordView` 原型和 Step 06C-1 的帧元数据接入一个真实、可选、兼容的 dispatch 路径。先迁移 `JsonEventSink`，旧 Sink 继续通过适配器使用 `FormattedMsg`。

## 执行要求

1. 先统一 `SinkRequirementsTrait` 与 `SinkProducerMetadataTrait`，形成单一 `DispatchPlan` 来源。`JsonSink` legacy、`JsonEventSink` event、未知 Sink 的模式必须在编译期或配置阶段明确，不允许两套 trait 产生矛盾。
2. 将 `RecordMetadataView` 合并为真实 `LogRecordView` 的字段来源。明确 message、event time、producer thread、source location、logger name 和 level 的生命周期。
3. 增加独立的可选虚拟 Sink 边界，包含 `requirements()`。不要破坏现有 `Sink` concept、`SinkList` 或所有旧用户代码。旧 Sink 必须有保守兼容适配器。
4. 增加 `DispatchPlan` 和 `OutputGroup`。需求在 logger/runtime 配置阶段计算一次，热路径不能遍历 Sink、查字符串、动态分配或重复计算需求。
5. 迁移 `JsonEventSink` 到 `write_record(LogRecordView)`。legacy `JsonSink` 保持旧 `FormattedMsg` 路径和逐字节兼容。RotatingFileSink 继续使用 `sink_local_time`，不要把事件时间用于轮转或周期 flush。
6. 同一消息同时存在 raw-record Sink 和 rendered-text Sink 时，参数只解码一次。多个相同文本组 Sink 只渲染一次。Console 的 ANSI 颜色必须在 Sink 写出阶段添加，不能进入共享文本或文件。
7. 明确 raw-record `message` 与当前 Json `body_view()` 的兼容语义。覆盖 Pattern 不含 Message、长消息截断、换行、引号、反斜杠、控制字符、格式化异常和后续恢复。发现语义差异时，增加显式模式或适配逻辑，不要静默改旧输出。
8. 视图必须是非拥有的临时对象。禁止 Sink 保存 `LogRecordView`、`RenderedLine` 或其中的 `string_view`。增加生命周期测试，包括生产者线程退出、ManualPump 延迟消费、stop、flush 和异常。
9. 继续使用 Step 06C-1 的按需帧元数据。没有 raw/event 需求的路径帧大小和 producer 时钟调用不能增加。记录新的帧大小、front 成本、drain 成本和端到端结果。
10. 不要在本阶段引入新的公开 DSL，不要删除 `FormattedMsg`，不要重写 SPSC、notify、flush ticket 或生命周期状态机。
11. 运行 Release、Debug、ASan+UBSan、TSan、全量 CTest、单头文件一致性、模块化编译和基准。保留既有 TSan `17_pipeline_test` 绝对线程数断言的说明。

## 必须保持的语义

- legacy JsonSink、ConsoleSink、FileSink 和 RotatingFileSink 输出兼容
- JsonEventSink 的 event time 和 producer thread 语义正确
- RotatingFileSink 使用本地维护时间
- 字符串提交时快照、顺序、截断、换行、颜色和错误处理不变
- `flush_async()`、`flush_all()`、`stop()`、ManualPump、Block、Drop、回绕和异常恢复不变
- 未知 Sink/Field 继续采用保守路径

## 交付物

生成 `docs/STEP06C2-RESULT.md`，包含：

- 统一 DispatchPlan 的结构和计算时机
- 虚拟 Sink `requirements()` 接口和旧 Sink 适配方式
- OutputGroup 分组规则
- JsonEventSink 的真实 raw-record dispatch 差分结果
- raw + rendered 同记录一次解码的证据
- 多 Sink 共享渲染和颜色隔离证据
- 帧大小、前端成本、后端成本、分配和完整交付结果
- 全部测试、故障注入、sanitizer 和单头文件验证
- 是否具备进入下一阶段的公开 Runtime Sink/API 整理条件

如果兼容适配无法证明生命周期或输出一致性，请保留原路径并只提交原型，不要强行替换现有 Sink。
