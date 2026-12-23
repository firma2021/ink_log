# ink_log Step 07B 实施报告：Runtime/Sink 所有权与不可变 DispatchPlan 生命周期收敛

状态：已完成 Step 07A 公开 API 的 Sink 所有权收紧、跨 Runtime 绑定拒绝与回滚、RuntimeState/DispatchPlan/Sink 销毁顺序保障、Runtime 配置/stop 并发线性化、Sink 回调异常隔离与串行性证明、Core Stopped 幂等去重、可注入故障测试、50 轮连续运行、Release/Debug/ASan+UBSan/TSan/全量 CTest/示例/单头文件/模块化验证和公开 API 基准重测。未实现运行中动态增删 Sink，未引入版本切换或 raw-only 独立解码，未改变 SPSC、帧布局、flush ticket、事件时间、文本 Pattern 默认语义或现有 JsonSink 行为。

## 1. 最终选择的 Sink 所有权策略

**策略：每个 `RuntimeSink` 实例终身至多绑定一个 Runtime；配置阶段发现重复绑定时抛 `LogError`。**

- 在基类 `RuntimeSink` 增加私有 `std::atomic<void const*> binding_owner_{nullptr}` 与配置期方法 `claim_owner/release_owner/owned_by/is_bound`。
- `PublicDispatchState::configure()` 在构建 `DispatchPlan` 前对每个 Sink 执行一次 `claim_owner(this)`（单次 atomic CAS `nullptr → owner_token`）；失败时：
  - 若 token 属于同一 Runtime/同一列表，抛 `LogError`（同一 Runtime 重复 Sink 实例）；
  - 若属于其他 Runtime，抛 `LogError{"Runtime: RuntimeSink instance is already bound to another Runtime"}`；
  - 配置循环中已 claim 的其他 Sink 全部回滚，不构建计划、不启动线程；`RuntimeState` 构造在 `configure` 之后若 engine 分配/启动抛异常，catch 调用 `dispatch_.release_all_bindings()` 回滚。
- 正常成功配置后，绑定不随 RuntimeState 析构解除：只要 `SinkConfig` / 外部 `shared_ptr` 仍持有同一个 RuntimeSink 对象，即使第一个 Runtime 已销毁，该 Sink 仍不能绑定到第二个 Runtime（Strict one-owner-for-instance-lifetime）。只有 Sink 对象本身析构（所有 `SinkConfig/shared_ptr` 释放）后，其绑定随对象消失；新建 Sink 实例可正常用于新 Runtime。
- 不引入隐藏的全局锁、全局注册表或“隐式线程安全共享 Sink”包装器；不假设自定义 `RuntimeSink` 线程安全。需要对同一目标并发输出的用户应各自创建独立 Sink 实例（如各自 `console()`/`file()`，或共享底层线程安全资源但使用独立 RuntimeSink 实例）。
- 绑定检查只在配置阶段发生一次 per-sink atomic CAS，不在日志热路径检查、不作 `shared_ptr` 拷贝、不加锁。

### 1.1 SinkConfig 复制/移动/跨 Runtime 语义

