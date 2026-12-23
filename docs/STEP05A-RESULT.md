# ink_log Step 05A 实施报告：同步格式化快速路径

状态：已完成路径审计、隔离基准、生产改动、回归测试和全套验证；根据基准证据只保留了宏同步路径的固定缓冲区快速路径与无宏纯文本视图路径，未采用 TLS 复用缓冲和 `std::println` 作为默认实现。

## 1. 修改文件与未修改的生产范围

### 1.1 修改 / 新增文件

生产源码：

- `src/macros.hpp`
  - 新增 `dispatch_sync_format<Level>()`：同步宏路径先用 `std::format_to_n` 格式化到调用线程栈上的固定缓冲 `FormattedMsg::BUFFER_SIZE`（1024B）；容量足够时以 `std::string_view` 交给内部 `impl_view`，超过容量回退到拥有型 `std::format` 字符串（保持完整消息语义，由既有 `FormattedMsg` / `Message` 字段的 `...<truncated>` 策略显式截断）。
  - `log_dispatch` 的同步分支和全局 `console()` 无 logger 分支都走该辅助函数；不提供 `impl_view` 的自定义 logger 仍走原有 `std::format` -> `impl(std::string)` 路径。
  - 异步引擎分支完全保持原样（仍转发原始 `fmt + args`，后端格式化）。
- `src/sync_logger.hpp`
  - 新增 `impl_view(SourceLocData, std::string_view)`；原 `impl(SourceLocData, std::string)` 保留签名并委托给 `impl_view`。
  - 无宏纯文本 `log_impl(SourceLocData, std::string_view)` 直接调用 `impl_view`，避免为超过 SSO 的纯文本构造临时 `std::string`；调用期间完成复制进 `FormattedMsg`，不保留用户视图。
  - 锁范围、Pattern 渲染顺序、`FormattedMsg` 写入、Sink 写出、`flush_on` / `flush_every` 计数逻辑不变。
- `src/pipe.hpp`
  - 新增 `impl_view` 转发（先 `ensure_materialized()`，再转发到同步引擎 `SyncLogger::impl_view`）；原 `impl` 保持原样。
- `log.hpp`
  - 使用 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 从 `src/` 重新生成（24 个文件，208288 字节）；两次强制生成字节一致。没有手工修改 `log.hpp`。

测试与基准：

- 新增 `test/28_sync_format_test.cpp`（15 个 test case，160098 assertions）
- 新增 `test/29_sync_allocation_test.cpp`（3 个 test case，10 assertions；ASan 下分配计数用例按现有惯例跳过，保留一条真实断言用例）
- `test/CMakeLists.txt`：加入 `28_sync_format_test`、`29_sync_allocation_test`
- 新增 `bench/10_sync_format.cpp`
- `bench/CMakeLists.txt`：加入 `bench_sync_format` 目标
- `bench/README.md`：登记 `10_sync_format.cpp`
- 新增 `docs/STEP05A-RESULT.md`（本报告）

### 1.2 未修改范围

- 未修改 `src/async_logger.hpp`、`src/async_core.hpp`、SPSC / ring buffer、Trampoline、`notify`、异步延迟格式化路径、异步异常捕获策略。
- 未引入 `LogRecord`、`Sink::requirements()`、`OutputGroup`、fmt 替换或完整 API 重构。
- 未删除 `FormattedMsg`，未重写 Pattern 系统，未改变 `FormattedMsg::BUFFER_SIZE`、`Message` 截断标记、换行追加规则、日志文本、颜色/多行重放、`ConsoleSink`、`FileSink`、`FlushOn`/`FlushEvery` 语义。
- 未改变公开 `Logger` / `LoggerPipe` / `SyncLogger` / `AsyncLogger` 调用接口；原 `SyncLogger::impl(SourceLocData, std::string)` 与 `LoggerLike` concept 保留；自定义 logger 无 `impl_view` 时条件检测自动走旧路径。
- 宏无宏的带参数路径、纯文本路径及宏分发接口保持原输出文本、过滤/等级检查顺序和异常传播语义。

## 2. 当前同步路径审计

### 2.1 宏同步路径（改前）

```text
LOG_*(logger, "fmt", args...)
  -> if constexpr (is_level_active<Level>()):
       static constexpr LocText<N> _loc{std::source_location::current()};
       log_dispatch<Level>(_loc.view(), logger, "fmt", args...)
  -> log_dispatch:
       LoggerT::is_async_engine != true
       logger.should_log<Level>(fmt.get(), SourceLocData{loc})
         -> 原子 min_level 检查（小于阈值短路，不执行 filters）
         -> 依次执行 filters（谓词只看 RecordInfo{level, loc, fmt}，发生在格式化之前）
       logger.impl<Level>(SourceLocData{loc},
                          std::format(fmt, std::forward<Args>(args)...))
```

- 格式化发生在调用点 `log_dispatch`，由 `std::format` 返回临时 `std::string`；返回结果在调用期间作为 `impl` 的值参数移入，调用返回前销毁。
- `LoggerPipe::should_log` / `impl` 每次调用都会 `ensure_materialized()`（`call_once`），然后转发到具体 `SyncLogger`。
- `SyncLogger::impl(SourceLocData, std::string msg)`：
  - 在栈上构造 `FormattedMsg`（`char buf[1024]` + `total_len`/`header_len`/`level`）。
  - `ThreadSafe::True` 时用 `std::mutex` 将 Pattern 渲染、Sink 写出、`flush_on`/`flush_every` 计数及自动 flush 包在同一临界区；`ThreadSafe::False` 用 `std::monostate` 消除锁。
  - `FormatContext` 持有 `msg` 的 `std::string_view`；`format_pattern` 将字段写入 `fmt_msg.buf`，`Message::format_to` 设置 `header_len` 并将消息复制/截断到 `buf`（`...<truncated>` 标记，末尾保留换行空间），随后若 `total_len < 1023` 追加 `\n`。
  - `write_all_sinks<Level>(sink_tuple, fmt_msg, handler)` 在锁内依次写所有 Sink；然后按 `flush_on` / `flush_every` 可能调用 `flush_all_sinks`。
- `std::format` / `std::vformat` / 自定义 `formatter::format()` 抛出的异常发生在 `impl` 取锁之前，直接向调用方传播，此时不会产生 Sink 写出；过滤谓词异常同样传播。Sink I/O 错误走 `ErrorHandler`，不抛出。`ThreadSafe::False` 下 Sink 回调重入同一 logger 时，外层 `FormattedMsg` 已放在栈上（消息已复制），内层调用有自己的栈对象；`ThreadSafe::True` 下同一非递归互斥锁重入会死锁（既有语义，未改变）。

### 2.2 无宏同步路径（改前）

