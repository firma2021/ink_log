# ink_log Step 08B-1 实施报告：legacy-compatible raw-only Pattern 跳过优化

状态：已实现 legacy-compatible raw-only Pattern skip 生产路径、唯一 Pattern 分类/截断规则、异步/同步 skip 分支、安全回退、公开 Runtime 三种 Sink 组合（24 个编译期 EngineVariant）、测试 39（enabled/disabled 回滚双目标）、`bench/16_raw_only_implemented.cpp`（新/旧双目标）与全量验证。未增加 `LogRecordView.raw_message`，未改变 `JsonEventSink` 语义、SPSC 帧布局、flush/stop/票据/Sink 生命周期或动态配置。

## 1. 实际修改的生产代码

- **`src/raw_pattern.hpp`（新增，唯一生产分类来源）**
  - `RawHeaderFieldTraits<Field>`：仅 `Literal`、`LogLevelField`、`Time`（固定 23B）为 header-safe；`Message` 仅允许末尾 body（不计 header）；`TimeFmt`、`SourceLocation/Full`、`ThreadId`、`ThreadName`、`ProcessId`、`LoggerName`、自定义/未知 Field 全部 unsafe。
  - `RawPatternSafety<PatternType>`：唯一分类 trait，提供：
    - `legacy_skip_safe`（恰好一个 `Message` 且位于最后 + 前置全部 header-safe）；
    - `pattern_uses_shared_time`（沿用 `pattern_needs_shared_time_v`）；
    - `header_len(LogLevel)` / `header_len<Level>()`（Literal size + LogLevelField `level_name(level).size()` + Time 23）；
    - `header_fits(LogLevel)`（`header_len <= 1023`）；
    - `message_space(LogLevel)`（`1023 - header_len`，header 不 fit 时为 0）；
    - `legacy_skip_available<Level>()`（编译期宏 ⇄ 结构安全 ⇄ header fits）；
    - `needs_full_pattern_structurally()` / `needs_full_pattern<Level>()`。
  - `legacy_raw_message_in_place` / `legacy_raw_message_from_view`：复刻当前 `Message::format_to` + trampoline 尾部换行/`body_view` 去尾换行规则，包括：
    - `total <= space` 不截断；消息中含 `\n` 原样保留；
    - `total > space` 使用 `space - 1` 预算、`...<truncated>` 14B marker，截断长度与旧路径逐字节一致；
    - 旧路径特殊边界 `header_len + message_len == 1023` 且末尾为 `\n` 时去掉该换行（profile 与旧 `body_view` 一致）；
    - `header_len > 1023` 返回 fallback 信号，调用方走完整 Pattern；
    - 不分配、不依赖 TLS、不增加缓冲区。
  - 编译期回退开关：
    ```cpp
    #ifndef INK_LOG_ENABLE_LEGACY_RAW_SKIP
        #define INK_LOG_ENABLE_LEGACY_RAW_SKIP 1
    #endif
    inline constexpr bool kRawSkipOptimizationEnabled = INK_LOG_ENABLE_LEGACY_RAW_SKIP != 0;
    ```
    置 0 时 `legacy_skip_available` 全 false，所有 safe Pattern 回到原完整 Pattern 路径；不改帧布局/公开 API。
- **`src/format.hpp`**：仅在 `INK_LOG_ASYNC_TEST_HOOKS` 下增加 `ink_log_test_hook::on_pattern_format_collect` 钩子并在 `format_pattern` 调用；正式构建（无该宏）无任何计数代码/热路径指令（预处理计数 0）。
- **`src/async_logger.hpp`**：
  - include `raw_pattern.hpp`。
  - `post` lambda 增加编译期分支 `kRawOnlyPatternSkip = raw_pattern_legacy_skip_available_v<PatternType, Level> && !SinkListRequirementsTrait<SinksType>::value.needs_rendered_text && sink_list_uses_raw_record_v<SinksType>`。
  - skip 分支：保留原闭包捕获/变长参数解码/`source_out` 赋值与 guard；用 `BoundedCharOutput{msg.buf, 1024}` + `std::vformat_to` 直接写入消费者 `FormattedMsg.buf`（Core 局部，dispatch 期间有效），调用 `legacy_raw_message_in_place`，返回 `out + body.size` 复用 trampoline 既有换行/`body_view` 逻辑；不调用 `format_pattern`；无 lambda 局部缓冲悬空引用。
  - 格式化异常仍由 trampoline 捕获：`record_view.valid=false`，不写半条；闭包 guard 仍析构。
  - 混合 raw+rendered 因 SinkList `needs_rendered_text=true` 不进入 skip；unsafe Pattern 走原完整路径；帧头/帧大小/闭包布局/SPSC 不变。
