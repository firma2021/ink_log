# Step 05B 给 DeepSeek 的提示词

你现在处理 `/home/firma/Documents/my_cpp_projects/ink_log` 的 Step 05B。请先阅读：

- `docs/STEP04-RESULT.md`
- `docs/STEP05A-RESULT.md`
- `docs/STEP05B-ASYNC-FORMAT-PLAN.md`
- `docs/INK_LOG-DESIGN-ROADMAP.md`
- `src/async_logger.hpp`
- `src/async_core.hpp`
- `src/format.hpp`
- `src/trampoline.hpp`
- `src/memory.hpp`
- `bench/06_async_perf.cpp`
- `bench/07_backend_breakdown.cpp`

这是普通 C++ 日志库的异步后端性能工作。不要把任务扩展成网络、安全或无关的审查。

## 任务目标

Step 04 和 Step 05A 显示异步后端处理 256 字节及更长字符串的成本明显高于整数。当前实现使用 `thread_local std::string msg_buf` 和 `std::vformat_to(std::back_inserter(...))`，请先审计并测量这一条路径，再决定是否值得改动生产代码。

## 执行顺序

1. 画出当前异步消息从 SPSC 读取、参数恢复、格式化、Pattern、`FormattedMsg` 到 Sink 的实际数据流，列出每次内容复制、每次分配和每个缓冲区的生命周期。
2. 先增加隔离 benchmark，至少比较当前路径、可复用动态缓冲、有界连续输出迭代器和单次增长缓冲。固定格式化结果校验，防止编译器删除工作。
3. 测量整数、整数加浮点、10/64/256/1023/1024/1025/2048/8192 字节字符串，覆盖 MinimalPattern、DefaultPattern、FullPattern。
4. 使用 NullSink、`/dev/null` 和真实文件的可行子集，分别报告 producer front、backend drain、flush 和完整收尾。每种场景至少两次独立运行，记录 P50、P99、P99.9、最大值、样本数、交付数量和分配次数。
5. 只有在完整 drain 或端到端结果稳定改善后才修改生产代码。优先做局部实现，保留当前路径作为回退或可对照实现。
6. 任何有界输出迭代器必须有明确的容量检查，不能越界。任何增长缓冲必须说明增长策略、最大容量、重分配次数和线程局部内存成本。
7. 特别检查格式化异常和自定义 formatter。不能通过“先写满再重新格式化”的方式悄悄改变 formatter 调用次数，除非报告明确说明该语义变化并增加测试。优先考虑单次格式化的安全增长路径。
8. 保持异步参数快照。不得保存用户 `string_view`、`const char*` 或 `std::string` 的借用引用。
9. 不要在本阶段引入 `LogRecord`、`Sink::requirements()`、OutputGroup、fmt、SPSC 新帧布局、notify 重构或公开 API 重构。
10. 运行 Release、Debug、ASan+UBSan、TSan、全量 CTest 和单头文件一致性检查。Step 05A 的 TSan 说明要保留，既有 `17_pipeline_test` 的绝对线程数断言不能被误报为本次改动的并发问题。

## 必须保持的语义

- 队列中的字符串是提交时快照
- 同一生产者的消息顺序不变
- 长消息继续遵守当前显式截断规则
- 格式化异常不写半条消息，之后仍可继续记录
- `flush_async()`、`stop()`、ManualPump、Block 和 Drop 行为不变
- ConsoleSink 的颜色和多行重放不变
- FileSink、RotatingFileSink 和 JsonSink 的输出语义不变

## 不要做的事情

- 不要把异步格式化搬回生产者线程
- 不要为了少一次 memcpy 直接借用队列外的字符串
- 不要只报告格式化微基准而忽略 drain 和端到端时间
- 不要用单次最小值宣称优化成功
- 不要顺便修改同步 Step 05A 的实现

## 交付物

生成 `docs/STEP05B-RESULT.md`，包含：

- 当前路径审计和数据流图
- 每个候选方案的完整基准结果
- 复制、分配、容量和线程局部内存分析
- 正确性测试和故障注入结果
- 生产代码是否修改以及理由
- 收益、成本、风险和未覆盖平台
- 如果没有稳定收益，明确撤回了哪些实验改动

完成后回复修改文件、完整命令、关键结果和报告路径。
