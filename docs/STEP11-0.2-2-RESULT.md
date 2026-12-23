# ink_log Step 11 / 0.2-2 实施结果：D1 TLS MRU 快速槽与 A2 Universal Public Bridge

状态：**完成**。本阶段只实施 D1 与 A2 两个已由 0.2 第一阶段选中并完成基准评估的优化，未增加新日志语义，未实现 native `raw_message`、动态 Sink、版本化 `DispatchPlan` 或新公开配置选项。Release/Debug/ASan+UBSan/TSan 全量 CTest 均为 **45/45 通过**，发布检查脚本连续两次完整通过。

## 1. 修改/新增文件

### 1.1 生产源码

| 文件 | 修改 |
| --- | --- |
| `src/async_core.hpp` | 新增 `INK_LOG_ENABLE_TLS_MRU_FASTPATH`（默认 1）与每模板/每线程 MRU 快速槽 `(last_core_id, last_ctx, entries)`；`get_local_context` 先快速槽后线性扫描并回填；Core 保存可选 `RuntimeDispatchFlags`（旧 API 空类型无额外存储）；`RenderedLine` 构造按不可变计划标志门控 |
| `src/trampoline.hpp` | 将 `core.runtime_dispatch_flags()` 传给 formatter lambda（不改变 SPSC 帧头/布局） |
| `src/async_logger.hpp` | 热路径 raw-only skip 增加 Universal Bridge 运行期 `allow_legacy_raw_only_skip` 判断；保留旧 API 编译期 skip 分支；lambda 增加只读 flags 参数 |
| `src/sync_logger.hpp` | 增加可选 `RuntimeDispatchFlags` 存储与运行期 raw-only skip / `RenderedLine` / raw record 视图门控；旧 API 编译期分支保持 |
| `src/dispatch_plan.hpp` | 增加配置期计算的 `RuntimeDispatchFlags`；`make_dispatch_plan` 一次性发布 `has_raw_sinks`、`has_rendered_sinks`、`needs_raw_record`、`needs_rendered_line`、`allow_legacy_raw_only_skip`；增加 `SinkListRuntimePlanAware` 主模板（false） |
| `src/public_api.hpp` | 新增 `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE`（默认 1）；Universal 模式下 `PublicSinksFor` 统一映射到 MixedPlain/MixedMeta 桥接集，`EngineVariant` 24→8；为 Mixed 桥接集特化 `SinkListRuntimePlanAware` 从不可变计划初始化标志；raw/line bridge 按计划标志门控 write/flush/sync；宏 0 恢复原 24 变体路径 |
| `log.hpp` | 重新生成单头文件（30 文件、**374,874 B**、sha256 `de49c82a7bc2e5dfc5743c555bda280f6a078d5648c7b6ced5acd6a8871b50a7`），两次生成 `cmp` 一致 |

### 1.2 测试/基准/脚本

- 修改 `test/39_raw_only_skip_test.cpp`：`EngineVariant` 静态断言按开关为 8/24；
- 新增 `test/42_step11_runtime_optimizations_test.cpp`（4 cases / 60 assertions）：
  Universal 静态变体与 8 组合覆盖、旧 API trait 非 Universal、公开 Runtime raw-only/rendered-only/mixed（async/sync）、JsonEventSink 内容与字段、DefaultPattern raw-only skip 与生产者元数据、Sink 生命周期/异常恢复/flush/sync/stop、`requirements()==1`；
- 新增 `test/43_d1_tls_mru_test.cpp`（3 cases / 709 assertions）：多 Core 同线程切换、Core 析构与新 Core、旧 context 不悬空命中、1/4/16/64/256 顺序 Runtime、线程退出净释放、稳态 alloc=0、交付字节不变；
- `test/CMakeLists.txt`：加入 42/43 及回滚目标 `39_raw_only_skip_universal_disabled_test`、`42_step11_universal_bridge_disabled_test`、`43_d1_tls_mru_disabled_test`；
- 新增 `bench/18_step11_universal_bridge.cpp`、`bench/19_step11_d1_tls_mru.cpp`，`bench/CMakeLists.txt` 注册 enabled/disabled 四个基准目标；
- 本阶段未修改生产路径的日志语义、公开 API 形态、Sink 所有权或 SPSC 帧布局。