- **`src/sync_logger.hpp`**：
  - include `raw_pattern.hpp`；
  - `impl_view<Level>` 增加编译期 `kRawOnlyPatternSkip` 分支：从调用方已有消息视图（宏栈缓冲/超长既有 `std::format` 回退或 no-macro standard path）用 `legacy_raw_message_from_view` 写入栈上 `FormattedMsg.buf`，构造 `LogRecordView`（message/source/logger/event_time/thread/valid=true）并 `dispatch_all_sinks_sync`；不调用 `format_pattern`；
  - unsafe Pattern 或混合 raw+rendered 走原 `FormatContext + format_pattern` 分支；不新增分配；既有同步宏 >1024B `std::format` 回退分配行为保留（与本优化分开测量）。
- **`src/public_api.hpp`**：
  - 新增 `PublicSinkCombo { raw_only, rendered_only, mixed }` 与 6 个 SinkList 组合：
    - `RawPlainRuntimeSinks = SinkList<PublicRawBridge<false>>`
    - `RawMetaRuntimeSinks = SinkList<PublicRawBridge<true>>`
    - `RenderedPlainRuntimeSinks = SinkList<PublicLineBridge<false>>`
    - `RenderedMetaRuntimeSinks = SinkList<PublicLineBridge<true>>`（`<true>` 特化 producer event/thread flags 为 true）
    - `MixedPlainRuntimeSinks = SinkList<PublicRawBridge<false>, PublicLineBridge<false>>`
    - `MixedMetaRuntimeSinks = SinkList<PublicRawBridge<true>, PublicLineBridge<false>>`
  - `AsyncPublicEngine<Pattern, WithMeta, Combo>` / `SyncPublicEngine<Pattern, WithMeta, Combo>` 与 `EngineVariant` 扩展覆盖 **Default/Minimal × async/sync × meta on/off × 3 Sink 组合 = 24** 个可选引擎；增加 `static_assert(std::variant_size_v<EngineVariant> == 24)` 以及各 SinkList 的 raw/rendered/producer-metadata/raw-record/rendered-line 静态检查。
  - `RuntimeState` 配置阶段由 `DispatchPlan.requirements.needs_raw_record/needs_rendered_text` 一次性选择组合；`with_meta` 来自 `needs_event_metadata/needs_producer_thread`；`make_async_public_engine`/`make_sync_public_engine` 按组合的桥接 tuple 构造既有 `AsyncLogger`/`SyncLogger`；raw-only 不含 `LineBridge`，`kNeedsRenderedLine=false`，不会无条件构造 `RenderedLine`；`requirements()` 仍只调用一次，热路径无新增分配/mutex/shared_ptr。
- **`src/log.hpp`**：在 `format.hpp` 后加入 `raw_pattern.hpp`。
- **`log.hpp`**：`python3 amalgamate.py src/log.hpp -o log.hpp --force` 重新生成（30 文件、359572 字节、sha256 `49e7cb7b40ba573bfeaf07653588ef6e15a0e45349e313553d3410055d785153`），再次生成 `cmp` 逐字节一致；正式预处理 `on_pattern_format_collect`/`on_shared_time_collect`/`on_producer_event_time_collect` 计数均为 0。

## 2. 逐字节兼容证据

