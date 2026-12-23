# Step 09 提示词：性能收敛与发布前代码审计

请在 `/home/firma/Documents/my_cpp_projects/ink_log` 执行 Step 09「性能收敛与发布前代码审计」。本阶段**不新增功能**，目标是确认当前设计是否足够稳定高效、哪些代价接受、哪些优化放弃，并为 Step 10 发布收尾。

## 必须遵守的边界

- 不创建第二套日志引擎；继续复用 `AsyncLoggerCore`/`AsyncLogger`/`SyncLogger`/SPSC/`RuntimeSinkAdapter`；
- 保持旧 `sync_logger<>`、`async_logger<>`、`LoggerPipe`、旧 Sink concept、`FormattedMsg`、legacy `JsonSink` 逐字节兼容；
- 不改 SPSC 帧布局、flush/stop 票据、事件时间语义、默认 Pattern 文本语义、`JsonEventSink` 语义、Runtime/Sink 所有权与不可变 DispatchPlan 生命周期；
- 热路径不得增加 per-message mutex、`shared_ptr` 拷贝、堆分配；`RuntimeSink::requirements()` 仅配置阶段一次；
- 不实现：`LogRecordView.raw_message`/native raw semantics/任意 Pattern Pattern-free raw、动态运行中 Sink 增删、版本化 DispatchPlan、复杂批量 DSL、无基准的 `writev`/`fwrite_unlocked`/`std::println` 大改、跨平台重写；
- 不为了统一而移除有收益的 TLS，也不新增未测量的 TLS 缓存；只在有稳定基准或明确重复/错误证据时修改生产代码。

## 必读与审计对象

先读 `docs/STEP07A-RESULT.md`、`docs/STEP07B-RESULT.md`、`docs/STEP08A-RESULT.md`、`docs/STEP08B-1-RESULT.md`、`docs/INK_LOG-DESIGN-ROADMAP.md`、`bench/README.md`、`src/` 全部核心/API/Sink/格式化/时间/I/O 头文件、现有 `test/` 与 `bench/`（特别是 14–16）。检查当前 39 个 CTest 目标。

## 任务 1：建立最终性能基线（至少两轮原始结果）

编写并运行 `bench/17_step09_baseline.cpp`，覆盖：

- 旧同步 API 与公开 API；异步旧 `AsyncLogger` 与公开 `Runtime`/`Logger`；
- 前端提交、后端排空、端到端交付、ManualPump（drain/flush 分离）、后台等待/刷新、sync、stop/teardown、冷启动/稳态；
- raw-only、rendered-only、raw+rendered；
- 单 Sink/多 Sink、单 Runtime 多 Logger；
- Null、Memory、`FILE*`、Json legacy、Json event、RotatingFileSink；
- 128B/1KiB/8KiB/64KiB；
- 稳态分配与线程/Runtime/Logger 创建成本；
- 所有场景输出 `delivered_ok` 与 `sink_input_bytes_per_msg`；不同 Sink/消息长度语义不直接混比；注明主机频率/调度波动；区分实测与推断。

保存两轮原始日志及关联 benchmark（14/15/16/01）两轮日志。

## 任务 2：全量 TLS 审计

列出所有 `thread_local` 的对象/泛型实例化、所属线程、生命周期与释放、分配与容量增长、跨 Core/Runtime 共享性、长期保留、热路径状态、实测或推断收益；形成清单与结论。重点：`time.hpp`、`async_core.hpp` 线程上下文缓存、`async_logger.hpp` 格式化缓冲、`json_sink.hpp` 缓冲、`macros.hpp` 限速/计数。

## 任务 3：格式化路径审计

覆盖同步宏/无宏、异步参数捕获/消费者格式化、raw-only safe skip、unsafe Pattern fallback、rendered-only、mixed raw+rendered、长消息截断/回退、异常路径闭包析构与恢复。核查：

- 一次参数解码、一次格式化（raw skip 跳过 Pattern 时 Pattern 调用为 0，unsafe/rendered 为 1，mixed raw+rendered Pattern 恰好 1 而非 2）；
- raw-only skip 内容与 legacy fallback 逐字节一致；
- `const char*` 长度等参数扫描是否重复；
- 已知 >1024B 同步回退分配/重复格式化不被误报为新回退。

## 任务 4：文件/控制台 I/O 审计

盘点 `FILE*`、`fwrite`/`fwrite_unlocked`、`fflush`/`fflush_unlocked`、`fsync`/`_commit`、`ofstream`、`write`/`writev`、`std::println` 的实际生产使用；测量优先；保留短写循环、错误处理/`errno`/`clearerr`、换行、多行、flush 与持久化 sync 区分。检查单行日志是否错误进入多行多段写路径；只有稳定收益才改生产代码，否则说明保留原因。

## 任务 5：公开 API 开销审计

审计 `Logger` `shared_ptr` 访问、`RuntimeState` `std::visit(EngineVariant)`、三种公开 Sink 组合、24 个 EngineVariant 对运行热路径、编译时间、对象大小、最小二进制大小的影响；与旧 API 对比；确认稳态零分配。判断开销是否可接受并明确冻结立场，不牺牲旧 API/所有权/计划不可变/语义。

## 任务 6：代码质量/重复审计

核对 `SinkRequirementsTrait` 单一来源、`RawPatternSafety` 唯一 raw Pattern 分类、legacy raw 截断单一实现、`requirements()` 仅配置期调用、正式预处理无测试钩子符号、无 error/flush/sync/stop 重复实现。修复明确的重复/错误/过期注释；不扩大改动面。

## 任务 7：验证与文档

必须完成并保存证据：

- Release、Debug、ASan+UBSan、TSan 全量 CTest；TSan 保留 `17_pipeline_test` 绝对线程数断言的既有说明，并补跑排除 17 的结果；
- 测试 39 enabled/disabled 各连续 50 轮；ASan/TSan 各 5 轮；新增测试（如 40）也可重复验证；
- Release 示例全量构建；
- 独立 TU 编译 `src/log.hpp`、根 `log.hpp`、`src/public_api.hpp`、`src/raw_pattern.hpp` 等模块化头；
- 单头 `log.hpp` 重新生成两次并 `cmp` 一致，记录大小/sha256；
- 正式预处理结果所有 hook 符号计数 0；
- 至少两轮相关基准原始结果；
- 生成 `docs/STEP09-PERFORMANCE-AUDIT-PLAN.md`（本文件）、`docs/STEP09-DEEPSEEK-PROMPT.md`（本提示词）、`docs/STEP09-RESULT.md`（结果报告）。

## 结果报告必须包含

1. 最终基线（含环境、两轮原始结果位置、各场景分段指标、输出工作量口径、实测 vs 推断、主机波动说明）；
2. TLS 全量清单与保留/修改/移除结论；
3. 格式化路径审计结论（含重复扫描/长消息/异常/混合路径证据）；
4. I/O 审计结论（含测量与保留原因）；
5. 公开 API 运行开销与编译/对象/二进制大小数据；
6. 本阶段实际修复项与行为保持证据；
7. 已接受成本、未采纳优化及原因；
8. 是否可冻结及 Step 10 发布剩余事项。