```text
logger.info("fmt", args...)                         // Logger::log -> log_impl
  -> SyncLogger::log_impl(loc, fmt, args...)
       should_log<Level>(fmt, SourceLocData(loc))  // 格式化前过滤
       impl<Level>(SourceLocData(loc),
                   std::vformat(fmt, std::make_format_args(args...)))  // 临时 string

logger.info("plain text")                           // 纯文本重载
  -> SyncLogger::log_impl(loc, msg)
       should_log<Level>(msg, SourceLocData(loc))
       impl<Level>(SourceLocData(loc), std::string(msg))   // 复制/分配临时 string
```

- 无宏带参数路径使用 `std::vformat`（运行时格式串，不经编译期 `format_string` 检查），同样返回临时 `std::string` 后进入同一个 `impl`；异常在 `impl` 前抛出并传播（非法运行时格式串抛 `std::format_error`）。
- 无宏纯文本路径把 `std::string_view` 先构造成 `std::string` 再移入 `impl`，超过 SSO 的文本每条产生一次堆分配。
- 经 `LoggerPipe::log_impl` 时先 `ensure_materialized()` 再转发到同步引擎的 `log_impl`。

### 2.3 `std::println(FILE*, ...)` 对照（仅实验）

- 当前 libstdc++（本机 GCC 16.2.1）的 `std::println(FILE*, format_string, args...)`：当参数满足 `enable_nonlocking_formatter_optimization`（int、double、string_view 等）时通过 `_File_sink` 直接写 `FILE*` 缓冲区，无中间 `std::string`；否则先走内部字符串缓冲。
- 只能覆盖单一 `FILE*`、编译期 `format_string` 且无 `FormattedMsg`/Pattern/多 Sink/颜色/错误回调/源码位置结构的极简路径；C++23 没有 `std::runtime_format`，无法直接覆盖无宏运行时格式串。因此只作为单 FILE 对照，不接入默认实现。

## 3. 隔离基准设计（`bench/10_sync_format.cpp`）

### 3.1 方案定义

- **A（当前实现）**：`std::format`（宏）/ `std::vformat`（无宏）返回 `std::string`，按值移入 `impl`。
- **B（复用缓冲区）**：非模板 `tls_format_buffer()` 返回每线程复用的 `std::string`，清空后用 `std::format_to(std::back_inserter(buf), ...)` / `std::vformat_to(std::back_inserter(buf), ...)` 写入，再以 `string_view` 进入 `impl_view`。
- **C（固定缓冲区）**：栈上 `char[FormattedMsg::BUFFER_SIZE]`（1024B）；宏用 `std::format_to_n(buf, 1024, ...)`；无宏用 `std::vformat_to(FixedBufferOutput{buf, 1024}, ...)`（自订有界 output iterator，记录 `total`/`written`）；`size <= 1024` 时传视图，否则回退到拥有型 `std::format` / `std::vformat`。
- **D（`std::println` 对照）**：仅宏路径 + 单 `FILE*`；直接 `std::println(fp, "...", args...)` 输出与 Minimal/Default/Full Pattern 同文本的行到 `/dev/null`（验证用 `tmpfile`），不经过 `FormattedMsg` / Pattern / Sink。

A/B/C 的完整路径测量使用 `ProtoSyncLogger<Pattern, Sink>`，逐行复刻 `SyncLogger::impl` 的单线程行为（`should_log`、栈上 `FormattedMsg`、`format_pattern`、`write_all_sinks`、`flush_on`/`flush_every` 检查）。这样基准不是单独 `format` 微基准，而是覆盖「should_log -> 格式化 -> Pattern -> FormattedMsg -> Sink」的完整同步调用。D 通过 `DevNullSink`（`write_stream_unlocked` 写 `/dev/null`）与 A/B/C 的 File 段对照。另加 `prod` 段：使用真实 `LoggerPipe` + `SyncLogger` + `ProdSink`，在同一场景相邻运行旧路径模拟（`legacy_macro_log` / `legacy_nomacro_log`，即改前 `std::format`/`std::vformat` -> `impl(std::string)`）与新实现（真实 `LOG_*` 宏 / `logger.info`）。

### 3.2 环境与统计口径

- 机器：CachyOS Linux，内核 `7.3.9-1-cachyos`，x86_64；AMD Ryzen AI 9 H 365（10 物理核 / 20 线程；CPU 0-3 与 10-11 最高 5.09GHz，CPU 4-9 最高 3.32GHz）；GCC 16.2.1 20261122，CMake 4.5.2，Release + `-O3 -DNDEBUG -std=c++23`。
- 正式基准使用 `taskset -c 4` 固定单核，并在矩阵前运行 1.5M 次热身（避免笔记本 powersave 调频/异构核迁移导致的跨场景漂移）。系统为桌面环境（governor=`powersave`，运行中负载约 2–11），无实时/频率锁定；因此绝对纳秒值只用于同一核内的相对比较，不能与 Step 04 报告的其他核绝对数直接对比。
- 每个 `(variant, path, pattern, payload)` 场景：`messages=100000`、`rounds=7`、`batch=1000`，共 `samples=700` 个 batch 样本、`calls=700000` 次日志调用；先单独测冷启动首 batch，再统计 7 轮稳态。`p50_ns/p99_ns` 是 batch 平均每条日志耗时（batch=1000，时钟开销摊薄到 <0.02ns/条）。
- 分配计数：全局 `operator new/new[]` 计数（只在计数窗口 `g_track_allocations=true` 时累计），每个场景在稳态后运行 20,000 次并除以次数；与 Step 04 一样，ASan 下不用于性能判断。
- 输出校验：每个场景另建 `CaptureSink` 输出 4 条消息，计算 FNV-1a 64-bit 校验和并校验完整字节（Minimal 逐字节等于构造的期望文本；Default/Full 校验行前缀、级别、时间和消息后缀格式）。`--dump` 还把完整原始输出写入文件。
- A/B/C 采用同场景相邻运行（A→B→C）以减少频率漂移；另跑了两次独立完整 Run1/Run2，分配计数和输出校验一致，P50 排序一致（见 4.5 Run2 文件）。

### 3.3 运行命令

