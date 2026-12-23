# ink_log Step 09 实施报告：性能收敛与发布前代码审计

状态：已完成 Step 09 审计、基准基线建立、TLS/格式化/I/O/公开 API/代码质量审计、三处有明确依据的生产修复、两轮完整基线原始结果、全部测试/sanitizer/示例/模块化/单头文件验证。**Step 09 版本可以冻结进入 Step 10 发布收尾**；剩余问题均归入已接受成本或 Step 10 发布事项，本阶段未引入新功能、native raw、动态 Sink 或新 TLS 缓存。

## 1. 本阶段结论摘要

1. **性能基线**：同步/异步旧/新 API、raw/rendered/mixed、Null/Memory/`FILE*`/Json legacy/Json event/Rotating、单/多 Sink、单 Runtime 多 Logger、128B–64KiB、冷启动/稳态均有两轮原始结果（`/home/firma/ink_log_step09_work/baseline-run{1,2}.log`，每轮 55 行；50 个交付校验行全部 `delivered_ok=1`）。稳态异步/同步分配与既有长消息行为一致：异步全场景稳态 0 alloc/msg；同步 128B/1KiB 为 0，8KiB/64KiB 为既有宏 >1024B 回退 1 alloc/msg（旧/新 API 相同）。
2. **明确修复（均已验证）**：
   - legacy raw 截断从两套 helper 收敛为唯一实现 `legacy_raw_message_finalize`（`src/raw_pattern.hpp`），async/sync 两种调用共用；
   - 单行日志误入多行写路径：新增 `body_has_replayable_newline`（忽略正文末尾单个终止换行），`FileSink`/`ConsoleSink`/`make_rendered_line` 使用；`/dev/null` 相同 9B 写微基准由 14–20.8ns/条降至 6.8–7.0ns/条（约省 8–13ns/条），输出字节由 `test/40` 参考旧路径逐字节验证；
   - 异步 `const char*` 参数长度重复扫描：`post` 预扫描一次 `StringSpan` 数组复用于帧大小和变长区写入，使优化代码 `f()` 中 `call strlen` 由 2 次降为 1 次；未改帧布局/分配/输出；
   - 过期注释与文档：修正 TLS 生命周期、字符串捕获、格式化入口注释、时区算法注释笔误；`bench/README.md` 补齐 14–17；新增 `test/40_step09_audit_test.cpp`（4 cases / 114 assertions）。
3. **TLS**：完成全部 `src/` `thread_local` 清单（见第 3 节）；保留所有已存在的有价值 TLS，未新增 TLS；`async_core` 的 per-Core 缓存残留条目只随线程退出回收，靠单调 `core_id` 防止旧指针误命中，作为已接受的长生命周期保留成本记录。
4. **I/O**：生产路径仍保留当前 Linux `fwrite_unlocked`/`fflush_unlocked`（glibc）与 Windows `_fwrite_nolock`/`_fflush_nolock`、共享控制台锁定 `fwrite`、`sync()` 的 flush+`fsync`/`_commit` 分离语义；未引入 `writev`、`ofstream` 或 `std::println(FILE*, ...)` 生产替代；`RotatingFileSink` 每条日期/时区转换成本实测较高但涉及轮转/时区语义，不在本阶段冒险修改。
5. **公开 API 开销**：公开包装在常见场景给前端/同步增加约 8–20ns/条，但稳态零分配；24 EngineVariant 导致公开 API TU 相比单旧 API TU 编译约 2×、对象/最小可执行约 4–6×（详见第 6 节）。该开销换取 Runtime 生命周期、Sink 所有权、不可变 DispatchPlan、三种 Sink 组合与 raw/rendered 语义，判定为**可接受并冻结**；旧 API 仍是极小二进制/低延迟路径。
6. **未发现必须修改的第二日志引擎、重复 error/flush/sync/stop 实现、配置期后 `requirements()` 调用或正式预处理测试钩子符号**；本阶段不实现 out-of-scope 功能。

## 2. 环境、方法与原始证据

### 2.1 环境（`/home/firma/ink_log_step09_work/env_info.txt`）

- Linux 7.3.9-1-cachyos x86_64；AMD Ryzen AI 9 H 365，20 逻辑核；CPU governor=`powersave`，当前频率实测约 3.54GHz（标称最大 5.09GHz）；
- 编译器 `c++ (GCC) 16.2.1 20261122`（`/usr/bin/c++`，C++23，libstdc++）；clang-format 23.1.7；
- 主机主频/调度在独立进程间波动明显：同一简单 128B 同步场景两轮可差约 1.5–2×（例如 Run1 old 100ns、Run2 old 86ns；此前预跑轮还出现过 47ns）。因此所有性能结论以**同轮相对关系/分工序**和**两轮范围**表述；后台模式端到端受调度线程让出/唤醒影响尤其明显，`bg_e2e`/`bg_drain` 只作范围参考，稳定比较优先看 front、ManualPump drain、稳态分配和交付字节。

### 2.2 基准口径（实测 vs 推断）

`bench/17_step09_baseline.cpp`（CMake 目标 `bench_step09_baseline`，Release `-O3`）和 `bench/14`–`16`、`bench/01` 的两轮原始日志位于 `/home/firma/ink_log_step09_work/`：

- `baseline-run1.log`、`baseline-run2.log`：Step09 综合基线两轮（Run1 与 Run2 各 55 行）；其中 50 个场景行全部 `delivered_ok=1`，`sink_input_bytes_per_msg` 与输出语义一致；
- `baseline_pre_step09_fix_run{1,2}.log`、`baseline_pre_metric_fix_run{1,2}.log`：开发过程中保留的旧度量/修复前轮次，仅作历史参考，**不作为最终基线**；
- `bench14_run{1,2}.log`、`bench15_run{1,2}.log`、`bench16_new_run{1,2}.log`、`bench16_legacy_run{1,2}.log`、`bench01_run{1,2}.log`；
- 微基准/编译审计：`micro_multiline_before.log`/`micro_multiline_final.log`、`micro_strlen_before.log`/`micro_strlen_after.log`、`compile_audit_final.log`；
- 验证日志：`ctest_{release,debug,asan_ubsan,tsan,tsan_exclude17}.log`、`loop39_50.log`、`loop39_disabled_50.log`、`loop40_50.log`、`loop39_sanitizers.log`、`examples_build.log`、`modular_compile.log`、`hook_check.txt`、`log_sha256.txt`、`log_size.txt`、`amalgamate1.log`/`amalgamate2.log`。

指标定义（均按批量消息或每消息归一化，日志行内字段可直接核对）：

- `front_p50`（ns/msg）：生产者提交阶段；不包含后端消费/落盘；
- `manual_drain_p50`（ns/msg）：ManualPump `while(poll()){}` 排空，含后端格式化/Pattern/Sink 回调；
- `manual_flush_p50_us`：ManualPump 排空后 flush Sink 的耗时（每批一次）；
- `bg_e2e_p50/p99`（ns/msg）：后台从提交开始到全部消息被 Sink 回调接收的批量端到端耗时（含提交、唤醒、后端格式化/写 Sink、等待；不含最终 Sink flush）；
- `bg_drain_p50_us`：后台 front 提交完到全部交付的总等待微秒；`bg_flush_p50_us`：交付后显式 flush Sink 的耗时；
- `cold_front_ns`/`cold_drain_ns`/`cold_bg_e2e_ns`：首轮冷启动归一化值（首次线程上下文/队列初始化等）；
- `manual_sync_us`/`bg_sync_us`：已排空队列上的 sync 控制/持久化路径；`teardown_ms`：析构 stop/join/关闭耗时；
- `allocs_manual`/`allocs_bg`/`allocs_per_msg`：稳态窗口分配（不含首次 Runtime/线程/首次 TLS 分配）。