## 2. 24 变体如何减少到 8 变体

原 `EngineVariant` 组合为：

- `2 PatternPreset`（Default/Minimal）
- `× 2`（async/sync）
- `× 2`（producer metadata on/off）
- `× 3 PublicSinkCombo`（raw_only/rendered_only/mixed）
- `= 24`

Universal Public Bridge（`INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=1`）：

1. 所有公开引擎统一使用 mixed 桥接 SinkList：
   - `MixedPlainRuntimeSinks = SinkList<PublicRawBridge<false>, PublicLineBridge<false>>`
   - `MixedMetaRuntimeSinks = SinkList<PublicRawBridge<true>, PublicLineBridge<false>>`
2. `PublicSinksFor<Combo, WithMeta>` 在 Universal 模式下忽略 `Combo`，仅按 `WithMeta` 选择 Mixed 桥接集；
3. `EngineVariant` 仅保留 8 个唯一替代类型：
   `Async/Sync × Default/Minimal × meta false/true`；
4. Sink 组合不再由引擎模板选择，而由配置阶段 `make_dispatch_plan<PatternType>` 生成的不可变 `RuntimeDispatchFlags` 决定；
5. 热路径只读取这些标志：
   - `has_raw_sinks`：是否派发 raw 桥写出；
   - `has_rendered_sinks`：是否派发 rendered 桥写出/是否经 line bridge flush/sync；
   - `needs_raw_record`：是否填充 raw record 视图；
   - `needs_rendered_line`：是否构造 `RenderedLine`；
   - `allow_legacy_raw_only_skip`：是否允许 legacy-safe raw-only Pattern skip；
6. 旧模板 API 不满足 `SinkListRuntimePlanAware`，继续使用编译期 `if constexpr` 原路径；静态检查确认旧 API 不使用 Universal Bridge（`test42` 断言非桥接/旧 SinkList trait=false，编译探针 old_sync/old_async 的 bridge 符号与 RuntimeState 符号均为 0）；
7. `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0` 恢复原 `PublicSinksFor` 24 组合与 `EngineVariant` 24 变体路径。

## 3. Universal Bridge 如何保留 raw-only Pattern skip

- `DispatchPlan` 在配置阶段计算 `allow_legacy_raw_only_skip = kRawSkipOptimizationEnabled && raw_pattern_legacy_skip_safe_v<PatternType> && has_raw_sinks && !has_rendered_sinks`；
- async 热路径：
  - 旧 API/旧 24 路径仍按编译期 `kCompileRawOnlyPatternSkip` 进入原 `BoundedCharOutput + legacy_raw_message_in_place`；
  - Universal 混合桥接路径在 Pattern/Level 编译期 safe 且使用 raw record 时读取 `runtime_flags.allow_legacy_raw_only_skip`，为 true 时走同一 skip 实现，否则走完整 `format_pattern`；
- sync 热路径同理，skip 使用原 `legacy_raw_message_from_view`，未改变截断 marker/尾换行规则；
- unsafe Pattern、header 超预算、`INK_LOG_ENABLE_LEGACY_RAW_SKIP=0` 继续完整 Pattern 回退；
- raw-only 时 `needs_rendered_line=false`，Core 不构造 `RenderedLine`；rendered-only 时 `has_raw_sinks=false`，raw bridge 不执行计划 raw 写出；
- 发现并保留了旧 24 路径的 flush/sync 细节：旧 raw-only 组合只含 `PublicRawBridge`，其 `flush/sync` 原为空操作；Universal 混合桥接中的 `PublicLineBridge::flush/sync` 因此按 `has_rendered_sinks` 门控，raw-only 不额外触发 Sink flush/sync，rendered-only/mixed 与原路径一样触发一次。基准中曾观察到若不加此门控会导致 raw-only JsonEventSink 在显式 flush 后多刷出尾部缓冲，加上门控后 enabled/disabled 输出字节与内容 hash 完全一致；
- `requirements()` 未改动：仍只在 `make_dispatch_plan` 配置阶段每 Sink 调用一次。