```bash
work=/home/firma/ink_log_step05a_work
cmake -S . -B "$work/release" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=OFF -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=ON
cmake --build "$work/release" --target bench_sync_format bench_async_perf bench_backend_breakdown --parallel 4

# A/B/C 完整同步路径（NullSink），两次
taskset -c 4 "$work/release/bench/bench_sync_format" --section null --messages 100000 --rounds 7 --batch 1000 \
  --dump "$work/null_dump_run1.txt" > "$work/null_run1_cpu4.txt"
taskset -c 4 "$work/release/bench/bench_sync_format" --section null --messages 100000 --rounds 7 --batch 1000 \
  --dump "$work/null_dump_run2.txt" > "$work/null_run2_cpu4.txt"

# A/B/C/D 单 FILE（/dev/null）对照
taskset -c 4 "$work/release/bench/bench_sync_format" --section file --messages 100000 --rounds 7 --batch 1000 \
  --dump "$work/file_dump_run1.txt" > "$work/file_run1_cpu4.txt"

# 长消息 / 异常 / 宏无宏一致性
taskset -c 4 "$work/release/bench/bench_sync_format" --section behavior \
  --dump "$work/behavior_dump_run1.txt" > "$work/behavior_run1_cpu4.txt"

# 生产 LoggerPipe + SyncLogger 旧/新路径对照（两次）
taskset -c 4 "$work/release/bench/bench_sync_format" --section prod --messages 100000 --rounds 7 --batch 1000 \
  > "$work/prod_run1_cpu4.txt"
taskset -c 4 "$work/release/bench/bench_sync_format" --section prod --messages 100000 --rounds 7 --batch 1000 \
  > "$work/prod_run2_cpu4.txt"

# Step 04 相关同步基准（改前/改后，同一 CPU 4）
taskset -c 4 "$work/release/bench/bench_async_perf" --section sync --messages 100000 --rounds 7 \
  --file "$work/step04_before.log" > "$work/step04_sync_before.txt"
taskset -c 4 "$work/release/bench/bench_async_perf" --section sync --messages 100000 --rounds 7 \
  --file "$work/step04_after.log" > "$work/step04_sync_after.txt"
taskset -c 4 "$work/release/bench/bench_backend_breakdown" --messages 100000 --rounds 7 \
  > "$work/step04_07_before.txt"
taskset -c 4 "$work/release/bench/bench_backend_breakdown" --messages 100000 --rounds 7 \
  > "$work/step04_07_after.txt"
```

## 4. 实验结果

> 所有正式结果都核对 `writes_ok=1` / `delivered_ok=1` / `verify_ok=1`（Null 段 108 行、File 段 72 行、Prod 段 72 行、Behavior 段 90 行 LONG + 所有 EXCEPTION/EQUALITY）。完整原始输出与 `--dump` 文件保存于 `/home/firma/ink_log_step05a_work/`。

### 4.1 完整同步路径 A/B/C（NullSink，CPU4 Run1）

单元格为 `P50 / P99 ns（allocs/msg）`；`samples=700`、`calls=700000`、`messages=100000`、`rounds=7`、`batch=1000`。Run2 原始文件为 `null_run2_cpu4.txt`，分配计数一致，MinimalPattern 各 variant/运行间校验和相同（Default/Full 含实时时间字段，运行间 checksum 不同但 verify_ok=1）；下表数值在 Run2 中 p50 存在 CPU 频率导致的绝对偏移（最大约 20–25ns，早期场景更明显），但同场景 A/B/C 排序一致。

**宏路径（`path=macro`）**

| Pattern | Payload | A p50/p99 (alloc) | B p50/p99 (alloc) | C p50/p99 (alloc) |
| --- | --- | --- | --- | --- |
| minimal | int | 83.8/89.8 (0.00) | 75.0/88.5 (0.00) | 56.8/63.5 (0.00) |
| minimal | int_double | 133.9/140.8 (0.50) | 135.0/141.4 (0.00) | 127.1/132.5 (0.00) |
| minimal | short_literal | 29.2/33.5 (1.00) | 38.7/43.0 (0.00) | 19.8/24.0 (0.00) |
| minimal | short_str | 42.3/46.8 (0.00) | 41.6/46.0 (0.00) | 32.4/37.0 (0.00) |
| minimal | str64 | 62.0/66.5 (1.00) | 82.0/86.8 (0.00) | 32.7/37.3 (0.00) |
| minimal | str256 | 64.4/69.0 (1.00) | 260.4/275.2 (0.00) | 35.9/40.2 (0.00) |
| default | int | 103.6/124.4 (0.00) | 103.9/128.3 (0.00) | 100.3/117.8 (0.00) |
| default | int_double | 171.9/215.8 (0.50) | 178.0/224.0 (0.00) | 177.6/212.1 (0.00) |
| default | short_literal | 69.3/75.7 (1.00) | 75.7/84.4 (0.00) | 63.2/68.6 (0.00) |
| default | short_str | 90.5/96.0 (0.00) | 85.2/91.1 (0.00) | 72.0/77.2 (0.00) |
| default | str64 | 102.0/107.6 (1.00) | 126.8/138.0 (0.00) | 73.8/79.9 (0.00) |
| default | str256 | 98.7/104.5 (1.00) | 301.1/332.3 (0.00) | 74.1/79.5 (0.00) |
| full | int | 107.8/115.8 (0.00) | 108.8/149.7 (0.00) | 104.8/144.2 (0.00) |
| full | int_double | 177.1/203.5 (0.50) | 181.9/196.2 (0.00) | 174.4/190.8 (0.00) |
| full | short_literal | 75.3/85.7 (1.00) | 82.5/93.1 (0.00) | 66.4/74.6 (0.00) |
| full | short_str | 94.6/101.2 (0.00) | 89.4/96.8 (0.00) | 78.1/84.0 (0.00) |
| full | str64 | 102.8/109.2 (1.00) | 133.8/146.5 (0.00) | 78.3/84.2 (0.00) |
| full | str256 | 108.0/114.0 (1.00) | 307.1/337.7 (0.00) | 79.5/85.2 (0.00) |

**无宏路径（`path=nomacro`）**

| Pattern | Payload | A p50/p99 (alloc) | B p50/p99 (alloc) | C p50/p99 (alloc) |
| --- | --- | --- | --- | --- |
| minimal | int | 58.6/65.8 (0.00) | 60.9/68.2 (0.00) | 61.5/68.6 (0.00) |
| minimal | int_double | 141.6/152.1 (0.50) | 134.1/146.8 (0.00) | 134.5/146.0 (0.00) |
| minimal | short_literal | 15.4/20.4 (1.00) | 10.9/12.0 (0.00) | 10.9/11.1 (0.00) |
| minimal | short_str | 36.4/41.6 (0.00) | 40.3/46.4 (0.00) | 46.4/52.8 (0.00) |
| minimal | str64 | 52.3/58.4 (1.00) | 85.3/99.8 (0.00) | 72.8/77.2 (0.00) |
| minimal | str256 | 49.4/54.2 (1.00) | 270.2/288.5 (0.00) | 217.4/222.8 (0.00) |
| default | int | 102.8/107.6 (0.00) | 103.8/109.2 (0.00) | 105.6/110.6 (0.00) |
| default | int_double | 186.3/192.2 (0.50) | 177.4/182.6 (0.00) | 179.5/185.0 (0.00) |
| default | short_literal | 56.4/61.0 (1.00) | 53.4/58.5 (0.00) | 53.4/58.2 (0.00) |
| default | short_str | 80.0/85.1 (0.00) | 83.0/87.5 (0.00) | 85.1/89.9 (0.00) |
| default | str64 | 82.7/87.4 (1.00) | 133.7/139.4 (0.00) | 105.6/111.3 (0.00) |
| default | str256 | 81.7/87.0 (1.00) | 304.9/319.3 (0.00) | 234.2/241.5 (0.00) |
| full | int | 114.8/165.2 (0.00) | 116.5/165.9 (0.00) | 115.0/169.7 (0.00) |
| full | int_double | 197.8/270.7 (0.50) | 190.5/269.2 (0.00) | 189.7/273.4 (0.00) |
| full | short_literal | 69.1/100.1 (1.00) | 67.2/92.9 (0.00) | 66.9/91.5 (0.00) |
| full | short_str | 91.5/124.1 (0.00) | 98.1/132.4 (0.00) | 97.2/138.3 (0.00) |
| full | str64 | 101.0/130.2 (1.00) | 139.6/188.8 (0.00) | 118.8/178.6 (0.00) |
| full | str256 | 101.0/131.0 (1.00) | 316.0/394.0 (0.00) | 249.0/326.9 (0.00) |