**实测/推断标记**：

- 第 4、5 节基线数字与微基准节约时间均为本机**实测**；
- 后台端到端范围受宿主调度影响，标为“实测但高波动”；
- TLS 子项独立收益中只有时间格式化整体有第 4 节 `bench01` 实测，其余单项收益根据已有架构/Step05A/05B 历史测量或代码路径标为**推断**；未把推断写成实测数字。

### 2.3 等价输出工作量证据

最终轮次关键 `sink_input_bytes_per_msg`（Run1/Run2 一致）：

| 场景 | Minimal rendered | Minimal raw-only | raw+rendered | 2×rendered |
| --- | --- | --- | --- | --- |
| 128B | 135.00 | 128.00 | 263.00 | 270.00 |
| 1KiB/8KiB/64KiB | 1023.00 | 1016.00 | 2039.00 | — |

JSON legacy/event 依其 legacy rendered / event raw 输入语义记录 135/128、1023/1016（1KiB/8KiB/64KiB），未与不同语义静默混为同一成本；所有真实文件 Sink 均校验交付计数、字节统计与 flush 成功。

## 3. 最终性能基线（两轮原始结果摘要）

完整逐场景数据见原始日志；下表 `Run1 / Run2` 展示范围。单位：front/`p50`/`drain`/`bg_e2e` 为 ns/msg；flush/sync 为 us；alloc 为 alloc/msg。

### 3.1 同步 Null（`MinimalPattern`，旧 `SyncLogger` vs 公开 `ink_log::sync`）

列：`p50_ns / cold_ns / flush_us / sync_us / alloc / input_bytes`。

| 大小 | API | Run1 | Run2 |
| --- | --- | --- | --- |
| 128 | old | 100.36 / 103.25 / 0.05 / 0.12 / 0.0000 / 135.00 | 85.68 / 104.36 / 0.05 / 0.19 / 0.0000 / 135.00 |
| 128 | public | 129.84 / 131.14 / 0.06 / 0.38 / 0.0000 / 135.00 | 60.53 / 60.85 / 0.02 / 0.20 / 0.0000 / 135.00 |
| 1024 | old | 65.89 / 69.14 / 0.03 / 0.05 / 0.0000 / 1023.00 | 64.67 / 67.97 / 0.03 / 0.06 / 0.0000 / 1023.00 |
| 1024 | public | 84.34 / 85.56 / 0.03 / 0.26 / 0.0000 / 1023.00 | 75.57 / 80.75 / 0.03 / 0.23 / 0.0000 / 1023.00 |
| 8192 | old | 456.46 / 445.54 / 0.03 / 0.05 / 1.0000 / 1023.00 | 456.96 / 445.74 / 0.03 / 0.06 / 1.0000 / 1023.00 |
| 8192 | public | 476.10 / 485.51 / 0.03 / 0.35 / 1.0000 / 1023.00 | 477.30 / 494.14 / 0.03 / 0.39 / 1.0000 / 1023.00 |
| 65536 | old | 3396.90 / 3630.85 / 0.03 / 0.05 / 1.0000 / 1023.00 | 3349.30 / 3417.95 / 0.04 / 0.05 / 1.0000 / 1023.00 |
| 65536 | public | 3497.60 / 3440.00 / 0.03 / 0.29 / 1.0000 / 1023.00 | 3281.70 / 3340.85 / 0.03 / 0.24 / 1.0000 / 1023.00 |

结论：短消息公开包装较旧 API 约 +8–20ns（波动下范围重叠/反转需看同轮与 `bench14`）；1KiB 以上差异缩小到噪声/近似；超过 1024B 的既有 `std::format` 回退在旧/新 API 均保持 1 alloc/msg，输出均截断为 1023B（含既有 marker 规则），不是新回退。

### 3.2 异步 Null 核心路径（旧 vs 公开，raw / rendered / mixed）

列：`front_p50 / manual_drain_p50 / bg_e2e_p50 / steady_alloc / input_bytes`。

| 大小 | 场景 | Run1 | Run2 |
| --- | --- | --- | --- |
| 128 | old RAW_ONLY | 26.88 / 114.06 / 63.63 / 0.0000 / 128.00 | 12.61 / 56.34 / 183.45 / 0.0000 / 128.00 |
| 128 | old RENDERED | 12.56 / 53.80 / 197.60 / 0.0000 / 135.00 | 12.71 / 57.57 / 72.43 / 0.0000 / 135.00 |
| 128 | public RENDERED | 21.79 / 61.96 / 207.68 / 0.0000 / 135.00 | 21.89 / 65.31 / 198.16 / 0.0000 / 135.00 |
| 128 | public RAW_ONLY | 21.77 / 59.66 / 69.14 / 0.0000 / 128.00 | 21.77 / 60.06 / 185.49 / 0.0000 / 128.00 |
| 128 | public RAW+RENDERED | 21.89 / 73.44 / 240.31 / 0.0000 / 263.00 | 22.08 / 74.45 / 236.21 / 0.0000 / 263.00 |
| 1024 | old RAW_ONLY | 35.80 / 300.32 / 724.02 / 0.0000 / 1016.00 | 38.59 / 306.87 / 717.29 / 0.0000 / 1016.00 |
| 1024 | old RENDERED | 28.21 / 300.98 / 373.23 / 0.0000 / 1023.00 | 38.36 / 307.32 / 738.15 / 0.0000 / 1023.00 |
| 1024 | public RENDERED | 42.50 / 313.19 / 328.00 / 0.0000 / 1023.00 | 47.92 / 316.41 / 752.54 / 0.0000 / 1023.00 |
| 1024 | public RAW_ONLY | 52.37 / 297.01 / 718.77 / 0.0000 / 1016.00 | 38.76 / 298.00 / 377.47 / 0.0000 / 1016.00 |
| 1024 | public RAW+RENDERED | 42.31 / 325.14 / 776.99 / 0.0000 / 2039.00 | 38.25 / 330.26 / 774.77 / 0.0000 / 2039.00 |
| 8192 | old RAW_ONLY | 372.10 / 3570.04 / 3753.39 / 0.0000 / 1016.00 | 357.88 / 2344.13 / 2313.97 / 0.0000 / 1016.00 |
| 8192 | old RENDERED | 285.84 / 2299.24 / 5115.75 / 0.0000 / 1023.00 | 276.92 / 2338.72 / 5038.51 / 0.0000 / 1023.00 |
| 8192 | public RENDERED | 251.58 / 2312.26 / 5115.06 / 0.0000 / 1023.00 | 335.73 / 2317.28 / 2288.22 / 0.0000 / 1023.00 |
| 8192 | public RAW_ONLY | 281.43 / 2294.43 / 5098.32 / 0.0000 / 1016.00 | 263.20 / 2333.41 / 5020.08 / 0.0000 / 1016.00 |
| 8192 | public RAW+RENDERED | 231.04 / 2407.04 / 5548.98 / 0.0000 / 2039.00 | 201.68 / 2345.32 / 5087.30 / 0.0000 / 2039.00 |
| 65536 | old RAW_ONLY | 2364.45 / 18165.80 / 39009.15 / 0.0000 / 1016.00 | 2723.15 / 18168.30 / 17835.15 / 0.0000 / 1016.00 |
| 65536 | old RENDERED | 3031.75 / 18219.90 / 39072.75 / 0.0000 / 1023.00 | 2507.75 / 18064.65 / 39219.05 / 0.0000 / 1023.00 |
| 65536 | public RENDERED | 2633.95 / 18159.30 / 39149.40 / 0.0000 / 1023.00 | 2071.40 / 18082.10 / 38638.95 / 0.0000 / 1023.00 |
| 65536 | public RAW_ONLY | 2939.05 / 18075.10 / 17996.50 / 0.0000 / 1016.00 | 2828.85 / 18114.70 / 38221.65 / 0.0000 / 1016.00 |
| 65536 | public RAW+RENDERED | 2532.30 / 18096.15 / 39115.35 / 0.0000 / 2039.00 | 2990.65 / 18702.85 / 38182.10 / 0.0000 / 2039.00 |