| 操作 | 语义 | 测试 |
| --- | --- | --- |
| `SinkConfig` 复制 | 共享同一 `shared_ptr<RuntimeSink>` 对象与唯一的绑定资格；不复制 Sink 实例；只有其中一个 Runtime 能成功 claim | `test37` 同名配置 copy/moved、同 shared_ptr 包装的新 `SinkConfig` 均只能绑定第一个 Runtime，第二个抛 `LogError` |
| `SinkConfig` 移动 | 转移 shared_ptr，源 `empty()==true`；移动后的空配置用于 Runtime 构造抛 `LogError` | `test37` `cfg_copy.empty()` / `Runtime{opts,{cfg_copy}}` 抛 `LogError` |
| 同一 `SinkConfig`/同一 `shared_ptr` 用于两个 Runtime | 第二个 Runtime 构造及 `async_logger(name,{cfg})` 在配置阶段抛 `LogError` | `test37` 两 Runtime 绑定、跨 Runtime 使用、失败后第一个 Runtime 仍正常输出 |
| 第一个 Runtime stop 时另一 Runtime 写入 | 同 Sink 实例第二 Runtime 无法完成配置，场景不会出现；不同 Sink 实例的两个 Runtime 完全独立，一个 stop 不影响另一个继续写 | `test37` 独立 Runtime 并发 stop/写入测试 |
| 一个 Runtime 析构时另一 Runtime 仍持有同一 Sink | 第二个 Runtime 已在配置阶段被拒绝；若 `SinkConfig` 仍持有 Sink，Runtime 销毁后仍不可绑定新 Runtime；存活 Logger 保持 RuntimeState/DispatchPlan/Sink 有效直到最后句柄释放 | `test37` 生命周期/绑定测试 |
| Runtime 正常析构/失败构造 | 正常析构停止/排空/刷新后释放 Runtime 引用（Logger 存活时 Sink/Plan 延后至最后引用）；失败构造（重复 Sink、已绑定 Sink、无效选项、空配置、engine 构造失败）回滚已 claim 的绑定且不留下线程/计划 | `test37` 多 Sink 中途失败回滚后第一个 Sink 可被新 Runtime 正常绑定；无效选项在 claim 前失败 |
| 同一 Runtime 重复传同一 Sink 实例 | 配置阶段抛 `LogError` 并回滚，不注册两次回调 | `test37` `Runtime{opts,{cfg,cfg_moved}}` 抛 `LogError` 后单配置仍可绑定 |

## 2. RuntimeState / DispatchPlan / Sink 销毁顺序与指针有效性

- 成员声明顺序保持：`PublicDispatchState dispatch_`（拥有 `std::vector<std::shared_ptr<RuntimeSink>> sinks` + 不可变 `DispatchPlan`）→ `EngineVariant engine_` → 控制字段；C++ 逆序析构确保 `engine_`（既有 `AsyncLoggerCore`/后台线程/`SyncLogger`）先销毁，再释放 `dispatch_` 中的 Sink shared_ptr。`DispatchPlan` 中所有 `RuntimeSink*` 在 RuntimeState 存活期间指向 `dispatch_.sinks` 拥有的对象，地址稳定（vector 配置后不修改）；计划不拥有 Sink、不保存 shared_ptr，Sink 存活由 `dispatch_.sinks` + 外部 `SinkConfig` 保证。
- `RuntimeState::~RuntimeState()` 调用 `stop()`；`RuntimeState::stop()` 是唯一执行 `engine_->stop()` 的路径，通过 `stopping_/stop_completed_` 互斥状态让并发 stop 等待同一次完成；`Runtime` 析构与 Logger 句柄释放也共用它。
- 异步 Core 幂等去重：
  - `AsyncLoggerCore::stop()` 对已 `Stopped` 直接返回，不再 `flush_all()`；
  - `AsyncLoggerCore::flush_async()` 在锁内记录 `already_stopped`，Stopped 后直接返回，不再触发 `flush_all()`/Sink flush；
  - `AsyncLogger::flush()` 对已停止 Core 直接等待/返回 no-op；
  - `AsyncLogger` 析构仍只按原样 `flush_async()`，但 Core 已 Stopped 后不再重复刷新，Core 析构 `stop()` 也 no-op；因此显式 `Runtime::stop()` 后 RuntimeState 析构与引擎/Core 析构不再重复触发危险的 Sink flush（sync 在 stopped 后仍可显式安全调用 `Sink::sync`）。
- 销毁/存活测试：
  - Runtime 析构时 Logger 仍存活：Runtime 析构停止并排空/刷新，DispatchPlan/Sink 仍由存活 RuntimeState(shared_ptr) 保持；存活 Logger 后续日志 no-op、`flush/sync/stop` 无悬空访问；最后 Logger 释放后 Sink 析构且析构时无活跃回调；
  - Runtime 析构与另一个线程的 Logger `flush()/sync()` 循环并发：RuntimeState 由句柄保持，Sink 回调串行且不访问已释放计划/Sink；
  - 失败构造不留下线程/计划/Sink：重复/已绑定 Sink 事务回滚；无效选项在 claim 前抛；`SinkConfig` 为空抛 `LogError`；随后正常构造函数正常。
- DispatchPlan 不可变边界：`PublicDispatchState::configure()` 只允许一次（`configured` 重复调用抛 `LogError`）；Runtime 创建/首次 `async_logger` 配置后不再增删/替换 Sink；不把 vector/shared_ptr/计划查找搬入日志热路径；`requirements()` 仍只在 `configure → make_dispatch_plan` 配置阶段调用一次。