## 4. D1 快速槽生命周期与失效规则

- 开关 `INK_LOG_ENABLE_TLS_MRU_FASTPATH` 默认 1；
- 开启时 `AsyncLoggerCore<SinksType>` 的每线程 TLS 结构为：
  `last_core_id`（uint64）、`last_ctx`（裸指针）、原 `entries` vector；
- 查找：
  1. `last_core_id == core_id_ && last_ctx != nullptr` → 直接返回；
  2. 否则线性扫描 `entries`；命中更新快速槽并返回；
  3. 未命中则走原有唯一 `ThreadContext` 创建、`contexts` 所有权、`contexts_version`/wake 通知路径，再追加 `entries` 并更新快速槽；
- 生命周期：
  - `ThreadContext` 所有权仍完全归 Core 的 `contexts`；
  - 快速槽只保存裸指针快照，不释放/不拥有/不增加 shared_ptr；
  - 条目仍不跨 Core 清除，随生产者线程退出连同 TLS 状态析构释放；
  - `core_id` 由进程级原子计数器单调递增、永不复用；Core 析构后即使新 Core 复用同一地址，`core_id` 不同，快速槽及旧 `entries` 条目都不会误命中旧悬空指针；
- `INK_LOG_ENABLE_TLS_MRU_FASTPATH=0` 时源码完整回到原 `thread_local std::vector` 线性扫描实现；
- 快速槽无锁、无每消息堆分配、不改变 SPSC 帧布局、不改变 `core_id` 防误命中语义。

## 5. 基准结果（至少两轮，原始日志保存）

所有原始日志位于 `/home/firma/Documents/my_cpp_projects/ink_log/build/step11_0_2_2_work/`。宿主仍为 Linux x86_64 + GCC 16.2.1、powersave，跨进程/调度波动大；同输出字节、同源码、enabled/disabled 对照优先，语义与大小数据为确定性结果。

### 5.1 A2 编译时间、对象与最小可执行大小

编译探针：`compile_probes/run_probe_alt.sh`，`g++ -std=c++23 -O2 -I<root> -c`，4 轮交替 enabled/disabled；原始日志 `compile_probes/compile_probe_alt_raw.log`（另有非交替两轮 `compile_probe_raw.log`）。

| TU | universal | 编译 wall 4 轮范围 (s) | `.o` bytes | 最小可执行 bytes | bridge 符号 | RuntimeState 符号 |
| --- | --- | --- | --- | --- | --- | --- |
| include_only | on | 1.308–1.572 | 1,960 | 15,896 | 0 | 0 |
| include_only | off | 1.800–2.312 | 1,960 | 15,896 | 0 | 0 |
| old_sync | on | 3.066–3.533 | 249,144 | 167,320 | 0 | 0 |
| old_sync | off | 3.454–3.684 | 249,144 | 167,320 | 0 | 0 |
| old_async | on | 3.457–3.653 | 303,104 | 197,944 | 0 | 0 |
| old_async | off | 4.335–4.497 | 302,080 | 197,912 | 0 | 0 |
| public_async | on | 4.823–5.501 | **598,632** | **340,296** | 127 | 15 |
| public_async | off | 7.843–8.032 | 1,804,472 | 818,376 | 454 | 91 |
| public_sync | on | 4.772–5.186 | **546,240** | **313,272** | 83 | 14 |
| public_sync | off | 7.157–8.349 | 1,663,032 | 753,208 | 320 | 88 |

结论（确定性大小）：