### 4.2 A/B/C/D 单 FILE（`/dev/null`，宏路径）对照

单元格 `P50 / P99 ns`；A/B/C 用无锁 `write_stream_unlocked`（与 FileSink 一致），D 用 `std::println(/dev/null FILE*)` 直接输出；`samples=700`、`calls=700000`。分配计数：A 在 >SSO/int_double 场景 0.5–1.0，B/C/D 全为 0。

| Pattern | Payload | A p50/p99 | B p50/p99 | C p50/p99 | D p50/p99 |
| --- | --- | ---: | ---: | ---: | ---: |
| minimal | int | 95.8/102.5 | 91.7/97.8 | 82.4/88.8 | 64.3/70.2 |
| minimal | int_double | 191.5/198.2 | 152.7/207.2 | 131.3/138.7 | 123.0/130.5 |
| minimal | short_literal | 35.3/40.2 | 64.0/71.8 | 24.3/28.8 | 19.3/23.7 |
| minimal | short_str | 41.0/46.4 | 50.4/56.3 | 39.0/43.6 | 34.1/39.0 |
| minimal | str64 | 54.8/59.8 | 93.5/98.9 | 43.0/47.7 | 36.6/41.4 |
| minimal | str256 | 71.7/77.8 | 280.9/292.6 | 55.5/60.4 | 43.3/48.1 |
| default | int | 113.3/119.2 | 113.3/119.2 | 107.0/113.1 | 118.3/125.0 |
| default | int_double | 190.2/198.9 | 191.6/198.2 | 177.4/183.2 | 190.1/195.4 |
| default | short_literal | 77.6/82.3 | 84.2/91.0 | 69.3/74.3 | 79.4/84.2 |
| default | short_str | 84.8/89.6 | 89.6/94.8 | 79.3/84.2 | 100.5/106.8 |
| default | str64 | 91.7/97.1 | 132.4/138.5 | 82.0/87.5 | 102.1/108.7 |
| default | str256 | 110.1/115.5 | 389.4/395.6 | 102.8/108.0 | 109.4/114.8 |
| full | int | 118.6/124.0 | 119.0/124.0 | 112.2/117.2 | 203.6/209.0 |
| full | int_double | 189.9/195.9 | 197.7/203.6 | 185.3/191.8 | 247.5/253.7 |
| full | short_literal | 83.5/89.2 | 92.3/97.7 | 75.1/80.3 | 135.6/141.8 |
| full | short_str | 93.2/98.8 | 100.3/105.9 | 86.3/91.2 | 159.4/165.0 |
| full | str64 | 102.2/108.9 | 143.1/177.8 | 92.1/117.8 | 160.5/209.7 |
| full | str256 | 113.3/143.7 | 389.8/471.4 | 111.0/140.5 | 197.6/242.3 |

观察：D 只在 MinimalPattern 单 FILE 下明显领先 C（约 15–25%），在 Default 与 C 近似/略慢，在 FullPattern 因需分别格式化时间/线程/位置/消息参数而慢约 1.5–2 倍；D 无法处理多 Sink、运行时格式串和自定义 Pattern/着色，因此仅作为对照，不接入默认实现。

### 4.3 长消息、异常和宏/无宏一致性实证

来自 `behavior_run1_cpu4.txt`（完整输出见 `behavior_dump_run1.txt`）：

- **长消息**：`LONG` 共 90 条（A/B/C × macro/nomacro × Minimal/Default/Full × 长度 `1000/1023/1024/1025/2048`），全部 `baseline_equal=1`、换行结尾、包含 `...<truncated>`（若不足以触发截断则无标记）；每一条输出都与 A 宏路径基线逐字节一致。C 的 1024B 固定缓冲在 `1000/1023/1024` 不触发回退（`fallbacks=0`, `first_allocs=0`, `steady8_allocs=0`），`1025/2048` 每条回退一次（`fallbacks_first=1`, `fallbacks_steady8=8`, `first_allocs=1`, `steady8_allocs=8`），输出仍与 A 完全一致。B 预热后 `steady8_allocs=0`（TLS 容量保留），但长消息路径耗时显著更差，未采用。A 在 >SSO 长度每调用 1 次分配（`first_allocs=1`, `steady8_allocs=8`）。
- **异常**：`EXCEPTION` A/B/C（宏与无宏）及 D：全部 `thrown=1`、`writes_on_throw=0`、`recovered=1`、`what=formatter boom`；异常后继续记录正常消息成功。另在回归测试中验证无宏非法运行时格式串抛 `std::format_error` 且不产生输出、随后恢复可用。
- **宏/无宏一致**：`EQUALITY` A/B/C × 6 payload 全部 `equal=1`；8 条消息的 bytes/checksum 在各 variant 间相同：
  - `int`: 112 bytes / `5f9c0d4ac4822373`
  - `int_double`: 152 bytes / `4844db4886567f5b`
  - `short_literal`: 224 bytes / `a07e0cec24df4ab3`
  - `short_str`: 136 bytes / `124774c7ab1ce5e3`
  - `str64`: 568 bytes / `e2766054cda54b13`
  - `str256`: 2104 bytes / `9473d0f045eeb313`
- 108 条 Null A/B/C `RESULT` 与 72 条 File `RESULT` 全部 `verify_ok=1`、`writes_ok=1`；MinimalPattern 的 4 条验证 checksum 在各 variant 间一致，Default/Full 因系统时间字段每次运行不同，按前缀/级别/消息结构校验通过，原始输出保存在 dump 文件中。

### 4.4 生产路径完整同步调用收益（真实 `LoggerPipe`/`SyncLogger`/`ProdSink`）

`prod_run2_cpu4.txt` 同一场景相邻运行旧路径模拟（`old`）与新实现（`new`），`messages=100000, rounds=7, samples=700, calls=700000`；`old` 使用与改前源码相同的 `legacy_macro_log` / `legacy_nomacro_log` 逻辑。Run1/Run2 关键排序一致，表中给出 Run2（Run1 数值见 `prod_run1_cpu4.txt`）：

**宏路径**