## 3. 并发配置、stop 与析构线性化点

- **配置串行化**：`Runtime::async_logger_impl` 在 `CallGuard` 活动计数保护下持有 `config_mutex_`；在锁内检查 `destroying_`/`stopped_`、在首次调用创建唯一 `RuntimeState`（含 Sink 绑定/requirements/计划/engine 启动），后续带非空 Sink 抛 `LogError`，不带 Sink 共享现有 state。
- **首次配置唯一赢家**：多线程同时调用同一 Runtime 的 `async_logger(name, sinks)` 时，锁内只有一个线程创建 state/执行 Sink 绑定；其余带 Sink 调用稳定抛 `LogError`；测试用阻塞 `requirements()` 卡住赢家并确认 6 个并发 loser 均抛 `LogError`、loser Sink 未被 claim/requirements 调用为 0。
- **stop 线性化**：`Runtime::stop()/Logger::stop()` 最终经 `RuntimeState::stop()` 互斥状态执行一次停止/排空/刷新；`Runtime::stop` 在 `config_mutex_` 下设置 `stopped_` 并取 state 快照；`async_logger` 在锁内观察到 stopped 后抛 `LogError`。并发 `stop` 等待 `stop_completed_` 后才全部返回，等待者不会再触发 Sink 回调。
- **Runtime 析构线性化**：析构先在 `config_mutex_` 下设置 `destroying_`/`stopped_`，随后等待 `CallGuard` 活动调用计数归零（`CallGuard` 析构最后一步仅 `fetch_sub`，析构轮询到 0 后不再与活动调用共享成员），再取走 `state_` 并调用 `state->stop()`；析构后存活 Logger 只能操作由自身 shared_ptr 保持的停止态 RuntimeState。已进入配置的 `async_logger` 要么在析构等待前完成并返回完整 Logger（随后 state 被 stop），要么观察到 `destroying_` 抛 `LogError`；不会创建半初始化 Logger。
- **stop 与 Logger 创建并发**：确定性测试阻塞配置中的 `async_logger`，同时启动 `runtime.stop()`；创建先取得配置锁→返回有效 Logger→stop 随后停止；stop 后的新日志 no-op，新 `async_logger` 抛 `LogError`，无死锁/悬空。另有 8 轮 5 线程 `stop` vs `async_logger` 竞争循环，结果只允许完整 Logger 或 `LogError`。
- **Runtime 析构与 Logger 创建并发**：确定性测试阻塞配置后重置 `Runtime`；析构等待配置完成与活动计数退出；返回的 Logger 句柄有效，后续日志 no-op、flush/sync/stop 安全；并发 `flush/sync` 与析构测试无释放后访问。
- 并发配置/stop/flush/sync 额外同步仅在配置、析构、stop/flush/sync 控制路径：`config_mutex_`、`CallGuard` 活动计数、`RuntimeState` stop 互斥；日志热路径未增加 mutex、shared_ptr 拷贝或动态分配。

## 4. Sink 回调串行性、异常隔离与视图契约

### 4.1 串行性与顺序

- 同一 Runtime 的回调执行来源：
  - 异步后台：唯一后端消费线程执行 `write_record/write_line`，`flush/sync` 通过 Core flush ticket / 新增 sync ticket 在后端线程执行；`stop` 先 join 后端线程，再在 `consumer_mutex` 下最终刷新；
  - ManualPump：`poll()`/`flush()`/`sync()` 由 `consumer_mutex`（Core `poll`、`flush_all`、`sync_all`）串行化；
  - Sync 引擎：`SyncLogger` 内部 `ThreadSafe::True` 互斥区串行化 write/flush/sync/stop；
  - 跨 Runtime：同一 RuntimeSink 实例禁止绑定多个 Runtime，因此不会出现两个后端线程并发回调同一 Sink。