- **只保留一种 legacy 语义**：`LogRecordView.message` 仍为旧 `body_view()` 去掉尾部换行的结果；所有 skip 路径仅通过 `RawPatternSafety` + `legacy_raw_message_*` 重建成完全相同的字节。`JsonEventSink` 仍读取 `message`，不新增 `raw_message` 字段/标志。
- **`test/39_raw_only_skip_test.cpp`（8 cases / 132 assertions；enabled 与 disabled 两个编译目标均通过）**：
  - MinimalPattern async/sync raw-only 对同输出 fallback 参考 Pattern（`ReferenceMinimalPattern` 含 `ZeroWidthField`，强制完整 Pattern 且 header 实际输出相同）逐字节相等；消息覆盖 `"hello"`、多行 `"line1\nline2"`、控制字符 `"ctrl\x01\t\r end"`、尾换行 `"trailing newline\n"`、2048B 长消息（1016B + `...<truncated>`）。
  - DefaultPattern async raw-only 与 `ReferenceDefaultPattern` 短/长消息逐字节相等；长消息 body 为 989B + marker（因默认 header_len=33）。
  - 精确 header 预算边界 `NearBudgetPattern`（Literal 1017 + Minimal header 6 = 1023）：`"abcdefg"`→`"...<t"`（space=6、截断预算5 marker前缀）、`"abcde\n"`→`"abcde"`（旧规则占满1023时去尾换行）、`"abcdef"`→`"abcdef"`；async/sync 均与 fallback 参考相等。
  - `Pattern<Message>`（header_len=0）边界：1023B 尾换行→1022B、1023B 非换行→1023B、1024B→1008B 前缀+marker（1022B）；与 fallback 参考相等。
  - `OverBudgetPattern`（header_len=1024）：结构 header-safe 但 `legacy_skip_available=false` 回退完整 Pattern，Pattern 调用计数=1/条，body 为空且 `valid=true`。
  - Unsafe Pattern 回退：`NoMessagePattern`→`"INFO"`、`MultipleMessagePattern`→最后 Message body、`LiteralAfterPattern`→`"msg tail"`、`MsgReaderPattern`/`HeaderLenPattern` 自定义 Field 调用计数=输入条数、Pattern 调用计数=输入条数；`TimeFmt`/`ThreadName`/`SourceLocation`/未知自定义 Field 分类 false。
  - JsonEventSink enabled/disabled 输出对参考 fallback Pattern：normalize time 后逐字节相等；thread/level/引号/反斜杠/`\u0001`/换行转义全部固定；测试包含 `safe_calls==0`（enabled）或 `==1`（disabled），`ref_calls==1`。
- **`bench/16`** 所有 raw-only old/new/reference 场景 `sink_bytes_per_msg` 完全一致（128B=128.00；1KiB/8KiB/64KiB=1016.00）；rendered-only=1023.00，mixed 两路合计=2039.00（与 raw-only 不同输出语义，单独列示，不直接混比）。
- 旧有 `test/34` Json legacy/event 差分、`test/36` 公开 API 差分、`test/38` 语义样例全部继续通过；disabled 回滚目标下 JsonEventSink 字节差分仍通过。

## 3. Pattern 调用次数与 unsafe 回退证据

`format_pattern` 测试钩子只在 `INK_LOG_ASYNC_TEST_HOOKS` 编译下存在（正式构建预处理符号 0），`test/39` 与 `bench/16` 测量：

| 场景（100 条消息，enabled skip） | Pattern 调用数 |
| --- | --- |
| Minimal async raw-only（safe skip） | **0**（disabled 目标=100） |
| Minimal sync raw-only（safe skip） | **0**（disabled 目标=100） |
| 同输出 fallback `ReferenceMinimalPattern`（ZeroWidthField） | **100** |
| rendered-only（Minimal） | **100** |
| raw + rendered 混合（Minimal） | **100**（每条只执行一次，不是 raw+rendered 各一次/200） |
| 无 Message / 多 Message / Message 后 Literal / 自定义 ctx.msg/header_len | 各 **100**（全部回退完整 Pattern） |
| header 超预算 `OverBudgetPattern` | **1/条**（回退，不会 skip） |
| 格式化异常记录（ThrowArg）再下一条正常 | enabled 0；disabled 第一条格式化抛异常未进 Pattern、第二条 1 |

`bench/16` 原始输出：
- 新目标（`skip_enabled=1`）：`PATTERN_COUNT ... raw_async=0 ref_raw_async=100 rendered_async=100 mixed_async=100 raw_sync=0 ref_raw_sync=100`
- legacy 目标（`skip_enabled=0`）：`PATTERN_COUNT ... raw_async=100 ref_raw_async=100 rendered_async=100 mixed_async=100 raw_sync=100 ref_raw_sync=100`

## 4. 公开 Runtime 三种 Sink 组合验证

`test/39` 编译期与运行期覆盖：