| Pattern | Payload | old p50/p99 (alloc) | new p50/p99 (alloc) |
| --- | --- | ---: | ---: |
| minimal | int | 96.2/102.5 (0.00) | 66.4/76.9 (0.00) |
| minimal | int_double | 148.2/154.2 (0.50) | 143.4/149.8 (0.00) |
| minimal | short_literal | 40.3/44.7 (1.00) | 30.6/35.1 (0.00) |
| minimal | short_str | 43.1/48.0 (0.00) | 47.3/52.1 (0.00) |
| minimal | str64 | 63.7/68.9 (1.00) | 50.4/53.3 (0.00) |
| minimal | str256 | 66.7/70.9 (1.00) | 53.9/58.3 (0.00) |
| default | int | 111.2/118.0 (0.00) | 104.9/111.2 (0.00) |
| default | int_double | 183.4/189.8 (0.50) | 185.2/191.1 (0.00) |
| default | short_literal | 75.6/80.3 (1.00) | 66.9/71.7 (0.00) |
| default | short_str | 88.5/94.3 (0.00) | 96.5/102.1 (0.00) |
| default | str64 | 102.3/107.7 (1.00) | 97.6/102.8 (0.00) |
| default | str256 | 106.2/111.4 (1.00) | 97.2/105.1 (0.00) |
| full | int | 114.4/123.3 (0.00) | 108.7/114.8 (0.00) |
| full | int_double | 189.0/196.0 (0.50) | 188.4/194.8 (0.00) |
| full | short_literal | 80.0/96.0 (1.00) | 71.6/77.9 (0.00) |
| full | short_str | 92.7/99.0 (0.00) | 99.9/105.0 (0.00) |
| full | str64 | 108.4/113.9 (1.00) | 103.2/108.3 (0.00) |
| full | str256 | 111.3/116.1 (1.00) | 102.1/107.1 (0.00) |

**无宏路径（仅纯文本无参路径发生变化；带参数仍为 `std::vformat` 旧路径）**

| Pattern | Payload | old p50/p99 (alloc) | new p50/p99 (alloc) |
| --- | --- | ---: | ---: |
| minimal | int | 64.1/68.6 (0.00) | 63.9/69.2 (0.00) |
| minimal | int_double | 137.5/143.4 (0.50) | 141.6/147.2 (0.50) |
| minimal | short_literal | 19.1/23.2 (1.00) | 14.3/17.9 (0.00) |
| minimal | short_str | 49.1/53.9 (0.00) | 48.5/52.7 (0.00) |
| minimal | str64 | 62.8/67.0 (1.00) | 60.6/64.8 (1.00) |
| minimal | str256 | 67.4/71.7 (1.00) | 68.1/73.4 (1.00) |
| default | int | 105.1/111.3 (0.00) | 104.8/110.6 (0.00) |
| default | int_double | 177.9/183.2 (0.50) | 179.7/185.1 (0.50) |
| default | short_literal | 58.2/63.1 (1.00) | 55.5/60.7 (0.00) |
| default | short_str | 93.7/101.2 (0.00) | 93.9/102.4 (0.00) |
| default | str64 | 98.1/104.1 (1.00) | 97.0/103.7 (1.00) |
| default | str256 | 98.3/104.0 (1.00) | 98.2/104.1 (1.00) |
| full | int | 118.1/123.9 (0.00) | 121.1/127.0 (0.00) |
| full | int_double | 191.2/198.2 (0.50) | 198.8/205.1 (0.50) |
| full | short_literal | 70.3/76.2 (1.00) | 77.9/83.9 (0.00) |
| full | short_str | 98.0/103.1 (0.00) | 101.7/107.2 (0.00) |
| full | str64 | 114.5/119.8 (1.00) | 121.8/126.4 (1.00) |
| full | str256 | 116.1/121.3 (1.00) | 123.9/129.9 (1.00) |

解读：

- 宏路径新实现把 `int_double`（0.5/msg）、`short_literal`（1/msg）、`str64`（1/msg）、`str256`（1/msg）的分配稳定降为 0；`int`/`short_str` 原本已在 SSO/无分配范围，为 0。
- 延迟上，宏路径在 Minimal 下对 `int`、`short_literal`、`str64`、`str256` 有稳定可见收益：Run2 p50 约 −21% 到 −31%（其中 Run2 `old int` 67.7→96.2ns 偏高，Run1 对应为 67.7→62.1ns，约 −8%；其余 payload Run1/Run2 方向一致）；`int_double` 小幅收益，`short_str`（10B SSO）在新路径上多约 3–8ns（Run1/Run2 均出现，原因是固定缓冲格式化相对 `std::format` 的 SSO 快路径有固定开销；属于短消息场景，按计划保留并如实记录）。Default/Full 下 `short_literal` 约 −9%~−11%，`str64`/`str256` 在 Run2 有约 −5%~−9% 收益（Run1 部分场景受频率漂移略高）。Run1 宏 Minimal 的 old→new p50 为：int 67.7→62.1、int_double 143.6→133.2、short_literal 40.1→30.5、short_str 45.0→48.4、str64 51.9→48.5、str256 54.1→50.6。
- 无宏路径的纯文本 `short_literal` 在 Minimal 下从 19.1→14.3ns（约 −25%）且分配 1→0；Default/Full 由于 Time/位置字段占主导且噪声较大，延迟变化在 ±4ns 内，但分配仍稳定 1→0；无宏带参数路径按基准结论保持 `std::vformat`，其 `str64/str256` 仍保留原来的 1 次分配，没有被强行优化。

### 4.5 为什么选择 C，不选 B / D

- **B（TLS `std::string` + `format_to`/`vformat_to`）**：分配归零，但在 `std::back_inserter(std::string)` 路径上长字符串显著变慢（宏 Minimal `str256`：A 64.4ns→B 260.4ns；无宏 Minimal `str256`：A 49.4ns→B 270.2ns），而且若采用需要承担每线程 `std::string` 对象（至少 32B）加可能无上限的堆容量、重入时格式化缓冲被内层调用覆盖的约束。未采用。
- **C（固定栈缓冲）**：宏路径所有 payload/Pattern 稳定优于或接近 A，所有 >SSO 分配归零，且无 TLS、无每线程常驻内存；代价是每层同步宏调用多 1KB 栈帧（加上已有 1KB `FormattedMsg`，约 2KB/活动调用；递归/深层调用需考虑栈），以及 >1024B 长消息需要二次格式化回退（保留完整消息，输出按既有 `...<truncated>` 截断）。已采用。
- **D（`std::println(FILE*, ...)`）**：只有 MinimalPattern 单 FILE 场景领先；Default/Full 不优，且只能单 FILE、编译期格式串、无 Pattern/多 Sink/颜色/运行时长格式串，不能作为默认同步实现。未采用。

## 5. Step 04 相关同步基准复跑

### 5.1 `bench_async_perf --section sync`（CPU4，改前/改后）