- `test37` 的 `ProbeSink` 记录每个回调的线程数值 ID、事件名、`active_callbacks` 最大值与递归深度最大值：
  - ManualPump 确定性顺序：两条 `write_line` → 显式 `flush` → `sync` 内部先 `flush` 再 `sync`，事件序列精确为 `["write_line","write_line","flush","flush","sync"]`，全部在同一调用线程；
  - raw + rendered 同记录顺序：Plan 先 raw 后 rendered，事件序列 `["write_record","write_line","write_record","write_line"]`，`max_active==1`、`max_depth==1`；
  - 后台 4 生产者 × 100 条 + 并发 flush/sync/stop：`max_active==1`、`max_depth==1`、`violation==false`，所有 `write_line` 线程 ID 相同且为后台消费线程（≠提交线程），`write_line_calls==400`。
- 不同 Runtime 共享同一 Sink 被配置阶段禁止（第 1 节）；独立 Runtime 使用独立 Sink 实例时互不影响（测试一个 Runtime stop/析构期间另一 Runtime 继续写 50 条并完整交付）。

### 4.2 Sink 异常隔离与恢复

- 移除 `RuntimeSink` 虚回调 `write_record/write_line/flush/sync` 的 `noexcept` 约束（派生实现仍可自标 `noexcept`）；`RuntimeSinkAdapter` 继续捕获旧 Sink 异常并保留 `noexcept override`。
- `dispatch_runtime_plan_raw/rendered`、`flush_runtime_plan`、`sync_runtime_plan` 对每个 Sink 回调独立 `try/catch`，异常经 `report_runtime_sink_error` 交给 ErrorHandler（handler 自身异常也被吞掉，空 handler 落默认处理），然后继续下一个 Sink、同一记录后续分发或后续 flush/sync。
- `test37` 验证：
  - 故障 Sink 在 `write_line/flush/sync` 抛出异常时：正常 Sink 仍完整写出、刷新、同步；ErrorHandler 收到对应错误；并发 4 flush + 3 sync + 4 stop 线程全部返回，不 terminate/不阻塞其他等待者；
  - 一次性故障恢复：第一条消息 faulty write 抛异常被捕获，healthy 正常写；后续消息 faulty 恢复；flush/sync 抛一次后恢复，下一次 flush/sync 正常；stop 安全；
  - 失败 Sink 不破坏其他等待者的 stop/flush/sync 完成顺序。
- 视图生命周期：`LogRecordView`/`RenderedLine` 仍只在当前回调调用期间有效（非拥有）；`ProbeSink` 仅在回调内复制内容/记录事件，不保存视图；`test36` 生产者线程退出 + ManualPump 延迟消费的 raw view 捕获继续通过。

## 5. 新增测试、故障注入与全量验证

### 5.1 新增/修改测试

- `test/37_runtime_ownership_test.cpp`（新增，8 cases / 548 assertions）：
  1. `SinkConfig` 复制/移动与 `RuntimeSink` 唯一绑定：同配置 copy/shared_ptr 跨 Runtime 拒绝、同 Runtime 重复拒绝并回滚、无效选项/空配置抛错、多 Sink 中途失败回滚后可重新绑定。
  2. RuntimeState/DispatchPlan/Sink 销毁顺序：Runtime 析构时 Logger 存活、Sink 延迟析构且无活跃回调、显式 stop 后析构不重复 flush/sync、Runtime 析构与 Logger flush/sync 并发。
  3. 并发配置竞争：阻塞赢家 `requirements()`，6 个带不同 Sink 并发 loser 全部 `LogError`；winner `requirements_calls==1`，loser 为 0；后续带 Sink 稳定抛错、不带 Sink 共享输出。
  4. stop 与 Logger 创建并发：确定性阻塞配置 vs `stop()`、Runtime 析构 vs 创建、8 轮竞争循环。
  5. stop/flush/sync 并发与 Sink 异常恢复：4 flush + 3 sync + 4 stop 线程同时运行于带抛异常 Sink 的 Runtime；一次性故障恢复序列。
  6. Sink 回调串行性：ManualPump 顺序/线程 ID、raw+rendered 顺序、后台 4 生产者并发 flush/sync/stop 的线程 ID/递归深度/活跃数。
  7. 独立 Runtime 与 `Logger::stop` 共享语义：不同 Runtime 使用独立 Sink 互不影响；`Logger::stop()` 影响同一 Runtime 所有句柄、已提交消息排空刷新、后续 no-op。
  8. requirements 单次与 DispatchPlan 不可变：跨 Logger 复制、flush/sync/stop 后仍为 1；同一 Sink 跨 Runtime 绑定被拒。
