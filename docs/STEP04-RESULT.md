# ink_log Step 04 实施报告：性能基线与环境审计

状态：已完成基准审计、工具修正、两次 Release 基线采集和报告；未修改 `src/`、`log.hpp` 或公共 API。

## 1. 环境与构建

- 机器：CachyOS Linux，内核 `7.3.9-1-cachyos`，x86_64
- CPU：AMD Ryzen AI 9 H 365 w/ Radeon 880M，10 物理核 / 20 逻辑线程（在线 CPU 0-19）
- 亲和性：所有正式运行使用 `taskset -c 1-9`，对应 9 个不同物理核（CPU 1-9；未使用 SMT sibling 11-19）
- 内存/存储：30 GiB RAM；`/tmp` 为 tmpfs；真实文件场景使用 `/home/firma/ink_log_step04_bench.log`（btrfs，运行后删除）
- 编译器：GCC 16.2.1 20261122；CMake 4.5.2
- C++ 标准：`-std=c++23`（`__cplusplus=202302`）
- 构建类型：Release，额外由 `bench/CMakeLists.txt` 对所有基准目标统一追加 `-O3`（录到命令行 `-O3 -DNDEBUG -std=c++23 -O3`）
- Git 工作树状态：项目目录不是 Git 仓库（`git status` 返回“不是 Git 仓库”）；实际修改范围仅 `bench/` 与本报告，生产 `log.hpp` 已重新从 `src/` 生成并与现有 `log.hpp` `cmp` 一致（24 个文件，180720 字节）

## 2. 基准审计发现与修正

### 2.1 `bench/06_async_perf.cpp`

审计问题（旧版会导致错误结论）：

- 只打印 `min` 与 `median`，没有 P99/尾部；且每次 round 重建 logger，无法区分冷启动与预热稳态。
- `NullSink::calls` 只打印 `delivered` 但没有断言或失败条件；未确认每轮交付数等于消息数。
- 没有多生产者、`/dev/null`、真实文件、字符串类型矩阵、小批量/近容量场景。
- 没有单独报告初始化、`flush()`、后台自然排空、完整析构收尾；分配计数未覆盖异步前端/不同参数。
- 使用 `64MB` 大缓冲避免丢弃，但没有在交付数不符时报告或停止。

修正后：

- 保留并修正 CLI `--section`、`--messages`、`--rounds`、`--file`，默认 `messages=100000`、`rounds=7`。
- 所有异步场景使用 `QueueFullPolicy::Block` 防止溢出丢消息（近容量专门用 1MB `Drop` 场景并核对 `delivered_ok=1` 确认无丢弃）；每轮 Sink 原子计数必须等于消息数才输出 `delivered_ok=1`。
- 每场景记录 `init_ms`、冷启动第一轮、7 轮稳态的中位数/P99/最大值、`teardown_ms`；同步/异步前端计时不包含 flush/初始化/析构；`flush()` 单独计时。
- 增加参数矩阵：`int`、`int+double`、短文本、短/长 `const char*`、`string_view`、`std::string`、64 字节与 256 字节字符串、`int` 小批量、`Drop` 近容量。
- 增加 Sink 矩阵：`NullSink`、`/dev/null` 缓冲 FILE Sink、真实文件（`fwrite_unlocked` 风格，与库内 `write_stream_unlocked` 对齐）。
- 增加 1/2/4/8 生产者吞吐与逐调用延迟（每线程 20000 消息，7 轮合并样本，并测 `steady_clock` 空 pair 开销 20ns）。
- 在 `bench/step04_bench_common.hpp` 中共享 Stats、交付 Sink、闸门 Sink、等待交付函数。

### 2.2 `bench/07_backend_breakdown.cpp`

审计问题：

- 旧版异步段在生产者入队完成后才启动计时，且后台消费者在入队期间并发排空，`flush()` 只测到残余尾部，不能把 73ns 当作完整后端/跨线程成本。
- `FastSink::calls` 没有验证交付数量。
- 每个 round 新建 logger，无冷/热区分；纯格式化使用 `std::vformat_to` + `std::string` 可能混入堆分配与编译优化风险。

