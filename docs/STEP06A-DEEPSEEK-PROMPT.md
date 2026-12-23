# Step 06A 给 DeepSeek 的提示词

你现在处理 `/home/firma/Documents/my_cpp_projects/ink_log` 的 Step 06A。请先阅读：

- `docs/STEP03-RESULT.md`
- `docs/STEP04-RESULT.md`
- `docs/STEP05A-RESULT.md`
- `docs/STEP05B-RESULT.md`
- `docs/STEP06A-REQUIREMENTS-PLAN.md`
- `docs/INK_LOG-DESIGN-ROADMAP.md`
- `src/format.hpp`
- `src/async_logger.hpp`
- `src/async_core.hpp`
- `src/sink_list.hpp`
- `src/console_sink.hpp`
- `src/file_sink.hpp`
- `src/json_sink.hpp`
- `src/rotating_file_sink.hpp`

这是普通 C++ 日志库的字段需求和性能工作。不要把任务扩展成网络、安全或无关的审查。

## 任务目标

实现一个不破坏现有 API 的字段需求原型。当前后端每轮都会获取 `system_clock::now()`，即使 `MinimalPattern` 不使用时间。请让 Pattern 能在编译期声明字段需求，并让后端按需决定是否采集共享时间。

## 执行要求

1. 先审计 `Pattern<Fields...>` 中所有内置 Field，列出每个 Field 需要的数据。未知自定义 Field 必须采用保守策略，不能错误省略上下文。
2. 增加内部 `FieldMask` / `PatternRequirements` trait。优先使用编译期递归或特化，不引入每条日志的哈希表、字符串查找或动态分配。
3. 让 `MinimalPattern` 在 `poll_once()` 和 `flush_all_locked()` 中不调用共享 `system_clock::now()`。DefaultPattern、FullPattern 和已有时间字段必须保持输出结构与现有语义。
4. 不要把 JsonSink 或 RotatingFileSink 当前自行获取时间的行为伪装成已经解决。它们的事件时间统一属于后续阶段。若本次为兼容它们增加了保守需求，请在报告中说明。
5. ManualPump、后台 consume、`flush_async()`、`flush_all()`、`stop()` 必须使用一致的需求判断。不能只优化后台 `poll_once()` 而遗漏同步收尾路径。
6. 为需求 trait 增加编译期断言和运行时行为测试。至少覆盖 Minimal、Default、Full、Threaded、自定义未知 Field，以及空 Pattern 或消息字段组合。
7. 增加一个时钟调用观测或等价测试钩子，证明 MinimalPattern 不取共享时间，Default/Full 在需要时取时间。测试钩子只能在测试宏下存在，正式构建不能保留。
8. 扩展基准，测量 Minimal 与 Default/Full 在 NullSink、文件 Sink、后台 drain、flush 和 stop 下的差异。区分冷启动与稳态，至少两次独立运行，报告 P50、P99、样本数和完整交付数量。
9. 不要在本阶段实现完整 `LogRecord`、`Sink::requirements()` 虚接口、OutputGroup、运行时 Sink 容器、SPSC 新帧布局、notify 重构或 API 重构。可以增加内部适配 trait，但不能改变现有 Sink concept。
10. 运行 Release、Debug、ASan+UBSan、TSan、全量 CTest、单头文件一致性和模块化编译。Step 05A/05B 的 TSan 线程计数说明要保留，不要把既有 `17_pipeline_test` 的运行时线程断言误判为本次数据竞争。

## 必须保持的语义

- 日志文本、换行、颜色和多行重放不变
- 异步字符串参数仍然保存提交时快照
- 格式化异常不写半条消息，后续消息继续可用
- `flush_async()`、`flush_all()`、`stop()` 和 ManualPump 的完成语义不变
- Block、Drop、flush ticket、SPSC 回绕和生命周期状态机不变
- JsonSink、RotatingFileSink 和自定义 Pattern 不出现未经记录的时间语义变化

## 交付物

生成 `docs/STEP06A-RESULT.md`，必须包含：

- 当前 Field、Pattern 和 Sink 的需求表
- trait 设计和未知 Field 的保守策略
- 修改文件和未修改范围
- Minimal/Default/Full 的时钟调用证据
- 行为测试、故障注入和基准原始结果
- 生产代码收益、复杂度、风险和未覆盖平台
- 是否建议进入 Step 06B 的 `Sink::requirements()` / `LogRecord` 设计

如果省略时间采集没有稳定端到端收益，保留测试和报告并撤回运行时改动。完成后回复修改文件、完整命令、关键结果和 `docs/STEP06A-RESULT.md` 路径。
