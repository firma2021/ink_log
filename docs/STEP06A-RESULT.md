# ink_log Step 06A 实施报告：字段需求原型与按需共享时间采集

状态：已完成字段审计、编译期字段需求 trait、按需共享批次时间采集、测试钩子/行为/故障注入与两轮端到端基准。生产改动保留：`MinimalPattern` 在后台 consume、ManualPump、`flush_async()`/`flush_all()`/`stop()` 中不再调用共享 `system_clock::now()`；Default/Full/Threaded、未知自定义 Field/Pattern、JsonSink、RotatingFileSink 的现有输出与时间语义保持不变。本阶段未引入 `LogRecord`、`Sink::requirements()` 虚接口、OutputGroup、运行时 Sink 容器或 SPSC 新帧布局。

## 1. 当前 Field、Pattern 与 Sink 需求表

### 1.1 内置 Field 需求表（`FieldRequirements<Field>`）

| Field 类型 | `fields`（LogField 掩码） | 实际读取的数据 | 说明 / 现状 |
| --- | --- | --- | --- |
| `Literal<Str>` | `none`（0） | 编译期 `Str.view()` | 直接 memcpy 静态文本，不依赖运行时采集。 |
| `LogLevelField` | `none`（0） | `ctx.level_name` | 级别来自帧模板参数 `Level`，`FormatContext`/`FormattedMsg.level` 始终携带；`FieldMask` 按计划不设 level 位。 |
| `Time` | `time` | `ctx.shared_time`，空则 `system_clock::now()` | 需要事件时间；后端按需采集共享批次时间并传指针。 |
| `TimeFmt<Format>` | `time` | 目前自行调用 `system_clock::now()` + `std::vformat` | 保留原输出语义，未改成 shared_time；需求仍标记 `time`（保守），避免时间语义被误判为可省略。 |
| `SourceLocation` / `SourceLocationFull` | `source_location` | `ctx.loc`（宏路径预格式化 `LocText`，无宏路径 `source_location`） | 帧内已带位置元数据；字段掩码为未来按需采集/LogRecord 预留。 |
| `ThreadId` | `thread_id` | `thread_id()` 格式化时调用 | 格式化时直接调用线程标识；掩码预留。 |
| `ThreadName` | `thread_name` | `ink_log::thread_name()`，空显示 `"-"` | 格式化时直接查询线程名；掩码预留。 |
| `ProcessId` | `process_id` | `process_id()` + `format_to_n` | 格式化时直接调用；掩码预留。 |
| `LoggerName<N>` / `LoggerName<"name">` | `logger_name` | `ctx.logger_name` | 来自 logger 模板参数 `Name`，在 `post` 的 lambda 中传递；掩码预留。 |
| `Message` | `message` | `ctx.msg`（`string_view`） | 消息正文；需要提交时快照/格式化正文。 |
| 未知自定义 Field | `all_fields_mask`（time + thread_id + thread_name + source_location + process_id + logger_name + message） | 未知 | `FieldRequirements<T>::known == false`，保守声明全部字段；后端仍采集共享时间并传非空 `shared_time`。 |

### 1.2 内置 Pattern 需求表（`PatternRequirements<Pattern<Fields...>>`）

| Pattern | `pattern_fields_v` / `known` | `pattern_needs_shared_time_v` | 说明 |
| --- | --- | --- | --- |
| `MinimalPattern`（`LogLevelField, Literal<": ">, Message`） | `message` / true | false | 无时间字段，后端跳过共享 `now()`。 |
| `DefaultPattern`（`Literal, Time, Literal, LogLevelField, Literal, Message`） | `time \| message` / true | true | 保留时间格式与结构；采集共享批次时间。 |
| `ThreadedPattern` | `time \| thread_name \| message` / true | true | 需要时间与线程名。 |
| `FullPattern` | `time \| thread_id \| source_location \| message` / true | true | 需要时间、线程 ID、源码位置与消息。 |
| `Pattern<>`（空） | `0` / true | false | 合法空 Pattern，无字段；不采集时间。 |
| `Pattern<Message>` | `message` / true | false | 仅消息，不采集时间。 |
| `Pattern<LogLevelField, Literal<"x">, Message>` | `message` / true | false | 无不依赖时间。 |
| `Pattern<SourceLocation, Message>` | `source_location \| message` / true | false | 只有位置与消息。 |
| `Pattern<LoggerName<"app">, Message>` | `logger_name \| message` / true | false | 只有 logger 名与消息。 |
| `Pattern<ProcessId, Message>` | `process_id \| message` / true | false | 只有进程 ID 与消息。 |
| `Pattern<TimeFmt<"{}">>` | `time` / true | true | 时间字段保守需要时间。 |
| 含任意未知自定义 Field 的 Pattern（如 `UnknownPattern`） | `all_fields_mask` / false | true | 保守完整路径，不省略时间/消息/任何上下文。 |

### 1.3 当前 Sink 需求表（Step 06A 只做审计，不改 Sink concept/行为）

| Sink | 读取 `FormattedMsg` 的内容 | 是否自行取时间 | 是否自行取线程名 | 与共享批次时间的关系 / 遗留 |
| --- | --- | --- | --- | --- |
| `ConsoleSink` | `buf`/`total_len`、`header_len`（多行重放与着色）、`level`（颜色与 stdout/stderr 流选择） | 否 | 否 | 完全依赖 Pattern 已渲染文本；颜色/多行语义未改。 |
| `FileSink` | `buf`/`total_len`、`header_len`（多行重放） | 否 | 否 | 依赖 Pattern 文本；无需额外字段采集。 |
| `RotatingFileSink` | `buf`/`total_len`、`header_len` | **是**：每次 `write_impl` 自行 `system_clock::now()` 用于本地日期轮转与 `flush_interval` 判断；`init/open_file` 也取 now | 否 | 事件时间独立于 Pattern/后端共享时间；本阶段未统一，仍属后续阶段遗留。 |
| `JsonSink` | `msg.body_view()`（去末尾换行）、`msg.level` | **是**：每次写入自行 `system_clock::now()` 格式化 `"time"` | **是**：每次写入自行 `ink_log::thread_name()` | JSON 的事件时间/线程名是 Sink 自有语义，未与共享批次时间合并；未假装解决。 |
| 测试/自定义未知 Sink（`StringSink`、`NullSink`、用户 Sink） | `FormattedMsg`（具体未知） | 未知 | 未知 | 本阶段不使用 Sink 需求来裁剪 Pattern 字段；不改变 `Sink` concept；未知 Pattern Field 已保守保留全部上下文，未知 Sink 不影响格式化数据。 |

> 没有为 JsonSink/RotatingFileSink 增加“保守需求”来强迫 Pattern 采集时间：它们的时间由自身获取，不从 `FormatContext::shared_time` 读取。若未来要求统一事件时间，需要在 Step 06B 设计 `Sink::requirements()`/`LogRecord` 时明确“事件时间来源/由谁采集”。

## 2. Trait 设计与未知 Field 保守策略

- 在 `src/format.hpp` 新增内部类型：
  - `enum class LogField : std::uint32_t { none, time, thread_id, thread_name, source_location, process_id, logger_name, message }`；
  - `using FieldMask = std::underlying_type_t<LogField>`；`field_bit(LogField)`、`field_required(FieldMask, LogField)`、`operator|` 便于编译期折叠；`all_fields_mask` 为全部 7 位。
  - `template <typename Field> struct FieldRequirements`：默认未知 Field 为 `fields = all_fields_mask, known = false`；各内置 Field 通过全特化/偏特化给出精确需求并 `known = true`（`Literal<Str>`、`LogLevelField`、`Time`、`TimeFmt<Format>`、`SourceLocation`、`SourceLocationFull`、`ThreadId`、`ThreadName`、`ProcessId`、`LoggerName<N>`、`Message`）。
  - `template <typename PatternT> struct PatternRequirements`：默认 `fields = all_fields_mask, known = false`；`Pattern<Fields...>` 偏特化为 `fields = (FieldRequirements<Fields>::fields | ... | 0)`、`known = (true && ... && FieldRequirements<Fields>::known)`。
  - 对外只读常量模板：`pattern_fields_v<PatternT>`、`pattern_fields_known_v<PatternT>`、`pattern_needs_shared_time_v<PatternT>`。
