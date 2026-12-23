# ink_log 0.2 第二阶段实施计划（Step 11 / 0.2-2）

状态：计划对象为 Step 11 第一阶段已评估并选中的两个低/中风险优化：**D1 Async Core TLS MRU 快速槽** 与 **A2 公开 Runtime Universal Bridge（24→8 EngineVariant）**。本阶段不增加日志语义，不实现 native `raw_message`、动态 Sink、版本化 `DispatchPlan` 或新公开配置选项。

## 1. 硬性边界

全过程保持：

- 旧模板 API（`SyncLogger<>`/`AsyncLogger<>`/管道 DSL/旧 Sink concept/`FormattedMsg`）原路径与性能，不使用 Universal Bridge；
- 新 `ink_log::Runtime`/`Logger`/SinkConfig/工厂/`RuntimeSink` API 兼容；
- raw-only、rendered-only、raw+rendered、JsonSink、JsonEventSink 输出字节兼容；颜色隔离不变；
- 事件时间、生产者线程名/线程 ID、source、logger_name、异常恢复语义不变；
- `requirements()` 仅配置阶段调用一次；热路径不查询 `requirements()`、不遍历 vector 判断 Sink 组合；
- SPSC 帧布局不变；稳态不新增每消息 mutex、shared_ptr 拷贝、动态分配；
- flush/sync/stop/poll/Block/Drop/丢弃上报/Sink 所有权/Runtime 生命周期语义不变；
- `test39_raw_only_skip_test` enabled 目标 `pattern_calls()==0` 保持，不放宽断言、不关闭 raw-only skip。

## 2. D1：Async Core TLS MRU 快速槽

### 2.1 设计

`AsyncLoggerCore<SinksType>::get_local_context()` 当前每个生产者线程维护 thread-local
`std::vector<ThreadLocalEntry>`（`core_id` + `ThreadContext*`），在长命线程顺序使用多个
短生命周期 Core 后需线性扫描。新增编译期开关：

- `INK_LOG_ENABLE_TLS_MRU_FASTPATH`，默认 `1`；`0` 完整回退原线性扫描实现。

开启时每模板实例化每线程 TLS 状态包含：

- 原有 `entries` vector（所有权、容量增长、线程退出释放均不变）；
- 非堆快速槽 `(last_core_id, last_ctx)`（约 16B 静态 TLS，不拥有 `ThreadContext`，无锁、无 shared_ptr）。

查找顺序：

1. 若 `last_core_id == core_id_ && last_ctx != nullptr`，直接返回 `last_ctx`；
2. 否则线性扫描 `entries`；命中后更新快速槽并返回；
3. 均未命中时创建 `ThreadContext`（原有 unique_ptr/contexts 所有权与通知路径不变），加入 `entries`，更新快速槽。

失效与生命周期规则：

- `core_id` 由进程级原子计数器单调递增，永不复用；
- Core 析构后其 `ThreadContext` 释放，旧快速槽仍可能保存旧 `(core_id, ptr)`，但新 Core 的
  `core_id` 不同，快速槽不会命中；即使地址复用也不会因旧 `core_id` 误命中；
- 快速槽不参与所有权，不释放任何对象；`entries` 仍随生产者线程退出析构释放；
- 不改变 `ThreadContext` 所有权、不改变 SPSC 帧布局、不增加每条日志分配。

### 2.2 测试与基准计划

- 测试：`test/43_d1_tls_mru_test.cpp` 覆盖 1/4/16/64/256 顺序 Runtime、同线程 A/B/A/B
  切换 Core、Core 析构后新 Core、旧 context 不悬空命中、线程退出净释放、稳态 alloc=0、
  交付字节不变；编译 enabled/disabled 两目标；
- 基准：`bench/19_step11_d1_tls_mru.cpp` 同源编译 enabled/disabled，N=1/4/16/64/256，
  测 front p50/p99、drain、TLS 保留字节、线程退出净字节、alloc/msg、构造/sync/交付。

## 3. A2：公开 Runtime Universal Bridge（24→8）

### 3.1 变体收敛

原 24 个 `EngineVariant` 为：

`2 Pattern(Default/Minimal) × 2 sync/async × 2 producer metadata(on/off) × 3 SinkCombo(raw_only/rendered_only/mixed)`。

Universal Bridge 在开关 `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE`（默认 `1`）开启时：

- 所有公开引擎统一使用 mixed 桥接集：
  - `MixedPlainRuntimeSinks = SinkList<PublicRawBridge<false>, PublicLineBridge<false>>`
  - `MixedMetaRuntimeSinks  = SinkList<PublicRawBridge<true>,  PublicLineBridge<false>>`
- `EngineVariant` 仅保留 `2 Pattern × 2 async/sync × 2 meta = 8` 个替代类型；
- Sink 组合不再决定引擎模板实例化，而由配置期构建的不可变 `DispatchPlan` 决定；
- `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0` 恢复原 24 变体路径与旧 Sink 组合引擎选择，用于回滚验证和回滚构建。

### 3.2 配置期不可变计划标志

在 `DispatchPlan` 中增加配置阶段一次性计算的 `RuntimeDispatchFlags`：