修正后：

- 纯格式化使用栈缓冲 + 防优化 checksum 与编译器屏障。
- 同步段使用 NullSink 计数并核对 `delivered_ok`。
- 异步段使用闸门 Sink 暂停后端首次写入，分别测量：
  - 预装入队 `front`（后端被暂停，只计生产者队列写入成本）；
  - 释放闸门到 Sink 收齐全部 N 条的 `drain`（后端处理、格式化、Pattern、Sink 及队列读取成本）；
  - 全部轮次核对交付数；冷启动与 7 轮稳态分开。
- 输出派生量但明确作为近似：`sync_minus_format_ns`（Pattern+Sink 等）与 `serial_queue_overhead_ns`（预装入队+预装排空-同步，含缓存行/队列/读取消解开销，不是纯 ARM 内存传递成本）。

### 2.3 `bench/04_ink_log_vs_quill.cpp`

审计发现：

- 当时源码使用旧 API `ink_logError`、`safe_fwrite`/`safe_fflush`，在外部目标下无法编译。
- 异步测试使用默认容量，百万消息会丢；没有在测试之间 flush 或核对交付数；等待 Quill 后端使用固定 `sleep_for`；结束时未停止 Quill 后端。

修正：

- 修复 `LogError` 与当前 `write_stream_unlocked` / `flush_stream_unlocked`、Sink handler 签名，已用 `INK_LOG_BENCH_EXTERNAL=ON` 成功编译。
- ink_log 异步与多线程基准改为 `128MB + Block`，每项后 `alogger.flush()` 并检查 `NullSink::writes == g_iterations`。
- Quill warmup/每项/多线程/结束使用 `quill_logger->flush_log()`，退出前 `quill::Backend::stop()`。
- 运行了 5000 次迭代的 smoke 测试（退出码 0），但仍**不用于性能结论**：ink_log 使用 `MinimalPattern`、Quill 使用默认带时间戳/线程等 Pattern，Sink 一侧为自定义 `/dev/null` Sink、另一侧为 `quill::FileSink("/dev/null")`，且 Quill 是外部可选库，无法确认严格同条件与同尾延迟语义。按计划标记为**不可比/暂不报告**。

### 2.4 CMake 优化选项

- 旧 CMake 在 `bench/CMakeLists.txt` 后部用目录级 `add_compile_options(-O2)`，而外部对比目标在该行之前创建，导致内部基准被强制 `-O2` 覆盖 Release `-O3`，外部基准却无该选项，优化选项不一致。
- 已改为 `ink_log_benchmark_options(target)`，对所有基准目标（含外部目标）统一 `target_compile_options(... -O3)`；正式运行记录 Release + `-O3`。

### 2.5 修改文件

- `bench/step04_bench_common.hpp`（新增）
- `bench/06_async_perf.cpp`（重写）
- `bench/07_backend_breakdown.cpp`（重写）
- `bench/04_ink_log_vs_quill.cpp`（修正旧 API/交付/flush/容量）
- `bench/CMakeLists.txt`（统一基准优化选项）
- `bench/README.md`（标记 06/07 与 04 不可比说明）
- `docs/STEP04-RESULT.md`（本报告）

未修改 `src/`、`log.hpp`、公共 API、日志格式或 flush 语义。现有 Release 测试重新构建运行 25/25 通过（`0.14s` 总测试时间）。

## 3. 测量方法与统计口径

- 每个场景：先测一次冷启动样本（新 logger 首次批量，含首次线程上下文/环形缓冲区映射等冷启动成本），再用同一 logger 运行 7 轮稳态并统计。
  - 同步/异步均记录 `init_ms`：logger 构造 + `ensure_materialized()`；`teardown_ms`：重置/析构 logger（包括异步后端 join/stop；文件 Sink 关闭）。
  - 异步额外分别记录 `flush` 成本与 `drain` 成本；冷启动与稳态分开。