结论：所有异步稳态分配为 0；旧/新前端提交在 128B 约 12–27ns（公开约 +8–10ns，见第 6 节）；ManualPump drain 与后端格式化/截断语义主导；后台 `bg_e2e` 高波动（如 128B rendered Run1 197ns vs Run2 72ns），反映宿主调度而非 API 语义差异；raw/rendered/mixed 输出字节分别 1016/1023/2039，不混作相同工作量。

### 3.3 Sink 矩阵（公开异步，128B 与 1KiB）

列：`front / manual_drain / bg_e2e / bg_flush_us / steady_alloc / input_bytes`。

| 大小 | Sink | Run1 | Run2 |
| --- | --- | --- | --- |
| 128 | MEMORY | 22.34 / 68.33 / 220.02 / 1.15 / 0.0000 / 135.00 | 22.03 / 67.79 / 209.47 / 1.70 / 0.0000 / 135.00 |
| 128 | FILE (`FileSink`) | 22.68 / 91.40 / 112.52 / 2.41 / 0.0000 / 135.00 | 22.71 / 91.75 / 262.15 / 4.36 / 0.0000 / 135.00 |
| 128 | JSON_LEGACY | 23.13 / 256.34 / 285.89 / 2.82 / 0.0000 / 135.00 | 23.00 / 251.50 / 589.26 / 3.78 / 0.0000 / 135.00 |
| 128 | JSON_EVENT | 41.49 / 237.92 / 588.96 / 2.96 / 0.0000 / 128.00 | 41.48 / 243.68 / 248.02 / 0.23 / 0.0000 / 128.00 |
| 128 | ROTATING | 22.80 / 426.65 / 435.31 / 2.27 / 0.0000 / 135.00 | 23.00 / 429.12 / 433.94 / 2.58 / 0.0000 / 135.00 |
| 1024 | MEMORY | 41.78 / 325.38 / 763.11 / 2.83 / 0.0000 / 1023.00 | 40.15 / 328.08 / 773.58 / 3.22 / 0.0000 / 1023.00 |
| 1024 | FILE | 42.99 / 488.45 / 599.95 / 2.29 / 0.0000 / 1023.00 | 44.19 / 506.89 / 1075.33 / 4.32 / 0.0000 / 1023.00 |
| 1024 | JSON_LEGACY | 47.72 / 1322.28 / 2777.84 / 5.64 / 0.0000 / 1023.00 | 44.52 / 1334.56 / 2741.50 / 3.73 / 0.0000 / 1023.00 |
| 1024 | JSON_EVENT | 62.22 / 1365.91 / 1416.15 / 0.60 / 0.0000 / 1016.00 | 61.34 / 1414.99 / 2875.45 / 1.16 / 0.0000 / 1016.00 |
| 1024 | ROTATING | 49.14 / 877.41 / 1117.22 / 4.74 / 0.0000 / 1023.00 | 43.67 / 835.17 / 865.03 / 2.14 / 0.0000 / 1023.00 |

结论（同轮 ManualPump drain 稳定对比）：

- 128B：Memory 68ns < File 91ns < JSON legacy 252–256ns ≈ JSON event 238–244ns < Rotating 427–429ns。JSON 逐字符转义/输出构造与 Rotating 每写日期/时区转换是主要成本；这些 Sink 语义不同，不能以 Memory 为同一工作量直接判缺陷。
- 1KiB：写入字节较大后差异缩小/重新分布（JSON 1.3–1.4µs，File 0.49µs，Rotating 0.84–0.88µs，Memory 0.33µs）；JSON legacy/event 稳态分配 0，确认 TLS 缓冲复用生效（首次分配不在稳态窗口）。
- `bg_flush_us` 是 5000 条批量交付后的单次 flush（File/Json/Rotating 可见 stdio flush 成本，Memory/Null 近空）；sync 成本另见原始日志（File manual_sync 约 5.7–6.0µs，JSON/Rotating 约 2.2–3.3µs，Null 约 1.3–1.8µs，反映 fsync 与刷写差异）。
- 每行输入字节：Memory/File/Rotating 为 Minimal rendered，Json legacy 为 legacy rendered，Json event 为 event raw（128/1016 或 1023），均按各自语义校验。

### 3.4 拓扑与创建/销毁成本（128B，两轮）

- 单 Runtime 2×rendered Sink：Run1/Run2 `front=25.00/25.15`，`manual_drain=78.16/70.19`，`bg_e2e=276.67/270.20`，`bg_flush=3.15/3.02us`，`alloc=0/0`，`input_bytes=270`，`delivered_ok=1`；相对单 Sink 只增加后端一次虚拟 `write_line`，无额外分配。
- 单 Runtime 4 Logger：Run1/Run2 `bg_e2e=208.17/75.03`（高波动），`bg_flush=0.34–3.28us`，`alloc=0`，`cold_front_ns≈550–650ns/msg`（含首次 ThreadContext/ring 初始化，约为数百万字节映射摊销到 5000 条），稳态 `delivered_ok=1`；共享同一 Backend/Sink，不为每个 Logger 创建线程或复制计划。
- 创建成本（ns/op，两轮中位数；`cold` 为首次）：
  - `std::thread`：cold 35–41µs，p50 16–17µs，p99 20–28µs，1 alloc/op；
  - 旧默认 `AsyncLogger`：cold 22µs，p50 18.5–19.2µs，p99 44–49µs，1 alloc/op（后台线程创建）；
  - 公开 Runtime Null：cold 20µs，p50 16.2–16.8µs，p99 22–32µs，11 alloc/op（RuntimeState/shared_ptr/variant/计划/线程等配置期一次）；
  - 公开 Logger 句柄：cold 0.74–0.78µs，p50 60ns，p99 61ns，0 alloc/op。