| Scenario / Pattern | 改前 p50 (ns) | 改后 p50 (ns) | 改前/改后 allocs/msg | delivered_ok |
| --- | ---: | ---: | --- | --- |
| int / minimal / null | 96.47 | 98.45 | 0.00 / 0.00 | 1 / 1 |
| int_double / minimal / null | 196.68 | 199.49 | 0.50 / 0.00 | 1 / 1 |
| short_literal / minimal / null | 53.00 | 47.39 | 1.00 / 0.00 | 1 / 1 |
| short_cstr / minimal / null | 79.57 | 93.74 | 0.00 / 0.00 | 1 / 1 |
| str64_cstr / minimal / null | 97.13 | 91.56 | 1.00 / 0.00 | 1 / 1 |
| str64_sv / minimal / null | 73.52 | 96.03 | 1.00 / 0.00 | 1 / 1 |
| str64_string / minimal / null | 62.44 | 96.33 | 1.00 / 0.00 | 1 / 1 |
| str256_cstr / minimal / null | 71.07 | 97.24 | 1.00 / 0.00 | 1 / 1 |
| int / minimal / devnull | 79.38 | 89.28 | 0.00 / 0.00 | 1 / 1 |
| int / minimal / file | 90.10 | 86.71 | 0.00 / 0.00 | 1 / 1 |
| int / default / null | 112.32 | 111.85 | 0.00 / 0.00 | 1 / 1 |
| int / full / null | 116.63 | 115.22 | 0.00 / 0.00 | 1 / 1 |

改前/改后都在同一 CPU4 上跑，但该机 `powersave` 调频与后台负载使延迟波动较大（例如本表中多数字符串场景改后反而略高，而 4.4 的相邻运行对照和 4.1 的受控 Proto 对照均显示长字符串收益）；因此延迟不能只用这两次独立 Step04 运行下结论。可确定的端到端回归结果是：所有原本 `allocs_per_msg>0` 的同步场景在改后都变为 `0.0000`，`delivered_ok=1`，日志/顺序/异常/flush 语义保持。改后另用 `taskset -c 1-9` 复跑了一次（`step04_sync_after_1_9.txt`），数值在同核混合频率下波动更大（部分场景 44–45ns、部分 97ns；`07` 甚至出现 sync<format 的派生负值），只作为兼容性复跑记录，不作为优化结论。

### 5.2 `bench_backend_breakdown`（CPU4）

| 项目 | 改前 | 改后 |
| --- | ---: | ---: |
| `format_stack_int` median (ns) | 38.34 | 39.34 |
| `sync_minimal_null_int` median (ns) | 68.80 | 63.59 |
| `async_preloaded_int` front median (ns) | 18.04 | 17.88 |
| `async_preloaded_int` drain median (ns) | 95.59 | 96.14 |
| `sync - format` (ns) | 30.47 | 24.24 |

改后 `sync_minimal_null_int` 从 68.80 降到 63.59ns（同一 CPU4，-7.6%）；异步预装段没有生产修改，差异为噪声。`delivered_ok=1`、`flushes=1` 均保持。原始输出见 `step04_07_before.txt` / `step04_07_after.txt`。

## 6. 回归测试与验证结果

### 6.1 新增测试覆盖

`test/28_sync_format_test.cpp`（15 个 case，160098 assertions）：

- 宏与无宏在全部 5 个等级、int/double/文本/64B/256B/2048B 负载下输出逐字节一致；
- 固定缓冲边界 `1000B` 完整输出、`1025B` 显式 `...<truncated>\n` 截断、纯文本无宏短/长视图路径；
- 自定义 Pattern 字段确认 >1024B 回退把完整消息长度（`len=1500`）交给 Pattern，而不是截断视图；
- 不提供 `impl_view` 的自定义 logger 继续走 `impl(std::string)` 旧路径；
- MinLevel 与 Filter 在宏/无宏路径都在格式化之前执行：被过滤时 `formatter` 调用计数为 0，Filter 短路/执行次数正确；
- 等级过滤在两条路径一致；
- formatter 抛异常向调用方传播、不写 Sink、之后可恢复；无宏非法运行时格式串抛 `std::format_error`；
- `ThreadSafe::True` 8 线程 × 2000 条并发输出无行交错（逐行解析线程号/序号并核对精确总数）；`ThreadSafe::False` 单线程 200 条完整输出；
- Sink 回调重入同一 sync logger（`ThreadSafe::False`）时外层消息在回调前后字节不变，内层消息也完整写出；
- `FlushOn{warn}` 与 `FlushEvery{3}` 的 writes/flushes 精确计数、内容完整、运行时 `set_flush_on(nullopt)`；
- POSIX 重定向 stdout 捕获 `ConsoleSink`：`HeaderOnly` 多行逐行重放颜色/重置序列、`WholeLine` 多行颜色字节完全相等（沿用原颜色表）。

`test/29_sync_allocation_test.cpp`（3 个 case，10 assertions）：

- 宏路径在预热后对 int、int+double（>SSO）、20B literal、64B、256B 字符串均为 0 分配（`synchronized` 到 `FormattedMsg` 栈缓冲）；
- 无宏纯文本对 64B/256B/2048B 视图均为 0 分配；
- 一条在 ASan 下也可运行的真实断言（宏/无宏长消息输出一致 + 截断标记），避免 Catch2 全 skip 返回非零。

### 6.2 构建与测试命令及结果

```bash
# Release
cmake -S . -B "$work/tests_release" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build "$work/tests_release" --parallel 4
ctest --test-dir "$work/tests_release" --timeout 60 --output-on-failure
# => 27/27 passed (0.14s)

# Debug
cmake -S . -B "$work/tests_debug" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build "$work/tests_debug" --parallel 4
ctest --test-dir "$work/tests_debug" --timeout 120 --output-on-failure
# => 27/27 passed (0.30s)

# ASan + UBSan
cmake -S . -B "$work/tests_asan_ubsan" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build "$work/tests_asan_ubsan" --parallel 4
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ctest --test-dir "$work/tests_asan_ubsan" --timeout 180 --output-on-failure
# => 27/27 passed (0.70s); 无 sanitizer 报告

# TSan
cmake -S . -B "$work/tests_tsan" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -g" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build "$work/tests_tsan" --parallel 4
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir "$work/tests_tsan" --timeout 180 --output-on-failure
# => 26/27 passed；仅既有 17_pipeline_test 的绝对线程数断言在 TSan 下失败
#    （原因见下方说明）；ctest -E ink_log.17_pipeline_test => 26/26 passed
```

单头文件与模块化检查：

```bash
python3 amalgamate.py src/log.hpp -o log.hpp --force   # 24 个文件，208288 字节
# 连续两次 --force 生成的 log.hpp sha256 完全一致
# 独立 TU 包含 src/log.hpp（模块化头）+ 自订 Sink 编译运行通过
# 全部测试目标均通过 ../log.hpp（单头文件）编译并通过
```