- 公开异步：对象文件 **-66.8%**，最小可执行 **-58.4%**，编译 wall 4 轮下降约 **31–40%**（user 时间同向）；
- 公开同步：对象文件 **-67.2%**，最小可执行 **-58.4%**，编译 wall 4 轮下降约 **35–42%**；
- 相对旧 API：Universal 公开异步对象 599KB vs 旧异步 303KB、最小可执行 340KB vs 198KB；公开同步 546KB vs 249KB、313KB vs 167KB，仍大于旧 API，但比 24 变体公开路径显著收敛；
- 旧 API：old_sync 对象/可执行逐字节相同；old_async 对象 +1,024B（+0.34%，来自头文件条件模板解析/代码布局，无任何 Public Bridge/RuntimeState 符号），其运行基准行无系统性回退。

### 5.2 A2 运行时对比与语义检查

基准：`bench/18_step11_universal_bridge.cpp`，`bench18_u{1,0}_run{1,2}.log`；另以 `bench/17_step09_baseline.cpp` enabled/disabled 各跑两轮（`bench17_u{1,0}_run{1,2}.log`）。

**所有场景检查结果（两轮 × enabled/disabled）**：

- `delivered_ok=1`：bench18 每个日志文件 16/16 场景行全部通过；bench17 每个日志 50/50 数据交付行全部通过（4 个 CREATE 行无 delivered 字段）；
- 输出字节：raw-only 128B、rendered-only 135B、mixed 128+135=263B、Json legacy/event 各自字节与各尺寸 `sink_input_bytes_per_msg` 在 enabled/disabled/两轮完全一致；bench17 全 50 行 bytes 字段逐行一致；
- Json 输出内容：Json legacy 与 Json event 完整文件（每阶段 10 批 ×5000 行 = 9,950,000B，归一化时间后 9,100,000B）归一化 FNV hash 均为 `882832a25227c223`，enabled/disabled 及 manual/bg 四文件完全一致；`json_fields_ok=1`；
- Pattern 调用次数：raw-only Minimal async/sync `0`；raw-only Default `0`（test42）；rendered-only `5000/5000 条`；mixed `5000/5000 条`；JsonEventSink `0`；Json legacy `5000`；enabled/disabled 相同；
- requirements 调用次数：每个单 Sink 场景 `1`，mixed/多 Sink 每个 Sink `1`（打印 `1/1`），两轮/enabled/disabled 相同；未在热路径增加调用；
- 稳态分配：每场景 `allocs_per_msg=0.0000`（含 manual/bg 提交+drain/flush 窗口），构造 Runtime 为一次性 12 alloc/op（配置期既有分配），Logger 复制 0 alloc；
- test39 enabled `pattern_calls()==0` 保持，断言未放宽。

**性能对比（同轮范围，ns/msg；host 波动大，语义数据见上）**：

| 场景（输出字节/条） | enabled Run1/Run2 | disabled Run1/Run2 | 结论 |
| --- | --- | --- | --- |
| async ManualPump raw-only front (128B) | 21.06 / 43.77 | 20.59 / 22.18 | 噪声内 |
| async ManualPump raw-only drain (128B) | 65.31 / 137.82 | 59.41 / 67.59 | 噪声内，无稳定 >5% 结论 |
| async ManualPump rendered-only front (135B) | 21.62 / 42.92 | 22.88 / 21.73 | 噪声内 |
| async ManualPump rendered-only drain (135B) | 76.88 / 154.96 | 73.84 / 73.57 | 噪声内 |
| async ManualPump mixed front (263B) | 20.41 / 23.11 | 21.44 / 22.16 | 噪声内 |
| async ManualPump mixed drain (263B) | 88.02 / 106.01 | 95.33 / 91.02 | 噪声内 |
| sync raw-only p50 (128B) | 57.02 / 59.76 | 56.76 / 57.55 | 噪声内 |
| sync rendered-only p50 (135B) | 71.63 / 72.41 | 77.29 / 78.02 | 噪声内 |
| sync mixed p50 (263B) | 93.60 / 185.02 | 93.09 / 191.22 | 噪声内（Run2 同向偏高） |
| async JSON_EVENT manual drain | 253.38 / 502.67 | 256.23 / 272.04 | 噪声内（Run2 enabled 宿主流波动） |
| async JSON_LEGACY manual drain | 288.11 / 277.00 | 267.79 / 281.63 | 噪声内 |
| Runtime 构造 p50 | 9,087 / 10,781 | 10,019 / 10,971 | 噪声内，12 alloc/op 相同 |
| Logger 复制 p50 | 20 / 20 | 20 / 50 | 噪声内 |
| 单 Runtime 双 rendered Sink drain | 89.98 / 89.73 | 80.52 / 182.71 | 噪声内/宿主流波动 |
| 单 Runtime 4 Logger drain | 73.33 / 81.62 | 70.37 / 155.12 | 噪声内/宿主流波动 |