- 既有 `36_public_api_test` 17 cases / 136 assertions、`35_logrecord_dispatch_test` 8 cases / 146 assertions 等全部通过；`test/34_producer_metadata_test` 保持 Step07A 修正后的提交窗口断言。
- 新增测试连续运行：Release `test37` 连续 **50 轮全部通过**（每轮 548 assertions / 8 cases）；TSan `test37` 连续 20 轮、ASan+UBSan 5 轮全部通过。TSan 曾捕获 test37 自身的测试代码竞态（并发 thread 创建前正在向 `loser_configs` vector push 导致 reallocation 与线程读并发），已改为先完整构建 vector 再启动线程；修复后无该竞态。

### 5.2 故障注入（临时副本 `/tmp/ink07b/fault*`，未修改项目源码）

1. **允许同一 RuntimeSink 跨 Runtime 绑定**：临时将 `RuntimeSink::claim_owner` 改为恒返回 `true` → `test37` 在跨 Runtime `REQUIRE_THROWS_AS(Runtime{opts,{cfg_moved}}, LogError)` / `Runtime{opts,{cfg}}` 失败（无异常抛出），退出码 42；日志 `fault1_run.log`。
2. **热路径重新查询 requirements**：临时在 `PublicLineBridge::write_line` 每次 dispatch 调用 `all_sinks.front()->requirements()` → `test37` 在 `requirements_calls == 1` 断言失败（如 `3 == 1`、`2 == 1`），退出码 42；日志 `fault2_run.log`。
3. **已 Stopped 重复 flush**：临时将 `AsyncLoggerCore::stop()` 的 Stopped 分支恢复为 `flush_all()` → `test37` 在显式 stop 后 `flush_calls == 1` 断言失败（`2 == 1`），退出码 42；日志 `fault3_run.log`。

### 5.3 全量构建与测试结果

```bash
# Release
100% tests passed out of 35   Total Test time = 0.25 sec
# Debug
100% tests passed out of 35   Total Test time = 0.38 sec
# ASan + UBSan (RelWithDebInfo, -fsanitize=address,undefined -fno-sanitize-recover=all,
#   ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1)
100% tests passed out of 35   Total Test time = 0.97 sec
# TSan (RelWithDebInfo, -fsanitize=thread -g, TSAN_OPTIONS=halt_on_error=1)
100% tests passed out of 35   Total Test time = 0.79 sec
# TSan 排除既有 17_pipeline_test 绝对线程数断言
TSAN_OPTIONS=halt_on_error=1 ctest -E "ink_log.17_pipeline_test"
=> 100% tests passed out of 34 (0.65 sec)，无 ThreadSanitizer 数据竞争报告
```

- **保留既有 TSan `17_pipeline_test` 说明**：该用例断言 `/proc/self/task` 实际线程数恰为 `before+1`，TSan 运行时内部线程可能使其失败（Step 05A 最小复现 `start=1/with_thread=3`）；本次最终全量 TSan 恰 35/35 通过，同时保留排除用例 34/34 通过结果；无 TSan 数据竞争报告，不视为新的并发问题。
- 示例构建：Release `INK_LOG_BUILD_EXAMPLES=ON` 全量编译通过。
- 模块化/单头文件：
  - `python3 amalgamate.py src/log.hpp -o log.hpp --force`：29 文件、336939 字节、sha256 `1a80f427f6205010640773e2cd0790eb6f84ea501a19eeb14b86b902d39c8b96`，再次生成 `cmp` 逐字节一致；
  - 独立 TU 分别包含 `src/log.hpp`、根 `log.hpp`、`src/public_api.hpp` 均编译/运行通过；正式预处理 `log.hpp` 中测试钩子符号计数均为 0。
- 原始日志保存于 `/home/firma/ink_log_step07b_work/`：`ctest_{release,debug,asan_ubsan,tsan,tsan_exclude17}.log`、`loop37_50.log`、`bench14_run{1,2}.txt`、`fault{1,2,3}_*.log`、`amalgamate.log`、`log_preprocessed.ii`。

## 6. 性能与分配对比（Step 07A 基准重测）