- **编译期**：`std::variant_size_v<EngineVariant> == 24`；`RawPlainRuntimeSinks` 无 rendered / 有 raw / 无 RenderedLine；`RenderedPlainRuntimeSinks` 有 rendered / 无 raw / 有 RenderedLine；`MixedPlainRuntimeSinks` 有 raw+rendered+line；Meta 变体 producer event/thread flags 为 true，Plain 为 false；`PublicLineBridge<true>` 特化 meta flags；`PublicRawBridge<false/true>` trait 保持。
- **运行期 async**：
  - raw-only（Minimal，无 meta）：`record_calls==N`、`line_calls==0`、`requirements_calls==1`、`message` 正确、Pattern 调用 = 0（enabled）/N（disabled）；
  - rendered-only：`record_calls==0`、`line_calls==N`、`line_text=="INFO: pub line 3\n"`、Pattern 调用=N；
  - mixed raw+rendered：`record_calls==N`、`line_calls==N`、raw `message` 与 line text 正确、Pattern 调用=N（不是 skip、也不重复渲染）；
  - raw-only DefaultPattern + 生产者元数据（producer event/thread flags）：`RawMetaRuntimeSinks` 路径；生产者线程退出后 ManualPump flush 仍得到 `event_time`、`producer_thread_name=="step08b1-producer"`、`thread_id`、`source` 含本测试文件、`logger=="runtime"`、`level=info`、message 正确；Pattern 调用 =0（enabled）/1（disabled）。
- **运行期 sync**：`ink_log::sync` raw-only Minimal 跳过 Pattern（Pattern 0 enabled / N disabled），`requirements_calls==1`、raw message 正确；mixed raw+rendered Pattern 1/条、raw/line 各 N；rendered-only Pattern N。
- `Sink` 生命周期/异常：`TestRuntimeSink` 回调仅在 dispatch 期间读取 `LogRecordView.message/source/thread/event_time` 并复制保存，不保存非拥有视图；格式化异常记录不调用 raw Sink（valid=false），下一条恢复。

## 5. 分配与性能数据

### 5.1 `bench/16_raw_only_implemented.cpp`（生产实现新/旧路径；两轮）

两个 CMake 目标：`bench_raw_only_implemented`（`skip_enabled=1`）和 `bench_raw_only_implemented_legacy`（`skip_enabled=0`）；相同 MinimalPattern/info/16MiB/Block/相同 no-op atomic Sink/相同 flush；128B×10000、1KiB×2000、8KiB×200、64KiB×40，冷启动首轮 + 稳态 7 轮 + 分配窗口。另同源码含 `RAW_ONLY_REFERENCE`（`ReferenceMinimalPattern`：`BenchZeroWidthField` 特化 `IsBuiltinMsgSafeField=true` 保持 bounded async mode2、分类 unsafe 回退完整 Pattern；输出与 Minimal 逐字节相同，仅多一次零宽 Field 调用），用于同进程对照旧完整 Pattern。

新目标同进程（new RAW_ONLY vs fallback reference）关键稳态 P50（ns/msg，Run1 / Run2）：

| 大小 | Async drain new / ref | Async e2e new / ref | Sync p50 new / ref | Sync allocs/msg new / ref |
| --- | --- | --- | --- | --- |
| 128B | 120.62 / 122.81；79.77 / 86.33 | 134.67 / 146.30；95.22 / 102.39 | 99.98 / 114.76；68.01 / 80.83 | 0 / 0 |
| 1KiB | 635.66 / 668.51；454.30 / 470.62 | 661.35 / 687.36；477.74 / 488.89 | 108.64 / 150.78；81.22 / 86.20 | 0 / 0 |
| 8KiB | 5151.27 / 5021.87；3506.51 / 3517.03 | 4934.70 / 4968.17；3523.34 / 3531.51 | 963.47 / 975.79；694.06 / 711.04 | **1 / 1**（既有宏 >1024 `std::format` 回退） |
| 64KiB | 40385.90 / 38549.70；27738.80 / 29933.92 | 38833.72 / 38647.62；27630.85 / 27584.03 | 7014.23 / 7140.95；5023.98 / 4970.88 | **1 / 1**（既有宏回退，未被本优化改变） |