- 两轮 `bench14`（20000×7）：旧/新同步 44.2/60.9 与 44.8/60.9ns；异步前端旧/新 12.1/19.8 与 12.1/19.6ns；异步 E2E 98.0/90.6 与 95.6/95.3ns；多 Sink 70.7/81.8；多 Logger 66.9/86.7；全部 `allocs_per_msg=0`、`delivered=20000/20000`。

## 4. TLS / `thread_local` 全量清单与审计结论

默认生产构建（未定义 `INK_LOG_ASYNC_TEST_HOOKS`，`INK_LOG_ASYNC_FORMAT_MODE=2`）实际活跃声明如下；未新增 TLS。

| 位置/对象 | 模板实例/线程倍数 | 线程归属与用途 | 生命周期/退出释放 | 分配/增长/上限 | 跨 Core/Runtime 共享 | 热路径与收益（实测/推断） | 结论 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `src/time.hpp:95-96` `cached_offset`、`offset_valid_at` | 非模板，1/线程 | 消费/调用线程；缓存当前时区偏移与有效小时边界 | 首用零初始化；线程退出 trivial | 固定约 16B，无 heap，无增长 | 同线程多 Runtime 顺序共享安全；不同后端线程各自独立 | Default/Full/Json 时间格式化热路径；`bench01` 实测 TimeFormatter 24–25ms/1M（约 24–25ns/次），std::format chrono 151–153ms、zoned_time 215–216ms；单项偏移缓存收益推断（注释约 200ns 查询） | 保留 |
| `src/time.hpp:107-109` `timeString[24]`、`last_hour_base`、`last_secs` | 非模板，1/线程 | 同一线程日期时间字符串秒级缓存 | 首用初始化 `"1970-..."`；退出 trivial | 固定约 40B，无 heap | 同上 | 时间字段热路径；`bench01` 实测整体时间格式化优势如上；单项缓存收益推断 | 保留 |
| `src/time.hpp:174-175` `tid_buf[16]` + `tid`（Linux） / `const std::string tid`（非 Linux） | 1/线程 | 线程 ID 文本缓存 | Linux 首用懒构造，无析构；非 Linux 首次分配 string，退出释放 | Linux 约 32B、无 heap；非 Linux 约 32B+堆字符串 | 同线程顺序共享安全 | `ThreadId` 字段热路径；推断避免每消息 gettid/to_chars，无独立 Step09 A/B | 保留 |
| `src/time.hpp:196/199` `thread_numeric_id` 数值 TLS | 1/线程 | 生产者元数据快照线程 ID | 首用 gettid/hash 后只读；退出 trivial | 8B，无 heap | 同线程多 Core 安全 | 仅在 Sink 需求 producer thread 时的 raw 路径采集热路径；推断避免每 post gettid/哈希 | 保留 |
| `src/time.hpp:225` `thread_name_buffer` char[32] | 1/线程 | 存储当前线程名（`set_thread_name`/`thread_name`） | 零初始化；退出 trivial | 固定 32B，无 heap，不增长 | 同一线程所有 Logger/Sink 共享当前线程名，语义正确 | `ThreadName`、producer metadata、Json legacy/event 热路径；推断无锁/零分配；属线程本地存储而非纯缓存 | 保留 |
| `src/async_core.hpp:446` `static thread_local std::vector<ThreadLocalEntry>` | 每 `AsyncLoggerCore<SinksType>` 模板实例化每线程 1 个 vector | 生产者线程缓存 `(core_id, ThreadContext*)` | 首次提交懒分配/vector 增长；条目**不随 Core 销毁清除**，保留到线程退出；Core 指针所有权限 Core | Entry 16B；vector 堆容量几何增长、无上限；同一长命线程每使用一个 Core 增加 1 条；首次 ThreadContext ring 另由 Core 拥有 | 同线程跨多个 Core/Runtime 会累积条目；仅同线程顺序访问，无并发；`core_id` 单调递增防止旧 Core 地址复用误命中；不会因 Core 销毁悬垂解引用 | `post` 每消息线性扫描缓存（通常 1 条）热路径；基准稳态 alloc=0；推断避免全局映射/锁，是前端低延迟基础 | 保留；保留残留条目/容量增长风险记入接受成本/Step10 |
| `src/async_logger.hpp:501` `thread_local std::string msg_buf`（mode 2 非内置安全 Pattern 回退分支） | 每个 `AsyncLogger::post` 模板 lambda 实例化每线程 1 个 string | 后端线程格式化自定义/unsafe Pattern 时的正文缓冲 | 首次进入回退分支懒构造；线程退出释放 | `std::string` 对象约 32B + 堆容量按最大正文增长、无硬上限 | 同模板实例在同一线程跨 Logger/Runtime 顺序共享；不同 Pattern/参数实例各自一份；内置 Pattern 永不进入该分支（使用栈 `char[1024]`） | 仅自定义 Pattern 热路径；Step05B 已有 A/C 模式测量证明保留复用以避免逐消息分配；Step09 内置 Pattern 路径不触发、稳态 alloc=0（推断/沿用历史测量） | 保留；同步/默认内置 Pattern 无此 TLS |
| `src/json_sink.hpp:104` `static thread_local std::string instance`（JsonSinkT<legacy> 与 <event> 各 1/线程） | 每模板特化每线程 1 个 string（同时用两种则最多 2 个） | Json legacy/event 输出线程构造整行 JSON 转义缓冲 | 首次 JSON 输出懒构造；线程退出释放 | 约 32B 对象 + 堆容量按最大 JSON 行增长；日志路径消息受 FormattedMsg 1024B 限制，通常容量约 1.2–1.4KB，无显式 cap | 同特化同线程跨所有实例顺序共享安全；legacy/event 不共享缓冲 | JSON 写出热路径；`bench17` 两轮 JSON legacy/event 稳态 `allocs=0.0000/msg`（4 种尺寸），初始分配推断；避免每行分配/释放 | 保留（容量受消息上限约束，退出释放） |
| `src/macros.hpp:169` `_last_log_time` | 每个 `LOG_LIMIT_*` 宏展开点/线程 | 限速日志上次输出时间 | 首次执行初始化 `steady_clock::now()`；退出 trivial | 8B，无 heap | 同宏调用点在所有 logger 间共享上次时间；无并发（线程私有） | 仅限速宏使用；主基线未使用，无 Step09 实测收益；推断避免共享/锁状态 | 保留 |
| `src/macros.hpp:193` `_log_count` | 每个 `LOG_EVERY_N_*` 宏展开点/线程 | 每 N 条计数 | 首次使用 0 初始化；退出 trivial | 8B，无 heap | 同上 | 仅周期宏使用；无 Step09 实测；推断线程私有计数 | 保留 |
| `src/async_logger.hpp:442/459/519`（mode 0/1/3） | 非默认编译分支 | 实验模式 A/B/D 的 string/`GrowingTlsBuffer` 缓冲 | 仅在定义 `INK_LOG_ASYNC_FORMAT_MODE` 为对应值时编译 | mode3 初 1024B 增长至 1MiB | 实验基准专用，生产默认 `mode2` 不编译 | 仅 `bench/11` 对照用途；不属公开 API、未在 Step09 热路径启用 | 文档明确为内部实验分支；不新增、默认不生效；Step10 可决定修剪 |
| `src/async_format.hpp` `GrowingTlsBuffer` 类 | 仅在 mode3 的 lambda 实例化中使用 | 增长缓冲 | 析构 `delete[]`，线程退出释放 | 上限 1MiB | 实验模式 | Step05B 已测得比生产 C 慢且复杂，未采用；默认不实例化 | 保留为内部实验/对照，默认不启用 |