- 全部在编译期折叠完成：无每条日志哈希表、字符串查找、动态分配或运行时 Pattern 名称判断；`pattern_needs_shared_time_v` 是常量表达式，直接用于 `AsyncLogger` 构造时设置 Core 标志。
- **未知 Field 的保守策略**：`FieldRequirements` 默认 `fields = all_fields_mask` 且 `known = false`，因此任何包含未知类型的 Pattern 都保留 time/message/全部上下文；`pattern_needs_shared_time_v` 为 true，后端行为与改前一致（仍采集共享批次时间）。这样不会出现“不认识字段而误省略其依赖”的情况。测试对未知 Field Pattern 做编译期等式断言并运行时证明共享时钟仍被请求。
- 运行时适配：`AsyncLoggerCore` 新增内部状态 `std::atomic<bool> needs_shared_time_{true}`（直接构造 Core 默认 true 保守）和内部方法 `set_shared_time_required` / `require_shared_time_if_needed` / `shared_time_required`；`AsyncLogger` 独占 Core 构造前按 `pattern_needs_shared_time_v<PatternType>` 设置精确值；`SharedBackend` 初始 false，`AsyncLogger(shared_ptr<Core>)` 共享构造按 OR 升级（多个共享 logger 中只要有一个需要时间就保守采集）；`poll_once()` 与 `flush_all_locked()` 共享同一 `should_collect_shared_time()` 判断，不需要时向 trampoline 传 `shared_time = nullptr`。
- 测试钩子：`src/memory.hpp` 的 `ink_log_test_hook::on_shared_time_collect` 仅在 `#define INK_LOG_ASYNC_TEST_HOOKS` 下声明；`async_core` 的 `collect_shared_time_point()` 在调用 `system_clock::now()` 前 `#ifdef` 触发该 hook。正式构建不定义宏，预处理后 `log.hpp` 中 `on_shared_time_collect` 符号计数为 0。

## 3. 修改文件与未修改范围

### 3.1 修改 / 新增文件

- `src/format.hpp`：新增 `LogField`、`FieldMask`、`FieldRequirements`、`PatternRequirements` 与 `pattern_fields_v`/`pattern_fields_known_v`/`pattern_needs_shared_time_v`；不改变任何 Field 的 `format_to` 实现或格式化输出。
- `src/async_core.hpp`：新增 Core 共享时间需求状态/内部方法；`poll_once()` 与 `flush_all_locked()` 仅在 `should_collect_shared_time()` 为 true 时调用共享 `system_clock::now()`，否则传 `nullptr` 给 trampoline；新增 `collect_shared_time_point()`（含仅测试 hook 调用）。`consume_loop`、队列/票据/帧布局/异常处理未改。
- `src/async_logger.hpp`：各独占构造函数在 `core->start()` 前按 `pattern_needs_shared_time_v<PatternType>` 设置需求；共享 Core 构造函数调用 `require_shared_time_if_needed(...)`（OR 升级）。`post`/参数快照/格式化 lambda（Step 05B 的 mode 2 快速路径）未改。
- `src/shared_backend.hpp`：各构造函数在 `core_->start()` 前把共享时间需求初始化为 false，交由共享 logger 按 Pattern OR 升级；其余共享后端语义未改。
- `src/memory.hpp`：仅在 `INK_LOG_ASYNC_TEST_HOOKS` 下新增 `on_shared_time_collect` 原子钩子。
- `test/32_field_requirements_test.cpp`（新增）：静态断言 + 运行时 hook 行为测试，见第 4/5 节。
- `test/CMakeLists.txt`：加入 `32_field_requirements_test` 并对该目标启用 `INK_LOG_ASYNC_TEST_HOOKS`。
- `bench/12_field_requirements.cpp`（新增）：Step 06A 端到端基准（BURST/STREAM/FLUSH/STOP × Minimal/Minimal 强制旧行为/Default/Full × NullSink/File 路径 × 1/4 生产者）。
- `bench/CMakeLists.txt`：加入 `bench_field_requirements` 目标；`bench/README.md` 登记 12 号基准。
- `log.hpp`：通过 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 重新生成（25 文件，231347 字节，sha256 `fe89bdf25b0f4bde10bad0955cba5bfc824d218079cfca1e46737f4ac5907558`；再次生成逐字节一致），未手改。
- `docs/STEP06A-RESULT.md`（本报告）。

### 3.2 未修改范围

- 未修改 `src/serialize.hpp`、`src/trampoline.hpp`（签名和帧布局保持不变）、`src/memory.hpp` 的 SPSC/镜像映射实现、notify/唤醒策略、flush 票据、生命周期状态机、`flush_async()`/`stop()`/ManualPump 的完成语义。
- 未修改 `src/console_sink.hpp`、`src/file_sink.hpp`、`src/json_sink.hpp`、`src/rotating_file_sink.hpp`；JsonSink/RotatingFileSink 自行取时间/线程名的行为原样保留，未伪装成已统一事件时间。
- 未修改 Step 05A/05B 的格式化实现、`src/macros.hpp`/`src/sync_logger.hpp`、异常不写半条消息/快照/顺序/换行/颜色/多行重放语义。
- 未引入 `LogRecord`、`Sink::requirements()` 虚接口、OutputGroup、运行时 Sink 容器、SPSC 新帧或 fmt 替换；未改变现有 `Sink` concept。

## 4. Minimal / Default / Full 的时钟调用证据

### 4.1 编译期断言（`test/32_field_requirements_test.cpp` 内 `static_assert`）

- `pattern_fields_v<MinimalPattern> == message`、`!pattern_needs_shared_time_v<MinimalPattern>`、`known == true`
- `DefaultPattern == time|message`、`ThreadedPattern == time|thread_name|message`、`FullPattern == time|thread_id|source_location|message`；均 `pattern_needs_shared_time_v == true`
- `Pattern<>`：`fields == 0`、`known == true`、needs_time false
- `Pattern<Message>`、`Pattern<LogLevelField, Literal<"x">, Message>`：仅 message、needs_time false
- `Pattern<SourceLocation, Message>`、`Pattern<SourceLocationFull>`、`Pattern<LoggerName<"app">, Message>`、`Pattern<ProcessId, Message>`、`Pattern<TimeFmt<"{}">>` 分别给出对应位（TimeFmt 标记 time）
- `UnknownPattern = Pattern<UnknownField, Literal<": ">, Message>`：`known == false`、`fields == all_fields_mask`、`needs_time == true`、`field_required(..., message) == true`

### 4.2 运行时 hook 证据（仅 `INK_LOG_ASYNC_TEST_HOOKS`）

`--section behavior` / `ctest` 中 `32_field_requirements_test` 3 cases / 33 assertions 全部通过：

| 路径 / Pattern | 观测结果 |
| --- | --- |
| ManualPump `MinimalPattern`：`LOG_INFO` + `logger.flush()`（`poll_once`） | `g_clock_calls == 0`，输出 `INFO: value 7\n` |
| 后台 `MinimalPattern`：50 条消息 + `flush_async()` + 作用域结束析构 `stop()` | 全过程 `g_clock_calls == 0` |
| `Pattern<Message>` / `Pattern<>` ManualPump | `g_clock_calls == 0`；输出分别为 `plain\n` / `\n` |
| ManualPump `DefaultPattern` / `FullPattern` / `ThreadedPattern` | `g_clock_calls >= 1`；输出仍为 `[...]` 开头、含 `INFO`/消息/换行 |
| ManualPump 未知自定义 Field `UnknownPattern` | `g_clock_calls >= 1`；输出 `?: u\n`（保守采集时间） |
| 共享后端 ManualPump（`SharedBackend` + `MinimalPattern`）`flush_async()`（走 `flush_all_locked`）与 `stop()` | 两次路径前后 `g_clock_calls == 0`，输出 `INFO: first\nINFO: second\n` |
| 共享后端 ManualPump `DefaultPattern` 同路径 | `flush_async()` 后 `>=1`；`stop()` 后计数继续增加，输出时间行结构不变 |
| 共享后端 `MinimalPattern` + `DefaultPattern` 混合 | `flush_async()` 计数 `>=1`（OR 保守），两个 Pattern 输出均完整 |

测试钩子只存在于 `INK_LOG_ASYNC_TEST_HOOKS` 宏下；正式预处理 `log.hpp` 中 `on_shared_time_collect` 计数为 0。

## 5. 行为测试、故障注入与基准结果

### 5.1 全量测试与 sanitizer

