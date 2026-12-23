# ink_log 0.2 性能收敛计划（Step 11 / 第一阶段）

状态：0.1.0 Release Candidate 已冻结；Step 11 第一阶段只建立 0.2 性能路线图、统一基线与候选实测数据，并选择下一轮进入生产实现的项目，**本阶段不修改生产代码**（不改变日志语义、API、SPSC 布局或默认输出）。所有原型/基准与原始输出保存在 `/home/firma/ink_log_step11_work/`。

## 1. 0.2 目标与硬性边界

0.2 的目标是 **性能收敛与工程成本降低**，不是增加日志语义。第一阶段覆盖四类候选项：

- A. 公开 Runtime 的 24 个 EngineVariant 带来的编译时间、对象/最小可执行体积与运行时分发成本；
- B. 同步长消息超过 1024B 时的有界探测 + 拥有型回退二次格式化；
- C. RotatingFileSink 每条写入的本地日期/时区成本；
- D. Async Core 每线程 TLS 缓存条目残留与后续 Core 查找线性扫描成本。

**必须保持（0.2 全程）**：

1. 旧 `SyncLogger<>`/`AsyncLogger<>`/管道 DSL/旧 Sink concept/`FormattedMsg` API 兼容；
2. 新 `ink_log::Runtime`/`Logger`/工厂/`SinkConfig`/`RuntimeSink` API 兼容；
3. 默认日志输出逐字节兼容；`LogRecordView.message` 保持 legacy body 语义；JsonSink/JsonEventSink 语义不变；
4. SPSC 帧布局不变（除非先提交独立设计并证明必要）；flush/sync/stop/poll/Block/Drop/丢弃上报语义不变；
5. Sink 所有权与 Runtime 生命周期不变；稳态日志路径不新增每条日志 mutex、shared_ptr 拷贝或动态分配；
6. 不实现运行中动态增删 Sink、不实现 native `raw_message`、不实现新 Polling 策略、不切换 fmt、不照搬第三方库完整架构。

**明确不属于 0.2**：native raw 语义、任意 Pattern 的 Pattern-free raw、动态 Sink/版本化 DispatchPlan、跨进程日志消费者、新 batching DSL、Windows/macOS 全面原生重写（可做静态/条件修复与探针）、新 Sink 类型、新的公开配置选项（除候选回滚所需内部宏）。0.2 的后续实现阶段不得顺手混入这些项目。

## 2. 统一基线与测量口径

沿用 `bench/14_public_api.cpp`、`bench/15_raw_only_design.cpp`、`bench/16_raw_only_implemented.cpp`（new/legacy 双目标）、`bench/17_step09_baseline.cpp` 的口径，在 0.1.0 冻结代码上重新运行两轮并保存原始输出（目录 `/home/firma/ink_log_step11_work/baseline/`）：

- 区分冷启动、稳态 P50/P99、前端提交、ManualPump drain、后台端到端、flush、sync、stop/teardown；
- 统计分配（稳态 allocs/msg，排除首次配置/线程/TLS 初始化）、输出输入字节 `sink_input_bytes_per_msg`、交付 `delivered_ok`；
- 不把不同输出字节语义（raw-only / rendered-only / mixed / Json legacy / Json event）直接横向混比；
- 基准至少两轮，环境 Linux x86_64 + GCC 16.2.1；宿主 powersave 频率/调度波动显著（同一简单场景跨进程可差 1.5–2×），比较优先使用同轮、同命令、输出字节相同的场景，并对候选原型与对照使用相同基准程序；
- 候选 A 额外使用统一编译探针：`include_only`、`old_sync`、`old_async`、`public_async`、`public_sync`，相同 `g++ -std=c++23 -O2 -c`，记录编译 wall/user/sys、`.o` 大小、`size` text/data/bss、最小可执行文件大小；
- 候选 B 使用独立同步格式化基准（4 种 API 路径 × 128B/1KiB/8KiB/64KiB，自定义 `Payload` formatter 计数/抛异常，输出 hash/长度/marker/newline、稳态分配、TLS 峰值容量），对照/原型均使用同一基准源码；
- 候选 C 分离测量 `current_zone()`、`zoned_time`、`get_info`、候选日期缓存、正确性场景（多时区跨日/DST/时钟回退/大小轮转/时间轮转/flush interval/异常恢复/多线程串行）；
- 候选 D 测量 1/4/16/64/256 个短生命周期 Runtime 在长命线程上的 TLS 保留字节、线程退出释放、后续 Core 查找/front 延迟、drain/sync/构造语义；用自定义 `operator new` 精确追踪 `new/delete` 净字节。