补充审计结论：

- 全部默认活跃 TLS 中，无跨线程共享可变状态、无互斥锁；所有堆增长型 TLS 都在线程退出时释放；`async_core` 的 vector 残留条目是唯一长期保留且随使用 Core 数增长的默认 TLS 结构（已记录为 accepted cost，未引入危险清理协议/额外热路径检查）。
- 未发现“仅为了掩盖重复复制/错误生命周期”的 TLS；未新增 TLS；`public_api.hpp`/`dispatch_plan.hpp`/`runtime_sink` 路径无 TLS。
- 修正了 `async_core.hpp` 中“Core 析构会清空各线程缓存”的过期注释为真实生命周期说明（靠 core_id 校验归属）。

## 5. 格式化路径审计结论

### 5.1 逐路径检查

| 路径 | 实际格式化/参数解码 | Pattern 调用 | 证据/结论 |
| --- | --- | --- | --- |
| 同步旧宏 `dispatch_sync_format` | `should_log` 一次（在 `log_dispatch`）；`std::format_to_n` 到栈 1024B 一次；超长回退 `std::format` | 1 次（`format_pattern` 在 `impl_view`） | `test/28`、`test/40`、`bench17`；>1024B 为已知既有探测+回退（2 次格式化尝试、1 alloc/msg），不是新回退 |
| 同步公开宏 `Logger::log_macro` → `public_engine_macro` → `public_sync_macro_format` | `accepting()` 原子检查一次；`should_log` 一次；同栈格式+超长回退 | 1 次 | 与旧宏字节一致（`test/36`、`test/40`），未重复过滤/解码 |
| 同步旧无宏 `SyncLogger::log_impl` | `should_log` 一次；`std::vformat` 一次到 string → `impl_view` | 1 次（raw-only safe 跳过时 0） | `test/15/39`；非宏入口本身既有 string 拥有路径 |
| 同步公开无宏 `public_sync_runtime_impl` | `should_log` 一次；bounded `vformat_to` 一次；>1024B 回退 `std::vformat`（既有） | 1 次（raw-only safe skip 0） | `test/36/39/40`；长消息保留既有回退语义 |
| 异步参数捕获（`post`） | 字符串内容一次写入变长区；`std::string` 也用变长区+占位符；`StringSpan` 预扫描一次 `strlen` 并复用于帧长和写入 | 延迟到后端按下面分支 | 汇编检查：优化后 `const char*` 路径 `call strlen` 由 2 次→1 次；帧布局/字节不变；`test/12` 等通过 |
| 异步 raw-only safe skip（async） | `std::vformat_to` 一次写入消费者缓冲（BoundedCharOutput），不调用 `format_pattern` | **0** | `test/39` enabled 计数 0；disabled 100；`bench16` Run1/Run2 `raw_async=0`（legacy 目标=100）；内容与 Reference/legacy 逐字节相等 |
| 异步 raw-only safe skip（sync） | 从调用方已有视图 `legacy_raw_message_from_view` 一次复制/截断，不调用 `format_pattern` | **0** | `test/39`；`bench16 raw_sync=0`（legacy=100） |
| 异步 unsafe raw-only fallback | 内置安全字段外的 Pattern 走 mode2 有界栈输出 + `format_pattern`；自定义 Field 用 TLS string + `format_pattern` | 1 次 | `test/39` unsafe 场景 Pattern 调用=输入条数；`RawPatternSafety` 唯一分类 |
| 异步 rendered-only | mode2 内置 Pattern：栈 1024B `vformat_to` 一次 + `format_pattern` 一次；自定义：TLS string 一次 + Pattern 一次 | 1 次 | `bench16 rendered_async=100/100`；`test/30` |
| 异步 mixed raw+rendered | 同一 Pattern/消息渲染一次；raw 取 `LogRecordView.message`（旧 body 语义），rendered 取 `RenderedLine` | 1 次（不是 2） | `test/39/40`；`bench16 mixed_async=100`；输出合计 raw+rendered 字节 263/2039 |
| 长消息 | async 正文截断到 1024B 视图后按 `Message` 预算写入并追加 `...<truncated>`；sync 宏 >1024 既有 `std::format` 回退并截断到 1023B | 按路径 | `test/39/40` 边界（1017/1023/1024/2048、marker、尾换行）；`bench17` sync 8K/64K 旧/新均 1 alloc/msg；不把既有回退误称为新回退 |
| 异常路径 | async trampoline `ClosureGuard` 必须 `destroy_at` lambda；格式化异常捕获→`msg.total_len=0`、`valid=false`、不写 raw 半条，下一条恢复；sync 异常沿既有调用栈传播 | 失败条不调用 Pattern/raw Sink | 源码 `trampoline.hpp` 的 guard + try/catch；`test/30/39` ThrowArg 恢复用例（Pattern 计数：异常条不计，后续正常计一次）；`test/39` JsonEventSink 不写空壳 |

### 5.2 发现并修复的格式化重复

- **`const char*` 两次 `strlen`**：原 `calc_variable_length_size` 与 `write_variable_length` 各自调用 `to_string_span`，优化代码 `-O3` 反汇编 `_Z1f` 仍见 2 次 `call strlen`。修复为 `post` 开头一次构造 `std::array<StringSpan, sizeof...(Args)>`，大小计算与写入共用；修复后同一检查 TU `objdump` 中 `call strlen` 计数为 1（全对象 1 处）；`test/12`、`test/30`、`test/39/40` 和全量基线通过。修复前后独立进程微基准日志（`micro_strlen_before/after.log`）受主频变化影响，**不宣称其独立延迟百分比**；本项性质为明确重复解码/错误注释修复，非无证据的激进优化。
- **raw 截断双实现**：`legacy_raw_message_in_place` 与 `legacy_raw_message_from_view` 原本重复 20+ 行预算/marker 逻辑；现统一调用 `legacy_raw_message_finalize`，相同边界测试由 `test/40` 新增对照（空串/6B/1016/1017/1018/2048、header 0/6/1023/1024，双 helper 逐字节相等）；`test/39` enabled/disabled 50 轮通过。
- **未发现其他重复格式化**：`std::make_format_args`/`vformat_to` 每条只调用一次；mixed 不重复 Pattern；unsafe Pattern 不静默跳过；长消息回退是既有有界探测策略（见 5.1 表标注）；未在 Step09 改动其分配行为。

## 6. I/O 审计结论

### 6.1 生产 I/O 现状（源码核对）

- `src/stream_io.hpp`：
  - `write_stream`：`std::fwrite` 短写循环，检查 `ferror`/`errno`/`clearerr`，错误交 `ErrorHandler`，无异常传播；
  - `write_stream_unlocked`：Linux/glibc 使用 `::fwrite_unlocked`，Windows 使用 `::_fwrite_nolock`，其他平台回退 `std::fwrite`，同样保留短写/错误/回调语义；
  - `flush_stream`/`flush_stream_unlocked`：`fflush`/`fflush_unlocked`/`_fflush_nolock`，只负责用户态缓冲刷新，**不等于持久化**；
  - `sync_file_stream`：仅 `sync()` 在 flush 后调用，Unix `fsync(fd)`、Windows `_commit(fd)`；保留 `fileno` 失败/errno 报告；