```bash
cmake -S . -B /tmp/opencode/step06a/verify_tests/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build /tmp/opencode/step06a/verify_tests/release --parallel 6
ctest --test-dir /tmp/opencode/step06a/verify_tests/release --timeout 60 --output-on-failure
# => 30/30 passed (0.15s)
# Debug => 30/30 passed (0.24s)
# ASan+UBSan (RelWithDebInfo, -fsanitize=address,undefined -fno-sanitize-recover=all,
#   ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1)
# => 30/30 passed (0.72s)，无 sanitizer 报告
# TSan (RelWithDebInfo, -fsanitize=thread, TSAN_OPTIONS=halt_on_error=1)
# => 本次 30/30 passed (0.57s)，无 ThreadSanitizer 数据竞争报告
# TSan 排除既有 17_pipeline_test 绝对线程数断言 => 29/29 passed
```

- 现有 29 个测试目标全部通过（含 05A/05B 测试、`16_sink_advanced` 的 Console 颜色/多行、File/Rotating、`22_manual_pump`、`24_async_flush`、`26_overflow_policy`、`27_async_lifecycle`），新增 `32_field_requirements_test` 共 30 个 CTest 目标。
- **TSan 说明（保留 Step 05A/05B）**：既有 `17_pipeline_test` 的 `/proc/self/task` 绝对线程计数断言在 TSan 下可能受 TSan 内部线程影响；本次 TSan 全量 30/30 通过，同时给出 `-E ink_log.17_pipeline_test` 的 29/29；无数据竞争报告，不将该运行时断言当作本次改动的并发问题。
- 单头文件/模块化：`python3 amalgamate.py src/log.hpp -o log.hpp --force`（25 文件，231347 字节，sha `fe89...`），再生成 `cmp` 一致；独立 TU 包含 `src/log.hpp` 与 `log.hpp` 均编译运行成功。

### 5.2 故障注入

在 `/tmp/opencode/step06a/fault1|fault2` 的临时 `log.hpp` 副本上注入（未改项目源码，原始 `log.hpp` 未被修改）：

1. **故障 1：强制每批都采集共享时间**（把 `should_collect_shared_time()` 改为 `return true;`）：`32_field_requirements_test` 退出码 42；dedicated Minimal 路径 `2 == 0` 失败、shared backend flush_all/stop 路径 `1 == 0` 失败，证明 hook 能捕获“Minimal 多取了时钟”。
2. **故障 2：忽略 Pattern 需求、独占 `AsyncLogger` 强制 `set_shared_time_required(false)`**：`32_field_requirements_test` 退出码 42；`DefaultPattern` 的 `g_clock_calls >= 1` 失败（`0 >= 1`），证明 hook 能捕获“Default/时间字段漏采共享时间”。

日志：`fault_force_time.log`、`fault_ignore_trait.log`（在 `/home/firma/ink_log_step06a_work/`）。

### 5.3 基准设计与命令

基准 `bench/12_field_requirements.cpp`（`bench_field_requirements`）使用真实 `LoggerPipe`/`SharedBackend`/`AsyncLoggerCore`/SPSC/Sink；主线程 pin CPU0，后端通过 `BackendConfig::cpu_affinity=2` 绑定 CPU2，多生产者限制在 CPU0-9 除 2；开始前 300ms 升温。每场景两组独立运行（顺序同设置），两轮结果如下。文件 Sink 使用与 `FileSink` 相同的 `fopen` + `write_stream_unlocked` 写路径（`BenchSink<File>`），路径 `/home/firma/ink_log_step06a_bench.log` 运行后删除。

```bash
cmake -S . -B /tmp/opencode/step06a/bench_build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=OFF -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=ON
cmake --build /tmp/opencode/step06a/bench_build --target bench_field_requirements --parallel 4
for r in 1 2; do
  /tmp/opencode/step06a/bench_build/bench/bench_field_requirements --section all \
    --messages 20000 --rounds 7 --stream-samples 10000 --flush-samples 200 \
    --stop-iterations 15 --pin-main 0 --pin-backend 2 \
    --file /home/firma/ink_log_step06a_bench.log \
    > /home/firma/ink_log_step06a_work/field_req_run${r}.txt
done
rm -f /home/firma/ink_log_step06a_bench.log
```

场景定义：

- **BURST**：GateSink 暂停后端，1 或 4 个生产者把 20000 条（File 10000 条）`"value {}"` 消息入队；记录 cold + 7 轮稳态 front/drain/flush P50/P99/samples；释放闸门后等待全部交付（`delivered_rounds=8`，全部 `delivered_ok=1`），随后 `flush()`，结束后析构 teardown。`samples=7`。
- **STREAM**：单条消息后台 drain：每发 1 条等待 Sink 交付，记录 cold + 500 warmup + 10000 稳态样本的端到端往返延迟 P50/P99；末尾追加 100 条突发 + flush 验证交付数（`calls=10601`，`samples=10000`，全部 `delivered_ok=1`）。
- **FLUSH**：每轮入队 64 条后调用 `flush()` 往返，冷启动 + 20 warmup + 200 稳态样本（`samples=200`，`calls=14144`，全部 `delivered_ok=1`）。
- **STOP**：每轮新建共享后端/logger、入队 1000 条后计时 `core.stop()`（含 join 与 `flush_all`），共 16 次 stop 调用（首轮 cold、第二轮热身、14 个稳态样本，输出 `iterations=15 samples=14`）；每次核对 1000 条全部交付（`delivered_ok=1`）。
- `minimal_forced` 是因果对照：使用 `MinimalPattern` 但显式设置 `core->set_shared_time_required(true)`，等价于改前“即使 Minimal 也每轮采集共享时间”；`default`/`full` 按 `PatternRequirements` 自动需要时间。

### 5.4 基准结果（两轮独立运行）

#### STREAM 单消息后台 drain 延迟（每发 1 条等待交付；10000 样本，warmup=500，calls=10601）

| pattern | sink | Run1 cold_ns | Run1 P50/P99 (ns) | Run2 cold_ns | Run2 P50/P99 (ns) | samples | delivered_ok |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| minimal | null | 3009893 | 211.00/261.00 | 3262024 | 211.00/261.00 | 10000 | 1/1 |
| minimal | file | 2894803 | 220.00/280.00 | 2793179 | 220.00/261.00 | 10000 | 1/1 |
| minimal_forced | null | 2693358 | 240.00/270.00 | 2629577 | 241.00/311.00 | 10000 | 1/1 |
| minimal_forced | file | 2574853 | 241.00/331.00 | 2783932 | 240.00/271.00 | 10000 | 1/1 |
| default | null | 2631341 | 240.00/280.00 | 2571416 | 240.00/270.00 | 10000 | 1/1 |
| default | file | 2552821 | 251.00/1433.00 | 2612595 | 251.00/1543.00 | 10000 | 1/1 |
| full | null | 2672869 | 251.00/291.00 | 2697947 | 241.00/281.00 | 10000 | 1/1 |
| full | file | 2540507 | 251.00/1623.00 | 2576565 | 271.00/1924.00 | 10000 | 1/1 |

#### BURST 预装入队/后台 drain / flush（messages=20000 Null / 10000 File；rounds=7；front/drain/flush samples=7；delivered_rounds=8）