**实测 vs 推断**：本计划与结果文档中凡标“实测”的数值均来自保存的原始日志/反汇编/编译产物；未单独 A/B 的收益（例如某缓存子项、D2 清理策略的预期内存回收、跨平台风险）明确标注为“推断/设计分析”，不得写成实测结论。

## 3. 候选 A：公开 Runtime 编译/体积与分发成本

### 3.1 当前基线事实

- `src/public_api.hpp` 以 `std::variant<std::unique_ptr<Engine>,...>` 容纳 24 个组合：
  `2 PatternPreset (Default/Minimal) × 2 (async/sync) × 2 (meta on/off) × 3 SinkCombo (raw_only/rendered_only/mixed)`。
- 当前 0.1.0 冻结代码编译探针（两轮）：公开 async TU 约 6.37–6.38s / `.o` 1,777,240B / 最小可执行 816,344B；公开 sync TU 约 6.03–6.05s / 1,633,752B / 751,456B；旧 async TU 3.82–3.83s / 302,968B / 198,208B；旧 sync 2.93–2.99s / 248,608B / 167,240B。公开 async 对象中 bridge/Core/SyncLogger/AsyncLogger 符号占主导，RuntimeState 控制符号仅约 3–4%。

### 3.2 候选设计

**A1：拆分同步/异步 RuntimeState（理想隔离原型）**

- 思路：`AsyncRuntimeState` 只持有 12 个 async 引擎变体，`SyncRuntimeState` 只持有 12 个 sync 引擎变体；`Runtime` 只创建 async state，`sync()` 工厂只创建 sync state；各自 Sink/计划/生命周期不变。
- 难点：公开 API 只有一个 `ink_log::Logger` 类型；若 Logger 同时持有两种 state 并用 variant/访问器，则 `log_macro/impl` 模板会同时实例化 sync+async 两组引擎，回到 24 组合；要真正按 TU 消除另一组实例化，必须：改变 `sync()`/`async()` 返回类型（破坏 API），或引入每消息类型擦除（新增热路径虚调用/回调，且任意 Args 的异步延迟捕获难以无分配/无模板地通过虚接口表达）。因此当前仅制作“单模式隔离头”原型作为**收益上界**测量：async/sync 各自只含 12 个引擎，评估独立编译/二进制上限与运行时热路径，不宣称可直接落地。

**A2：统一 mixed 桥接 SinkList（减少 variant 实例化：24→8）**

- 思路：所有公开引擎组合统一使用 `MixedPlainRuntimeSinks = SinkList<PublicRawBridge<false>, PublicLineBridge<false>>` 与 `MixedMetaRuntimeSinks = SinkList<PublicRawBridge<true>, PublicLineBridge<false>>`；`EngineVariant` 只保留 2 Pattern × 2 async/sync × 2 meta = **8 个**替代类型。运行期仍按 `DispatchPlan.raw_sinks/groups` 分发，raw-only/rendered-only/mixed 的 Sink 回调与输出字节保持不变。
- 代价/风险：raw-only 时 engine 编译期 `needs_rendered_text=true`，当前 raw-only Pattern skip 条件失效，`test/39` 的 Pattern 调用计数会从 0 变 1（输出字节仍一致）；同时 raw-only 会额外构造 `RenderedLine`/调用空 groups 的 line bridge。后续实现必须解决：用运行期 plan 标志/轻量桥接状态恢复 raw-only skip 且证明不改变帧布局、Pattern 副作用与输出；否则该测试契约不可接受。

**A3：更薄类型擦除/控制面与配置期分离（设计评估）**

- 仅将 `RuntimeState` 非模板控制方法（stop/flush/sync/set_level 等）改为虚/函数表边界无法显著减少对象/编译：实测符号分布显示 RuntimeState 控制符号仅约 3–4% 对象文本，主要成本来自 6 个 SinkList 的 Core/Logger 模板（尤其 async+sync 双份）；且若把热路径模板也类型擦除，会引入每消息间接调用/回调，与 0.2 禁止新增稳态开销冲突。列为不进入实现的设计说明，不再单独做原型。
- 将配置期工厂分发与热路径分开可减小部分 std::visit 控制面，但收益上界有限（推断 <10% 对象），除非与 A2 合并；优先级低于 A1/A2 实测原型。

### 3.3 必须验证的 A 门禁（进入实现前）

