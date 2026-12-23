# Step 06B 给 DeepSeek 的提示词

你现在处理 `/home/firma/Documents/my_cpp_projects/ink_log` 的 Step 06B。请先阅读：

- `docs/STEP06A-RESULT.md`
- `docs/STEP06B-LOGRECORD-SINK-PLAN.md`
- `docs/INK_LOG-DESIGN-ROADMAP.md`
- `src/format.hpp`
- `src/sink_list.hpp`
- `src/async_logger.hpp`
- `src/async_core.hpp`
- `src/console_sink.hpp`
- `src/file_sink.hpp`
- `src/json_sink.hpp`
- `src/rotating_file_sink.hpp`
- `test/32_field_requirements_test.cpp`

这是普通 C++ 日志库的 Sink、记录视图和字段需求设计工作。不要扩展成网络、安全或无关审查。

## 任务目标

在不破坏现有 `SinkList`、`FormattedMsg`、公开 API 和消息格式的前提下，建立内部 `SinkRequirements` 与 `LogRecordView` 原型，为后续虚函数 Sink 和 OutputGroup 做契约准备。

## 执行要求

1. 先审计每个内置 Sink 当前读取的字段、是否自行获取时间、是否获取线程名、是否依赖多行元数据，以及这些数据是事件数据还是 Sink 本地维护数据。
2. 增加内部 `SinkMode`、`TimeSource`、`SinkRequirements` 和需求合并函数。可以使用 compile-time traits 或自由函数，不要立刻替换当前 Sink concept。
3. 增加非拥有的 `LogRecordView`，明确字段生命周期。它只能在当前消息分发期间使用，不得放入 SPSC，也不得由 Sink 保存。
4. 区分 `event_time` 与 `sink_local_time`。JsonSink 的日志事件时间和 RotatingFileSink 的轮转/周期 flush 时间不能共用一个含义。
5. 为 Console、File、RotatingFile、Json 和未知自定义 Sink 建立需求映射。未知 Sink 或未知 Field 必须走保守需求，不能因为无法识别而省略数据。
6. 增加测试用 raw-record sink 和 rendered-line sink，验证需求合并、视图生命周期、同一记录同时分发两种模式、颜色隔离、自定义 Field 保守路径和异常后的恢复。
7. 需求合并必须在 logger/runtime 配置阶段完成，日志热路径不能遍历 Sink、查找字符串或动态分配。
8. 不要在本阶段把现有 ConsoleSink、FileSink、RotatingFileSink、JsonSink 全部改成新 dispatch，不要实现 OutputGroup，不要重写 `FormattedMsg`，不要修改 SPSC 帧布局。
9. 不要改变当前 JsonSink/RotatingFileSink 的实际时间输出语义。若发现它们需要事件时间改造，请记录为 Step 06C 的明确迁移项。
10. 运行 Release、Debug、ASan+UBSan、TSan、全量 CTest、单头文件一致性和模块化编译。保留 Step 06A 关于 TSan `17_pipeline_test` 绝对线程计数断言的说明。

## 必须保持的语义

- 日志文本、换行、颜色、多行重放和截断规则不变
- 异步字符串参数仍然是提交时快照
- `flush_async()`、`flush_all()`、`stop()`、ManualPump、Block、Drop 和票据语义不变
- 未知自定义 Sink/Field 不丢数据
- Sink 不能保存 `LogRecordView` 或其中的 `string_view`
- 任何异常都不能写出半条消息，后续消息继续可用

## 交付物

生成 `docs/STEP06B-RESULT.md`，包含：

- 当前 Sink 字段和时间语义审计表
- `SinkRequirements`、`LogRecordView` 和合并规则
- 需求生命周期和视图生命周期证明
- 测试、故障注入和构建结果
- 修改文件和未修改范围
- JsonSink/RotatingFileSink 仍需迁移的具体问题
- 是否建议进入 Step 06C 的真实 LogRecord dispatch

如果原型需要大规模重写或没有可证明的生命周期边界，请停止生产代码扩展，保留设计报告和测试，不要强行实现。