| pattern | sink | producers | Run1 cold_drain / P50 / P99 (ns) | Run2 cold_drain / P50 / P99 (ns) | Run1 flush P50 (us) | Run2 flush P50 (us) | samples | delivered_ok |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| minimal | null | 1 | 93.6 / 72.3 / 109.2 | 49.5 / 48.8 / 69.7 | 0.40 | 0.32 | 7 | 1/1 |
| minimal | null | 4 | 72.5 / 72.5 / 96.9 | 49.2 / 50.1 / 52.3 | 0.42 | 0.40 | 7 | 1/1 |
| minimal | file | 1 | 113.0 / 97.5 / 98.7 | 62.9 / 65.1 / 97.3 | 2.99 | 2.19 | 7 | 1/1 |
| minimal | file | 4 | 95.1 / 96.8 / 128.8 | 63.3 / 63.6 / 64.2 | 6.22 | 2.95 | 7 | 1/1 |
| minimal_forced | null | 1 | 72.4 / 72.5 / 107.9 | 48.7 / 48.9 / 49.3 | 0.42 | 0.22 | 7 | 1/1 |
| minimal_forced | null | 4 | 74.4 / 66.1 / 67.3 | 62.1 / 50.1 / 59.3 | 4.64 | 0.46 | 7 | 1/1 |
| minimal_forced | file | 1 | 91.7 / 85.7 / 133.9 | 61.7 / 62.4 / 65.4 | 2.60 | 2.07 | 7 | 1/1 |
| minimal_forced | file | 4 | 80.1 / 81.3 / 88.3 | 64.2 / 64.2 / 67.3 | 3.83 | 2.42 | 7 | 1/1 |
| default | null | 1 | 144.8 / 64.2 / 69.5 | 120.0 / 54.2 / 77.7 | 0.41 | 0.29 | 7 | 1/1 |
| default | null | 4 | 63.5 / 57.5 / 59.2 | 54.9 / 54.9 / 73.9 | 3.92 | 0.48 | 7 | 1/1 |
| default | file | 1 | 86.5 / 90.2 / 93.8 | 76.4 / 84.2 / 118.5 | 1.71 | 2.10 | 7 | 1/1 |
| default | file | 4 | 81.2 / 86.8 / 88.8 | 77.9 / 85.5 / 114.0 | 5.45 | 4.07 | 7 | 1/1 |
| full | null | 1 | 59.0 / 59.5 / 66.4 | 57.2 / 57.7 / 86.7 | 0.30 | 0.29 | 7 | 1/1 |
| full | null | 4 | 59.0 / 59.2 / 60.2 | 57.8 / 58.2 / 73.6 | 0.49 | 0.57 | 7 | 1/1 |
| full | file | 1 | 125.8 / 162.4 / 167.7 | 121.9 / 161.1 / 201.6 | 2.74 | 2.69 | 7 | 1/1 |
| full | file | 4 | 122.0 / 165.5 / 174.1 | 122.2 / 160.8 / 206.2 | 4.50 | 4.51 | 7 | 1/1 |

#### BURST front P50/P99（ns/msg）与 teardown（ms）

| pattern | sink | producers | Run1 front P50/P99 | Run2 front P50/P99 | Run1 teardown_ms | Run2 teardown_ms |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| minimal | null | 1 | 15.95/17.37 | 11.23/12.27 | 1.090 | 1.040 |
| minimal | null | 4 | 68.16/79.14 | 41.62/61.95 | 3.850 | 2.171 |
| minimal | file | 1 | 16.33/17.89 | 11.40/12.27 | 0.928 | 1.305 |
| minimal | file | 4 | 31.38/52.82 | 33.74/55.70 | 2.518 | 1.648 |
| minimal_forced | null | 1 | 15.92/17.57 | 11.16/12.36 | 1.029 | 0.878 |
| minimal_forced | null | 4 | 52.11/76.25 | 14.10/21.30 | 2.185 | 1.240 |
| minimal_forced | file | 1 | 15.46/21.16 | 11.30/13.19 | 1.684 | 1.334 |
| minimal_forced | file | 4 | 31.99/32.48 | 14.02/21.47 | 2.205 | 1.618 |
| default | null | 1 | 13.09/13.81 | 11.26/11.70 | 0.808 | 0.797 |
| default | null | 4 | 43.00/44.00 | 60.46/85.08 | 1.049 | 2.688 |
| default | file | 1 | 12.14/12.89 | 11.27/12.85 | 1.518 | 1.588 |
| default | file | 4 | 29.35/30.14 | 29.72/43.47 | 2.207 | 1.995 |
| full | null | 1 | 11.27/12.17 | 11.25/12.46 | 0.791 | 0.808 |
| full | null | 4 | 28.84/37.60 | 51.35/66.73 | 1.145 | 1.180 |
| full | file | 1 | 11.32/12.62 | 11.73/13.11 | 2.223 | 2.687 |
| full | file | 4 | 31.46/31.65 | 33.47/71.42 | 2.835 | 2.970 |

#### FLUSH 批量 64 条入队后 flush() 往返（200 样本）

| pattern | sink | Run1 cold_us | Run1 P50/P99 (us) | Run2 cold_us | Run2 P50/P99 (us) | samples | delivered_ok |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| minimal | null | 12.36 | 3.748/4.439 | 6.75 | 2.104/3.787 | 200 | 1/1 |
| minimal | file | 25.68 | 3.266/4.669 | 16.09 | 3.056/4.399 | 200 | 1/1 |
| minimal_forced | null | 5.60 | 1.964/3.507 | 4.89 | 2.054/3.556 | 200 | 1/1 |
| minimal_forced | file | 13.21 | 3.006/5.110 | 21.84 | 3.978/7.243 | 200 | 1/1 |
| default | null | 23.61 | 4.409/6.202 | 16.30 | 2.074/3.427 | 200 | 1/1 |
| default | file | 35.75 | 4.538/10.921 | 16.63 | 5.089/6.402 | 200 | 1/1 |
| full | null | 14.30 | 2.946/3.546 | 11.34 | 2.235/3.096 | 200 | 1/1 |
| full | file | 22.61 | 13.376/31.981 | 22.83 | 11.552/14.127 | 200 | 1/1 |

#### STOP 批量 1000 条后 core.stop()（iterations=15，稳态 14 样本）

| pattern | sink | Run1 cold_ms | Run1 P50/P99 (ms) | Run2 cold_ms | Run2 P50/P99 (ms) | samples | delivered_ok |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| minimal | null | 0.019 | 0.011/0.055 | 0.035 | 0.017/0.047 | 14 | 1/1 |
| minimal | file | 0.062 | 0.044/0.072 | 0.086 | 0.038/0.177 | 14 | 1/1 |
| minimal_forced | null | 0.015 | 0.004/0.041 | 0.033 | 0.005/0.021 | 14 | 1/1 |
| minimal_forced | file | 0.107 | 0.034/0.056 | 0.061 | 0.036/0.076 | 14 | 1/1 |
| default | null | 0.034 | 0.004/0.029 | 0.042 | 0.010/0.022 | 14 | 1/1 |
| default | file | 0.079 | 0.055/0.086 | 0.079 | 0.052/0.080 | 14 | 1/1 |
| full | null | 0.009 | 0.004/0.024 | 0.013 | 0.004/0.318 | 14 | 1/1 |
| full | file | 0.123 | 0.100/0.146 | 0.166 | 0.143/0.415 | 14 | 1/1 |

解读：

- **STREAM（核心正收益）**：Minimal 相对同格式的 forced 旧行为，NullSink Run1/Run2 P50 从 240/241ns 降至 211/211ns（约 **29–30ns，-12%**）；File Sink 从 241/240ns 降至 220/220ns（约 **20–21ns，-8.5%**）。两次独立运行方向与幅度一致，完整交付/校验均通过。Default（240/240ns Null，251/251ns File）和 Full（251/241ns Null，251/271ns File）在需要时间时仍调用共享时间并保持时间输出结构；Minimal 的收益来自稀疏/逐条场景每次唤醒省掉的共享 `now()`（以及避免格式化完整链路中多余额外时间采集）。
- **BURST（大批量后台 drain）**：Minimal vs forced Null 单生产者 P50：Run1 72.28 vs 72.54ns，Run2 48.84 vs 48.89ns；File 单生产者 97.45 vs 85.69、65.14 vs 62.35ns（方向不一致，噪声范围）；4 生产者同样在 ±10% 内。Default 57.5–64ns/Full 59–59ns（Null）与 Minimal 相近或略低（单次共享时间在高批量中被摊薄，时间字段本身的格式化成本差异在几 ns 内）。结论：**大批量 burst 下省略每批一次 `now()` 没有稳定端到端收益**，符合每轮一次采集、单轮处理 20000 条消息的摊销预期。
- **FLUSH**：Minimal vs forced Null P50 Run1 3.748 vs 1.964µs（反向）、Run2 2.104 vs 2.054µs（持平）；File 3.266 vs 3.006、3.056 vs 3.978µs（方向不稳定）。Default 2.07–4.41µs/Full 2.24–2.95µs（Null）；File Full 11.55–13.38µs 主要因输出行更长/更多字节写入，非时钟采集。**flush 无稳定收益**；冷启动首次 flush 6–35µs 含票据/首次唤醒开销。
- **STOP**：全部场景 P50 0.004–0.143ms、冷启动 0.009–0.166ms；Minimal vs forced 差异在噪声内（如 Null 0.011 vs 0.004ms / 0.017 vs 0.005ms）；File Sink 略高（0.036–0.143ms）来自 `flush_all` 文件刷新。**stop 无稳定收益**（join/收尾主导）。
- **冷启动/稳态**：STREAM 首次 cold ~2.5–3.3ms（首次 ThreadContext/共享内存 ring 创建）与稳态 ~211–271ns 分离；BURST cold front ~数百 ns（首次 worker/context）与稳态分离；文件 Sink 首次 init 0.16–1.25ms。冷启动不混入稳态 P50。