- 新 skip 在短/中消息带来可测收益：async drain/e2e 约 2–8%（128B/1KiB；8KiB/64KiB 由字符串格式化/拷贝主导，收益在 ±3% 噪声内）；sync 4–16% 左右（Run1 1KiB 参考值波动较大，给出两轮原始值，不将其归因于优化绝对值）；所有场景 `allocs_manual=0`/`allocs_e2e=0`，sync 8KiB/64KiB old/new 均为 1 次/消息（既有宏 >1024 `std::format` 回退，与 Pattern skip 分开记录，优化未增加新分配，也未改变既有回退分配）。
- 前端提交成本 new/ref 基本一致（29.02–29.92ns 128B Run1 等），因为生产者帧捕获/布局未变；冷启动轮与稳态 7 轮分开记录（`cold_front_ns`/`cold_e2e_ns` 等，见原始输出）。
- legacy 目标旧路径（`skip_enabled=0`）`RAW_ONLY` 与 new 目标 `RAW_ONLY_REFERENCE` 一致：128B bytes=128.00，1KiB/8KiB/64KiB bytes=1016.00，交付 100%；两个目标 raw output 逐字节相同。
- 主机频率在独立进程间波动明显（同轮参考/新目标作同进程对照；原始 two-run 文件保存在 `/home/firma/ink_log_step08b1_work/bench16_{new,old}_run{1,2}.txt`）。benchmark 编译了 `INK_LOG_ASYNC_TEST_HOOKS` 仅为 Pattern 调用计数诊断：计时阶段 hook 指针为 null，完整 Pattern 路径仅多一次 relaxed load；skip 路径不执行 format_pattern/该 load；正式构建不含 hook（见第 8 节预处理计数 0）。
- rendered-only/raw+rendered 场景单独报告（输出字节 1023/2039 与 raw-only 128/1016 不同，不与 raw-only 混为同一语义结论）；混合 raw+rendered Pattern 调用计数 100/100，无重复渲染，raw+rendered 稳态分配 0；`RENDERED` 与 `RAW_ONLY` 在相同表内仅作各自基线。

### 5.2 Step07A/07B/08A 基准回归

- `bench_public_api`（Step07A/07B 公开 API，20000×7，两轮）重跑：Run1 SYNC old 66.09 / new 91.73；ASYNC_FRONT old 18.40 / new 28.49；ASYNC_E2E old 86.09 / new 115.94；MULTI_SINK new 105.90；MULTI_LOGGER new 113.94；Run2 SYNC old 67.52 / new 88.01；ASYNC_FRONT old 18.36 / new 29.98；ASYNC_E2E old 111.89 / new 111.40；MULTI_SINK new 105.86；MULTI_LOGGER new 113.39；全部 `allocs_per_msg=0.0000`、`delivered_ok=1`，与 Step07A 报告量级一致，未因 Step08B-1 改动公开包装/生命周期热路径（新增 24 EngineVariant 仅配置期选择；日志热路径未新增同步原语/分配）。
- `bench_raw_only_design`（Step08A 基准）两轮重跑完成：全部 28 行 `delivered_ok=1`、异步/普通稳态 alloc=0、Pattern Field 计数 `raw_current=100 / proto_native_skip=0 / mixed=100` 仍正确；输出保存于 `bench15_run{1,2}.txt`（当前生产 raw-only 已实际走 skip，原型仍保留 Step08A 对比用途）。

## 6. 测试、sanitizer、示例与单头文件验证

- 新增/修改测试：
  - `test/39_raw_only_skip_test.cpp`（新增，8 cases / 132 assertions），CMake 注册 `39_raw_only_skip_test`（默认宏）与 `39_raw_only_skip_disabled_test`（`INK_LOG_ENABLE_LEGACY_RAW_SKIP=0`），均定义 `INK_LOG_ASYNC_TEST_HOOKS` 用于 Pattern 计数。
  - `test/raw_only_prototype.hpp`：移除测试分类器副本，统一委托生产 `ink_log_detail::RawPatternSafety` / `legacy_raw_message_*`；native raw_message helper 仅留 Step08A 对照。
  - `test/CMakeLists.txt`：新增 39 及其禁用回滚目标（共 38 个 CTest 目标）。
  - `bench/16_raw_only_implemented.cpp`（新增）与 `bench/CMakeLists.txt` 两个目标。
  - `docs/STEP08B-1-{RAW-SKIP-PLAN,DEEPSEEK-PROMPT,RESULT}.md`。