- 统计量：每场景 7 个稳态 round 样本；报告 `median`、`P99`、`max`，样本数 `rounds=7` 或逐调用延迟样本数（见原始行）。7 个 round 的 P99 实际接近/等于最大值，必须与 min/median 一起解读。
- 逐调用延迟 `LAT`：每线程 20000 条、7 轮合并样本（1/2/4/8 线程分别为 140k/280k/560k/1.12M 样本），测量包含 `steady_clock::now()` 成对开销，独立测得空 pair 中位 20ns、P99 21ns；不要把该开销当作日志本身。
- 高方差：两次运行的 CPU 频率/调度状态不同，结果有明显 run-to-run 波动（见下），因此不取单次最小值作为结论；主结论使用两次运行对照和观察到的区间。
- 完整原始输出保留在：
  - `/tmp/ink_log_step04/final_run1_06.txt`、`/tmp/ink_log_step04/final_run2_06.txt`
  - `/tmp/ink_log_step04/final_run1_07.txt`、`/tmp/ink_log_step04/final_run2_07.txt`
  - `/tmp/ink_log_step04/run04_smoke.txt`（不用于比较）
- 正式运行命令：

```bash
work=/tmp/ink_log_step04
# Release 全量构建基准
cmake -S /home/firma/Documents/my_cpp_projects/ink_log -B "$work/release" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DINK_LOG_BUILD_TEST=OFF \
  -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=ON
cmake --build "$work/release" --target bench_async_perf bench_backend_breakdown --parallel 4

# 两次基线（taskset 固定 9 个物理核；真实文件在 btrfs，运行后删除）
taskset -c 1-9 "$work/release/bench/bench_async_perf" --section all --messages 100000 --rounds 7 \
  --file /home/firma/ink_log_step04_bench.log > "$work/final_run1_06.txt" 2>&1
taskset -c 1-9 "$work/release/bench/bench_async_perf" --section all --messages 100000 --rounds 7 \
  --file /home/firma/ink_log_step04_bench.log > "$work/final_run2_06.txt" 2>&1
taskset -c 1-9 "$work/release/bench/bench_backend_breakdown" --messages 100000 --rounds 7 \
  > "$work/final_run1_07.txt" 2>&1
taskset -c 1-9 "$work/release/bench/bench_backend_breakdown" --messages 100000 --rounds 7 \
  > "$work/final_run2_07.txt" 2>&1

# 现有 Release 测试（验证基准改动未影响测试接入）
cmake -S . -B "$work/tests" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build "$work/tests" --parallel 4
ctest --test-dir "$work/tests" --timeout 60 --output-on-failure
```

## 4. 实测结果

所有异步结果的 `delivered_ok` 在两次运行中均为 `1`，即每轮交付数等于提交消息数；`int_near_capacity_drop`（1MB、Drop、10000 条）两次也都 `delivered_ok=1`。

### 4.1 纯格式化基线（RAW，100000 条，7 轮中位数）

| 场景 | Run1 median / P99 (ns) | Run2 median / P99 (ns) | allocs/msg |
| --- | ---: | ---: | ---: |
| stack_int（栈 `format_to`） | 59.72 / 63.13 | 59.54 / 59.67 | 0 |
| stack_str64（栈 `format_to`） | 29.76 / 29.84 | 19.82 / 20.00 | 0 |
| string_alloc_int（`std::format` 返回 string） | 55.67 / 73.73 | 47.90 / 51.24 | 0（结果 ≤ SSO） |
| string_alloc_str64 | 33.69 / 34.33 | 33.45 / 34.21 | 1 |

### 4.2 同步日志成本（NullSink，MinimalPattern，除注明外）

所有同步 `delivered_ok=1`；`init_ms` 通常 0.001-0.021ms（真实文件首次 0.106ms/0.033ms），`teardown_ms` 约 0.001ms（文件约 0.006-0.007ms）。

