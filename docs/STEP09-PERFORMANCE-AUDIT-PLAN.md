# ink_log Step 09 计划：性能收敛与发布前代码审计

状态：执行计划（本阶段不新增功能；只在有稳定基准证据或明确代码质量/正确性问题时修改生产代码）。

## 1. 目标与边界

Step 09 是发布前的收敛与审计阶段，目标是回答三个问题：

1. 当前架构在同步/异步、旧/新公开 API、raw/rendered/mixed、单/多 Sink、单 Runtime 多 Logger、不同 Sink 类型、128B/1KiB/8KiB/64KiB、冷启动/稳态下的性能基线是多少；
2. 现有 TLS、格式化、I/O、公开 API 包装与代码质量是否存在必须修复的问题，哪些代价应明确接受；
3. 本版本是否可以冻结，以及留给 Step 10 的发布事项。

**明确不做（out of scope）**：

- 不新增 `LogRecordView.raw_message`、native raw 语义或任意 Pattern 的 Pattern-free raw；
- 不实现运行中动态增删/替换 Sink、版本化 DispatchPlan、复杂批处理 DSL；
- 不改变旧 `sync_logger<>`/`async_logger<>`/`LoggerPipe`/旧 Sink concept/`FormattedMsg`/legacy `JsonSink` 逐字节兼容语义；
- 不改变 SPSC 帧布局、flush/stop 票据、事件时间语义、`JsonEventSink` 语义或 Sink 所有权规则；
- 不做跨平台/编译器大改；
- 不对无稳定基准收益的路径引入 `writev`/`fwrite_unlocked` 替代/`std::println(FILE*, ...)` 重写；
- 不移除已被证明有价值的 TLS，也不增加未测量的 TLS 缓存。

## 2. 最终性能基线建立方法

### 2.1 输出工作量口径

- 所有对照使用相同消息数、相同 payload 长度、相同队列容量（16 MiB）、`Overflow::block`、`MinimalPattern`、`level=info`、7 个稳态轮次 + 首轮冷启动轮；
- 不把不同 Sink 语义（如 Null/Memory vs 真实 JSON 转义 vs Rotating 轮转检查）直接当作相同输出成本横比；每行输出 `sink_input_bytes_per_msg` 校验实际输入字节量：
  - Minimal rendered 128B → 135B/msg；1KiB/8KiB/64KiB → 1023B/msg（既有 1024B FormattedMsg 截断策略）；
  - Minimal raw-only 128B → 128B/msg；更大 → 1016B/msg；
  - raw+rendered → 两者之和（128B=263B；1KiB/8KiB/64KiB=2039B/msg）；
  - 多 Sink 2×rendered → 270B/msg；
  - JSON legacy/event 分别按其 legacy rendered / event raw 语义记录，不混为同一输出工作量。
- 所有场景输出 `delivered_ok` 校验完整交付（Null/Memory 通过计数与字节，File/Json/Rotating 通过真实 Sink 写出代理计数并校验 `flush` 成功）。

### 2.2 场景矩阵

`bench/17_step09_baseline.cpp` 覆盖：

- 同步：旧 `SyncLogger` Null vs 公开 `ink_log::sync` Null；
- 异步旧 API：`AsyncLogger` ManualPump / 后台 × raw-only / rendered-only Null；
- 异步公开 API：`ink_log::Runtime`/`Logger` ManualPump / 后台 × rendered-only / raw-only / raw+rendered；
- Sink 类型（公开 async）：Memory、真实 `FileSink`（`FILE*`）、legacy `JsonSink`、`JsonEventSink`、`RotatingFileSink`；
- 拓扑：单 Runtime 2 Sink（2×rendered）、单 Runtime 4 Logger 共享后端；
- 尺寸：128B、1KiB、8KiB、64KiB（消息数 5000/1000/100/20）；
- 冷启动首轮与稳态 7 轮（按轮记录 P50/P99）；
- 分配：稳态窗口计数（`allocs_manual`/`allocs_bg`/`allocs_per_msg`）；
- 创建/销毁成本：`std::thread`、旧默认 `AsyncLogger`、公开 `Runtime`、公开 `Logger` 句柄。

### 2.3 分段指标定义