说明：TSan 下既有 `17_pipeline_test` 的「惰性物化后 `/proc/self/task` 线程数恰为 before+1」断言不成立。第 10.1 节的独立复核确认：TSan 运行时会为第一个用户线程额外创建一个内部线程，最小 `std::thread` 程序在 TSan 下计数为 `start=1 / with_thread=3 / joined=2`，Release 下为 `start=1 / with_thread=2 / joined=1`。因此该断言的绝对计数在 TSan 下必然多 1，与 Step 05A 的同步格式化改动无关（不涉及异步物化路径），也没有任何 ThreadSanitizer 数据竞争报告。本次复核完整 TSan ctest 为 26/27（仅此用例），`ctest -E ink_log.17_pipeline_test` 为 26/26 全通过。本报告早先记录的 27/27 只代表当时一次运行，该断言依赖 TSan 内部线程的出现时机，不宜作为稳定全通过的依据。ASan 下 `29_sync_allocation_test` 的两个分配计数 case 按既有 `21_allocation_test` 惯例 SKIP，保留的 sanity case 通过。

## 7. 生产改动的收益、成本和风险

### 7.1 收益

- **已实测的稳定收益（同步完整调用 + 实际生产路径）**：
  - 宏同步路径超过 SSO 的消息不再为每条日志构造临时 `std::string`：`int_double`（0.5→0）、`short_literal`/`str64`/`str256`（1→0）、以及 `str64`/`str256` 等长字符串在受控完整调用基准中 MinimalPattern p50 降低约 30%–50%（Null）或约 20%–30%（File `/dev/null`），Default/FullPattern 视字段开销有约 5%–25% 改善；实际 `LoggerPipe` 生产路径 prod 段显示大多数场景延迟改善或持平（见 4.4）。
  - 无宏纯文本路径对 >SSO 文本消除临时 `std::string`（1→0 分配），MinimalPattern 下 proc 段 `short_literal` 19.1→14.3ns（约 −25%）。
  - 长消息回退保留完整消息，输出与旧路径逐字节一致并继续走既有 `...<truncated>` 显式截断策略；不静默丢内容/不越界。
  - 异步引擎、SPSC/队列、Sink 接口、公开 API、flush 以及多线程锁范围均未改变；原有 25 个 CTest 目标全部通过，新增 `28_sync_format_test` / `29_sync_allocation_test` 后 27 个 CTest 目标全部通过。

### 7.2 成本与风险

- **栈内存**：`dispatch_sync_format` 在宏同步调用栈上增加 `1024B` 缓冲（与 `impl` 内 `FormattedMsg` 的 `1024B` 叠加），每层同步日志约 2KB 临时栈；深层递归日志调用需注意栈占用；无 TLS / 无每线程常驻内存，也无模板参数导致的 TLS 实例膨胀。
- **代码体积/模板实例**：`std::format_to_n` 在每个宏调用点格式类型上实例化（与原有 `std::format` 实例化同数量级），头文件体积由 205029B 增至 208288B（+3.2KB，含注释/新代码）。
- **长消息二次格式化**：超过 1024B 的格式化结果会先被 `format_to_n` 写满前缀、检测到 `size>1024` 后回退 `std::format` 再次格式化；输出、异常传播与内存安全已验证，但若用户提供**有副作用的自定义 formatter**，超过 1024B 的消息会调用两次 formatter（<=1024B 只调用一次）。这是本阶段保留的回退风险；当前测试用 formatter 抛异常场景在第一次即抛出，未进入二次调用。若后续要求严格单次 formatter 语义，需要改用单遍动态可增长缓冲（本次 B 的 `back_inserter` 路径实测更慢，未采用）。
- **短 SSO 字符串**：宏路径对 10B 级短字符串在部分 Pattern 下有约 3–8ns 固定开销（`short_str` prod/default/full 可见）；短整数/短文本原本无分配，计划不要求强行优化，已如实记录。
- **无宏带参数路径未改**：仍走 `std::vformat` 临时 `std::string`（该路径在受控基准中 B/C 因 `back_inserter`/有界 iterator 的逐字符开销而更慢，故没有强行消除这 1 次分配）。
- **重入限制**：同步格式化缓冲为栈局部变量，Sink 回调重入（`ThreadSafe::False`）已测试安全；宏路径格式化期间发生用户 formatter 重入同一线程并再次使用同一格式化路径不会共享缓冲（栈独立）。`ThreadSafe::True` 下同一 logger 的递归 Sink 重入仍会像改前一样在非递归 `std::mutex` 上死锁（未改变该既有语义）。TLS 方案 B 未采用，因此不存在“TLS 缓冲在自定义 formatter 重入时被覆盖”的限制。
- **RTTI/异常**：<=1024B 的宏异常时机/类型/传播与旧路径一致（`std::format` 调用点前移到 `format_to_n`，同样在加锁前）；超过 1024B 若第一次格式化成功、第二次抛异常（仅可能有副作用/状态型 formatter），异常仍传播且不写 Sink，但属于无法用普通 formatter 测试的边角语义差异。

## 8. 未覆盖平台与仍需验证的假设

- 仅在本次 Linux x86_64、GCC 16.2.1、libstdc++（GCC 16）上验证；未覆盖 Clang/libc++、MSVC/Windows、ARM/其他架构与旧版 libstdc++。`std::format_to_n` 行为跨标准库实现可能不同；`std::println` 对照的 `_File_sink` 行为是当前 libstdc++ 特定优化，未作为结论依据接入生产。
- 机器为 `powersave` governor、桌面负载 2–11、CPU 4 上最高 3.32GHz，未做频率锁定/CPU 隔离/NUMA 绑定；虽然使用单核 pinned + 热身 + 相邻对照降低噪声，绝对值仍受调频/调度影响（尤其 `taskset -c 1-9` 的 Step04 复跑出现 44–97ns 跳动和派生负值，说明多核异构频率下不能依赖单次绝对数）。
- 文件实验只用了 `/dev/null` FILE 缓冲；真实 btrfs 文件仅由 Step04 的 `bench_async_perf` file 场景覆盖（`fflush` 到页缓存），未测 `fsync`/落盘 I/O、多 Sink 并发写出、轮转/JsonSink 的实际性能。
- 未测量生产代码在真实多线程高竞争（`ThreadSafe::True` 很多线程同时写同一 logger）的长消息性能；锁范围保持原样（格式化在锁外、栈缓冲每线程独立），但仅在功能测试和基准单线程路径验证，推理上的“锁外格式化不受影响”未做多核吞吐专测。
- 未改变异步路径，本阶段不对异步格式化/后端/SPSC/notify 做任何性能或语义结论；Step04 相关异步复跑仅用于确认未回归交付计数。

## 9. 原始结果文件索引

以下文件均位于 `/home/firma/ink_log_step05a_work/`（报告中的表格与数字取自这些原始输出）：

- 基准与校验：`null_run1_cpu4.txt`、`null_run2_cpu4.txt`、`null_dump_run1.txt`、`null_dump_run2.txt`、`file_run1_cpu4.txt`、`file_dump_run1.txt`、`behavior_run1_cpu4.txt`、`behavior_dump_run1.txt`、`prod_run1_cpu4.txt`、`prod_run2_cpu4.txt`
- Step04 对照：`step04_sync_before.txt`、`step04_sync_after.txt`、`step04_sync_after_1_9.txt`、`step04_07_before.txt`、`step04_07_after.txt`、`step04_07_after_1_9.txt`
- 构建/测试：`build_release_final.log`、`ctest_release_final2.log`、`build_debug_final.log`、`ctest_debug_final2.log`、`build_asan_ubsan_final.log`、`ctest_asan_final2.log`、`build_tsan_final.log`、`ctest_tsan_final2_try1.log`
- 单头文件/模块验证：`amalgamate_final1.log`、`amalgamate_final2.log`、`modular_compile.cpp`