- 全量验证：
  - Release：`38/38` CTest 通过（0.28s）
  - Debug：`38/38` 通过（0.62s）
  - ASan+UBSan（RelWithDebInfo，`-fsanitize=address,undefined -fno-sanitize-recover=all`）：`38/38` 通过（0.95s），无报告
  - TSan（RelWithDebInfo，`-fsanitize=thread -g`）：本次 `38/38` 通过（0.72s）；排除既有 `17_pipeline_test` 绝对线程数断言为 `37/37` 通过（0.72s），无数据竞争报告
  - **保留 TSan `17_pipeline_test` 历史说明**：该用例断言 `/proc/self/task` 线程数恰为 `before+1`，TSan 内部线程可能使其失败（Step05A 最小复现 `start=1/with_thread=3`）；本次全量恰好通过，仍需保留该说明，不视为新并发问题。
  - 测试 39 连续运行：enabled 目标 **50 轮全部通过**（132 assertions / 8 cases）；disabled 回滚目标 **50 轮全部通过**（132 assertions / 8 cases）；TSan 39 enabled/disabled 各 5 轮、ASan+UBSan 39 5 轮全部通过。
  - 示例构建：Release `INK_LOG_BUILD_EXAMPLES=ON` 全量编译通过。
  - 模块化：独立 TU 包含 `src/log.hpp`、`src/raw_pattern.hpp`（含静态断言）编译/运行通过；`log.hpp` 预处理正式宏下 `on_shared_time_collect` / `on_producer_event_time_collect` / `on_pattern_format_collect` 计数均为 0。
  - 单头文件：30 文件、359572 字节、sha256 `49e7cb7b40ba573bfeaf07653588ef6e15a0e45349e313553d3410055d785153`；再次生成 `cmp` 一致。
  - 原始日志位于 `/home/firma/ink_log_step08b1_work/`（`ctest_{release,debug,asan_ubsan,tsan,tsan_exclude17}.log`、`bench16_{new,old}_run{1,2}.txt`、`bench14_run{1,2}.txt`、`bench15_run{1,2}.txt`、`loop39_50.log`、`loop39_disabled_50.log`、`amalgamate.log`、`log.hpp`、`log_preprocessed.ii`）。

## 7. 回滚验证

- 编译器回退点：`-DINK_LOG_ENABLE_LEGACY_RAW_SKIP=0`（或修改 `src/raw_pattern.hpp` 宏默认值）；`RawPatternSafety::legacy_skip_available` 全 false，async lambda/sync impl_view 的 `if constexpr` 全部进入原完整 Pattern 分支；不改变帧头/帧大小/闭包布局/公开 API/JsonEventSink 输出。
- 验证证据：`39_raw_only_skip_disabled_test` 在 Release/Debug/ASan+UBSan/TSan 全量 CTest 通过，连续 50 轮通过；测试覆盖 Minimal/Default/Header 边界全回退（Pattern 调用=输入条数）、unsafe Pattern 回退、JsonEventSink 字节差分通过、公开 Runtime raw/rendered/mixed 组合通过；legacy benchmark 目标 `bench_raw_only_implemented_legacy` 正常生成并全部输出逐字节一致。

## 8. 未实现项与限制

- **未实现 `LogRecordView.raw_message` / native raw 语义**：无 Message、多 Message、Message 后 Literal、自定义 Field（读取/修改 ctx.msg/header_len）的 Pattern 仍回退完整 Pattern；native raw 设计仅保留在 Step08A 原型/文档中，待 Step 08B-2 单独决定，不进入本阶段 API。
- **未改 Sink 生命周期/动态配置**：DispatchPlan/Sink 所有权、flush/stop/sync、block/drop/wrap、SPSC 帧布局、RuntimeSink 接口保持 Step07B/08A 状态；未增加动态 Sink 增删/版本化计划。
- **同步长消息既有分配**：超过 1024B 的同步宏仍按原行为回退 `std::format` 分配完整字符串（8KiB/64KiB 1 alloc/msg，old/new 均如此）；本阶段只跳过 Pattern，不把该既有分配的移除声称为已有收益。
- **公开 Runtime EngineVariant 编译体积**：24 个变体均为 `unique_ptr<不同 SinkList 的既有 AsyncLogger/SyncLogger>`；仅配置期选择，无热路径分配/虚调用新增，但会增加模板实例化与二进制/编译体积（本阶段未量化编译时间/二进制增长；公共 API 走既有引擎，未创建新引擎）。
- **基准限制**：`bench/16` 以 `INK_LOG_ASYNC_TEST_HOOKS` 编译以便 Pattern 调用计数诊断；计时阶段 hook 指针为 null，但完整 Pattern 路径仍有一次 relaxed load，skip 路径无该 load；正式构建无 hook（预处理计数 0）。宿主频率/调度在独立进程间波动明显，已提供同进程 `RAW_ONLY_REFERENCE` 对照和两轮原始结果；原实现旧路径的主对照仍以 legacy 宏目标与同进程参考双重提供。未覆盖跨平台/其他编译器（仅 Linux x86_64 GCC 16.2.1/libstdc++ C++23），未测更多复杂 formatter/参数类型组合的 skip 性能。
