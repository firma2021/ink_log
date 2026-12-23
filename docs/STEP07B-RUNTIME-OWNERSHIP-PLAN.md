# ink_log Step 07B 计划：Runtime/Sink 所有权与不可变 DispatchPlan 生命周期收敛

## 背景

Step 07A 已落地公开 `Runtime`、`Logger`、`SinkConfig`、`RuntimeSink` 与 `DispatchPlan`，但 SinkConfig 使用 `shared_ptr<RuntimeSink>`，同一配置/同一 Sink 对象当前可以被复制后绑定到两个 Runtime；自定义 `RuntimeSink` 若不线程安全，会在两个后端线程上被隐式并发回调。此外 RuntimeState/Logger/Runtime 的销毁、配置竞争与 Core 已 Stopped 后的重复 flush/sync 路径仍需审计。

本阶段不实现运行中动态增删 Sink，不引入动态配置 API，不实现 raw-only 独立解码，不改变 SPSC、帧布局、flush ticket、文本 Pattern 或事件时间语义。

## 1. 审计发现

1. `SinkConfig` 复制共享 `shared_ptr<RuntimeSink>`；两个 Runtime 可按同一实例构造，导致：
   - 同一 Sink 被两个后端线程并发调用；
   - 一个 Runtime stop 时另一个仍在写，Sink 内部状态（FILE* / 用户容器）无并发保护；
   - 一个 Runtime 析构释放引用时另一个 Runtime 仍持有同一 Sink 实例。
2. `RuntimeSink` 回调虚函数标记 `noexcept`，自定义 Sink 若在 `flush/sync/write_*` 抛异常会直接 terminate；`RuntimeSinkAdapter` 仅覆盖旧 Sink 异常，`dispatch/flush/sync_runtime_plan` 未统一捕获。
3. `Runtime::async_logger_impl` 在 `config_mutex_` 上串行配置，但 `Runtime` 析构与配置/控制方法并发时没有活动调用计数保护；需明确析构线性化点，避免等待 `config_mutex` 的调用访问已销毁成员。
4. `AsyncLoggerCore::stop()` 对已 Stopped 调用仍执行 `flush_all()`；`AsyncLogger` 析构又调用 `flush_async()`（Stopped 分支也 `flush_all()`），导致显式 `Runtime::stop()` 后析构路径重复触发 Sink flush。
5. `RuntimeState` 成员顺序为 `dispatch_` 在 `engine_` 之前，C++ 逆序析构保证 engine（后端线程 C++ 对象/Core）先于 DispatchPlan/Sink 销毁；需用测试确认无悬空指针/无回调活跃时析构 Sink。

## 2. 选定所有权与线程安全策略

**选择：每个 `RuntimeSink` 实例终身至多绑定一个 Runtime；跨 Runtime 绑定在配置阶段抛 `LogError`。**

- `RuntimeSink` 增加私有 `std::atomic<void const*> binding_owner_`；`PublicDispatchState::configure()` 在每个 Sink 配置时执行一次 `claim_owner(this)`（CAS null→owner），失败即抛 `LogError`，并对本次配置已 claim 的 Sink 回滚。
- 不引入隐藏全局锁/全局注册表；绑定检查只在配置阶段（单次 per-sink atomic CAS），日志热路径完全不检查绑定、不加锁、不复制 `shared_ptr`。
- 不假设自定义 Sink 线程安全，也不自动为同一实例套共享锁。需要跨 Runtime 共享输出的用户应创建独立 Sink 实例（或未来显式线程安全 Sink 包装器，本阶段不实现）。
- `SinkConfig` 保持可复制/可移动值语义：
  - 复制共享同一 `RuntimeSink` 所有权与绑定资格；
  - 移动后源配置为空，空配置用于 Runtime 构造抛 `LogError`；
  - 复制后的配置只能由一个 Runtime 成功绑定；第二个 Runtime（包括在第一个 Runtime 停止/销毁后但 SinkConfig 仍持有 Sink 时）抛 `LogError`；
  - 配置失败时回滚尚未提交的 claim；成功配置后不在 RuntimeState 析构时解除绑定（Sink 实例仍归原 Runtime 所有，只有 Sink 对象本身析构后绑定自然消失）。
  - `RuntimeState` 构造在 `dispatch_.configure()` 之后若 engine 分配/启动失败，会调用 `release_all_bindings()` 回滚，保证失败构造不留下线程、计划或绑定。