| 场景 | Run1 median / P99 (ns) | Run2 median / P99 (ns) | allocs/msg |
| --- | ---: | ---: | ---: |
| int | 65.65 / 66.05 | 74.13 / 86.59 | 0 |
| int+double | 129.13 / 129.44 | 94.96 / 96.43 | 0.5（前20k中约半数次结果超过 SSO） |
| short_literal（无参数纯文本） | 25.25 / 25.40 | 25.82 / 30.18 | 1 |
| short_cstr（10B `const char*`） | 40.80 / 40.89 | 42.97 / 43.33 | 0 |
| str64_cstr | 44.98 / 45.13 | 86.25 / 88.44 | 1 |
| str64_string_view | 41.72 / 42.11 | 102.64 / 104.63 | 1 |
| str64_std_string | 42.37 / 42.82 | 49.90 / 51.37 | 1 |
| str256_cstr | 54.22 / 54.53 | 46.39 / 91.52 | 1 |
| int / dev/null Sink | 54.84 / 56.20 | 58.97 / 66.10 | 0 |
| int / 真实文件 Sink | 67.56 / 71.94 | 66.80 / 73.80 | 0 |
| int / DefaultPattern | 74.43 / 74.68 | 80.35 / 81.89 | 0 |
| int / FullPattern | 78.73 / 79.32 | 108.46 / 173.08 | 0 |

同步 `flush_p50`：NullSink 约 0.0001-0.0002ms；`/dev/null` 约 0.0001-0.0002ms；真实文件约 0.0022-0.0025ms（fflush 到页缓存，未 fsync）。

### 4.3 异步单生产者：前端、后端排空与 flush（NullSink，Block，100000 条）

`front` 为生产者入队/调用时间；`drain` 为生产者结束后等待 Sink 收齐消息（含后台并发重叠后的尾部）；`flush` 单独报告总微秒。

| 场景 | Run1 front / drain / total (ns) | Run2 front / drain / total (ns) | flush p50 (us) R1/R2 |
| --- | ---: | ---: | ---: |
| int (64MB) | 32.98 / 35.70 / 62.49 | 32.05 / 29.64 / 60.42 | 0.75 / 1.03 |
| int+double | 21.05 / 87.93 / 109.17 | 19.83 / 95.41 / 115.51 | 2.46 / 0.70 |
| short_literal | 61.89 / 48.64 / 111.12 | 44.27 / 0.01 / 44.27 | 1.82 / 1.07 |
| short_cstr | 64.21 / 0.01 / 105.87 | 134.07 / 0.06 / 134.13 | 0.86 / 0.66 |
| str64_cstr | 50.23 / 19.03 / 69.33 | 53.29 / 18.48 / 71.58 | 2.02 / 2.21 |
| str64_string_view | 137.16 / 30.33 / 187.69 | 49.79 / 19.23 / 68.95 | 1.64 / 1.12 |
| str64_std_string | 56.13 / 119.00 / 174.62 | 43.16 / 28.82 / 70.59 | 1.37 / 2.29 |
| str256_cstr | 99.11 / 296.26 / 351.42 | 23.93 / 175.26 / 199.07 | 3.15 / 2.67 |
| int_small_batch (1000) | 72.51 / 53.52 / 125.88 | 75.49 / 74.44 / 153.56 | 0.96 / 1.67 |
| int / dev/null | 66.90 / 60.37 / 127.01 | 36.18 / 79.11 / 131.22 | 1.31 / 3.20 |
| int / 真实文件 | 70.09 / 30.15 / 92.88 | 27.74 / 49.96 / 77.96 | 8.86 / 6.64 |
| int_near_capacity Drop (1MB, 10k) | 46.12 / 13.52 / 59.65 | 142.36 / 0.22 / 142.49 | 0.28 / 1.21 |

