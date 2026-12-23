# Step 07A 给 DeepSeek 的提示词

你现在处理 `/home/firma/Documents/my_cpp_projects/ink_log` 的 Step 07A。请先阅读：

- `docs/STEP06C2-RESULT.md`
- `docs/STEP07A-PUBLIC-API-PLAN.md`
- `docs/INK_LOG-DESIGN-ROADMAP.md`
- `src/dispatch_plan.hpp`
- `src/shared_backend.hpp`
- `src/async_logger.hpp`
- `src/sync_logger.hpp`
- `src/pipe.hpp`
- `src/sink_list.hpp`
- `src/json_sink.hpp`
- `test/35_logrecord_dispatch_test.cpp`

这是普通 C++ 日志库的公开 API 和生命周期设计工作。不要扩展成网络、安全或无关审查。

## 任务目标

在保留旧模板 API 的前提下，提供第一版非模板优先的 `Runtime` 和 `Logger` 公开入口，并把内部 `DispatchPlan`、`RuntimeSink` 和 Sink 所有权契约接到稳定的工厂函数上。

## 执行要求

1. 先审计现有 `shared_backend.hpp`、`LoggerPipe`、AsyncLogger/SyncLogger 的构造、移动、复制、析构、flush 和 stop 语义，列出现有行为与目标 API 的差异。
2. 设计并实现最小公开入口，例如 `Runtime`、`Logger`、`async()`、`sync()`、`console()`、`file()`、`rotating_file()` 和显式 `json_event()`。命名可以调整，但必须保持一致和可解释。
3. Runtime 拥有 Backend 和 Sink，Logger 是轻量句柄。首版禁止运行中增删 Sink，Logger 创建后使用不可变 `DispatchPlan`。动态配置必须明确标记为不支持，不要隐式修改共享计划。
4. 新 API 必须复用现有提交、SPSC、后台线程、flush、stop、错误处理和 `RuntimeSinkAdapter`。不要创建第二套日志引擎，不要把格式化搬到生产者，也不要增加每条日志的动态分配。
5. `RuntimeSink::requirements()` 只在配置阶段调用。增加测试计数证明构造后热路径不会重新查询 requirements。RuntimeSink 的非拥有视图不能被 Sink 保存。
6. 明确并测试 Logger 的复制、移动、类成员保存、Runtime 析构、Logger 析构、显式 stop、并发 flush/stop 和构造异常。`flush()`、`sync()`、`poll()` 的语义分开写清楚。
7. 保持旧 API，包括 `sync_logger<...>()`、`async_logger<...>()`、`LoggerPipe`、旧 Sink concept 和 `FormattedMsg` 路径。旧 API 与新 API 对同一场景输出逐字节比较。
8. 明确所有默认值并增加测试，包括同步/异步模式、默认级别、默认 Sink、队列容量、Block/Drop、Polling、Runtime 共享 Backend、Json legacy/event 模式。
9. 不在本阶段支持运行中增删 Sink，不改变 SPSC 帧布局，不改变现有事件时间和文本 Pattern 默认语义，不实现 raw-only 跳过 Pattern 的新模式，不切换 fmt。
10. 运行 Release、Debug、ASan+UBSan、TSan、全量 CTest、示例、单头文件一致性、模块化编译和新旧 API 基准。保留 TSan `17_pipeline_test` 绝对线程数断言的历史说明。

## 必须保持的语义

- `flush()` 返回时目标消息已消费并刷新用户态 Sink 缓冲
- `sync()` 的持久化语义单独定义，不能把 `flush()` 当成 fsync
- `stop()` 幂等，析构先停止生产、排空并刷新，再释放 Sink
- Block、Drop、SPSC 回绕、flush ticket、ManualPump 和异常恢复不变
- legacy JsonSink、JsonEventSink、ConsoleSink、FileSink、RotatingFileSink 语义不变
- 旧 API 不产生新的动态分配或额外全局线程

## 交付物

生成 `docs/STEP07A-RESULT.md`，包含：

- 新公开 API 示例和类型职责
- 所有权、线程安全、Logger 复制/移动和生命周期契约
- 默认值和兼容策略
- RuntimeSink requirements 查询次数证据
- 新旧 API 差分测试
- 并发 flush/stop、异常构造和析构测试
- 性能与分配对比
- 未覆盖平台和后续动态配置限制

如果公开 API 会迫使现有底层路径大规模重写，先提交 API/生命周期设计和兼容适配，不要强行破坏旧实现。
