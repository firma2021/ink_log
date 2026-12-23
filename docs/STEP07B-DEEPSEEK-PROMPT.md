# Step 07B 给 DeepSeek 的提示词

你现在处理 `/home/firma/Documents/my_cpp_projects/ink_log` 的 Step 07B。请先阅读：

- `docs/STEP07A-RESULT.md`
- `docs/STEP07A-PUBLIC-API-PLAN.md`
- `docs/INK_LOG-DESIGN-ROADMAP.md`
- `src/public_api.hpp`
- `src/dispatch_plan.hpp`
- `src/async_core.hpp`
- `src/async_logger.hpp`
- `test/36_public_api_test.cpp`

本阶段是 Runtime/Sink 所有权与不可变 DispatchPlan 生命周期收敛；不实现运行中动态增删 Sink，不做 raw-only 独立解码，不改变 SPSC、帧布局、flush ticket、事件时间、文本 Pattern 默认语义和现有 JsonSink 行为。

## 任务目标

审计并收紧 Step 07A 的 Runtime、Logger、SinkConfig、RuntimeSink、DispatchPlan 契约，为未来版本化计划保留清晰边界。

## 必须完成

1. 审计 SinkConfig 复制/移动与 `shared_ptr<RuntimeSink>` 语义：
   - 同一 SinkConfig 被两个 Runtime 使用；
   - 同一 `shared_ptr<RuntimeSink>` 被多个 Runtime 使用；
   - 一个 Runtime stop 时另一 Runtime 仍写入；
   - 一个 Runtime 析构时另一 Runtime 仍持有同一 Sink；
   - 非线程安全自定义 Sink 的并发回调风险。
   选择明确方案（禁止同一 RuntimeSink 绑定多个 Runtime 并配置阶段抛 `LogError` / 每 Runtime 独立 Sink 实例 / 明确线程安全共享包装器）；不要用隐藏全局锁掩盖所有权，也不要假设自定义 Sink 线程安全。
2. 验证 RuntimeState 与 DispatchPlan 生命周期：Sink 指针在整个 RuntimeState 生命周期有效、后端线程停止前不释放 Sink、Runtime 析构/Logger 存活/Sink 析构无悬空指针、失败构造不留线程/计划/Sink、stop/flush/sync 并发不访问已释放计划或 Sink。
3. 修复 Runtime 配置阶段并发：多线程同时 `async_logger()`、首次配置 Sink 只有一个成功、后续带不同 Sink 稳定抛 `LogError`、`stop()` 与 `async_logger()` 并发不产生半初始化 Logger、Runtime 析构与创建 Logger 并发无死锁/悬空。
4. 明确并测试停止语义：`Runtime::stop()` 后存活 Logger 安全 no-op；`Logger::stop()` 影响同一 Runtime 所有 Logger；stop 幂等；stop 与 flush/sync 并发不丢已承诺交付消息；stop 期间 Sink 异常不破坏其他等待者；RuntimeState 析构与显式 stop 不重复危险操作。
5. 增加 Sink 回调串行性测试：自定义 RuntimeSink 记录线程 ID、递归深度与事件顺序，证明同 Runtime 内回调不并发、flush/sync/write_line/write_record 顺序符合契约；不同 Runtime 共享同一 Sink 必须被禁止或有明确测试语义；回调视图只在当前调用有效。
6. 保持 DispatchPlan 不可变边界：Runtime 创建后不支持增删/替换 Sink，不新增动态配置 API，不把 vector/shared_ptr/计划查找带到每条日志热路径，requirements() 仍只在配置阶段调用一次。
7. 不因生命周期修复给每条日志增加 mutex、shared_ptr 拷贝或动态分配；如增加同步机制只放在配置、flush、sync、stop、Sink 绑定阶段并量化成本。

## 测试与验证

- 新增独立测试 `test/37_runtime_ownership_test.cpp` 覆盖：SinkConfig 复制/跨 Runtime 绑定、重复绑定、Runtime 析构时 Logger 存活、多线程 async_logger 配置竞争、stop 与创建 Logger 并发、stop/flush/sync 并发、Sink 回调串行性、Sink 异常后的恢复、requirements 只调用一次、失败构造资源清理。
- 运行 Release / Debug 全量 CTest、ASan+UBSan、TSan、示例、模块化头文件编译、单头文件重新生成+cmp、bench/14 公开 API 基准（同步前端、异步前端、异步端到端、零分配、单/多 Sink、单 Runtime 多 Logger）。
- 新增测试连续运行至少 50 轮；TSan 保留 `17_pipeline_test` 绝对线程数历史说明。
- 生成 `docs/STEP07B-RUNTIME-OWNERSHIP-PLAN.md`、`docs/STEP07B-DEEPSEEK-PROMPT.md`、`docs/STEP07B-RESULT.md`，报告说明最终 Sink 所有权策略、SinkConfig 复制/移动/跨 Runtime 语义、RuntimeState/DispatchPlan/Sink 销毁顺序、并发配置与 stop 线性化点、测试与故障注入结果、性能变化与热路径开销、未实现动态配置限制。