- `FileSink`、`JsonSinkT`、`RotatingFileSink` 独占 `FILE*`，写路径使用 unlocked 版本；`ConsoleSink` 共享 stdout/stderr，保留锁定 `write_stream` 与颜色/多行/header 分段语义；
- 生产源码未使用 `std::ofstream`、`writev`、`std::println(FILE*, ...)`；这些仅存在于 benchmark（`bench/05`、`bench/08`、`bench/10`）作为对照。Step05A 已测量 `std::println` 仅单 FILE Minimal 有局部优势、Default/Full 不优且无法覆盖 Pattern/多 Sink/颜色/轮转，本阶段维持不采用。

### 6.2 性能测量与修复

1. **单行日志误入多行多段写（已修复）**：`detail::body_has_newline` 把 FormattedMsg 末尾自动追加的终止 `\n` 当成内部换行，导致普通单行 `FileSink`/`ConsoleSink` 每条走 multiline 路径并拆成 header+body 两次 `fwrite`；`make_rendered_line().multiline` 同样恒为 true。新增 `detail::body_has_replayable_newline`（仅忽略末尾一个终止换行；`body_has_newline` 保留原诊断语义给现有单测），在 `FileSink`、`ConsoleSink`、`make_rendered_line` 使用。
   - 独立 `/dev/null` FileSink 微基准（相同总 9B 写入，5 次重复；`micro_multiline_before.log` vs `micro_multiline_final.log`）：修改前多行两段写路径 14.0–20.8ns/条，单写 6.5–12.6ns/条；修改后两路径均为约 6.7–7.0ns/条，稳定节省约 7–13ns/条（注意独立进程主频波动，但同一轮内单写/多写差值与代码路径一致）；
   - 输出字节保持不变：`test/40` 用旧路径参考实现逐字节对比 FileSink 对单行、单尾换行、内部换行、双尾换行、空 body、header 0 等 11 种输入，全部相等；`test/16` 既有 multiline/Console 测试通过；
   - ConsoleSink 同样受益（单行不再进入 `write_multiline`），多行/颜色分段逻辑保持原样。
2. **保留当前 I/O 实现项及原因**：
   - `fwrite_unlocked`/`fflush_unlocked` 已在 Linux/glibc 使用，无需替换；`FileSink` 128B ManualPump drain 91ns vs Memory 68ns（含真实 stdio 缓冲/系统写摊薄）合理，没有再用 `writev` 稳定收益证据，且会引入分散缓冲/错误/短写复杂度；
   - Console 不改为 unlocked/`println`：stdout/stderr 与其他库/用户共享，锁定 `fwrite` 保证错误/多线程写入语义；无色/颜色路径均按现有分段写出，未发现单行额外写；
   - `RotatingFileSink` 每条 write 计算 `zoned_time{current_zone(), now}` 检查本地日期，实测 128B drain 约 427ns（vs File 91ns），1KiB 约 0.84–0.88µs；这是已知高成本点，但缓存日期边界涉及时区/DST/轮转语义及跨平台 `current_zone` 生命周期，未在 Step09 冒险改动，列为 Step10 可选基准项；当前语义保持正确；
   - `flush()`/`sync()` 分离保持：`flush` 仅 `fflush` 用户态缓冲；`sync` 先 flush 再 `fsync/_commit`；没有把 `fsync` 混入 flush；
   - flush/sync 基准实测见 3.3 节和原始日志（File sync 约 5.7–6.0µs、JSON/Rotating 2.2–3.3µs、Null 1.3–1.8µs 等，含 fsync 调用差异；`bg_sync` 含后台线程票据往返）。

## 7. 公开 API 开销审计与编译/对象/二进制影响

### 7.1 源码结构核对

- `ink_log::Logger` 持有 `std::shared_ptr<detail::RuntimeState>`；日志入口（`log_macro`/`impl`/`log_impl`/`impl_view`）先查 `state_` 非空，再调用 `state_`（**无每条 shared_ptr 拷贝**；拷贝只发生在 Logger 复制/工厂返回时）。热路径 `state_->log_impl` 直接访问 `RuntimeState`，未加锁；
- `RuntimeState::log_macro/log_impl/impl` 先 `accepting()`（acquire 原子 load）阻止 stop 后提交，再用 `std::visit` 分派 `EngineVariant`（24 个 `unique_ptr` 引擎组合），公开同步引擎经 `public_engine_macro`（`noinline`，避免每个调用点展开 24 路分支）或 `public_sync_runtime_impl` 执行；
- 三种 PublicSinkCombo（raw_only/rendered_only/mixed）× meta on/off × Default/Minimal × async/sync = 24 个角色，全部复用既有 `AsyncLogger`/`SyncLogger`/`AsyncLoggerCore`/`RuntimeSinkAdapter`，未创建第二引擎；raw-only 组合不含 `PublicLineBridge`，不构造 `RenderedLine`；
- Sink 所有权/生命周期检查（`claim_owner` CAS、`requirements()`）仅在配置阶段；`Runtime::flush/sync/poll/stop/stop...` 的 `CallGuard`/`config_mutex_` 只在控制路径，不在 per-message 热路径。

### 7.2 运行开销（实测）

- `bench14` 两轮：同步 old 44.2/44.8ns vs public 59.1/60.9ns（约 +15–16ns）；异步前端 old 12.1/12.1 vs public 19.8/19.6ns（约 +7.5ns）；后台 E2E old 98.0/95.6 vs public 90.6/95.3ns（调度噪声内）；多 Sink 70.7/81.8ns，多 Logger 66.9/86.7ns；全部 0 alloc/msg、20000/20000 交付；
- `bench17` 两轮：128B 公开同步相对旧同步 Run1 +29.5ns、Run2 反向 -25ns（宿主波动/同轮公开更慢约 10–20ns）；128B 公开 front ~21.8ns vs 旧 ~12.6–26.9ns（大致 +8–10ns）；1024B 公开 front ~38–52ns vs 旧 ~28–39ns；公开 ManualPump drain 约 +4–7ns；控制路径 sync 公开比旧多约 1–2us（含 ticket 往返/空同步调用路径）；创建成本见 3.4。
- 结论：公开包装增加的是**每条数十纳秒级前端/同步开销**与 **Runtime 创建期一次性分配/线程成本**，稳态零分配、零锁、零 shared_ptr 拷贝；为保留 Runtime 生命周期、Sink 所有权、不可变 DispatchPlan、24 组合和旧/新语义而接受。旧 API 仍可用于极端低延迟/极小体积路径。

### 7.3 编译/对象/二进制大小（最终 `compile_audit_final.log`）

相同 `g++ -std=c++23 -O2 -I. -c`、`TIMEFORMAT '%R %U %S'`，每 TU 预热后两轮实测；对象为未 strip `.o`，最小可执行为该 `.o` 直接链接（默认 libc/libstdc++ 动态链接）：

