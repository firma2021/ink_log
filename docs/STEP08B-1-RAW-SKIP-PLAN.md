# ink_log Step 08B-1 计划：legacy-compatible raw-only Pattern 跳过优化

## 边界与目标

仅实现能保持当前 `LogRecordView.message` 与 `JsonEventSink` 输出逐字节一致的 raw-only Pattern 跳过优化；不增加 `raw_message`、不实现 native raw、不支持无/多 Message、Message 后 Literal 或自定义 Field 的 Pattern-free 路径；不改 SPSC 帧布局、flush/stop/票据/Sink 生命周期、动态配置，不引入每条日志 mutex/shared_ptr/堆分配。

## 1. 唯一生产分类与截断 helper

新增 `src/raw_pattern.hpp`（唯一分类来源，替换 Step08A 测试原型分类器副本）：

- header-safe 字段集合：`Literal`、`LogLevelField`（长度取决于 level_name）、`Time`（固定 23B）；其余（`Message` 仅作末尾 body、`TimeFmt`、`SourceLocation/Full`、`ThreadId`、`ThreadName`、`ProcessId`、`LoggerName`、自定义 Field）均为 unsafe。
- `RawPatternSafety<PatternType>` 提供：
  - `legacy_skip_safe`：恰好一个 `Message` 且位于最后 + 前置字段全部 header-safe；
  - `pattern_uses_shared_time`（沿用 Step06A `pattern_needs_shared_time_v`）；
  - 固定 `header_len(Level)`（编译期/constexpr：Literal size + LogLevelField level_name size + Time 23 + Message 0）；
  - `header_fits(Level)`：header_len <= 1023；
  - `message_space(Level)`：(1024-1) - header_len，header 不 fit 时为 0；
  - `legacy_skip_available<Level>()`：编译期开关 && legacy_skip_safe && header_fits；
  - `needs_full_pattern<Level>()` / `needs_full_pattern_structurally()`。
- 截断 helper `legacy_raw_message_in_place` / `legacy_raw_message_from_view`：严格复刻当前 `Message::format_to` 与 trampoline `\n` 追加/`body_view` 去尾换行规则，包括 `header_len + message_len == 1023` 时旧规则去掉用户尾换行、以及截断时 `space-1` 字节预算与 `...<truncated>` marker；无堆/TLS/额外分配。
- 编译期回退开关 `INK_LOG_ENABLE_LEGACY_RAW_SKIP`（默认 1）；置 0 时 `legacy_skip_available` 全 false，所有路径回退完整 Pattern，不改帧布局/公开 API。

## 2. 异步路径

- `AsyncLogger::post` lambda 新增编译期 skip 分支（`raw_pattern_legacy_skip_available_v<PatternType, Level>` && 当前 SinkList 无 rendered_text Sink && 有 raw Sink）：
  - 仍按原路径捕获/写入帧、payload 不变；lambda 仍解码一次闭包/变长参数、析构守卫不变；
  - `std::vformat_to` 一次写入消费端 `FormattedMsg` 缓冲（Core 局部，`out` = `msg.buf`，在 dispatch 期间有效），不调用 `format_pattern`；
  - `legacy_raw_message_in_place` 原地按 header_len 预算生成最终 message；返回 `out+size` 复用 trampoline 现有换行/`body_view` 逻辑；
  - 格式化异常由 trampoline 捕获：`record_view.valid=false`，不写半条；闭包 guard 正常析构；
  - 混合 raw+rendered 因 SinkList 存在 rendered_text Sink 不进入 skip，保持消息一次解码 + Pattern 一次渲染；unsafe Pattern 自动走原完整路径。
- `Trampoline` 帧头、frame_size、闭包布局、metadata 位置均不变。

## 3. 同步路径