冷启动：异步 `init_ms` 通常 0.03-0.09ms（真实文件首次 1.1ms）；冷启动首轮 `cold_front_ns` 约 0.16-0.37us/msg（`int_small_batch` 为约 11.8-12.6us/msg，反映首次环形缓冲/线程上下文初始化）；`teardown_ms` 约 3-5.5ms（含后台 stop/join，真实文件约 7-8ms）。这些初始化/收尾成本均未混入稳态前端数值。

### 4.4 后端拆解（07 基准，100000 条，7 轮中位数）

| 项目 | Run1 | Run2 |
| --- | ---: | ---: |
| 纯 `format_to` 栈整数 | 26.23ns | 55.00ns |
| 同步 MinimalPattern + NullSink 整数 | 52.62ns | 77.48ns |
| 异步预装前端入队（闸门暂停消费者） | 11.82ns | 17.75ns |
| 异步预装后端排空 | 52.27ns | 84.19ns |
| `sync - format`（Pattern/Sink 等近似） | 26.39ns | 22.48ns |
| `front + drain - sync`（串行队列/传输等近似） | 11.47ns | 24.47ns |

两次 07 运行均 `delivered_ok=1`、`flushes=1`。说明：异步预装实验将后端暂停后先入队、再释放消费者，故 `front` 只包含生产者队列写入成本，`drain` 包含从释放到 Sink 收齐的处理成本；但两次运行差值大（format 26 vs 55ns、drain 52 vs 84ns），只能作为量级参考，不能把某个小数差值当作精确微架构常数。旧 07 把并发重叠后的 `flush()` 残尾当作 73ns 后端成本的解释不再使用。

### 4.5 多生产者吞吐与尾延迟（NullSink，Block，每线程 25000 条，7 轮）

| 场景 | Run1 吞吐 Mmsg/s | Run2 吞吐 Mmsg/s | Run1 front 中位 ns/msg | Run2 front 中位 ns/msg |
| --- | ---: | ---: | ---: | ---: |
| int 1 线程 | 12.29 | 8.35 | 81.35 | 119.81 |
| int 2 线程 | 30.79 | 23.26 | 32.48 | 42.99 |
| int 4 线程 | 32.21 | 28.65 | 31.05 | 34.90 |
| int 8 线程 | 39.85 | 34.41 | 25.10 | 29.06 |
| str64_cstr 1 线程 | 15.84 | 11.04 | 63.15 | 90.59 |
| str64_cstr 2 线程 | 23.44 | 23.53 | 42.66 | 42.51 |
| str64_cstr 4 线程 | 33.46 | 25.81 | 29.88 | 38.74 |
| str64_cstr 8 线程 | 22.23 | 25.31 | 44.99 | 39.50 |

逐调用延迟（`LAT int`，每线程 20000 条、7 轮合并样本；含成对时钟 20ns 中位开销）：

| 线程数 | 样本数 | Run1 P50 / P99 / P99.9 / max (ns) | Run2 P50 / P99 / P99.9 / max (ns) |
| ---: | ---: | ---: | ---: |
| 1 | 140000 | 101 / 190 / 321 / 21019 | 80 / 451 / 531 / 61356 |
| 2 | 280000 | 100 / 231 / 331 / 13586 | 101 / 401 / 511 / 65534 |
| 4 | 560000 | 120 / 411 / 521 / 24727 | 100 / 390 / 601 / 24276 |
| 8 | 1120000 | 90 / 431 / 781 / 2637169 | 180 / 401 / 561 / 2671945 |

观察：2 线程在两次运行中都显著高于 1 线程，4/8 线程继续提升但受运行波动和共享后端单消费者影响；`str64_cstr` 的 8 线程吞吐未稳定超过 4 线程。P99 随线程数从约 190ns 上升到约 400-430ns，P99.9 约 300→780ns（Run1），max 存在毫秒级调度离群值；8 线程样本包含约 1.12M 样本。多生产者尾延迟与吞吐的 run-to-run 方差较大，尚不足以支持具体优化决策。