- 编译时间、`.o`/最小可执行/`size` 两轮；
- 同步前端/异步前端/ManualPump drain/后台 e2e/稳态分配/构造/flush/sync/stop 语义（原型已用统一基准/bench17 两轮测量）；
- 输出字节与交付：`bench17` 全场景 `sink_input_bytes_per_msg` 与 `delivered_ok`；测试 36/39/40/41（39 disabled 回滚与字节差分必须通过；若启用 39 Pattern 计数因 raw-only skip 策略变化需先恢复或在实施阶段显式设计并测试）；
- 若体积下降但前端/后端每条日志明显增加开销（建议阈值：同输出字节、同轮、同进程/相邻对照 >5% 稳定回退即视为明显；最终以原始两轮数据与重复测量判断），保留当前实现并记录已接受成本；
- 配置/析构/异常语义与 Sink 所有权/生命周期回归（现有 `test/36/37/40/41` + 新增专门回归）。

## 4. 候选 B：同步长消息二次格式化

### 4.1 当前事实与已知风险

- 同步宏旧/公开路径当前为 `format_to_n(1024)` 探测 + `if size > 1024` 回退 `std::format`；公开同步无宏为 `BoundedCharOutput + vformat_to` + 回退 `std::vformat`；旧同步无宏直接 `std::vformat` 返回 string。超过 1024B 时宏与公开无宏调用自定义 formatter **两次**、并伴随拥有型 string 分配（Step 09 基线普通长字符串 8KiB/64KiB 为 1 alloc/msg；本次自定义 `Payload` formatter 基准显示其本身在 `std::format` 路径下还会因内部字符串增长产生更多分配，见结果）。
- Step 05A 已测得 `std::string` TLS + `back_inserter` 方案慢且需考虑 TLS 容量/重入；本阶段重新评估更直接的输出迭代器。

### 4.2 候选设计

- **B1 受控 TLS 单遍溢出缓冲**：栈上 1024B 起始缓冲 + 首次溢出时使用线程局部连续缓冲（2048B 起 2 倍增长至 1MiB 上限；超过上限回退既有拥有型二次格式化）；使用自定义 `SpillOutputIterator` 单遍写入；≤1024B 不触碰 TLS 堆，8KiB/64KiB 稳态 0 alloc/msg；TLS 容量保留至线程退出（最大 64KiB 测试场景为 65536B）。
- **B2 拥有型单遍溢出路径**：相同迭代器但溢出使用每调用 `std::unique_ptr<char[]>` 增长（2048→…），不保留 TLS；长消息每条 3–6 次分配（取决于长度），单次 formatter 调用；
- **B3 编译期已知长度特判（设计，不原型）**：仅无可替代地覆盖固定字面量/0 参数等极少数情况；`std::format_string` 不暴露输出长度，带 `{{}}` 转义与动态参数仍需格式解析，无法避免通用单遍缓冲的收益/语义问题；列为低收益不实现。
- 统一原则：**不能静默改变自定义 formatter 调用次数或日志内容**。当前 >1024B 宏/公开无宏已是 2 次调用（Step05A 已记录风险）；任何单遍方案降到 1 次，且“第一次成功、第二次抛异常”（有副作用 formatter）的输出/异常行为会从抛出并丢弃变为成功写出——这是可观察语义变化，必须先做产品决策/显式版本说明或开关，不能偷偷改。

### 4.3 必须验证的 B 门禁

- 128B/1KiB/8KiB/64KiB × 旧/新 API × 宏/无宏；输出长度/hash/marker/newline 逐字节一致（B 结果中以 FNV hash 比对）；
- 自定义 formatter 调用次数、throw-on-first、throw-on-second、异常后不写半条/下一条恢复、`valid` 语义（raw-only 视图有效性与格式异常不产生 raw 回调）；稳态 alloc/msg 与 TLS 峰值容量；旧 API 无宏既有 1 alloc/msg 是否可保持/改善以及是否有回退；
- 若出现 ≤1KiB 单遍 iterator 性能回退（本次原型已见约 1.5–2× 短消息回退）或自定义 formatter 语义无法接受，则保持当前实现，只保留设计与基准。

## 5. 候选 C：RotatingFileSink 日期/时区成本

### 5.1 当前事实与设计问题

- 当前每条 `write_impl` 执行：
  `now = system_clock::now(); local_now = floor<days>(zoned_time{current_zone(), now}.get_local_time());`
  如果 `local_now != log_day` 则轮转；另检查 `written + len > max_file_size` 和独立的 `flush_interval`。