### 5.5 生产收益、复杂度、风险与是否保留

**保留判断：保留运行时按需采集改动。** 通过标准逐项核对：

1. 需求 trait 编译期可测试（`static_assert` 覆盖内置/空/Message-only/自定义未知 Pattern，共 33 assertions 中的编译期断言全通过）；
2. `MinimalPattern` 在 ManualPump/后台 consume/`flush_async`/`flush_all`/`stop` 全部实际跳过共享 `now()`（hook 计数 0；故障注入可捕获回归）；
3. Default/Full/Threaded/未知 Field 的共享时间采集与输出结构保持，现有 30/30 CTest + ASan/UBSan/TSan 通过；
4. 稳定端到端正收益在 STREAM（稀疏/逐条后台 drain）上两轮一致约 20–30ns（8–12%）；大批量 burst、flush、stop 无稳定收益，已如实记录；
5. 复杂度低：编译期递归/特化无运行时表/查找/分配；运行时仅 Core 增加一个 atomic bool 与每 `poll_once`/`flush_all_locked` 一次 acquire 读取（非每消息）；`AsyncLogger`/`SharedBackend` 构造时写入。没有改变 SPSC/队列/frame/Sink 接口。

**收益边界**：高吞吐批量场景下节省的是一次 `poll_once` 批次的 `now()`，被数千/数万条消息摊销，端到端不可测（BURST/FLUSH/STOP 数据）；低延迟、逐条/小批量空闲唤醒场景收益稳定（STREAM ~8–12%）。若产品只关注批量吞吐，收益接近零但仍无回归；若关注逐条延迟/稀疏调试日志，收益明确。`Time` 的每消息时间格式化成本（Default/Full vs Minimal）仍存在，属于既有 Pattern 输出语义，未在本阶段优化。

**成本/风险**：

- Core 新增 atomic 标志与每批一次读取；共享后端多 Pattern 时采用 OR 保守（混合 Minimal+Default 时 Minimal 也采共享时间，避免吞吐/时间字段错误）。直接构造 `AsyncLoggerCore` 仍是默认 true 保守旧行为；共享后端构造初始 false，由共享 logger 升级。
- `TimeFmt` 仍自行 `now()`（需求标记 time，未改为 shared_time），`literal`/`process_id`/`thread_id`/`thread_name`/`source_location`/`logger_name` 需求位目前仅用于 trait 声明与未来 LogRecord，后端尚未按这些位裁剪采集（它们本就按字段在格式化时才读取，无当前可省略的批量采集）。
- JsonSink/RotatingFileSink 仍独立取时间/线程名，与共享批次时间未统一；本阶段明确不假装解决。
- 自定义 Field 默认全量保守；如果未来希望自定义 Field 声明精确需求，需要公开/受控的特化协议（本阶段内部 trait 不保证外部可扩展；保守行为不会错误省略）。
- 测试钩子仅测试宏下存在；正式预处理无符号。

## 6. 是否建议进入 Step 06B 的 `Sink::requirements()` / `LogRecord` 设计

**建议进入。** 理由：

- `FieldMask`/`PatternRequirements` 已把 Pattern 侧字段依赖固定为编译期、可断言、无运行时分配的表示，可直接作为未来 `LogRecord` 的字段需求/采集裁剪输入。
- Step 06A 暴露了两个必须由 06B 明确设计的问题：`JsonSink`/`RotatingFileSink` 的事件时间/线程名是 Sink 自有获取而非共享批次时间；`TimeFmt` 也仍自行取时。建议 06B 区分“事件时间（event timestamp）”与“输出表示时间”，为 Sink 声明需求/时间来源（共享 vs 自有），并保持未知 Sink/Field 的保守策略。
- 不建议把 `Sink::requirements()` 虚接口与 Pattern trait 混为一体；保留编译期 `SinkList` 同时提供非破坏性适配 trait/未来运行时 Sink 边界；本阶段未实现虚接口，符合边界。
- 建议 06B 规划 `LogRecord` 时使用 `FieldMask`（含 message/time/thread_id/thread_name/source_location/process_id/logger_name，必要时补 level）做按需采集与 Sink 需求求并集，同时保留现有模板热路径和未知类型保守回退。

## 7. 未覆盖平台与假设

- 仅验证 Linux x86_64、GCC 16.2.1/libstdc++、C++23；未覆盖 Clang/libc++、MSVC/Windows、ARM/其他架构与旧标准库；不同平台 `system_clock::now()` 成本与调度唤醒开销不同，STREAM 的 20–30ns 收益需重新测量。
- 基准 pin 本机 CPU0/CPU2 与 300ms 升温；共享宿主有瞬时负载（STREAM file P99 max 偶发 20µs 级、BURST/FLUSH 个别噪声）；两轮 STREAM P50 稳定，但 FLUSH/BURST 的小差异不能当结论；文件 Sink 用 `BenchSink<File>` 模拟同 `write_stream_unlocked` 路径，未测真实 `FileSink` 类/JsonSink/RotatingFileSink 吞吐；未测 fsync/落盘。
- 多生产者基准限制在 9 个物理核（CPU0-9 除 2），8 生产者上限场景未测；未测共享后端混合 Pattern 切换的极端并发时序（但 atomic release/acquire 保守 OR 且输出 fallback 时间语义安全）。
- `TimeFmt` 未改造为 shared_time；除时间外其他字段需求位未转化为采集优化；未知 Sink concept 未形式化需求 trait（留给 06B）。
- 基准 `STREAM` 的 cold 为首次 ThreadContext/ring 创建成本，不作为稳态；`BURST/FLUSH/STOP` 稳态样本数分别 7/200/14（`STREAM` 10000），P99 在样本少的场景接近最大值，已按样本数标注；故障注入只覆盖 hook 两个方向与已有 formatter 异常测试，未做 OOM/failing allocator 注入。

## 8. 原始结果文件索引

均位于 `/home/firma/ink_log_step06a_work/`：

- 基准：`field_req_run1.txt`、`field_req_run2.txt`（完整 `BURST/STREAM/FLUSH/STOP` 原始行见下方第 9 节）
- 测试/构建：`build_release.log`、`build_debug.log`、`build_asan_ubsan.log`、`build_tsan.log`、`cmake_*.log`、`ctest_release.log`、`ctest_debug.log`、`ctest_asan_ubsan.log`、`ctest_tsan.log`、`ctest_tsan_exclude17.log`、`test32_compact.txt`、`build_bench.log`、`cmake_bench.log`
- 单头文件/模块化：`amalgamate.log`、`modular.cpp`、`single.cpp`；`log.hpp` sha256 `fe89bdf25b0f4bde10bad0955cba5bfc824d218079cfca1e46737f4ac5907558`
- 故障注入：`fault_force_time.log`、`fault_ignore_trait.log`

## 9. 基准原始输出（两轮完整行）

### Run1