### 4.6 Sink 对比摘要

- 同步 `int`：Null 约 55-65ns、`/dev/null` 约 55-59ns、真实文件约 67ns（两次 run 中都在噪声范围内，真实文件略慢）；真实文件 `fflush` 约 2.2-2.5us，`/dev/null`/Null 约 0.1-0.2us。
- 异步 `int`：Null/devnull/文件 front 约 27-70ns，drain 约 30-79ns，差异受运行噪声影响；真实文件 flush 约 6.6-8.9us（高于 null 的 0.7-2us），init 约 1.1ms（新建/打开），teardown 约 7-8ms（关闭）。
- 结论：在“已打开 FILE 的每消息 fwrite”路径上，`/dev/null` 与普通文件页缓存写入的单条中位成本接近 NullSink；真实文件影响主要体现在打开/关闭、flush 和可能的 page cache/fsync 之外 I/O。本实验只到 `fflush` 到内核页缓存，未测 fsync/落盘延迟。

## 5. 对计划问题的回答

1. **同步一次调用成本主要来自哪里？**
   - 格式化本身占主要部分：`std::format`/`std::format_to` 整数约 60ns（RAW），同步 `int` 约 65-74ns；`int+double` 约 95-129ns，浮点格式化明显更贵。
   - 同步宏在调用点调用 `std::format`，结果超过 SSO 时产生堆分配：`short_literal`、`str64*`、`str256` 观测到 1 次/msg，`int_double` 在前 20k 混合样本中 0.5 次/msg；`short_cstr` 与短整数落入 SSO 为 0。
   - Pattern 响明确：Default/FullPattern 比 MinimalPattern 高约 10-30ns（但 run-to-run 有噪声）。
   - Sink 单条写入影响相对小（Null vs `/dev/null` vs 文件中位差在噪声和约 10-20ns 量级），但真实文件 flush/初始化和关闭是独立的微秒/毫秒级成本。
2. **异步前端与后端排空分别是多少？**
   - 预装队列（后端暂停）单生产者前端约 12-18ns/msg；正常并发单生产者前端约 20-33ns/msg（`int`）。
   - 预装后端排空约 52-180ns/msg（两次 07/06 的不同场景区间，波动较大）；正常并发单生产者总 front+drain 约 60-65ns/msg（`int`），`int_double` 约 110ns，`str256` 约 200-350ns。
   - 后端处理成本明显高于入队成本；`str256` 后端排空约 175-296ns 显著高于整数，格式化/长字符串处理是后端主要成本。
3. **1/2/4/8 生产者吞吐与尾延迟：** 见 4.5；2 线程吞吐接近翻倍，4/8 继续提升但幅度下降，`int` P99 约 190-430ns、8 线程 max 出现过 ms 级调度离群；`str64` 后端 drain 较大且 8 线程未稳定扩展。
4. **Sink 影响：** Null 与 `/dev/null`/普通文件在热路径单条成本上差异有限（真实文件略慢 +1~15ns），文件 flush 约 2-9us，文件打开/关闭约 1-8ms；高 flush 频率或持久化场景才会显著不同。`Drop` 近容量场景交付校验通过，仅用于确认无丢弃，不作为吞吐结论。
5. **参数类型：** 整数主要开销在格式化；浮点/多参数更高；长字符串 `str256` 后端排空显著更贵；`std::string` 与 `string_view` 在异步生产者侧均走变长存储/延迟格式化，前端都观测 0 堆分配，但同步侧 `std::format` 会在超过 SSO 时分配；`str64` 三种字符串形式（cstr/sv/string）同步成本在同一量级（个别 run 有调度噪声）。
6. **现有基准审计结论：** 06/07 旧版缺少交付断言、P99/冷热/收尾/多生产者/Sink 矩阵；07 旧版后端计时边界不成立；04 旧版不可编译且缺少 flush/容量/交付验证、Quill 未停后端，输出 Pattern/Sink 不同不可比；CMake 优化选项不一致。均已按第 2 节处理并在报告中明确不可比项。