- 本阶段微基准实测（保存两轮）：`current_zone()` 单次约 **244–257ns**，生产 `zoned_time{current_zone(), now}` 约 **281–288ns**，而缓存 `const time_zone*` 后 `zoned_time{zone,now}` 约 **27–29ns**、`zone->get_info(now)` 约 **27.5–28.5ns**；说明短消息 Rotating 的主要额外成本来自每写 `current_zone()` 查找（与 bench17 Rotating 128B ManualPump drain ~421–424ns vs File ~91–92ns 一致）。
- 设计问题：`current_zone()` 指针/offset 缓存涉及 C++20 tzdb 生命周期（`reload_tzdb()`/TZ 变化/平台时区实现差异）、本地午夜与 DST 同日转换（如午夜跳变/跳过日期）、系统时钟回退、轮转异常恢复、多线程 Sink 回调串行性；在 Linux 之外未实测，必须按用户要求只形成设计、不改生产代码。

### 5.2 候选设计（均为设计+原型模拟，不改生产）

- **C1 按本地日期/小时偏移缓存**：每 Sink 保存 `zone` 指针 + 小时级 offset 缓存（类似 `TimeFormatter`），每写用缓存 offset 计算 local day；复杂度低，~2ns 日期检查；风险是 offset 在 DST/时区变更小时内（尤其午夜转换）可能产生短窗口错误，`current_zone()` 指针失效。
- **C2 下一次本地午夜边界缓存**：缓存 `cached_day`、`day_start`、`next_boundary`（`zone->to_sys(local_days{day+1}, choose::earliest)`），当 `now < last_seen`（时钟回退）或跨边界/日期时重算；配合缓存 `time_zone*`，每写 2 次比较+算术（实测 ~2–3ns）；需处理 DST 插入/删除午夜、跨日跳跃、时区重载。
- **C3 日期缓存与 flush interval 分离**：日期检查走 C1/C2，flush interval 仍使用独立 `last_flush/now` 判断，不改变 flush 语义；大小轮转继续每条以 `written+len` 精确触发。
- **C0（补充发现）**：即使不做日期边界缓存，仅缓存 `current_zone()` 指针（避免每写 ~250ns 查找）+ 精确 `zoned_time{zone, now}`（~28ns）就可大幅降低短消息 Rotating 成本；但同样受 tzdb 指针生命周期/跨平台约束，需先证明。

### 5.3 必须验证的 C 门禁（在任何生产修改前）

- 普通写入、跨日、多时区 DST 边界、时钟回退、大小轮转、时间（日期）轮转、flush interval、轮转异常恢复、多线程回调串行性；
- 当前原型已验证（Linux tzdb）：12 个时区 2025–2027 逐分钟扫描 C1/C2 本地日期与精确 `zoned_time` 零 mismatch；时钟回退序列零 mismatch；sink 普通/size/flush/异常恢复/多线程场景通过；额外发现 `RotatingFileSink::Config::flush_interval=0` 注释称“每次 write 后 flush”，实际实现 `count()>0` 跳过 flush（0 表示不自动 flush），属于既有文档/实现不一致，需单独记录/决策；
- 但 Linux tzdb 原型**不等于**Windows/macOS/libc++ 时区语义与 `reload_tzdb` 安全性证明；在能证明跨平台正确性或提供可验证的失效检测/回退策略前，**不进入生产实现**（本轮只保留设计/基准）。

## 6. 候选 D：Async Core TLS 缓存残留与查表成本

### 6.1 当前事实

- 每个 `AsyncLoggerCore<SinksType>` 模板实例化每线程有一个 `thread_local std::vector<ThreadLocalEntry>`（`{core_id, ThreadContext*}`，16B/条）；条目仅在生产者线程退出时释放，Core 销毁后条目仍保留（靠单调递增 core_id 防止悬垂误命中）。
- 本阶段精确 new/delete 净字节基准（两轮）实测：1/4/16/64/256 个短生命周期 Runtime 顺序使用后，长命线程保留堆字节为 128/176/368/1136/4208B（含约 112B 固定每线程开销；增量每额外条目 16B：vector 容量 16/64/256/1024/4096B）；线程退出后保留字节全部归 0（释放确认）。稳态延迟：final Runtime 重复 post 的 front p50 随历史条目数线性增长——1/4/16/64/256 对应约 43/21/22/30/88ns（第二轮 21/21/22/30/88ns）；drain ~42–66ns、sync ~0.2–1.8µs 无显著变化；稳态分配 0；交付 bytes=135/消息全部 ok。
- 线性扫描成本在 64 条目约 +10ns，256 条目约 +67ns front（约 4×）；内存残留在 256 条目仅 4KiB/线程/模板实例，但随 Runtime 创建数无上限增长。

### 6.2 候选设计