```text
CONFIG tool=bench_field_requirements section=all burst_messages=20000 rounds=7 stream_samples=10000 flush_samples=200 stop_iterations=15 pin_main=0 pin_backend=2 cxx=202302 compiler=16.2.1 20261122
BURST pattern=minimal sink=null producers=1 messages=20000 rounds=7 init_ms=0.073 cold_front_ns=325.31 cold_drain_ns=93.58 cold_flush_us=2.74 front_p50_ns=15.95 front_p99_ns=17.37 front_samples=7 drain_p50_ns=72.28 drain_p99_ns=109.23 drain_samples=7 flush_p50_us=0.40 flush_p99_us=1.63 flush_samples=7 teardown_ms=1.090 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal sink=file producers=1 messages=10000 rounds=7 init_ms=0.081 cold_front_ns=397.47 cold_drain_ns=112.99 cold_flush_us=10.78 front_p50_ns=16.33 front_p99_ns=17.89 front_samples=7 drain_p50_ns=97.45 drain_p99_ns=98.67 drain_samples=7 flush_p50_us=2.99 flush_p99_us=6.73 flush_samples=7 teardown_ms=0.928 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal sink=null producers=4 messages=20000 rounds=7 init_ms=0.029 cold_front_ns=716.31 cold_drain_ns=72.50 cold_flush_us=1.35 front_p50_ns=68.16 front_p99_ns=79.14 front_samples=7 drain_p50_ns=72.49 drain_p99_ns=96.86 drain_samples=7 flush_p50_us=0.42 flush_p99_us=10.03 flush_samples=7 teardown_ms=3.850 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal sink=file producers=4 messages=10000 rounds=7 init_ms=0.295 cold_front_ns=962.98 cold_drain_ns=95.06 cold_flush_us=9.86 front_p50_ns=31.38 front_p99_ns=52.82 front_samples=7 drain_p50_ns=96.76 drain_p99_ns=128.79 drain_samples=7 flush_p50_us=6.22 flush_p99_us=8.76 flush_samples=7 teardown_ms=2.518 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal_forced sink=null producers=1 messages=20000 rounds=7 init_ms=0.043 cold_front_ns=215.53 cold_drain_ns=72.44 cold_flush_us=3.35 front_p50_ns=15.92 front_p99_ns=17.57 front_samples=7 drain_p50_ns=72.54 drain_p99_ns=107.89 drain_samples=7 flush_p50_us=0.42 flush_p99_us=2.31 flush_samples=7 teardown_ms=1.029 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal_forced sink=file producers=1 messages=10000 rounds=7 init_ms=0.181 cold_front_ns=397.13 cold_drain_ns=91.66 cold_flush_us=20.27 front_p50_ns=15.46 front_p99_ns=21.16 front_samples=7 drain_p50_ns=85.69 drain_p99_ns=133.86 drain_samples=7 flush_p50_us=2.60 flush_p99_us=4.50 flush_samples=7 teardown_ms=1.684 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal_forced sink=null producers=4 messages=20000 rounds=7 init_ms=0.032 cold_front_ns=392.44 cold_drain_ns=74.41 cold_flush_us=2.71 front_p50_ns=52.11 front_p99_ns=76.25 front_samples=7 drain_p50_ns=66.12 drain_p99_ns=67.30 drain_samples=7 flush_p50_us=4.64 flush_p99_us=5.71 flush_samples=7 teardown_ms=2.185 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal_forced sink=file producers=4 messages=10000 rounds=7 init_ms=0.197 cold_front_ns=934.50 cold_drain_ns=80.12 cold_flush_us=5.84 front_p50_ns=31.99 front_p99_ns=32.48 front_samples=7 drain_p50_ns=81.28 drain_p99_ns=88.26 drain_samples=7 flush_p50_us=3.83 flush_p99_us=6.23 flush_samples=7 teardown_ms=2.205 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=default sink=null producers=1 messages=20000 rounds=7 init_ms=0.034 cold_front_ns=179.82 cold_drain_ns=144.83 cold_flush_us=0.51 front_p50_ns=13.09 front_p99_ns=13.81 front_samples=7 drain_p50_ns=64.19 drain_p99_ns=69.45 drain_samples=7 flush_p50_us=0.41 flush_p99_us=10.88 flush_samples=7 teardown_ms=0.808 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=default sink=file producers=1 messages=10000 rounds=7 init_ms=0.170 cold_front_ns=327.43 cold_drain_ns=86.51 cold_flush_us=4.92 front_p50_ns=12.14 front_p99_ns=12.89 front_samples=7 drain_p50_ns=90.17 drain_p99_ns=93.75 drain_samples=7 flush_p50_us=1.71 flush_p99_us=3.63 flush_samples=7 teardown_ms=1.518 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=default sink=null producers=4 messages=20000 rounds=7 init_ms=0.025 cold_front_ns=398.38 cold_drain_ns=63.51 cold_flush_us=5.13 front_p50_ns=43.00 front_p99_ns=44.00 front_samples=7 drain_p50_ns=57.53 drain_p99_ns=59.16 drain_samples=7 flush_p50_us=3.92 flush_p99_us=5.05 flush_samples=7 teardown_ms=1.049 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=default sink=file producers=4 messages=10000 rounds=7 init_ms=0.274 cold_front_ns=735.40 cold_drain_ns=81.15 cold_flush_us=7.79 front_p50_ns=29.35 front_p99_ns=30.14 front_samples=7 drain_p50_ns=86.79 drain_p99_ns=88.77 drain_samples=7 flush_p50_us=5.45 flush_p99_us=6.07 flush_samples=7 teardown_ms=2.207 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=full sink=null producers=1 messages=20000 rounds=7 init_ms=0.039 cold_front_ns=173.22 cold_drain_ns=59.05 cold_flush_us=0.44 front_p50_ns=11.27 front_p99_ns=12.17 front_samples=7 drain_p50_ns=59.48 drain_p99_ns=66.37 drain_samples=7 flush_p50_us=0.30 flush_p99_us=2.83 flush_samples=7 teardown_ms=0.791 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=full sink=file producers=1 messages=10000 rounds=7 init_ms=0.273 cold_front_ns=300.65 cold_drain_ns=125.77 cold_flush_us=3.70 front_p50_ns=11.32 front_p99_ns=12.62 front_samples=7 drain_p50_ns=162.40 drain_p99_ns=167.72 drain_samples=7 flush_p50_us=2.74 flush_p99_us=3.90 flush_samples=7 teardown_ms=2.223 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=full sink=null producers=4 messages=20000 rounds=7 init_ms=0.027 cold_front_ns=377.10 cold_drain_ns=59.05 cold_flush_us=3.97 front_p50_ns=28.84 front_p99_ns=37.60 front_samples=7 drain_p50_ns=59.23 drain_p99_ns=60.18 drain_samples=7 flush_p50_us=0.49 flush_p99_us=1.01 flush_samples=7 teardown_ms=1.145 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=full sink=file producers=4 messages=10000 rounds=7 init_ms=1.176 cold_front_ns=586.89 cold_drain_ns=121.97 cold_flush_us=7.19 front_p50_ns=31.46 front_p99_ns=31.65 front_samples=7 drain_p50_ns=165.51 drain_p99_ns=174.10 drain_samples=7 flush_p50_us=4.50 flush_p99_us=6.28 flush_samples=7 teardown_ms=2.835 calls=80000 delivered_rounds=8 delivered_ok=1
STREAM pattern=minimal sink=null samples=10000 warmup=500 cold_ns=3009893.00 p50_ns=211.00 p99_ns=261.00 max_ns=4960.00 calls=10601 init_ms=0.032 teardown_ms=0.625 delivered_ok=1
STREAM pattern=minimal sink=file samples=10000 warmup=500 cold_ns=2894803.00 p50_ns=220.00 p99_ns=280.00 max_ns=21210.00 calls=10601 init_ms=1.247 teardown_ms=0.799 delivered_ok=1
STREAM pattern=minimal_forced sink=null samples=10000 warmup=500 cold_ns=2693358.00 p50_ns=240.00 p99_ns=270.00 max_ns=3407.00 calls=10601 init_ms=0.025 teardown_ms=0.641 delivered_ok=1
STREAM pattern=minimal_forced sink=file samples=10000 warmup=500 cold_ns=2574853.00 p50_ns=241.00 p99_ns=331.00 max_ns=27232.00 calls=10601 init_ms=0.055 teardown_ms=0.794 delivered_ok=1
STREAM pattern=default sink=null samples=10000 warmup=500 cold_ns=2631341.00 p50_ns=240.00 p99_ns=280.00 max_ns=2255.00 calls=10601 init_ms=0.023 teardown_ms=0.622 delivered_ok=1
STREAM pattern=default sink=file samples=10000 warmup=500 cold_ns=2552821.00 p50_ns=251.00 p99_ns=1433.00 max_ns=17714.00 calls=10601 init_ms=0.051 teardown_ms=0.849 delivered_ok=1
STREAM pattern=full sink=null samples=10000 warmup=500 cold_ns=2672869.00 p50_ns=251.00 p99_ns=291.00 max_ns=3266.00 calls=10601 init_ms=0.026 teardown_ms=0.596 delivered_ok=1
STREAM pattern=full sink=file samples=10000 warmup=500 cold_ns=2540507.00 p50_ns=251.00 p99_ns=1623.00 max_ns=18465.00 calls=10601 init_ms=0.068 teardown_ms=0.940 delivered_ok=1
FLUSH pattern=minimal sink=null samples=200 batch=64 cold_us=12.364 p50_us=3.748 p99_us=4.439 max_us=4.750 calls=14144 init_ms=0.022 teardown_ms=0.613 delivered_ok=1
FLUSH pattern=minimal sink=file samples=200 batch=64 cold_us=25.679 p50_us=3.266 p99_us=4.669 max_us=4.979 calls=14144 init_ms=0.162 teardown_ms=0.854 delivered_ok=1
FLUSH pattern=minimal_forced sink=null samples=200 batch=64 cold_us=5.601 p50_us=1.964 p99_us=3.507 max_us=5.040 calls=14144 init_ms=0.023 teardown_ms=0.598 delivered_ok=1
FLUSH pattern=minimal_forced sink=file samples=200 batch=64 cold_us=13.205 p50_us=3.006 p99_us=5.110 max_us=10.089 calls=14144 init_ms=0.057 teardown_ms=0.837 delivered_ok=1
FLUSH pattern=default sink=null samples=200 batch=64 cold_us=23.605 p50_us=4.409 p99_us=6.202 max_us=9.788 calls=14144 init_ms=0.022 teardown_ms=0.652 delivered_ok=1
FLUSH pattern=default sink=file samples=200 batch=64 cold_us=35.748 p50_us=4.538 p99_us=10.921 max_us=18.405 calls=14144 init_ms=0.061 teardown_ms=0.903 delivered_ok=1
FLUSH pattern=full sink=null samples=200 batch=64 cold_us=14.297 p50_us=2.946 p99_us=3.546 max_us=3.697 calls=14144 init_ms=0.024 teardown_ms=0.590 delivered_ok=1
FLUSH pattern=full sink=file samples=200 batch=64 cold_us=22.613 p50_us=13.376 p99_us=31.981 max_us=45.767 calls=14144 init_ms=0.074 teardown_ms=1.146 delivered_ok=1
STOP pattern=minimal sink=null samples=14 iterations=15 batch=1000 cold_ms=0.019 p50_ms=0.011 p99_ms=0.055 max_ms=0.055 calls=16000 delivered_ok=1
STOP pattern=minimal sink=file samples=14 iterations=15 batch=1000 cold_ms=0.062 p50_ms=0.044 p99_ms=0.072 max_ms=0.072 calls=16000 delivered_ok=1
STOP pattern=minimal_forced sink=null samples=14 iterations=15 batch=1000 cold_ms=0.015 p50_ms=0.004 p99_ms=0.041 max_ms=0.041 calls=16000 delivered_ok=1
STOP pattern=minimal_forced sink=file samples=14 iterations=15 batch=1000 cold_ms=0.107 p50_ms=0.034 p99_ms=0.056 max_ms=0.056 calls=16000 delivered_ok=1
STOP pattern=default sink=null samples=14 iterations=15 batch=1000 cold_ms=0.034 p50_ms=0.004 p99_ms=0.029 max_ms=0.029 calls=16000 delivered_ok=1
STOP pattern=default sink=file samples=14 iterations=15 batch=1000 cold_ms=0.079 p50_ms=0.055 p99_ms=0.086 max_ms=0.086 calls=16000 delivered_ok=1
STOP pattern=full sink=null samples=14 iterations=15 batch=1000 cold_ms=0.009 p50_ms=0.004 p99_ms=0.024 max_ms=0.024 calls=16000 delivered_ok=1
STOP pattern=full sink=file samples=14 iterations=15 batch=1000 cold_ms=0.123 p50_ms=0.100 p99_ms=0.146 max_ms=0.146 calls=16000 delivered_ok=1
```