`bench/14_public_api.cpp` 扩展了单 Runtime 多 Sink（2 个自定义 `RuntimeSink`）与单 Runtime 多 Logger（4 个 `Logger` 句柄轮转提交）场景；20000 条 × 7 轮 + 冷启动 + 稳态分配窗口 + 交付校验，taskset CPU4-7。最终两轮原始输出：

```text
Run1
SYNC api=old p50_ns=63.95 p99_ns=64.57 cold_ns=64.71 allocs_per_msg=0.0000 delivered_ok=1
SYNC api=new p50_ns=85.91 p99_ns=86.42 cold_ns=86.58 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_FRONT api=old p50_ns=18.26 p99_ns=18.48 cold_ns=915.97 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_FRONT api=new p50_ns=28.40 p99_ns=29.08 cold_ns=920.14 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_E2E api=old p50_ns=131.44 p99_ns=138.02 cold_ns=123.68 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_E2E api=new p50_ns=104.46 p99_ns=112.83 cold_ns=116.29 allocs_per_msg=0.0000 delivered_ok=1
MULTI_SINK api=new p50_ns=144.86 p99_ns=146.31 cold_ns=143.90 allocs_per_msg=0.0000 delivered_ok=1
MULTI_LOGGER api=new p50_ns=137.65 p99_ns=141.62 cold_ns=133.20 allocs_per_msg=0.0000 delivered_ok=1
Run2
SYNC api=old p50_ns=62.35 p99_ns=62.84 cold_ns=63.26 allocs_per_msg=0.0000 delivered_ok=1
SYNC api=new p50_ns=87.12 p99_ns=87.39 cold_ns=87.60 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_FRONT api=old p50_ns=18.35 p99_ns=18.50 cold_ns=899.02 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_FRONT api=new p50_ns=30.00 p99_ns=30.12 cold_ns=880.15 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_E2E api=old p50_ns=129.62 p99_ns=132.55 cold_ns=127.07 allocs_per_msg=0.0000 delivered_ok=1
ASYNC_E2E api=new p50_ns=136.30 p99_ns=140.19 cold_ns=133.96 allocs_per_msg=0.0000 delivered_ok=1
MULTI_SINK api=new p50_ns=141.71 p99_ns=144.25 cold_ns=141.75 allocs_per_msg=0.0000 delivered_ok=1
MULTI_LOGGER api=new p50_ns=138.92 p99_ns=143.90 cold_ns=139.51 allocs_per_msg=0.0000 delivered_ok=1
```

- 与 Step 07A 同机基准量级一致（Step07A Run1：old sync 61.69 / new 81.93；old front 18.41 / new 29.65；old e2e 130.38 / new 138.63）：Step 07B 未在日志热路径加入 mutex/shared_ptr 拷贝/计划查找/绑定检查或动态分配；同步/异步前端与 E2E 的包装层差异仍在同量级（同步约 +16–25ns、异步前端约 +10–12ns），Run1 new E2E 受 host 调度噪声出现低于 old 的波动，Run2 回到 +7–10ns；所有场景 `allocs_per_msg=0.0000`、`delivered_ok=1`。
- 单 Sink vs 多 Sink：2 个自定义 `RuntimeSink` 的 E2E 约 142–145ns/msg（单 Sink 新 API 约 104–136ns/msg，取决于 host/重叠），全部双路交付 20000 条；多 Sink 只增加后端每消息多一次虚拟 `write_line`，无额外分配。
- 单 Runtime 多 Logger：4 个 Logger 句柄共享同一 Backend/Sink 轮转提交，E2E 约 138–139ns/msg，与同轮单 Logger 新 API 接近（共享同一 Core/队列/Sink，没有为每个 Logger 创建线程或复制计划）；`allocs_per_msg=0.0000`。
- `requirements()` 计数：`test37` 在所有日志/flush/sync/stop/多 Logger 复制之后始终保持配置阶段计数为 1；基准热路径不调用 requirements。

## 7. 修改文件