- **D1 MRU 快速槽（选中候选）**：将线程缓存改为 `{entries vector, last_core_id, last_ctx}`；每写先比较 16B (`core_id`) 直接返回 `last_ctx`，不命中才扫描 vector 并在命中/注册时更新快速槽；不改变条目/容量/清理策略，不新增堆分配、锁、shared_ptr 或全局表；仅当同一线程重复写同一 Core（常态）避免 O(N) 扫描；线程退出仍完整释放。回滚开关设计：编译期 `INK_LOG_ENABLE_TLS_MRU_FASTPATH`（默认 1；0 保持原线性扫描）。
- **D2 生命周期 token + 注册期压缩/清理（设计，不选中）**：为每 Core 引入共享存活 token（TLS 条目持 token/weak 以便判断 dead），仅在新 Core 注册时压缩 dead 条目并收缩容量；可在顺序短 Runtime 场景把 4KiB 残留降为 ~16B/条目级，但需要 shared_ptr/token 扩展条目、注册期分配/原子开销，且 Core 析构时无法无锁通知任意线程缓存（不引入全局表/热路径锁的前提下只能延迟到下次注册或线程退出），收益仅几 KB 内存、无延迟优势，复杂度高。列为后续可选，不在本轮实现。
- **D3 固定上限/清空重建**：清空缓存会丢失同一线程仍在使用的活跃 Core→ThreadContext 映射，导致同一 Core 创建重复 ThreadContext/多队列，可能改变顺序/资源语义；拒绝。

### 6.3 D 门禁

- 回归：单线程用多个顺序 Runtime（1/4/16/64/256）后 front 延迟不随历史条目线性增长；D1 0/1 开关行为一致（开启/关闭结果、交付 bytes 一致）；线程退出净字节归 0；稳态 0 alloc/msg；flush/sync/stop/构造语义不变；连续 50 轮回归 + Release/Debug/ASan+UBSan/TSan + 模块化/单头文件/示例。

## 7. 候选排序标准与选择规则

排序与报告中必须按以下 9 项逐项给出量化/定性结论（高/中/低 + 实测数值/推断说明）：

1. 端到端收益；2. 前端收益；3. 后端收益；4. 内存收益；5. 编译/体积收益；6. 实现复杂度；7. 语义风险；8. 跨平台风险；9. 回滚难度。

选择原则：优先 **稳态路径无新增开销、语义/API 兼容证据完整、可回滚、有稳定两轮收益** 的项目；第一轮最多选两个进入下一阶段生产实现；无稳定收益或需产品级语义/跨平台证明的只保留设计与基准，不改生产代码。若某候选体积下降但每条日志增加明显开销，直接保留当前实现并记录为已接受成本。

## 8. 后续 0.2 阶段计划（预计）

- **Phase 0.2-1（本轮，已完成）**：统一基线、四候选原型/设计与两轮原始数据、排序与选择；不修改生产代码。
- **Phase 0.2-2（下一轮）**：最多实施两个选中项——本报告推荐 **A2 统一公共桥接（24→8 variants，条件：先恢复/保持 raw-only skip 与 test39 Pattern 计数契约）** 与 **D1 TLS MRU 快速槽**；新增对应回归测试、回滚宏、全套 Release/Debug/ASan+UBSan/TSan/单头文件/模块化/示例/关键测试 50 轮；若 A2 的 raw-only skip 无法在帧布局不变/无稳态开销下保持，则退化为只实施 D1 或继续 A2 设计。
- **Phase 0.2-3（设计收敛/可选）**：C（Rotating 日期/时区缓存）跨平台证明/macro 设计与基准；若产品政策允许改变 formatter 调用次数语义，再评估 B 的 >1024B 单遍路径；评估 D2 清理是否需要；清理/隔离 `INK_LOG_ASYNC_FORMAT_MODE` 实验分支（不属于本轮）；`flush_interval=0` 文档/实现一致性单独决策。
- **Phase 0.2-4（发布）**：0.2 版本号/CHANGELOG/README/COMPATIBILITY 更新，最终基线复测与全量验证；不引入前述“不属于 0.2”的功能。

## 9. 本轮第一阶段边界声明

本阶段交付物仅：
- `docs/STEP11-0.2-PERFORMANCE-PLAN.md`（本文件）
- `docs/STEP11-0.2-DEEPSEEK-PROMPT.md`
- `docs/STEP11-0.2-BASELINE-RESULT.md`

原型/基准源码与所有原始日志均放在 `/home/firma/ink_log_step11_work/`，**生产源码、CMake、测试、示例、根 `log.hpp` 均未修改**（根单头 `log.hpp` 保持 sha256 `30bf1b9fea7724b20ee13a41a064e2d56a522936a26f5f253e3f7ed014f65b48`，362,276B）；生产验证状态沿用 0.1.0 冻结结果并复核 Release CTest 40/40 通过。