- `front_p50`：生产者提交阶段每条消息耗时（入队、notify、捕获；公开路径包括 `shared_ptr`/EngineVariant 访问器开销）；
- `manual_drain_p50`：ManualPump 调用线程 `while(poll()) {}` 排空每条消息耗时（包括后端格式化、Pattern、Sink 写回调）；
- `manual_flush_p50_us`：ManualPump 排空后显式 `flush()` 的 Sink 刷新耗时（每批一次调用）；
- `bg_e2e_p50/p99`：后台模式下从提交开始到全部 N 条被 Sink 回调接收的端到端每条消息耗时（包括前端提交与等待；不含最终 Sink flush）；
- `bg_drain_p50_us`：后台模式 front 提交完成后，等待全部 N 条交付的总等待微秒数；
- `bg_flush_p50_us`：交付完成后显式 `flush()` 的 Sink 刷新耗时；
- `cold_front_ns`/`cold_drain_ns`/`cold_bg_e2e_ns`：首轮冷启动（首次线程上下文/队列初始化等）按消息归一化值；与稳态轮分开报告；
- `manual_sync_us`/`bg_sync_us`：已排空队列上的 `sync()` 控制/持久化路径（文件类包含 flush+fsync）；
- `teardown_ms`：Logger/Runtime 析构停止、join、排空/关闭 Sink 的耗时；
- 主机为主频 `powersave` 策略，独立进程间频率与调度波动明显；两轮原始日志全部保留并并列报告，不将单轮差异直接归因于优化。

### 2.4 保存与复核

- 至少保存两轮完整原始结果：`/home/firma/ink_log_step09_work/baseline-run1.log`、`baseline-run2.log`（每轮 55 行）；
- 同时保存关联基准两轮原始结果：`bench14_run{1,2}.log`、`bench15_run{1,2}.log`、`bench16_new_run{1,2}.log`、`bench16_legacy_run{1,2}.log`、`bench01_run{1,2}.log`；
- 记录环境（GCC 16.2.1、Linux x86_64、AMD Ryzen AI 9 H 365、20 核、powersave/当前 3.54GHz）；
- 结果文档明确区分「实测」与「推断/旧阶段结论」。

## 3. TLS / `thread_local` 全量审计计划

逐一检查 `src/`（及生成单头 `log.hpp`）中全部 `thread_local` 声明，填写：

- 所属文件/对象、泛型实例化倍数；
- 拥有线程与用途；
- 生命周期、初始化时机、退出释放；
- 是否堆分配、容量增长/上限、长期保留量；
- 是否可能跨 Core/Runtime/Logger 共享及安全性；
- 是否位于默认热路径；
- 保留/修改/移除结论及「实测」或「推断」的收益依据。

除源码静态清单外，结合 `bench/17` 的稳态分配（JSON/异步/同步均为 0/msg 或既有长消息 1/msg）、`bench/01_time_format` 两轮结果与 Step 05A/05B 的既有测量/文档进行交叉核对；无独立 A/B 证据的收益标记为推断，不新增 TLS。

## 4. 格式化路径审计计划

逐项核对：

1. 同步宏路径（旧 `dispatch_sync_format` 与公开 `public_sync_macro_format`）：`should_log` 只执行一次；栈上 1024B `format_to_n`；超长既有 `std::format` 回退；
2. 同步无宏路径：旧 `SyncLogger::log_impl` 一次 `std::vformat`；公开 `public_sync_runtime_impl` 一次 bounded `vformat_to` + 既有超长 `std::vformat` 回退；
3. 异步捕获/消费格式化：参数捕获一次；变长区字符串预扫描一次长度（核查 `const char*` 是否存在重复 `strlen`）；
4. raw-only safe skip：`RawPatternSafety` 唯一分类；async/sync 仅一次 `vformat`，内容与完整 Pattern 逐字节一致；sync 从视图只复制一次；不调用 `format_pattern`；
5. unsafe Pattern 回退：无/多 Message、Message 后 Literal、自定义/依赖 `ctx.msg`/`header_len`、header 超预算等完整 Pattern 调用一次；
6. rendered-only / mixed：Pattern 每条恰好一次；mixed raw + rendered 共享同一渲染结果，不重复渲染；
7. 长消息：既有 1024B 截断/marker 语义、已知超长同步分配 1/msg 与重复格式化回退不被误报为新回退；
8. 异常路径：trampoline `ClosureGuard` 无论格式化成功与否析构闭包；格式化异常置 `valid=false`，不写半条，下一条恢复；同步异常语义保持。

## 5. 文件/控制台 I/O 审计计划