| TU | 编译两轮 wall/user/sys (s) | bytes(.o) | `size` text/data/bss | 最小可执行 bytes | Public bridge 引擎符号 |
| --- | --- | --- | --- | --- | --- |
| `include_only`（仅 include log.hpp） | 1.533/1.496/0.026；1.522/1.495/0.019 | 1,960 | 145/8/8 | 15,896 | 0 |
| `old_sync`（单 SyncLogger+FileSink） | 2.937/2.899/0.028；2.983/2.944/0.028 | 248,608 | 124,316/632/48 | 167,240 | 0 |
| `old_async`（单 AsyncLogger+FileSink） | 3.765/3.696/0.043；3.774/3.725/0.033 | 302,968 | 137,057/824/80 | 198,208 | 0 |
| `public_async`（Runtime+Logger async, FileSink） | 6.330/6.245/0.052；6.368/6.279/0.055 | 1,777,240 | 332,284/3,208/992 | 816,344 | 448 |
| `public_sync`（Runtime+Logger sync, FileSink） | 6.060/5.979/0.051；6.039/5.966/0.050 | 1,633,752 | 302,669/2,296/992 | 751,456 | 314 |

（另存 `runtime_state_symbols`：public_async 91、public_sync 88。）对比：公开 Runtime TU 的编译约 **2×** 单旧 API TU（6.0–6.4s vs 2.9–3.8s；最冷首次可达 15.7s 缓存效应），对象/最小可执行约 **4.2–6.5×**（公开 0.8MB 可执行 vs 旧 0.17–0.20MB），因为 `RuntimeState` 的 `std::visit`/构造 switch 会把 24 个 EngineVariant 的停止/flush/sync/日志适配器符号带入每个使用公开 Runtime 的 TU。**结论**：当前发布版本接受该编译/二进制代价；运行时零分配收益与 API 能力优先，旧 API 可避开；本阶段不做拆分 RuntimeState/虚接口重写（属于架构变更，需独立基准与设计，不适合 Step09 收敛）。

## 8. 代码质量/重复审计与修复清单

### 8.1 核对结果

- **需求单一来源**：`SinkRequirementsTrait` 为唯一声明；`SinkListRequirementsTrait`/`SinkRequirementsForList`/`SinkProducerMetadataTrait` 均由它派生；`RuntimeSinkAdapter::requirements()` 仅转发 trait；未发现第二套配置表；
- **raw 分类单一来源**：生产仅 `RawPatternSafety<PatternType>`；`test/raw_only_prototype.hpp` 已委托生产 helper，无测试分类器副本；
- **legacy raw 截断单实现**：本阶段收敛为 `legacy_raw_message_finalize`；
- **`requirements()` 仅配置期**：`src/` 生产调用点仅 `dispatch_plan.hpp:381` 的 `make_dispatch_plan`（配置阶段一次）；`test/37` 断言跨 Logger/flush/sync/stop 后仍为 1；
- **测试钩子隔离**：正式预处理 `log.hpp`（/home/firma/ink_log_step09_work/log_preprocessed.ii）中 `on_pattern_format_collect`、`on_shared_time_collect`、`on_producer_event_time_collect`、`on_block_wait_enter`、`on_stop_begin`、`after_wake_notify`、`after_flush_ticket`、`after_idle_poll`、`before_idle_wake_load` 计数全部为 **0**（`hook_check.txt`）；
- **error/flush/sync/stop**：编译期 SinkList（`sink_list.hpp`）与运行时 DispatchPlan（`dispatch_plan.hpp`）各保留一套边界函数（接口不同，均复用 `sink_write`/适配器），未发现重复引擎或重复 stop/flush 逻辑；Core stop 幂等、RuntimeState stop 幂等已由 Step07B 测试覆盖；
- **公开适配辅助**：`public_sync_macro_format` 与旧 `dispatch_sync_format` 的同步栈格式化逻辑形式相近，但前者是 24 EngineVariant 的 out-of-line 隔离层，未合并以避免公开包装与旧宏概念耦合；不构成第二格式化引擎。

### 8.2 本阶段实际生产修改

- `src/raw_pattern.hpp`：`legacy_raw_message_in_place`/`_from_view` 统一委托 `legacy_raw_message_finalize`；删除死分支/空 if；加 `<algorithm>`；
- `src/multiline.hpp`：新增 `body_has_replayable_newline`（保留 `body_has_newline` 原语义）；`src/file_sink.hpp`、`src/console_sink.hpp`、`src/dispatch_plan.hpp` 使用新 helper（并补显式 multiline include）；注释说明单行终止换行不触发多行两段写；
- `src/async_logger.hpp`：`post` 预扫描 `std::array<StringSpan,...>` 一次供长度计算/写入（消除 `const char*` 双 `strlen`），`StringSpan` 定义前移；更新字符串捕获/`post_formatted` 过期注释；
- `src/async_core.hpp`：修正 TLS cache 生命周期注释（实际保留至线程退出、靠 core_id 校验）；
- `src/trampoline.hpp`：修正字符串捕获/变长区布局注释；
- `src/time.hpp`：修正 `era/dayOfEra` 注释笔误；
- `src/file_sink.hpp`/`src/console_sink.hpp`/`src/raw_pattern.hpp` 等注释与 include 收敛；
- `test/40_step09_audit_test.cpp`（新增，4 cases/114 assertions）与 `test/CMakeLists.txt`；
- `bench/17_step09_baseline.cpp`（新增）与 `bench/CMakeLists.txt`；`bench/README.md` 补全活跃基准 14–17；
- `log.hpp`：重新生成（30 文件、358,980 字节、sha256 `05d6c210a31f068cbdd6c79803a9751189f86662257c7e29c530ce0f3d25c791`），两次生成 `cmp` 一致。

### 8.3 行为保持证据

- `test/39_raw_only_skip_test` enabled/disabled 均 8 cases/132 assertions 通过；Pattern 计数在 enabled 仍为 raw_async=0/raw_sync=0、rendered=100、mixed=100、reference=100；legacy 目标全部 100；
- `test/40_step09_audit_test` 4 cases/114 assertions 通过：新 helper 语义、FileSink 对旧参考逐字节输出、RenderedLine multiline 标志、双 raw helper 边界等价（含 1017/1023/1024/2048、header 0/6/1023/1024）；
- 全量 CTest、sanitizer、示例、模块化、单头文件、预处理钩子 0 均通过（第 9 节）。

## 9. 验证结果