后台 `bg_e2e_p50/p99`、`bg_drain`、`flush_p50_us`、`sync_us`、`teardown_ms` 在日志逐行记录；可见同输出字节、同轮对比无稳定回退，部分场景受宿主 powersave/调度影响跨轮相反（与 Step09/第一阶段基线结论一致）。bench17 的旧 API 行（旧 AsyncLogger/SyncLogger）在 enabled/disabled 与两轮间亦处于同一宿主噪声范围，输出字节与 50/50 交付完全一致。

### 5.3 D1 enabled/disabled 对比

基准：`bench/19_step11_d1_tls_mru.cpp`，`bench19_d1_{on,off}_run{1,2}.log`；每案 20000 条 8B payload（Minimal rendered 15B/条，交付 300000B）。

| N 顺序短 Runtime | D1 on front p50 / p99 Run1; Run2 (ns) | D1 off front p50 / p99 Run1; Run2 (ns) | on/off 保留周期字节 | 带 final 字节 | 线程退出字节 |
| --- | --- | --- | --- | --- | --- |
| 1 | 28.32/29.28; 30.19/31.22 | 31.05/51.67; 30.32/31.60 | 56 / 56 | 736 / 736 | 0 |
| 4 | 30.83/40.57; 30.32/61.50 | 28.25/43.42; 30.83/31.68 | 104 / 104 | 832 / 832 | 0 |
| 16 | 28.01/29.05; 30.12/35.43 | 29.84/39.89; 30.11/30.76 | 296 / 296 | 1216 / 1216 | 0 |
| 64 | 28.20/29.55; 30.36/31.13 | 39.32/41.85; 41.96/42.77 | 1064 / 1064 | 2752 / 2752 | 0 |
| 256 | **28.02/28.78; 28.26/39.54** | **122.78/133.08; 125.28/129.29** | 4136 / 4136 | 8896 / 8896 | 0 |

- N=256 长命线程依次用完 256 个短 Runtime 后，D1 将后续 front p50 从约 **123–125ns 降至 28.0–28.3ns（约 -77%）**，p99 从约 129–133ns 降至约 28.8–39.5ns；N=64 从约 39–42ns 降至 28–30ns；
- N=1/4/16 无回退（与噪声同量级）；N=256 drain 在 on/off 均为约 64.9–67.0ns/条，无回归；
- TLS 保留字节（`new/delete` 净请求字节）：on/off 完全相同（N=1/4/16/64/256 周期后 56/104/296/1064/4136B；含最终 Runtime 736/832/1216/2752/8896B）；线程退出后净字节 0，整体 `baseline_live=0 final_live=0 net_delta=0`；
- 新增静态 TLS 快速槽约 16B（非堆，不计入 new 追踪），不改变 vector 条目布局/所有权；
- 所有场景 `allocs_per_msg=0.0000`、`bytes_delivered=300000`、`delivered_ok=1`；构造/sync 在噪声内；
- 快速槽无锁、无每消息分配、无 shared_ptr 拷贝；每 post 仅新增一次 `uint64` 比较与分支。

## 6. 是否增加热路径开销 / 是否改变输出或异常语义