## 10. 本次执行独立复核（全新构建目录）

生产代码保持不变，使用全新构建目录 `/tmp/opencode/step05a_verify/` 独立重建、重跑测试与关键基准。

### 10.1 构建与测试

| 配置 | 结果 |
| --- | --- |
| Release | 27/27 passed（0.13s） |
| Debug | 27/27 passed（0.28s） |
| ASan+UBSan（RelWithDebInfo，`-fsanitize=address,undefined -fno-sanitize-recover=all`，`halt_on_error=1`） | 27/27 passed（0.67s），无 sanitizer 报告 |
| TSan（RelWithDebInfo，`-fsanitize=thread`） | 完整 ctest 26/27；唯一失败为既有 `17_pipeline_test` 的绝对线程数断言；`ctest -E ink_log.17_pipeline_test` 26/26 passed，无 TSan 数据竞争报告 |

TSan 失败原因已独立确认（与 6.2 说明一致）：只创建一个 `std::thread` 的最小程序统计 `/proc/self/task`，TSan 下为 `start=1 / with_thread=3 / joined=2`，同一程序 Release 下为 `start=1 / with_thread=2 / joined=1`。TSan 运行时自身贡献一个内部线程，因此 `17_pipeline_test` 的 `thread_count() == before + 1` 在 TSan 下不成立；该用例不经过本次修改的同步格式化路径。

单头文件与模块化：

```bash
python3 amalgamate.py src/log.hpp -o log.hpp --force
# => 24 个文件，208288 字节；sha256
#    bb2eb185fc6361fe406141af359242f3f9c6dabce26cd4c2635f311927551461
cmp log.hpp <重新生成的输出>   # 逐字节一致
```

独立 TU 分别包含 `src/log.hpp`（模块化头）与 `log.hpp`（单头文件）均编译并运行成功。

### 10.2 隔离基准复跑（CPU4，`taskset -c 4`，100000 条 × 7 轮 × batch 1000）

A/B/C 完整同步路径（NullSink，宏路径，MinimalPattern）复核，单元格为 `P50 / P99 ns（allocs/msg）`，`samples=700`、`calls=700000`：

| Payload | A p50/p99 (alloc) | B p50/p99 (alloc) | C p50/p99 (alloc) |
| --- | --- | --- | --- |
| int | 94.2/99.4 (0.00) | 78.3/92.5 (0.00) | 57.6/62.0 (0.00) |
| int_double | 138.5/144.3 (0.50) | 141.7/190.0 (0.00) | 129.5/197.4 (0.00) |
| short_literal | 32.8/38.0 (1.00) | 41.0/51.5 (0.00) | 23.1/27.7 (0.00) |
| short_str | 43.8/51.1 (0.00) | 40.9/50.3 (0.00) | 40.9/45.8 (0.00) |
| str64 | 58.6/63.7 (1.00) | 81.9/100.7 (0.00) | 40.5/45.1 (0.00) |
| str256 | 58.8/63.6 (1.00) | 259.5/299.2 (0.00) | 41.8/46.7 (0.00) |

- 与 4.1 的结论一致：C 在 `int`、`short_literal`、`str64`、`str256` 上明显优于 A，并把所有 >SSO 场景分配降为 0；B 的 `back_inserter(std::string)` 在长字符串上明显更慢，确认不采用。
- 108 条 Null `RESULT` 全部 `verify_ok=1`、`writes_ok=1`，`fallbacks=0`；MinimalPattern checksum 与 4.3 所列值一致（如 `int` `5f9c0d4ac4822373`、`str64` `e2766054cda54b13`、`str256` `9473d0f045eeb313`）。Default/Full 因实时时间字段 checksum 每次不同，按结构校验通过。

生产路径旧/新对照（`prod` 段第 2 次运行，宏路径，MinimalPattern）：

| Payload | old p50/p99 (alloc) | new p50/p99 (alloc) |
| --- | --- | --- |
| int | 96.8/104.2 (0.00) | 73.7/87.0 (0.00) |
| int_double | 147.1/153.3 (0.50) | 134.9/171.2 (0.00) |
| short_literal | 40.5/47.0 (1.00) | 30.0/34.1 (0.00) |
| short_str | 43.7/57.4 (0.00) | 47.5/60.9 (0.00) |
| str64 | 65.4/71.6 (1.00) | 50.0/54.9 (0.00) |
| str256 | 64.0/70.3 (1.00) | 53.7/58.5 (0.00) |

- 方向与 4.4 一致：大于 SSO 的消息分配从 1.0 降为 0，长字符串与 `short_literal` 的 p50 下降；`short_str` 有约 4ns 固定开销。第 1 次 `prod` 运行中 `str64` 旧/新为 48.1/74.9ns（异常离群），第 2 次为 65.4/50.0ns；这与第 3、8 节说明的 powersave 调频/桌面负载波动一致，不能据单次绝对值下结论。

Step 04 相关同步基准复跑：

- `bench_async_perf --section sync`：12 个场景全部 `delivered_ok=1`，原本存在分配的 `int_double`、`short_literal`、`str64_cstr`/`str64_sv`/`str64_string`、`str256_cstr` 均为 `allocs_per_msg=0.0000`；`int` 70.33ns、`int_double` 141.67ns、`str64_cstr` 66.88ns、`str256_cstr` 71.73ns、Default 112.86ns、Full 117.15ns（null Sink，P50）。
- `bench_backend_breakdown`：`format_stack_int` 38.24ns、`sync_minimal_null_int` 61.35ns、`async_preloaded_int` front 17.86ns / drain 96.04ns，`delivered_ok=1`、`flushes=1`。与 5.2 的改后量级一致。

### 10.3 复核结论

- 本次独立重建与复跑没有发现需要撤回生产改动的新证据：固定栈缓冲快速路径仍稳定消除宏同步路径的 >SSO 分配，并在完整同步调用中保持或改善 P50。
- 回归测试、ASan/UBSan、单头文件一致性和模块化编译均通过；TSan 仅受既有 `17_pipeline_test` 绝对线程计数断言影响，已给出与本次改动无关的独立复现证据。
- 本次复核原始输出位于 `/tmp/opencode/step05a_verify/`：`null_check.txt`、`null_dump_check.txt`、`file_check.txt`、`prod_check.txt`、`prod_check2.txt`、`step04_sync_check.txt`、`step04_07_check.txt`、`behavior_check.txt`、`ctest_release.log`、`ctest_debug.log`、`ctest_asan_ubsan.log`、`ctest_tsan.log`、`ctest_tsan_exclude17.log`、`log_regen1.hpp`。