## 6. Step 05 生产代码优化候选与待测假设

以下仅列有端到端稳定证据的候选；没有稳定证据的先列为待测假设。

### 候选 1（优先）：同步路径 `std::format` 的临时 `std::string` / 格式化成本

- 证据：同步 `short_literal`/`str64`/`str256` 观测到 1 次/msg 堆分配；同步 `int_double` 约 95-129ns，`str64` 约 42-103ns；RAW `format_to` 栈缓冲对部分类型明显更快或至少避免临时 string。同步日志是用户调用线程路径，影响直接。
- 预期收益：消除同步路径临时 `std::string` 分配/拷贝，对超过 SSO 的消息和浮点/字符串组合有中等收益；对短整数（already SSO）收益较小。
- 成本/风险：需不破坏 `std::format` 编译期格式检查、Pattern 输出、错误语义和多线程安全；可能涉及改变同步引擎的格式化入口或复用线程局部缓冲（注意重入、异常和 Sink 回调格式化嵌套）。必须逐步测量并保留原 API。

### 候选 2（有条件）：异步后端长字符串/格式化写出路径

- 证据：后端 `str256_cstr` drain 约 175-296ns，而 `int` 约 30-36ns；格式化/长字符串处理是后端主要成本；`std::vformat_to(back_inserter(msg_buf))` 后拷入 Pattern 的实现已有注释称直接写入收益曾只有约 2.3ns（3%），但需要针对长字符串重新确认。
- 预期收益：若优化长字符串写出或避免中间 `msg_buf`/back_inserter 成本，对长字符串吞吐/尾部可能有可观收益；对 `int` 收益小。
- 成本/风险：会触碰格式化引擎和 `std::format` 行为，风险高；须先做独立 A/B 基准确认，且不得破坏多行/Pattern/异常路径。

### 候选 3（低优先级/先测量）：队列/通知/多生产者路径

- 证据：预装前端入队约 12-18ns，占端到端比例小于后端处理；多生产者吞吐随线程数提升但尾延迟上升，存在调度离群；没有稳定证据表明队列写入或 notify 是主要瓶颈。
- 处理：先列为待测假设，不进入 Step 05 修改；若后续在隔离 CPU 上仍显示入队占比升高，再评估批量化/通知合并；注意不得改变 flush 语义和现有生命周期。

### 非候选

- Sink `/dev/null` 与真实文件每消息热路径差异较小，文件成本主要在打开/flush/关闭；暂不建议优化 Sink 写入路径。
- Quill 对比当前不可比，不作为候选排序依据。

## 7. 未覆盖项与不确定项

- 两次 Release 运行存在明显 run-to-run 波动（例如后端拆解 `format_stack_int` 26 vs 55ns；异步 `str64_string_view` 前端 137 vs 50ns；多线程 1 线程吞吐 12.3 vs 8.35 Mmsg/s）。机器为笔记本 CPU，存在频率/温度/调度影响，未做实时隔离或频率锁定；结论按量级和两次区间使用，不能拿单次最小值下结论。
- 每个场景只有 7 个稳态 round 样本，P99（按 ceil）接近最大样本；逐调用 `LAT` 有更多样本但包含 20ns 成对时钟开销，且受生产者调度影响。
- 亲和性使用 `taskset -c 1-9`（9 个物理核），未做 CPU 隔离、NUMA 分核或实时优先级；8 线程+后端+主线程竞争同一组成员。
- 异步单生产者/多生产者容量分别固定 64MB/每上下文 8MB，`Block` 策略防止丢弃；未测溢出 Drop 的吞吐，除近容量 1MB Drop 确认 `delivered_ok=1`。
- 文件 Sink 只测 `fflush` 到 btrfs 页缓存，没有 `fsync`/落盘/磁盘带宽压力；`/tmp` 文件最初试运行未作为正式结果。
- 冷启动 `cold_ns` 包含首次线程上下文/环形映射等初始化成本（`int_small_batch` 约 12us/msg 即其一），报告未把它与稳态混淆；`init_ms`、`teardown_ms` 独立列出。
- 04 外部 Quill 仅完成编译与 5000 次 smoke 运行（exit 0），因为 Pattern/Sink/输出格式不同，未纳入性能结论；`INK_LOG_BENCH_EXTERNAL=ON` 仅用于验证修正后可编译。
- 未跑基线 sanitizer 性能数字；基准只使用 Release 数字，未将 sanitizer 结果与 Release 混合比较。现有生产代码 Release 测试 25/25 通过，生产源码与 `log.hpp` 保持一致。