- **D1**：开启后每 post 新增一次 `core_id` 比较/分支（快速槽），命中即返回；不增加锁、原子操作、shared_ptr 拷贝、动态分配或帧布局变化。N<=16 实测无回退，N>=64 有明确收益。
- **A2**：旧模板 API 完全不走 Universal Bridge，无新增热路径开销；公开 Universal 路径读取配置期发布的不可变计划布尔标志，用于跳过无意义 Pattern/RenderedLine/raw 桥分发，不逐条遍历 vector 判断组合、不逐条调用 `requirements()`、无新增分配/mutex/shared_ptr 拷贝；实测同输出字节场景在宿主噪声内无稳定回退。构造/flush/sync/stop/poll/Block/Drop 语义保持，其中 raw-only 旧路径的 flush/sync 调用语义也按计划标志精确保持。
- **输出与异常语义**：raw-only、rendered-only、raw+rendered、JsonSink、JsonEventSink 输出逐字节不变；颜色隔离不变；事件时间、生产者线程名/线程 ID、source、logger_name 不变；异常恢复（formatter 抛异常丢当前条且后续恢复、Sink 回调异常经 ErrorHandler 报告且不写半条）保持；`requirements()` 仍只配置阶段调用一次。

## 7. 测试/构建验证结果

原始日志位于 `build/step11_0_2_2_work/verify1/logs/` 与 `verify2/logs/`，脚本控制台日志 `verify1_console.log`、`verify2_console.log`。

| 验证项 | 结果 |
| --- | --- |
| `scripts/verify_release.sh` 连续两次 | 两次均 `ALL RELEASE CHECKS PASSED` |
| Release 全量 CTest | **45/45 通过** |
| Debug 全量 CTest | **45/45 通过** |
| ASan+UBSan 全量 CTest（`detect_leaks=1`, halt_on_error） | **45/45 通过**，无报告 |
| TSan 全量 CTest（含 `17_pipeline_test`，不排除） | **45/45 通过**，无竞争报告 |
| `test39_raw_only_skip_test` enabled 50 轮 | 通过（Pattern raw-only=0 断言保留） |
| `test39_raw_only_skip_disabled_test`（legacy raw skip=0）50 轮 | 通过 |
| `test40_step09_audit_test` 50 轮 | 通过 |
| 额外 50 轮：39 universal-disabled + 42 enabled/disabled + 43 D1 enabled/disabled | 全部通过（`extra_loops_50.log`） |
| `17_pipeline_test` Release 100 轮 | 通过（测试钩子计数修复路径） |
| 示例构建 | 20 个示例目标全部构建；13–20 运行通过 |
| 模块化编译 | `src/log.hpp`、根 `log.hpp`、`src/public_api.hpp`、`src/raw_pattern.hpp`、Sink 独立头 5 TU 全部编译运行通过 |
| 单头文件生成与 `cmp` | 两次生成完全一致；`log.hpp` **374,874B**，sha256 `de49c82a7bc2e5dfc5743c555bda280f6a078d5648c7b6ced5acd6a8871b50a7` |
| 正式预处理测试钩子符号 | 10 项全部为 0 |
| 安装后公开头探针 / `find_package(ink_log CONFIG REQUIRED)` 消费者 | 编译运行通过 |
| Clang 23.1.7 + libstdc++ 安装公开头探针 | 编译运行通过 |
| Clang + libc++ | 当前环境缺少 libc++ C++23 头文件：**NOT TESTED**（未声称通过） |
| `test42` Universal enabled/disabled 静态与运行时断言 | 4 cases / 60 assertions 通过 |
| `test43` D1 enabled/disabled 断言 | 3 cases / 709 assertions 通过 |

TSan 历史说明保留：Step 09 时代 `17_pipeline_test` 曾因统计 `/proc/self/task` 绝对线程数与 TSan 内部线程冲突出现 `3 == 2`；Step 10 已改为 `INK_LOG_ASYNC_TEST_HOOKS` 下的 `on_backend_thread_start` 钩子严格计数，本次未放宽断言、未排除 17，全量 TSan 45/45 通过，本阶段没有新的 TSan 失败。平台实测仍仅 Linux x86_64 + GCC 16.2.1；Windows/macOS/Clang+libc++ 未实测。

## 8. 回滚开关验证

