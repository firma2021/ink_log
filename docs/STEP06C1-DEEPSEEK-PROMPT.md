# Step 06C-1 给 DeepSeek 的提示词

你现在处理 `/home/firma/Documents/my_cpp_projects/ink_log` 的 Step 06C-1。请先阅读：

- `docs/STEP06B-RESULT.md`
- `docs/STEP06C1-PRODUCER-METADATA-PLAN.md`
- `docs/INK_LOG-DESIGN-ROADMAP.md`
- `src/async_logger.hpp`
- `src/async_core.hpp`
- `src/memory.hpp`
- `src/serialize.hpp`
- `src/trampoline.hpp`
- `src/json_sink.hpp`
- `src/rotating_file_sink.hpp`
- `src/sink_requirements.hpp`
- `test/33_sink_requirements_test.cpp`

这是普通 C++ 日志库的事件元数据和 Sink 迁移工作。不要扩展成网络、安全或无关审查。

## 任务目标

在进入真实 `LogRecord` dispatch 前，先解决异步事件时间和生产者线程信息的来源问题，并为 JsonSink 做可回退、可差分验证的迁移准备。

## 执行顺序

1. 审计当前异步帧、闭包、ThreadContext 和消费循环的生命周期，回答线程上下文是否能安全作为非拥有记录来源，以及线程退出、flush、stop、ManualPump 时何时可以回收。
2. 明确并记录三种时间语义：`event_time`、现有文本 Pattern 的 `pattern_time`、RotatingFileSink 的 `sink_local_time`。不要把它们混成一个字段。
3. 在方案 A（保存 ThreadContext 指针）和方案 B（帧保存线程 ID/线程名快照）之间做成本和生命周期比较。除非有足够测试证明方案 A 安全，否则采用不会产生悬空视图的方案。
4. 如果实现事件时间，请让它按需求计划启用。未使用 Json/event metadata 的 Minimal/File 路径不能增加每条消息的时钟读取或帧空间。禁止为了统一结构给所有日志无条件加时间戳。
5. 为 JsonSink 增加明确的兼容模式。默认优先保持当前消费者时间/消费者线程名语义，事件时间/生产者线程语义使用显式模式，除非报告给出改变默认值的兼容性决定。
6. 为 JsonSink 建立逐字节差分测试，覆盖同步、异步、ManualPump、Pattern 不含 Message、长消息截断、换行、引号、反斜杠、控制字符、错误和后续恢复。
7. RotatingFileSink 继续使用 `sink_local_time`。不能把事件时间偷偷用于文件轮转或周期 flush。若增加按事件日期轮转能力，必须作为独立配置和独立测试，不要混入默认路径。
8. 如果改 SPSC 帧布局，必须记录新增字节、flag/版本策略、Block/Drop/回绕影响、producer front 成本和所有旧测试结果。优先使用少数编译期路径，不要为字段组合产生模板爆炸。
9. 不要在本阶段实现完整虚拟 Sink 容器、OutputGroup 或替换现有 Sink concept。保留 `FormattedMsg` 旧路径，先让元数据来源和 Json 迁移可证明。
10. 运行 Release、Debug、ASan+UBSan、TSan、全量 CTest、单头文件一致性和模块化编译。保留 Step 06A/06B 对 TSan `17_pipeline_test` 绝对线程计数断言的说明。

## 必须保持的语义

- 默认文本 Pattern 的输出和时间语义不变
- Json 旧兼容模式逐字节不变
- RotatingFileSink 的本地轮转和周期 flush 语义不变
- 字符串参数仍是提交时快照
- 任何 `LogRecordView` 或线程上下文视图都不能在分发返回后保存
- `flush_async()`、`flush_all()`、`stop()`、ManualPump、Block、Drop、回绕和异常恢复不变
- 未启用事件元数据的路径不能增加无意义的成本

## 交付物

生成 `docs/STEP06C1-RESULT.md`，包含：

- 时间和线程信息来源的选择与理由
- 帧布局变化、每条成本和生命周期证明
- JsonSink 旧模式/事件模式差分结果
- RotatingFileSink 保持本地时间的测试结果
- Block、Drop、回绕、线程退出、flush、stop 和 ManualPump 测试结果
- 生产代码收益、兼容性影响、风险和未覆盖平台
- 是否具备进入 Step 06C-2 真实 `LogRecord` dispatch / OutputGroup 的条件

如果无法证明线程上下文生命周期或事件字段兼容性，请停留在设计和测试阶段，不要强行修改生产帧布局。