### Run2

```text
CONFIG tool=bench_field_requirements section=all burst_messages=20000 rounds=7 stream_samples=10000 flush_samples=200 stop_iterations=15 pin_main=0 pin_backend=2 cxx=202302 compiler=16.2.1 20261122
BURST pattern=minimal sink=null producers=1 messages=20000 rounds=7 init_ms=0.076 cold_front_ns=240.76 cold_drain_ns=49.52 cold_flush_us=1.06 front_p50_ns=11.23 front_p99_ns=12.27 front_samples=7 drain_p50_ns=48.84 drain_p99_ns=69.66 drain_samples=7 flush_p50_us=0.32 flush_p99_us=2.60 flush_samples=7 teardown_ms=1.040 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal sink=file producers=1 messages=10000 rounds=7 init_ms=0.076 cold_front_ns=280.76 cold_drain_ns=62.88 cold_flush_us=7.84 front_p50_ns=11.40 front_p99_ns=12.27 front_samples=7 drain_p50_ns=65.14 drain_p99_ns=97.32 drain_samples=7 flush_p50_us=2.19 flush_p99_us=7.67 flush_samples=7 teardown_ms=1.305 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal sink=null producers=4 messages=20000 rounds=7 init_ms=0.022 cold_front_ns=672.46 cold_drain_ns=49.24 cold_flush_us=0.67 front_p50_ns=41.62 front_p99_ns=61.95 front_samples=7 drain_p50_ns=50.08 drain_p99_ns=52.31 drain_samples=7 flush_p50_us=0.40 flush_p99_us=1.17 flush_samples=7 teardown_ms=2.171 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal sink=file producers=4 messages=10000 rounds=7 init_ms=0.167 cold_front_ns=784.51 cold_drain_ns=63.27 cold_flush_us=13.36 front_p50_ns=33.74 front_p99_ns=55.70 front_samples=7 drain_p50_ns=63.58 drain_p99_ns=64.15 drain_samples=7 flush_p50_us=2.95 flush_p99_us=4.99 flush_samples=7 teardown_ms=1.648 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal_forced sink=null producers=1 messages=20000 rounds=7 init_ms=0.043 cold_front_ns=169.57 cold_drain_ns=48.68 cold_flush_us=0.53 front_p50_ns=11.16 front_p99_ns=12.36 front_samples=7 drain_p50_ns=48.89 drain_p99_ns=49.30 drain_samples=7 flush_p50_us=0.22 flush_p99_us=1.36 flush_samples=7 teardown_ms=0.878 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal_forced sink=file producers=1 messages=10000 rounds=7 init_ms=0.149 cold_front_ns=307.37 cold_drain_ns=61.74 cold_flush_us=3.71 front_p50_ns=11.30 front_p99_ns=13.19 front_samples=7 drain_p50_ns=62.35 drain_p99_ns=65.41 drain_samples=7 flush_p50_us=2.07 flush_p99_us=3.97 flush_samples=7 teardown_ms=1.334 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal_forced sink=null producers=4 messages=20000 rounds=7 init_ms=0.021 cold_front_ns=399.96 cold_drain_ns=62.15 cold_flush_us=427.54 front_p50_ns=14.10 front_p99_ns=21.30 front_samples=7 drain_p50_ns=50.10 drain_p99_ns=59.33 drain_samples=7 flush_p50_us=0.46 flush_p99_us=1.37 flush_samples=7 teardown_ms=1.240 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=minimal_forced sink=file producers=4 messages=10000 rounds=7 init_ms=0.149 cold_front_ns=550.65 cold_drain_ns=64.22 cold_flush_us=6.49 front_p50_ns=14.02 front_p99_ns=21.47 front_samples=7 drain_p50_ns=64.20 drain_p99_ns=67.32 drain_samples=7 flush_p50_us=2.42 flush_p99_us=11.01 flush_samples=7 teardown_ms=1.618 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=default sink=null producers=1 messages=20000 rounds=7 init_ms=0.022 cold_front_ns=179.13 cold_drain_ns=120.03 cold_flush_us=0.43 front_p50_ns=11.26 front_p99_ns=11.70 front_samples=7 drain_p50_ns=54.16 drain_p99_ns=77.69 drain_samples=7 flush_p50_us=0.29 flush_p99_us=1.96 flush_samples=7 teardown_ms=0.797 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=default sink=file producers=1 messages=10000 rounds=7 init_ms=0.138 cold_front_ns=298.17 cold_drain_ns=76.41 cold_flush_us=8.09 front_p50_ns=11.27 front_p99_ns=12.85 front_samples=7 drain_p50_ns=84.16 drain_p99_ns=118.53 drain_samples=7 flush_p50_us=2.10 flush_p99_us=4.56 flush_samples=7 teardown_ms=1.588 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=default sink=null producers=4 messages=20000 rounds=7 init_ms=0.023 cold_front_ns=668.57 cold_drain_ns=54.90 cold_flush_us=1.83 front_p50_ns=60.46 front_p99_ns=85.08 front_samples=7 drain_p50_ns=54.92 drain_p99_ns=73.94 drain_samples=7 flush_p50_us=0.48 flush_p99_us=10.06 flush_samples=7 teardown_ms=2.688 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=default sink=file producers=4 messages=10000 rounds=7 init_ms=0.265 cold_front_ns=673.76 cold_drain_ns=77.94 cold_flush_us=5.52 front_p50_ns=29.72 front_p99_ns=43.47 front_samples=7 drain_p50_ns=85.51 drain_p99_ns=114.02 drain_samples=7 flush_p50_us=4.07 flush_p99_us=5.06 flush_samples=7 teardown_ms=1.995 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=full sink=null producers=1 messages=20000 rounds=7 init_ms=0.036 cold_front_ns=172.46 cold_drain_ns=57.16 cold_flush_us=0.47 front_p50_ns=11.25 front_p99_ns=12.46 front_samples=7 drain_p50_ns=57.68 drain_p99_ns=86.71 drain_samples=7 flush_p50_us=0.29 flush_p99_us=1.51 flush_samples=7 teardown_ms=0.808 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=full sink=file producers=1 messages=10000 rounds=7 init_ms=0.276 cold_front_ns=302.10 cold_drain_ns=121.91 cold_flush_us=3.39 front_p50_ns=11.73 front_p99_ns=13.11 front_samples=7 drain_p50_ns=161.06 drain_p99_ns=201.59 drain_samples=7 flush_p50_us=2.69 flush_p99_us=3.52 flush_samples=7 teardown_ms=2.687 calls=80000 delivered_rounds=8 delivered_ok=1
BURST pattern=full sink=null producers=4 messages=20000 rounds=7 init_ms=0.028 cold_front_ns=376.27 cold_drain_ns=57.79 cold_flush_us=0.75 front_p50_ns=51.35 front_p99_ns=66.73 front_samples=7 drain_p50_ns=58.24 drain_p99_ns=73.64 drain_samples=7 flush_p50_us=0.57 flush_p99_us=4.43 flush_samples=7 teardown_ms=1.180 calls=160000 delivered_rounds=8 delivered_ok=1
BURST pattern=full sink=file producers=4 messages=10000 rounds=7 init_ms=0.975 cold_front_ns=754.43 cold_drain_ns=122.19 cold_flush_us=5.59 front_p50_ns=33.47 front_p99_ns=71.42 front_samples=7 drain_p50_ns=160.78 drain_p99_ns=206.19 drain_samples=7 flush_p50_us=4.51 flush_p99_us=5.66 flush_samples=7 teardown_ms=2.970 calls=80000 delivered_rounds=8 delivered_ok=1
STREAM pattern=minimal sink=null samples=10000 warmup=500 cold_ns=3262024.00 p50_ns=211.00 p99_ns=261.00 max_ns=6412.00 calls=10601 init_ms=0.041 teardown_ms=0.620 delivered_ok=1
STREAM pattern=minimal sink=file samples=10000 warmup=500 cold_ns=2793179.00 p50_ns=220.00 p99_ns=261.00 max_ns=4288.00 calls=10601 init_ms=1.200 teardown_ms=0.777 delivered_ok=1
STREAM pattern=minimal_forced sink=null samples=10000 warmup=500 cold_ns=2629577.00 p50_ns=241.00 p99_ns=311.00 max_ns=55797.00 calls=10601 init_ms=0.014 teardown_ms=0.619 delivered_ok=1
STREAM pattern=minimal_forced sink=file samples=10000 warmup=500 cold_ns=2783932.00 p50_ns=240.00 p99_ns=271.00 max_ns=19758.00 calls=10601 init_ms=0.051 teardown_ms=0.793 delivered_ok=1
STREAM pattern=default sink=null samples=10000 warmup=500 cold_ns=2571416.00 p50_ns=240.00 p99_ns=270.00 max_ns=23505.00 calls=10601 init_ms=0.025 teardown_ms=0.595 delivered_ok=1
STREAM pattern=default sink=file samples=10000 warmup=500 cold_ns=2612595.00 p50_ns=251.00 p99_ns=1543.00 max_ns=36409.00 calls=10601 init_ms=0.051 teardown_ms=0.874 delivered_ok=1
STREAM pattern=full sink=null samples=10000 warmup=500 cold_ns=2697947.00 p50_ns=241.00 p99_ns=281.00 max_ns=29547.00 calls=10601 init_ms=0.030 teardown_ms=0.587 delivered_ok=1
STREAM pattern=full sink=file samples=10000 warmup=500 cold_ns=2576565.00 p50_ns=271.00 p99_ns=1924.00 max_ns=24467.00 calls=10601 init_ms=0.061 teardown_ms=1.028 delivered_ok=1
FLUSH pattern=minimal sink=null samples=200 batch=64 cold_us=6.753 p50_us=2.104 p99_us=3.787 max_us=6.002 calls=14144 init_ms=0.027 teardown_ms=0.591 delivered_ok=1
FLUSH pattern=minimal sink=file samples=200 batch=64 cold_us=16.091 p50_us=3.056 p99_us=4.399 max_us=4.699 calls=14144 init_ms=0.147 teardown_ms=0.819 delivered_ok=1
FLUSH pattern=minimal_forced sink=null samples=200 batch=64 cold_us=4.890 p50_us=2.054 p99_us=3.556 max_us=3.597 calls=14144 init_ms=0.017 teardown_ms=0.604 delivered_ok=1
FLUSH pattern=minimal_forced sink=file samples=200 batch=64 cold_us=21.842 p50_us=3.978 p99_us=7.243 max_us=8.235 calls=14144 init_ms=0.047 teardown_ms=0.859 delivered_ok=1
FLUSH pattern=default sink=null samples=200 batch=64 cold_us=16.301 p50_us=2.074 p99_us=3.427 max_us=37.972 calls=14144 init_ms=0.026 teardown_ms=0.584 delivered_ok=1
FLUSH pattern=default sink=file samples=200 batch=64 cold_us=16.632 p50_us=5.089 p99_us=6.402 max_us=6.854 calls=14144 init_ms=0.055 teardown_ms=0.850 delivered_ok=1
FLUSH pattern=full sink=null samples=200 batch=64 cold_us=11.342 p50_us=2.235 p99_us=3.096 max_us=3.487 calls=14144 init_ms=0.018 teardown_ms=0.583 delivered_ok=1
FLUSH pattern=full sink=file samples=200 batch=64 cold_us=22.834 p50_us=11.552 p99_us=14.127 max_us=39.645 calls=14144 init_ms=0.069 teardown_ms=1.312 delivered_ok=1
STOP pattern=minimal sink=null samples=14 iterations=15 batch=1000 cold_ms=0.035 p50_ms=0.017 p99_ms=0.047 max_ms=0.047 calls=16000 delivered_ok=1
STOP pattern=minimal sink=file samples=14 iterations=15 batch=1000 cold_ms=0.086 p50_ms=0.038 p99_ms=0.177 max_ms=0.177 calls=16000 delivered_ok=1
STOP pattern=minimal_forced sink=null samples=14 iterations=15 batch=1000 cold_ms=0.033 p50_ms=0.005 p99_ms=0.021 max_ms=0.021 calls=16000 delivered_ok=1
STOP pattern=minimal_forced sink=file samples=14 iterations=15 batch=1000 cold_ms=0.061 p50_ms=0.036 p99_ms=0.076 max_ms=0.076 calls=16000 delivered_ok=1
STOP pattern=default sink=null samples=14 iterations=15 batch=1000 cold_ms=0.042 p50_ms=0.010 p99_ms=0.022 max_ms=0.022 calls=16000 delivered_ok=1
STOP pattern=default sink=file samples=14 iterations=15 batch=1000 cold_ms=0.079 p50_ms=0.052 p99_ms=0.080 max_ms=0.080 calls=16000 delivered_ok=1
STOP pattern=full sink=null samples=14 iterations=15 batch=1000 cold_ms=0.013 p50_ms=0.004 p99_ms=0.318 max_ms=0.318 calls=16000 delivered_ok=1
STOP pattern=full sink=file samples=14 iterations=15 batch=1000 cold_ms=0.166 p50_ms=0.143 p99_ms=0.415 max_ms=0.415 calls=16000 delivered_ok=1
```