- **`INK_LOG_ENABLE_TLS_MRU_FASTPATH`**
  - 默认 1；设为 0 时 `get_local_context` 回到原 thread_local vector 线性扫描；
  - `43_d1_tls_mru_disabled_test` 连续 50 轮通过，D1 disabled 基准正常输出且复现 N=64/256 的线性扫描延迟回退（front p50 122.8–125.3ns at N=256），交付字节/稳态分配/线程退出净字节与 enabled 相同。
- **`INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE`**
  - 默认 1；设为 0 恢复 24 `EngineVariant`、原 `PublicSinksFor` 组合引擎选择与旧 Sink 组合路径；
  - `39_raw_only_skip_universal_disabled_test`、`42_step11_universal_bridge_disabled_test`、`bench_step11_universal_bridge_disabled` 全部编译运行通过；
  - macro 0 下 variant_size=24，raw-only skip pattern_calls 仍为 0，raw/rendered/mixed/Json 输出字节与归一化 hash 与 macro 1 完全一致，requirements 均 1，稳态 alloc=0；
  - 回滚构建对象/可执行恢复 24 变体规模（public_async 1,804,472B / 818,376B，public_sync 1,663,032B / 753,208B，相对 0.1 基线 +约 1.5–1.8% 为新配置标志/门控代码）。
- 原有 `INK_LOG_ENABLE_LEGACY_RAW_SKIP=0` 回滚目标继续通过；旧 API 不受 Universal 开关影响（object/bridge=0；old_sync 大小逐字节相同，old_async +0.34%，基准行在噪声内）。

## 9. 下一步：冻结当前 0.2 实现还是继续 0.2-3

**建议：冻结当前 0.2 实现，不继续把 0.2-3 的候选改入生产代码；下一步直接进入 0.2-4 发布/文档/最终基线准备。**

理由：

1. 当前 0.2 已落地两项明确收益：
   - A2 将公开 Runtime 对象/最小可执行缩小约 **67% / 58%**、编译时间下降约 **31–42%**，且所有输出字节/Json hash/Pattern/requirements 契约保持；
   - D1 将长命线程多 Core 场景 front p50 从约 123–125ns 降至约 28ns（N=256），且无分配/锁/所有权/帧布局变化；
2. 0.2-3 候选均带未解决风险或政策前提：
   - C（Rotating 日期/时区缓存）跨 Linux 之外的正确性/tzdb/重载/DST 风险未证明，且 `flush_interval=0` 文档/实现不一致需单独决策；
   - B（同步长消息单遍）会改变自定义 formatter 调用次数与 `throw_on_second` 异常行为，属于可观察语义改变，不能在 0.2 内静默合入；
   - D2（TLS token/压缩）在 D1 已解决主要延迟、线程退出已释放内存的情况下收益有限/复杂度高；
   - 实验格式化模式清理与 `flush_interval=0` 注释/行为一致性可作为 0.2-4 发布整理或单独后续问题记录，不需要为它们重新打开 0.2 性能实现；
3. 继续扩大 0.2 实现范围会重新引入跨平台/语义验证成本，与“性能收敛与工程成本降低、不增加日志语义”的目标不符；保留 0.2-3 文档/基准/未来选项即可。

## 10. 原始证据索引

目录 `/home/firma/Documents/my_cpp_projects/ink_log/build/step11_0_2_2_work/`：

- A2 语义/性能两轮：`bench18_u1_run1.log`、`bench18_u1_run2.log`、`bench18_u0_run1.log`、`bench18_u0_run2.log`
- D1 两轮：`bench19_d1_on_run1.log`、`bench19_d1_on_run2.log`、`bench19_d1_off_run1.log`、`bench19_d1_off_run2.log`
- Step09 综合基线 enabled/disabled 两轮：`bench17_u1_run{1,2}.log`、`bench17_u0_run{1,2}.log`
- 编译探针：`compile_probes/compile_probe_alt_raw.log`（4 轮交替）、`compile_probes/compile_probe_raw.log`（2 轮）、`compile_probes/out_alt/` 产物
- 全量验证：`verify1_console.log`、`verify1/logs/`、`verify2_console.log`、`verify2/logs/`
- 额外 50 轮回滚/新测试：`extra_loops_50.log`