- `has_raw_sinks`：是否存在 raw Sink；
- `has_rendered_sinks`：是否存在 rendered Sink；
- `needs_raw_record`：是否需要 raw record 视图/派发；
- `needs_rendered_line`：是否需要构造 `RenderedLine`；
- `allow_legacy_raw_only_skip`：是否允许 legacy-safe raw-only Pattern skip
  （由 `INK_LOG_ENABLE_LEGACY_RAW_SKIP`、Pattern 结构安全、仅 raw Sink 且无 rendered Sink 配置期决定）。

热路径只读取这些已发布不可变标志；不逐条遍历 Sink 列表判断组合，不逐条调用 `requirements()`。
为旧模板 API 不增加成员：通过 `SinkListRuntimePlanAware<SinksType>` 主模板（false）与仅对
Universal mixed 桥接集的条件特化，使用条件存储/`[[no_unique_address]]` 使旧 API 保持零额外布局与编译期原路径。

### 3.3 raw-only Pattern skip 恢复

Universal mixed 引擎编译期 `needs_rendered_text=true`，不能再仅靠编译期条件跳过 Pattern。
实现保留两层分支：

- 旧 API/旧 24 路径：沿用原编译期 `kCompileRawOnlyPatternSkip`，行为不变；
- Universal 混合桥接：若 Pattern/Level 编译期 legacy-skip-safe 且 SinkList 使用 raw record，
  则读取 `runtime_flags.allow_legacy_raw_only_skip`，true 时走原
  `BoundedCharOutput + legacy_raw_message_in_place`（async）/`legacy_raw_message_from_view`（sync）
  跳过 `format_pattern`；否则走完整 Pattern。
- unsafe Pattern、header 超预算、`INK_LOG_ENABLE_LEGACY_RAW_SKIP=0` 继续完整回退；
- raw-only 不构造 `RenderedLine`（按 `needs_rendered_line` 门控）；rendered-only 不派发
  raw 桥写出（按 `has_raw_sinks` 门控）。

### 3.4 网络桥接分发语义保持

- `PublicRawBridge::write_record` 仅在 `plan.runtime_flags.has_raw_sinks` 时调用 raw 计划分发；
- `PublicLineBridge::write_line` 仅在 `has_rendered_sinks` 时调用 rendered 计划分发；
- `PublicLineBridge::flush/sync` 仅在 `has_rendered_sinks` 时调用计划 flush/sync，以精确保持旧 24 路径中
  raw-only 组合使用 `PublicRawBridge`（原 flush/sync 为空操作）的既有 flush/sync 语义；rendered-only/mixed 保持原一次 flush/sync；
- `requirements()` 仍仅在 `make_dispatch_plan` 中每 Sink 调用一次。

### 3.5 A2 测试与基准计划

- 更新 `test/39_raw_only_skip_test.cpp` variant 静态断言按宏 8/24；
- 新增 `test/42_step11_runtime_optimizations_test.cpp`：Universal 静态变体/覆盖检查、公开
  Runtime raw-only/rendered-only/mixed（async/sync）、JsonEventSink 内容、事件元数据、
  Sink 生命周期、异常恢复、flush/sync/stop、`requirements()==1`；编译 enabled/disabled 两目标；
- 新增 `bench/18_step11_universal_bridge.cpp` 同源 enabled/disabled：覆盖公开异步前端、
  ManualPump drain、后台 e2e、flush/sync/stop/teardown、Runtime 构造、Logger 复制、
  raw-only/rendered-only/mixed、Json legacy/event、单/多 Sink、单 Runtime 多 Logger、
  稳态 alloc/msg；每场景检查 delivered_ok、输出字节、Json 归一化内容 hash、Pattern 调用次数、
  requirements 调用次数；
- 编译探针 5 TU × enabled/disabled：compile wall/user/sys、`.o`、最小可执行、bridge/RuntimeState 符号数；
- 现有 `bench/17_step09_baseline.cpp` 另以 enabled/disabled 各跑两轮验证全场景字节与交付不变、旧 API 行不变。

## 4. 回滚与验证门禁

- `INK_LOG_ENABLE_TLS_MRU_FASTPATH=0`：D1 线性扫描回退；测试/基准同源编译运行；
- `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0`：24 变体回退；`test39` universal-disabled、
  `test42` disabled 等编译运行；
- 回归：`test39` enabled/disabled 各 50 轮、`test40` 50 轮、`test17` 100 轮，并额外跑
  `test39` universal-disabled 与 `test42/43` enabled/disabled 各 50 轮；
- 全量 Release/Debug/ASan+UBSan/TSan CTest、示例构建、模块化编译、单头文件重新生成两次
  `cmp`、正式预处理测试钩子符号 0、安装/`find_package` 消费者；
- 保留 TSan `17_pipeline_test` 历史说明；不能把新的失败归因给历史问题。

## 5. 交付物

- `docs/STEP11-0.2-2-PLAN.md`（本文件）
- `docs/STEP11-0.2-2-DEEPSEEK-PROMPT.md`
- `docs/STEP11-0.2-2-RESULT.md`