## 3. RuntimeState / DispatchPlan / Sink 销毁顺序

- `RuntimeState` 成员声明顺序：`dispatch_`（持有 `shared_ptr<RuntimeSink>` 与 `DispatchPlan`）→ `engine_` → 其他控制字段；析构逆序先销毁 `engine_`（其中异步引擎 destructor/Core 已先 `stop`，后台线程 join），再销毁 `dispatch_` 与 Sink 引用。
- 显式 `RuntimeState::stop()`：唯一执行 `engine_->stop()`，排空、刷新、结算 flush ticket 与 sync 请求；重复 stop 等待者共享完成结果。
- `RuntimeState::~RuntimeState()` 调用 `stop()`；Core 已 Stopped 后 `stop()`/`flush_async()` 为 no-op，`AsyncLogger` 析构与 Core 析构不再重复触发 Sink flush；显式 `stop()` 后析构不重复危险操作。
- Runtime 析构：先禁止新的 `async_logger`/控制调用（`destroying_=true`），等待已进入的 Runtime 方法（`CallGuard` 计数）退出，再取走 `state_`、停止并释放引用；Logger 句柄持有共享 state 时保持 RuntimeState/Sink 存活，析构后的 Logger 只能安全检查/no-op。

## 4. 并发配置与 stop 线性化

- `Runtime::async_logger_impl` 在 `CallGuard` 保护下获取 `config_mutex_`；在该锁内检查 `destroying_`/`stopped_`、首次创建唯一 `RuntimeState`（含计划构建与后端启动）、后续带非空 Sink 抛 `LogError`。
- `Runtime::stop()`/`flush()`/`sync()`/`poll()`/`initialized()` 通过 `CallGuard` 纳入活动调用计数；`Runtime` 析构设置 `destroying_` 后等待活动调用计数归零，再停止并释放状态。已开始的 `async_logger` 要么在线性化点前完成并返回有效 Logger（随后被 stop 正常停止），要么观察到 destroying/stopped 抛 `LogError`，不会返回半初始化 Logger。
- 同一 Runtime 内 Sink 回调串行性：异步后台由唯一消费线程执行 write/flush/sync；ManualPump 由 `consumer_mutex` 串行化 poll/flush/sync；同步引擎由 `SyncLogger` 内部互斥区串行化；stop 在后端 join 后或同步锁内完成最终刷新，不并发回调同一 Sink。

## 5. Sink 异常与回调契约

- 移除 `RuntimeSink` 虚回调的 `noexcept` 约束（派生实现仍可自标 `noexcept`）；`dispatch_runtime_plan_raw/rendered`、`flush_runtime_plan`、`sync_runtime_plan` 对每个 Sink 回调单独 try/catch 并通过 `report_runtime_sink_error` 调用安全 ErrorHandler，单 Sink 异常不阻止其他 Sink、同一记录的后续分发、并发 stop/flush/sync 等待者或后续记录。
- 保留视图非拥有/当次调用有效契约；Sink 不得保存 `LogRecordView`/`RenderedLine` 视图内容。

## 6. 测试与验证计划

- 新增 `test/37_runtime_ownership_test.cpp`：SinkConfig 复制/移动/同共享指针跨 Runtime 拒绝与回滚、RuntimeState/DispatchPlan/Sink 销毁顺序、Runtime 析构时 Logger 存活、Runtime 配置多线程竞争、stop 与 async_logger 并发、stop/flush/sync 并发与 Sink 异常恢复、Sink 回调线程 ID/递归深度/顺序与串行性、requirements 单次与计划不可变。
- 独立测试连续运行至少 50 轮。
- 保留既有 35/36 测试兼容；run Release/Debug/ASan+UBSan/TSan/全量 CTest、示例、模块化头文件、单头文件 cmp、bench14 新旧 API + 单/多 Sink + 单 Runtime 多 Logger 基准；TSan 保留既有 17_pipeline_test 绝对线程数断言说明。
- 故障注入：临时禁用 Sink 唯一绑定检查、热路径重复 requirements 查询、恢复已 Stopped 重复 flush，验证测试可检出。