## 8. 完整原始 07 输出（两次）

```text
CONFIG tool=bench_backend_breakdown messages=100000 rounds=7 capacity=64MB policy=Block cxx=202302 compiler=16.2.1 20261122
BREAKDOWN line=format_stack_int messages=100000 rounds=7 cold_ns=46.78 median_ns=26.23 p99_ns=35.05 max_ns=35.05 samples=7 checksum=12888890
BREAKDOWN line=sync_minimal_null_int messages=100000 rounds=7 init_ms=0.004 cold_ns=52.55 median_ns=52.62 p99_ns=53.13 max_ns=53.13 samples=7 teardown_ms=0.001 delivered_ok=1
BREAKDOWN line=async_preloaded_int messages=100000 rounds=7 init_ms=0.091 cold_front_ns=163.06 cold_drain_ns=118.41 front_median_ns=11.82 front_p99_ns=12.48 front_max_ns=12.48 drain_median_ns=52.27 drain_p99_ns=75.46 drain_max_ns=75.46 teardown_ms=3.042 flushes=1 delivered_ok=1
DERIVED format_ns=26.23 sync_ns=52.62 async_front_preload_ns=11.82 async_drain_preload_ns=52.27 sync_minus_format_ns=26.39 serial_queue_overhead_ns=11.47

CONFIG tool=bench_backend_breakdown messages=100000 rounds=7 capacity=64MB policy=Block cxx=202302 compiler=16.2.1 20261122
BREAKDOWN line=format_stack_int messages=100000 rounds=7 cold_ns=55.71 median_ns=55.00 p99_ns=55.12 max_ns=55.12 samples=7 checksum=12888890
BREAKDOWN line=sync_minimal_null_int messages=100000 rounds=7 init_ms=0.004 cold_ns=88.26 median_ns=77.48 p99_ns=88.54 max_ns=88.54 samples=7 teardown_ms=0.001 delivered_ok=1
BREAKDOWN line=async_preloaded_int messages=100000 rounds=7 init_ms=0.082 cold_front_ns=196.72 cold_drain_ns=89.38 front_median_ns=17.75 front_p99_ns=17.94 front_max_ns=17.94 drain_median_ns=84.19 drain_p99_ns=91.93 drain_max_ns=91.93 teardown_ms=7.382 flushes=1 delivered_ok=1
DERIVED format_ns=55.00 sync_ns=77.48 async_front_preload_ns=17.75 async_drain_preload_ns=84.19 sync_minus_format_ns=22.48 serial_queue_overhead_ns=24.47
```

## 9. 完整原始 06 输出

完整 RAW/SYNC/ASYNC/BACKEND/MULTI_TP/LAT 行见：

- `/tmp/ink_log_step04/final_run1_06.txt`（46 行，Run1）
- `/tmp/ink_log_step04/final_run2_06.txt`（46 行，Run2）

两次均无 `delivered_ok=0`，所有 `MULTI_TP`/`LAT`/`ASYNC`/`BACKEND`/`SYNC` 场景交付校验通过；表格中的关键数值均逐字段取自上述原始输出的 `median`/`p99`/`max`/`throughput_mmsg_s` 等字段。