- `SyncLogger::impl_view<Level>` 编译期判定引发 `kRawOnlyPatternSkip`：
  - 调用方已完成一次消息格式化（原宏路径栈缓冲/超长既有回退或 no-macro std::vformat 不变）；
  - safe raw-only 在锁内用 `legacy_raw_message_from_view` 写入栈上 `FormattedMsg.buf`，直接构造 `LogRecordView`（message/source/logger/event/thread/valid）并分发；不调用 `format_pattern`；
  - 空消息 valid 仍为 true；unsafe Pattern 或混合 raw+rendered 回退原完整 Pattern 分支；
  - 不新增堆分配；长消息既有宏 `std::format` 回退行为保留并单独统计（不把 Pattern skip 与既有分配回退混为一个结论）。

## 4. 公开 Runtime Sink 组合

- `public_api.hpp` 将编译期桥接集合扩展为 3 组合 × 2 PatternPreset × 2 同步/异步 × 2 事件元数据 = **24** 个 `EngineVariant` 可选引擎：
  - `raw_only`: `RawPlainRuntimeSinks` (`PublicRawBridge<false>`) / `RawMetaRuntimeSinks` (`PublicRawBridge<true>`)；
  - `rendered_only`: `RenderedPlainRuntimeSinks` (`PublicLineBridge<false>`) / `RenderedMetaRuntimeSinks` (`PublicLineBridge<true>`)；
  - `mixed`: `MixedPlainRuntimeSinks` / `MixedMetaRuntimeSinks`。
- `PublicLineBridge<true>` 仅在显式 rendered-only + producer metadata 需求时使用，trait 声明生产者事件/线程需求；raw-only 不包含 LineBridge，因此 `kNeedsRenderedLine=false`，不会构造 RenderedLine，并可走 Pattern skip。
- `RuntimeState` 配置阶段由 `DispatchPlan.requirements.needs_raw_record/needs_rendered_text` 一次性选择组合、pattern、meta，再构造对应 `AsyncLogger`/`SyncLogger`；复用现有 Core/SPSC/线程/RuntimeSink，不创建第二套引擎；`requirements()` 仍只配置阶段调用一次。
- 增加 24 变体 `static_assert` 与各 SinkList trait 的 raw/rendered/producer-metadata/raw-record/rendered-line 静态检查。

## 5. 测试与基准计划

- 新增 `test/39_raw_only_skip_test.cpp` + CMake 注册 enabled（默认宏）与 disabled (`INK_LOG_ENABLE_LEGACY_RAW_SKIP=0`) 两个 CTest 目标，compile definition `INK_LOG_ASYNC_TEST_HOOKS` 仅测试计数；`format_pattern` 仅在该宏下提供 `on_pattern_format_collect` 钩子。
- 测试覆盖：安全分类与 header/空间/共享时间/needs_full_pattern；Minimal/Default async/sync safe 与同输出 fallback 参考 Pattern 的逐字节 parity；short/long/multiline/控制字符/尾换行/精确 header 预算边界/H0 边界/超预算回退；无 Message/多 Message/Message 后 Literal/自定义 Field 读取 ctx.msg/header_len unsafe 回退与 Pattern/Field 计数；混合 raw+rendered Pattern 一次 + 多 raw 共享同一 message 指针；JsonEventSink 输出逐字节兼容；公开 Runtime raw-only/rendered-only/mixed（async/sync、Default/Minimal、producer metadata）；requirements 单次；格式化异常恢复/闭包析构/非拥有视图；disabled 目标全量回归。
- 新增 `bench/16_raw_only_implemented.cpp`，由 `bench_raw_only_implemented`（新）与 `bench_raw_only_implemented_legacy`（宏 0 旧路径）两个 CMake 目标编译：同 Sink 工作量/队列/flush/冷热分离/7 轮/128B/1KiB/8KiB/64KiB；测 async rendered/raw/raw+rendered、sync rendered/raw、前端/drain/e2e/分配/Pattern 调用；同进程增加 `ReferenceMinimalPattern`（ZeroWidthField 强制 fallback 但输出/格式化路径相同）对照。
- 保留 Step07A/07B (`bench/14`)、Step08A (`bench/15`) 重跑与所有回归测试；保留 TSan `17_pipeline_test` 历史说明。