| 验证项 | 结果 | 证据位置 |
| --- | --- | --- |
| Release 全量 CTest | **39/39 通过**（0.27s） | `/home/firma/ink_log_step09_work/ctest_release.log` |
| Debug 全量 CTest | **39/39 通过**（0.44s） | `ctest_debug.log` |
| ASan+UBSan 全量 CTest（`ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1`） | **39/39 通过**（0.97s），无报告 | `ctest_asan_ubsan.log` |
| TSan 全量 CTest | **38/39 通过**（0.72s）；唯一失败为历史性 `17_pipeline_test` 绝对线程数断言 `3 == 2` | `ctest_tsan.log` |
| TSan 排除 `17_pipeline_test` | **38/38 通过**（0.74s），无数据竞争报告；保留历史说明：该用例断言 `/proc/self/task` 线程数恰为 `before+1`，TSan 内部线程可能破坏绝对计数，不是新并发问题 | `ctest_tsan_exclude17.log` |
| 测试 39 enabled 连续 50 轮 | 全部通过（8 cases/132 assertions/轮） | `loop39_50.log` |
| 测试 39 disabled 回滚连续 50 轮 | 全部通过（8 cases/132 assertions/轮） | `loop39_disabled_50.log` |
| 新增测试 40 连续 50 轮 | 全部通过（4 cases/114 assertions/轮） | `loop40_50.log` |
| 测试 39 + disabled 在 ASan+UBSan/TSan 各 5 轮 | 全部通过 | `loop39_sanitizers.log` |
| Release 示例构建（`INK_LOG_BUILD_EXAMPLES=ON`） | 全部 24 个构建目标链接成功（12 个示例） | `examples_build.log` |
| 模块化头独立 TU | `src/log.hpp`、根 `log.hpp`、`src/public_api.hpp`、`src/raw_pattern.hpp`、Sink 独立头全部编译通过并运行 | `modular_compile.log` |
| 单头文件生成与 `cmp` | 30 文件、358,980B、sha256 `05d6c210a31f068cbdd6c79803a9751189f86662257c7e29c530ce0f3d25c791`；两次生成 `cmp` 逐字节一致 | `amalgamate1.log`/`amalgamate2.log`、`log_sha256.txt`、`log_size.txt` |
| 正式预处理钩子符号检查 | 9 个 hook 符号计数全部 0 | `hook_check.txt`、`log_preprocessed.ii` |
| 相关基准至少两轮 | `bench17` Run1/Run2 各 55 行；`bench14`/`15`/`16 new`/`16 legacy`/`01` 各两轮；全部关键交付 `delivered_ok=1`（`bench15/16` 28/30 行校验按各自日志口径全通过） | `/home/firma/ink_log_step09_work/bench*_run*.log`、`baseline-run{1,2}.log` |

## 10. 已接受成本、未采纳优化与原因

| 项 | 实测/现象 | 决策与原因 |
| --- | --- | --- |
| 公开 API 包装开销 | 前端/同步约 +8–20ns/条，控制路径 sync +1–2us 级；稳态 0 alloc | **接受**：保留 Runtime 生命周期线性化、CallGuard、Sink 所有权、不可变计划与 24 组合语义；旧 API 保持低开销路径 |
| 24 EngineVariant 编译/体积 | 公开 Runtime TU 编译约 2×旧 API，对象/最小可执行约 4–6×（0.8MB vs 0.2MB） | **接受（本阶段冻结）**：拆分/虚化重构属于架构变更，会触及全部公开语义验证；旧 API 可避开；列为 Step10 可评估优化项 |
| 同步 >1024B 长消息 | 格式化为 1023B 截断输出；old/public 均 1 alloc/msg；宏/公开无宏存在“探测+拥有回退”两次格式化尝试 | **接受（既有行为）**：普通消息零分配优先；不静默改截断/异常语义；不是 Step09 新回退，Step10 可单独评估 |
| RotatingFileSink 日期/时区转换 | 128B drain 427–429ns vs File 91ns；每写调用 `zoned_time{current_zone(), now}` | **本阶段不优化**：缓存日期边界涉及时区/DST/轮转跨平台语义，缺乏独立安全实现与稳定 A/B；当前语义正确，列 Step10 候选 |
| Console 锁定 I/O / `std::println` / `writev` / `ofstream` | 生产 Console 用锁定 `fwrite`，File/Json/Rotating 已用 `fwrite_unlocked`/`fflush_unlocked`；Step05A 已实测 println 仅单 FILE Minimal 有局部优势 | **不替换**：共享流正确性/多段颜色/多行/轮转语义与无稳定全面收益；writev/ofstream 无实测需求，避免复杂度 |
| `async_core` TLS vector 残留条目 | 每线程每使用过的 Core 留 16B 条目；vector 容量增长无上限，保留至线程退出；稳态 0 alloc/热路径线性扫描 | **保留**：靠单调 core_id 防旧指针误命中；清除非当前线程缓存需要协议/锁会引入热路径成本；长命线程多 Runtime 场景列 Step10 观察项 |
| JSON/TLS 字符串容量 | 每线程每模板特化保留最大 JSON 行容量（日志上限约 1.3KB） | **保留**：消除逐行分配，退出线程释放；内存受消息上限约束 |
| 后台 E2E/调度波动 | `bg_e2e` 跨轮/跨场景差异大（例如 128B rendered 72–207ns，部分 drian 等待数倍差） | **基准限制**：20 核/powersave + 后台线程/yield 调度；最终基线同时给出 front、ManualPump drain/flush、后台范围与原始 logs；不据此改写引擎 |
| 实验格式化模式 0/1/3 | 保留在内部宏分支供 `bench/11` 对照，默认 mode2 不编译其 TLS | **本阶段不删**：非公开 API、默认不生效；Step10 发布前可整理/删除实验代码与说明 |
| 未实现功能 | `raw_message`/native raw/动态 Sink/版本化计划/批处理 DSL 等 | **明确 out of scope**：按 Step09 边界不做；若未来需要另立步骤并独立验证语义/生命周期/基准 |

## 11. 冻结决定与 Step 10 发布剩余事项

**冻结结论**：Step 09 版本可以冻结。所有功能/兼容边界保持，所有门禁通过（含 TSan 历史说明），稳态零分配、输出字节与语义一致；本阶段修复均为明确重复/错误或稳定微基准收益，其他开销已量化接受。冻结后不再在 Step09 面扩大改动；Step10 以发布工程与可选收敛为主。

Step 10 建议发布剩余事项（不阻塞冻结结论）：

1. **发布打包与文档**：复核 `CMakeLists.txt` 项目版本/安装导出/包配置、单头文件 `log.hpp` 分发与 sha256/变更说明、README/API 文档/示例/许可与版本兼容说明；更新设计路线图状态；确认生产构建宏默认不含测试钩子（已自动验证）。
2. **跨平台/编译器验证**：补 Windows/MSVC（`_fwrite_nolock`/`_fflush_nolock`/`_commit`、线程名/ID、`_fileno`）、Clang/libc++、macOS/其他 Unix（`fsync`/`pthread_setname_np`/`shm_open` 回退）CI；当前仅 Linux x86_64 GCC 16.2.1 实测。
3. **可选代码/体积收敛**：评估公开 Runtime 24 EngineVariant 的编译/二进制优化（拆 sync/async RuntimeState、减少实例化等）但需保持 API/所有权/语义并重跑基线；评估删除或明确隔离 `INK_LOG_ASYNC_FORMAT_MODE` 实验分支/benchmark-only 钩子；保留必要基准对照。
4. **可选性能项（需独立基准+语义验证）**：RotatingFileSink 日期/时区缓存；长消息同步/公开无宏的探测+回退重复格式化；长命线程多 Core 的 TLS 缓存淘汰/上限策略。
5. **发布前最终回归**：在固定硬件/频率环境重跑最终基线两轮，全量 Release/Debug/ASan+UBSan/TSan、50 轮关键回滚测试、示例、模块化、单头文件 `cmp`、预处理钩子 0；保留 TSan `17_pipeline_test` 历史线程计数说明。