- `src/dispatch_plan.hpp`：`RuntimeSink` 增加私有所有权绑定原子与 `claim_owner/release_owner/owned_by/is_bound`；移除虚回调 `noexcept` 约束以允许异常被统一捕获；`RuntimeSinkAdapter::report` 改走安全错误上报；`dispatch_runtime_plan_raw/rendered`、`flush_runtime_plan`、`sync_runtime_plan` 每 Sink try/catch 并继续其他 Sink/等待者。
- `src/public_api.hpp`：`SinkConfig` 显式复制/移动、`empty()/operator bool()`、空配置/重复绑定检查；`PublicDispatchState` 非复制/非移动、配置阶段一次性 CAS 绑定与事务回滚、`release_all_bindings()` 仅用于构造失败回滚、正常析构不解除绑定（Sink 终身归属）；`RuntimeState` 构造 catch 回滚绑定；`Runtime` 新增 `config_mutex_`+`destroying_`+`active_calls_`+`CallGuard`，析构线性化等待活动调用归零后再停止/释放状态；`Runtime::async_logger` 检查 destroying/stopped/唯一配置；`flush/sync/poll/stop/initialized` 纳入活动调用保护。
- `src/async_core.hpp`：`stop()` 对 Stopped 直接返回不重复 flush；`flush_async()` 锁内记录 `already_stopped` 并对 Stopped 返回；新增 `is_stopped()`。
- `src/async_logger.hpp`：`flush()` 对已停止 Core 直接返回 no-op。
- `test/37_runtime_ownership_test.cpp`（新增，8 cases / 548 assertions）；`test/CMakeLists.txt` 加入 37 号测试（共 35 个 CTest 目标）。
- `bench/14_public_api.cpp`：增加 `MULTI_SINK` 与 `MULTI_LOGGER` 测量，保留 old/new 同步/异步基准和稳态分配窗口。
- `log.hpp`：重新生成（29 文件、336939 字节、sha256 `1a80f427f6205010640773e2cd0790eb6f84ea501a19eeb14b86b902d39c8b96`），`cmp` 一致。
- `docs/STEP07B-RUNTIME-OWNERSHIP-PLAN.md`、`docs/STEP07B-DEEPSEEK-PROMPT.md`、`docs/STEP07B-RESULT.md`（本报告）。

## 8. 未覆盖项、兼容边界与后续限制

- **不支持运行中动态增删/替换 Sink**：保持 Step 07A 限制；首次配置后 `PublicDispatchState` 不可再次 `configure`，Runtime 拒绝后续带非空 Sink 的 `async_logger`。未来若支持动态配置，需要版本化不可变 `DispatchPlan`（引用计数/RCU 发布、生产者读取旧计划时 Sink 保持存活的 pin 协议、旧计划安全回收），本阶段只保留 `PublicDispatchState` 不可变边界与文档说明，不实现未验证的版本切换。
- **SinkConfig 终身绑定**：同一 `RuntimeSink` 实例不能跨 Runtime 复用；即使第一个 Runtime 已析构，只要 `SinkConfig`/shared_ptr 仍持有该 Sink，第二个 Runtime 仍抛 `LogError`。用户需要多 Runtime 输出时创建独立 Sink 实例（`file()`/`console()`/自定义 RuntimeSink 各一次）；本阶段未提供显式“线程安全共享 Sink 包装器”，如果未来实现，需要独立的锁/队列语义与性能量化，而不是隐式共享所有权。
- **Runtime 析构与并发方法调用的 C++ 生命周期边界**：已进入 Runtime 方法（配置/控制）且被 `CallGuard` 记录的活动调用会被析构等待并安全完成；在析构开始后仍发起全新的同一 Runtime 对象成员调用属于 C++ 对象生命周期外行为（调用方须使用外部分享所有权/生命周期同步），不在支持范围。
- **视图生命周期**：`LogRecordView`/`RenderedLine` 仍为当次回调非拥有视图；Sink 保存视图/`string_view` 仍属契约违约，由文档/测试而非类型系统强制。Sink 回调异常现在可由分发边界捕获并上报（基类虚函数移除 `noexcept`），但 Sink 析构函数仍不应抛异常。
- **平台/工具链**：仅验证 Linux x86_64、GCC 16.2.1/libstdc++、C++23；未验证 Clang/libc++、Windows/MSVC、ARM；`Runtime::sync()` 的持久化后端在 Unix 为 fsync、Windows 为 _commit，自定义 RuntimeSink 默认退化为 flush。基准受主机频率/调度波动影响，已保留两轮原始结果。
