# Step 11 / 0.2 第二阶段提示词：实施 D1 与 A2

请在 `/home/firma/Documents/my_cpp_projects/ink_log` 执行 0.2-2。先阅读
`docs/STEP11-0.2-BASELINE-RESULT.md`、`docs/STEP10-RESULT.md`、`docs/STEP09-RESULT.md`
以及 `src/public_api.hpp`、`src/async_core.hpp`、`src/async_logger.hpp`、`src/trampoline.hpp`、
`src/raw_pattern.hpp`、`src/dispatch_plan.hpp`、`test/39_raw_only_skip_test.cpp`、
`test/40_step09_audit_test.cpp`、`bench/17_step09_baseline.cpp`。

本阶段只实施两个已完成基准评估的优化：

1. D1 Async Core TLS MRU 快速槽；
2. A2 公开 Runtime Universal Bridge，将 24 个 EngineVariant 收敛为 8 个。

不得实现 native `raw_message`、动态 Sink、版本化 DispatchPlan 或新日志语义。

## 一、D1 TLS MRU 快速槽

`AsyncLoggerCore` 的生产线程当前用 thread_local vector 查找 `(core_id, ThreadContext*)`。
增加 thread_local MRU 快速槽：

- 先比较快速槽 `core_id`，命中直接返回 `ThreadContext*`；
- 未命中继续原 vector 查找，找到后更新快速槽；
- 无锁、无 shared_ptr、无每条日志动态分配；
- 不改变 `ThreadContext` 所有权、Core TLS 线程退出释放、SPSC 帧布局；
- 不改变单调 `core_id` 防止旧指针误命中的语义。

新增 `INK_LOG_ENABLE_TLS_MRU_FASTPATH`，默认 `1`；设为 `0` 完整回退原线性扫描实现。

必须覆盖：1/4/16/64/256 顺序 Runtime、同一长命生产线程反复切换 Core、Core 析构后创建新
Core、线程退出 TLS 内存释放、enabled/disabled 构建、稳态 alloc=0、输出字节/交付不变、
N=1/16/64/256 front 延迟测量、快速槽不返回旧 Core 悬空 ThreadContext。

## 二、A2 Universal Public Bridge

公开 Runtime 当前有 24 个 `EngineVariant`：Default/Minimal × sync/async × producer
metadata on/off × raw-only/rendered-only/mixed。收敛为 8 个：

- Default/Minimal × sync/async × metadata on/off；
- Sink 组合改由配置期 `DispatchPlan` 决定，不再为三种组合各实例化一组引擎；
- 只改变公开 Runtime 内部类型组织，旧模板 API 保持原路径与性能。

必须保持：raw-only/rendered-only/raw+rendered/JsonEventSink 输出逐字节不变、颜色隔离、
`requirements()` 仅配置阶段一次、事件时间/生产者线程名/线程 ID/source/logger_name 不变、
SPSC 帧布局、无热路径动态分配/mutex、flush/sync/stop/poll/Block/Drop 语义不变。

raw-only Pattern skip 硬性要求：

- safe raw-only Pattern `format_pattern` 调用次数 0；
- unsafe Pattern 完整回退；raw+rendered 每条一次 Pattern；rendered-only 每条一次 Pattern；
- `test39_raw_only_skip_test` enabled 的 `pattern_calls()==0` 保持，不放宽断言、不关闭 skip；
- 新增配置期计算、热路径只读的不可变计划标志（是否存在 rendered Sink、是否允许 legacy
  raw-only skip、是否需要 raw record、是否需要构造 `RenderedLine`）；
- 避免 raw-only 无条件 format_pattern/构造 RenderedLine、rendered-only 无意义 raw Sink
  写出、逐条遍历 vector 判断组合、逐条查询 `requirements()`。

增加静态检查：variant 数量 24→8、8 变体覆盖组合、三种 Sink 组合正确 dispatch、旧 API
不使用 Universal Bridge。

`INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE` 默认 `1`；设为 `0` 恢复原 24 变体路径，保持原输出
与 raw-only skip，不改变旧 API，测试/基准可同时编译运行。

## 三、基准要求

A2 enabled/disabled 比较：编译时间、`.o` 大小、最小可执行大小、公开同步 front、公开异步
front、ManualPump drain、后台 e2e、flush/sync/stop、Runtime 构造、Logger 复制、
raw-only/rendered-only/mixed、单/多 Sink、多 Logger、稳态 alloc/msg。所有场景检查
delivered_ok、输出字节、Json 输出内容、Pattern 调用次数、requirements 调用次数。

D1 enabled/disabled 比较：N=1/4/16/64/256 Core、front p50/p99、drain、TLS 额外内存、
线程退出净内存、稳态 alloc/msg。至少两轮并保存完整原始日志；不把不同输出字节数场景混成
一个结论。

## 四、测试与验证

覆盖 `test39` enabled/disabled、`test40`、`test41`、Runtime raw-only/rendered-only/mixed、
D1 多 Core TLS 查找、Core 析构与新 Core、Sink 生命周期、JsonEventSink、事件元数据、
异常恢复、公开 API requirements 只调用一次：

- Release 全量 CTest、Debug 全量 CTest、ASan+UBSan、TSan；
- 39 enabled/disabled 各连续 50 轮，40 连续 50 轮；
- 示例构建、模块化编译、单头文件重新生成并 `cmp`、正式预处理测试钩子符号为 0；
- 保留 TSan `17_pipeline_test` 历史说明，不能把新失败归因于历史问题。

## 五、交付物

生成 `docs/STEP11-0.2-2-PLAN.md`、`docs/STEP11-0.2-2-DEEPSEEK-PROMPT.md`、
`docs/STEP11-0.2-2-RESULT.md`。报告必须明确：24→8 方式、Universal Bridge 如何保留 raw-only
skip、D1 快速槽生命周期/失效规则、enabled/disabled 性能和体积差异、是否增加热路径开销、
是否改变输出/异常语义、回滚开关验证结果、下一步继续 0.2-3 还是冻结当前 0.2 实现。