- 盘点 `FILE*`、`fwrite`、`fwrite_unlocked`、`fflush`/`fflush_unlocked`、`fsync`/`_commit`、`ofstream`、`write`、`writev`、`std::println` 的实际生产使用（benchmark 不计入生产路径）；
- 确认错误处理（`ferror`/`errno`/`clearerr`/错误回调）、短写循环、换行/多行语义与 flush vs sync 持久化语义；
- 测量实测优先：用 `bench/17` 覆盖 File/Json/Rotating 与内存对照，另以独立微基准测试单行正常日志是否意外进入多行多段写路径；
- 仅在字节级语义保持且微基准稳定显示收益时替换；Console 共享 stdout/stderr 的锁保护、std::println 单 FILE 特定优化、writev/ofstream 等没有稳定证据则保留现状并说明原因。

## 6. 公开 API 开销审计计划

- 源码审计：`ink_log::Logger` 的 `shared_ptr<RuntimeState>` 访问、`RuntimeState` 的 `accepting()` 原子检查与 `std::visit(EngineVariant)` 分发、24 个 EngineVariant 组合、`public_engine_macro` 的 noinline 隔离；
- 运行时测量：旧/新同步、异步前端、端到端、多 Sink/多 Logger（`bench/17` 与 `bench/14` 两轮），确认稳态零分配；
- 编译/对象/二进制：用相同编译器与 `-O2` 分别编译最小 TU（仅 include、旧同步、旧异步、公开异步、公开同步），记录 3/2 轮编译 wall/user/sys、`.o` 大小、`size` text/data/bss、最小链接可执行文件大小及公开桥接引擎符号数；评估 24 EngineVariant 的实例化与体积影响；
- 判断是否可接受或需要牺牲兼容性/语义做优化。

## 7. 代码质量/重复审计计划

- 核对 `SinkRequirementsTrait` 为唯一需求来源，`SinkProducerMetadataTrait` 仅派生视图；
- 核对 `RawPatternSafety` 为生产唯一 raw Pattern 分类，测试原型不再复制分类器；
- 核对 `requirements()` 仅配置阶段由 `make_dispatch_plan` 调用一次；
- 核对生产预处理结果无任何 `ink_log_test_hook`/hook 符号；
- 核对 error/flush/sync/stop 单实现/单一策略，无第二日志引擎；
- 修复明确重复/错误/过期注释（legacy raw 截断双实现、单行日志多行检测、`const char*` 双 `strlen`、错误 TLS 生命周期注释、字符串捕获注释、实验模式注释等）；
- 不为了统一风格而修改无问题的代码。

## 8. 验证门禁（全部必须通过）

1. Release 全量 CTest（39 个目标，含 39 enabled/disabled 与新增 40）；
2. Debug 全量 CTest；
3. ASan+UBSan（`detect_leaks=1:halt_on_error=1`、`halt_on_error=1`）全量 CTest；
4. TSan 全量 CTest；保留历史说明：`17_pipeline_test` 的绝对 `/proc/self/task` 线程数断言可能因 TSan 内部线程失败，另行报告排除 17 的通过结果；
5. `39_raw_only_skip_test` enabled 与 `_disabled` 回滚目标各连续 50 轮通过；ASan/UBSan/TSan 下各 5 轮通过；
6. 新增 `40_step09_audit_test` 连续 50 轮通过；
7. Release 示例全量构建；
8. 模块化头文件独立 TU 编译/运行（`src/log.hpp`、根 `log.hpp`、`src/public_api.hpp`、`src/raw_pattern.hpp`、Sink 独立头）；
9. 重新生成单头 `log.hpp`，再次生成 `cmp` 逐字节一致并记录 sha256/大小；
10. 正式预处理结果中所有测试钩子符号计数为 0；
11. 相关基准至少两轮原始结果已保存，数据完整交付校验全部通过；
12. 生成 `docs/STEP09-PERFORMANCE-AUDIT-PLAN.md`、`docs/STEP09-DEEPSEEK-PROMPT.md`、`docs/STEP09-RESULT.md`。

## 9. 冻结判据

- 修复后所有门禁通过，无新增并发/内存/字节语义回归；
- 稳态零分配（除既有长消息回退）与输出字节保持一致；
- TLS 清单完整且无未测量的新增缓存；
- 公开 API 开销与 24 EngineVariant 编译/体积代价已被量化并明确接受；
- 剩余问题均明确归入「接受成本」或「Step 10 发布事项」，不在 Step 09 继续扩大改动面。
