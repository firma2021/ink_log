# ink_log 0.2 第一阶段结果：统一基线与候选评估

状态：**第一阶段完成（仅基线、原型、设计与选择；生产代码未修改）**。0.1.0 Release Candidate 保持冻结状态：生产源码、CMake、测试、示例、根 `log.hpp` 均未改动；根 `log.hpp` sha256 仍为 `30bf1b9fea7724b20ee13a41a064e2d56a522936a26f5f253e3f7ed014f65b48`（362,276B），Release CTest 复核 **40/40 通过**（`/home/firma/ink_log_step11_work/baseline/ctest_release_confirm.log`）。所有原型源码、编译探针与两轮原始日志位于 `/home/firma/ink_log_step11_work/`。

本报告按 0.2 性能路线图的要求，给出统一基线、A/B/C/D 四类候选的实测/设计数据、排序与下一轮最多两个实现候选；**明确区分实测与推断**，未稳定获益或存在未解决语义/跨平台风险的候选项不改生产代码。

## 1. 0.2 路线图摘要（详见 `docs/STEP11-0.2-PERFORMANCE-PLAN.md`）

0.2 目标：**性能收敛与工程成本降低**，不增加日志语义。硬性边界：旧模板 API 兼容、新 Runtime/Logger API 兼容、默认输出逐字节兼容、`LogRecordView.message` legacy 语义不变、JsonSink/JsonEventSink 语义不变、SPSC 帧布局不变、flush/sync/stop/poll/Block/Drop/丢弃上报/Sink 所有权/Runtime 生命周期不变、稳态路径不新增每消息 mutex/shared_ptr 拷贝/动态分配；不做动态 Sink、native `raw_message`、新 Polling 策略、切换 fmt、照搬第三方架构。

阶段安排：

| 阶段 | 内容 | 状态 |
| --- | --- | --- |
| 0.2 第一阶段（本轮） | 统一基线、A/B/C/D 设计与原型测量、排序与选择；不修改生产代码 | **完成** |
| 0.2 第二阶段（下一轮） | 最多实施两个选中项：推荐 A2（条件：保留 raw-only skip/test39 契约）+ D1；新增回归测试、回滚开关与全套 sanitizer/50 轮验证 | 待执行 |
| 0.2 第三阶段（设计/可选） | C 跨平台时区安全设计与证明、B 自定义 formatter 语义政策决策、D2 清理评估、实验模式清理、`flush_interval=0` 一致性决策 | 待执行 |
| 0.2 第四阶段（发布） | 0.2 版本/文档/兼容说明/最终基线/全量发布检查 | 待执行 |

**不属于 0.2**：native `raw_message`/任意 Pattern Pattern-free raw、运行中动态增删 Sink/版本化 DispatchPlan、跨进程日志消费者、新批处理 DSL、Windows/macOS 全面原生重写、新 Sink 类型/新公开选项（除内部回滚宏）、无稳定收益的 `writev`/`ofstream`/`std::println` 替代、切换 fmt。

## 2. 当前统一基线（0.1.0 冻结代码，两轮原始输出）

### 2.1 保存位置与口径

原始日志（全部两轮，未重写生产代码）：

- `baseline/bench14_run1.log`、`bench14_run2.log`（20000×7，公开/旧 API 前端/E2E/多 Sink/多 Logger）
- `baseline/bench15_run1.log`、`bench15_run2.log`（raw-only 设计/原型对照）
- `baseline/bench16_new_run1.log`、`bench16_new_run2.log`、`bench16_legacy_run1.log`、`bench16_legacy_run2.log`（已实现 raw-only skip 新/回退双目标）
- `baseline/bench17_run1.log`、`baseline/bench17_run2.log`（55 行/轮；Step09 综合基线）
- `baseline/compile_baseline/`（编译探针原始 `.o`、`.bin`、time txt）、`baseline/compile_baseline.log`
- 口径：冷启动首轮 + 7 个稳态轮次；ManualPump drain 与 flush 分离；后台 e2e/等待/flush 分离；稳态 allocs/msg；输出字节 `sink_input_bytes_per_msg`；交付 `delivered_ok`。宿主 Linux x86_64 + GCC 16.2.1、AMD Ryzen AI 9 H 365、20 核、powersave；跨进程频率/调度波动大（如 128B public sync Run1 137ns、Run2 60ns），**同输出字节同轮观测量**优先于跨进程绝对值。

### 2.2 bench14（公开 API vs 旧 API，20000 消息 ×7）

| 轮次 | SYNC old | SYNC new | ASYNC_FRONT old | ASYNC_FRONT new | ASYNC_E2E old | ASYNC_E2E new | MULTI_SINK new | MULTI_LOGGER new |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Run1 p50 ns | 63.18 | 83.16 | 17.16 | 27.89 | 111.56 | 106.03 | 118.56 | 139.87 |
| Run2 p50 ns | 62.39 | 88.49 | 17.13 | 26.92 | 107.38 | 106.15 | 95.79 | 78.24 |

所有场景 `allocs_per_msg=0.0000`、`delivered=20000/20000`、`delivered_ok=1`。确认 0.1.0 公开包装前端约 +10–11ns（Run1/2；宿主机波动可反转顺序但前端两轮同向），同步新 API 约 +21–26ns，E2E 与调度噪声同量级。

### 2.3 bench17 综合基线（两轮关键数据）

完整 55×2 行见原始日志；输入字节与 `delivered_ok=1`（50/50 行/轮）全部通过。128B / 1024B 摘要（Run1 / Run2，ns/msg，alloc 稳态）：

| 场景 | 128B Run1 | 128B Run2 | 1024B Run1 | 1024B Run2 | 稳态 alloc | 输入字节/msg |
| --- | --- | --- | --- | --- | --- | --- |
| SYNC old NULL p50 | 101.88 | 100.91 | 64.93 | 65.60 | 0 | 135 / 1023 |
| SYNC public NULL p50 | 137.22 | 60.56 | 75.57 | 75.23 | 0 | 135 / 1023 |
| ASYNC old RAW_ONLY front / m_drain | 26.84 / 120.91 | 12.77 / 52.59 | 35.62 / 359.57 | 34.47 / 296.56 | 0/0 | 128 / 1016 |
| ASYNC old RENDERED front / m_drain | 22.38 / 54.16 | 13.21 / 52.88 | 33.84 / 369.98 | 31.97 / 302.72 | 0/0 | 135 / 1023 |
| ASYNC public RENDERED front / m_drain | 21.70 / 61.37 | 21.96 / 61.07 | 42.41 / 313.85 | 38.95 / 311.51 | 0/0 | 135 / 1023 |
| ASYNC public RAW_ONLY front / m_drain | 21.77 / 56.04 | 21.79 / 56.13 | 39.83 / 292.80 | 39.97 / 297.89 | 0/0 | 128 / 1016 |
| ASYNC public RAW+RENDERED front / m_drain | 22.24 / 73.63 | 21.90 / 73.17 | 46.39 / 391.60 | 39.10 / 322.18 | 0/0 | 263 / 2039 |
| SINK MEMORY m_drain | 67.98 | 67.85 | 331.56 | 329.38 | 0 | 135 / 1023 |
| SINK FILE m_drain | 91.98 | 91.12 | 483.11 | 500.83 | 0 | 135 / 1023 |
| SINK JSON_LEGACY m_drain | 260.42 | 256.80 | 1297.47 | 1283.85 | 0 | 135 / 1023 |
| SINK JSON_EVENT m_drain | 250.99 | 229.57 | 1340.55 | 1331.45 | 0 | 128 / 1016 |
| SINK ROTATING m_drain | 420.71 | 423.82 | 834.71 | 827.98 | 0 | 135 / 1023 |

8KiB / 64KiB（两轮范围，ns/msg 或 alloc）：SYNC old/public 8192B 412.88–473.90ns、65536B 3261.65–3263.70ns；8KiB/64KiB 同步旧/新均 **1 alloc/msg**（既有 >1024 回退），异步稳态 0 alloc/msg；异步 old/public RENDERED/RAW_ONLY/RAW+RENDERED 的 m_drain 在 8KiB 约 2.3µs、64KiB 约 18µs；输出字节分别 1023/1016/2039。Rotating 128B 相对 File 的 +约 330ns 与候选 C 的 `current_zone()` 实测成本一致（见 5 节）。

拓扑与创建成本两轮范围：单 Runtime 双 rendered Sink `m_drain=69.6–69.8ns`、`bg_e2e=89–277ns`、`input_bytes=270`、`alloc=0`；单 Runtime 多 Logger `bg_e2e≈78–196ns`、`flush=3.06us`、`alloc=0`；CREATE p50：`std::thread` ~16.5–?µs、旧默认 AsyncLogger ~18.5–191?（见原始日志）、公开 Runtime ~16–17µs/11 alloc、公开 Logger 句柄 ~60ns/0 alloc（host 波动大，原始 `bench17` 为准）。

### 2.4 bench15/16 与 raw-only Pattern 计数

- `bench16_new` Run1/Run2 `PATTERN_COUNT ... raw_async=0 ref_raw_async=100 rendered_async=100 mixed_async=100 raw_sync=0 ref_raw_sync=100`；legacy 目标（skip_enabled=0）两轮 `raw_async=100 ... raw_sync=100`。
- `bench16_new` 128B Run1 关键：RENDERED front/drain/e2e=14.25/57.13/67.60ns、RAW_ONLY=13.72/53.46/182.68ns（后台 e2e 调度噪声；drain 与 reference 62.03ns 同量级）、RAW_ONLY_REFERENCE=13.91/62.03/69.11ns、RAW+RENDERED=13.98/68.00/72.06ns，输出字节 135/128/128/263；全部稳态分配 0、交付 ok。
- `bench15` Run1 128B current：RENDERED front/drain/e2e=13.22/53.65/62.17ns、RAW_ONLY=13.39/58.04/184.75ns、RAW+RENDERED=13.36/64.85/71.57ns；输出字节 135/128/263、alloc=0、交付 ok。协议/字段计数保持 `raw_current=100 / proto_native_skip=0 / mixed=100`。

### 2.5 编译探针基线（两轮，GCC 16.2.1 `-O2 -c`）

| TU | 编译 wall/user/sys (s，两轮) | `.o` bytes | `size` text/data/bss | 最小可执行 bytes | bridge 符号 | RuntimeState 符号 |
| --- | --- | --- | --- | --- | --- | --- |
| include_only | 1.694/1.663/0.025；1.478/1.436/0.029 | 1,960 | 145/8/8 | 15,896 | 0 | 0 |
| old_sync | 2.933/2.880/0.036；2.992/2.936/0.041 | 248,608 | 124,316/632/48 | 167,240 | 0 | 0 |
| old_async | 3.828/3.758/0.049；3.816/3.747/0.039 | 302,968 | 137,057/824/80 | 198,208 | 0 | 0 |
| public_async | 6.367/6.280/0.064；6.380/6.287/0.069 | 1,777,240 | 332,284/3,208/992 | 816,344 | 448 | 91 |
| public_sync | 6.047/5.961/0.052；6.025/5.951/0.049 | 1,633,752 | 302,669/2,296/992 | 751,456 | 314 | 88 |

公开 Runtime 编译/tu 仍约旧 API 2×，对象/最小可执行约 4–6×（Step09 结论在当前代码复现）。符号分布分析（Python 统计 `nm -C --size-sort`）：public_async 符号总 ~323KB 文本/w，其中 AsyncLoggerCore ~90.4KB（266 符号）、std_format ~68.8KB、SyncLogger ~49.7KB（160）、AsyncLogger ~29.6KB、RuntimeState/PublicDispatch ~9.7KB（~3%）；public_sync 中 AsyncLoggerCore ~79KB、SyncLogger ~52.5KB、RuntimeState/PublicDispatch ~11.9KB（~4%）。结论：**只瘦身 RuntimeState 控制/visit 边界无法解决主要体积**，必须减少引擎模板组合实例化。

## 3. 候选 A：公开 Runtime 编译/体积与运行成本

### 3.1 A1 拆分同步/异步 RuntimeState（理想隔离上界原型，未选入实现）

原型：复制 `src` 后分别生成单模式头 `a1_async/log.hpp`（仅 12 async 变体、移除 sync 构造/工厂）与 `a1_sync/log.hpp`（仅 12 sync 变体、移除 async Runtime/构造/工厂），不是可交付的单公开头 API，仅量化“若按模式隔离引擎集”的上界。原始产物在 `/home/firma/ink_log_step11_work/prototypes/a1_{async,sync}` 与 `candidates/A1_split_ideal/`。

编译/对象/二进制（两轮）：

| 探针 | 编译 wall/user/sys (s，两轮) | `.o` bytes（baseline→split） | 最小可执行（baseline→split） | bridge 符号 |
| --- | --- | --- | --- | --- |
| public_async | 5.552/5.481/0.048；5.540/5.477/0.043 | 1,777,240 → **1,088,024（-38.8%）** | 816,344 → **537,056（-34.2%）** | 448→340 |
| public_sync | 3.572/3.519/0.039；3.648/3.593/0.038 | 1,633,752 → **735,248（-55.0%）** | 751,456 → **378,656（-49.6%）** | 314→112 |

运行探针（同源码 `bench_sync_focus`/`bench_async_focus`，两轮，当前 header vs split header，128B Null rendered，20000 消息×7）：

- SYNC_FOCUS 基线两轮 p50 121.88/56.23ns vs A1 120.01/56.17ns（噪声内）；构造 251/120 vs 251/250ns；flush 0.061/0.030µs vs 0.060/0.030µs；sync 0.330/0.200µs vs 0.671/0.511µs；`allocs_per_msg=0.0000`、`input_bytes_per_message=135`、`delivered_ok=1`、`stop_sync_ok=1`。A1 无同步/异步运行热路径差异，构造/flush/stop 语义通过。
- ASYNC_FOCUS 基线两轮 front p50 22.33/20.89ns vs A1 20.81/45.52ns（宿主波动；基线 drain 64.56/62.53ms vs A1 62.98/108.09ns 同样波动）；flush 0.080/0.060 vs 0.060/0.201µs；sync 1.382/2.004 vs 1.483/1.233µs；构造 221/100 vs 220/220ns；`allocs=0.0000`、`input_bytes=135`、`delivered_ok=1`。稳态路径无新增分配；host powersave 导致部分轮次噪声大。

**结论/未选原因**：A1 理想隔离可降低 sync TU 约 55% 对象/50% 可执行、async 约 39%/34%，但公开 API 只有一个 `ink_log::Logger` 类型；若单头/单 Logger 保留 `sync()`+`async()` 两种状态，模板 `Logger::log_macro/impl` 必然同时实例化两套引擎（回到 24 组合），或必须引入每消息类型擦除/回调（新增热路径开销且任意 Args 异步延迟捕获难无分配表达）或改变 `sync`/`async` 返回类型（破坏 API 兼容）。代价与 API 硬边界冲突，**不选入首次实现**；保留为后续更薄跨模式边界研究上界。

### 3.2 A2 统一 mixed 公共桥接（24→8 variants，条件选中）

原型：复制 `src` 后修改 `public_api.hpp`：所有 `PublicSinksFor<Combo,WithMeta>` 统一为 `MixedPlainRuntimeSinks` / `MixedMetaRuntimeSinks`；`EngineVariant` 仅 8 个（2 Pattern × 2 async/sync × 2 meta）；`RuntimeState` 配置期直接构造 mixed 引擎。保存于 `prototypes/a2_universal`，原始编译/基准在 `candidates/A2_universal/`。

编译/对象/二进制（两轮）：

| 探针 | 编译 wall/user/sys (s，两轮) | `.o` bytes（baseline→univ） | 最小可执行（baseline→univ） | bridge 符号 |
| --- | --- | --- | --- | --- |
| public_async | 4.325/4.245/0.038；4.117/4.065/0.030 | 1,777,240 → **583,336（-67.2%）** | 816,344 → **333,288（-59.2%）** | 448→121 |
| public_sync | 3.892/3.830/0.039；3.866/3.814/0.032 | 1,633,752 → **525,016（-67.9%）** | 751,456 → **305,616（-59.3%）** | 314→75 |

相对旧 API：univ public_async `.o` 583KB vs old_async 303KB（1.93×）、可执行 333KB vs198KB（1.68×）；public_sync 525KB vs248KB（2.11×）、306KB vs167KB（1.83×）；公开 TU 编译约 4.1–4.3s/3.87s vs 旧 3.8s/2.9s，远低于当前 6.37/6.05s。

运行时 `bench17` 全场景两轮（`candidates/A2_universal/bench17_run{1,2}.log`）：

- 50/50 `delivered_ok=1`；49 个 `sink_input_bytes_per_msg` key 与基线完全一致（无任何字节口径变化）；稳态 alloc 仍全部 0/msg（含 manual/bg）。
- 128B：public RENDERED front 21.5/21.6ns（基线 21.7/22.0）、m_drain 60.3/60.6ns（基线 61.4/61.1）；public RAW_ONLY front 22.0/22.4ns（基线 21.8/21.8）、m_drain 58.6/56.5ns（基线 56.0/56.1，+2–4% 量级）；public RAW+RENDERED front 22.4/22.6ns、m_drain 66.0/67.1ns（基线 73.6/73.2）；JSON legacy/event 与 Rotating 在波动内（JSON event 128 m_drain 223.6/226.5 vs 基线 251.0/229.6；不作收益宣称）；MEMORY 64.7/64.4 vs 68.0/67.8（噪声内）；`MULTI_SINK` m_drain 69.6/65.9 vs基线69.6/69.8。
- 1024B：public RAW_ONLY m_drain 310.9/315.4ns vs基线 292.8/297.9（约 +5–6%，为 raw-only Pattern skip 关闭的可见代价）；public RENDERED 311.3/314.4 vs 313.9/311.5；RAW+RENDERED 393.7/325.0 vs391.6/322.2；File/JSON legacy/event/Rotating 在波动内（FILE 505.3/505.4 vs 483.1/500.8）；8KiB/64KiB 所有场景 m_drain/front/e2e 与基线在 ±5% 噪声内（64KiB raw-only 18099/18316 vs 18042/18120）。
- 构造/flush/sync/stop 语义：`bench17` teardown、sync、flush、`delivered_ok` 与基线同量级；补充用统一测试套件编译原型头（`prototypes/a2_universal/test_suite/`，修改副本 static_assert variant_size 8 以适配原型）：`36_public_api_test` 17 cases/136 assertions 通过；`40_step09_audit_test` 4 cases/114 assertions 通过；`41_public_api_compile_test` 2 cases/16 assertions 通过；`39_raw_only_skip_disabled_test` 8 cases/132 assertions 通过；`39_raw_only_skip_test` **7/8 cases、98/99 assertions 通过，唯一失败为 `pattern_calls() == 0` 实际 `4 == 0`**（raw-only skip 失效，输出字节相关断言仍全部通过）。`36/39 disabled/40/41` 的通过证明输出字节、异常/描述符、所有权/生命周期、工厂/旧 API 兼容未变；`39 enabled` 的 Pattern 计数失败是必须解决的契约/性能回归。

**结论**：A2 编译/体积收益最大（对象 -67%、可执行 -59%、编译 -32~-35%），运行时热路径/分配总体中性，公共 API 输出字节与交付保持一致；**进入下一轮实现候选，但有硬前提**：必须先恢复/保持 raw-only Pattern skip 与 `test/39 enabled` 的 Pattern 调用契约（例如在不改 SPSC 帧布局/不新增稳态开销下通过运行期 plan 标记/桥接状态实现 raw-only skip 分支，或在 A2 设计内证明 Pattern 计数/性能契约可接受；否则不得合入）。实现需同时新增/运行完整回归并保留回滚开关。

### 3.3 A3 更薄类型擦除/配置期分离（仅评估，不选）

控制面 `std::visit`/RuntimeState 符号仅占 public_async 对象文本约 3%（public_sync 约4%），主要体积是 6 SinkList×Pattern×async/sync 的 Core/Logger 模板实例；只把控制方法/配置期分发类型擦除预计对象/编译收益上限 <10%（推断，基于符号统计，未做完整原型），且若把热路径模板也擦除会引入每消息间接调用/回调与新的稳态开销，与硬边界冲突。列为设计记录，不进入实现。

## 4. 候选 B：同步长消息二次格式化（未选）

### 4.1 原型设计

- **B1 受控 TLS 单遍溢出缓冲**：`SpillOutputIterator` 先写调用栈 1024B；超过后切换到线程局部连续缓冲（2048B 起按 2 倍增长，上限 1MiB；超过上限回退既有拥有型二次格式化）。尝试覆盖旧/公开宏与无宏及旧 `SyncLogger::log_impl` 无宏；`<1024B` 路径不触碰 TLS 堆。
- **B2 拥有型单遍溢出路径**：相同迭代器，但溢出存储为每次调用 `std::unique_ptr<char[]>` 增长（2048B 起 2 倍，不保留 TLS）；超过 1MiB 回退既有二次格式化。
- **B3 编译期已知长度特殊路径**：设计分析：`std::format_string` 不提供输出长度，带转义/自定义 formatter 仍需解析参数；仅极少数无占位符字面量可特判，无法解决主要长消息场景，未原型/不选。
- 基准与原型：`prototypes/b_proto`（`-DINK_LOG_SYNC_FORMAT_PROTO_MODE=1/2` 选择 B1/B2）、`prototypes/bench_b_sync_format.cpp`；原始两轮日志 `candidates/B_sync_format/{baseline,b1_tls,b2_owned}_run{1,2}.log`。

### 4.2 实测结果（4 API × 4 长度 × 两轮）

输出字节/截断/marker/换行：所有路径/尺寸 `out_len/hash/marker/newline` 完全一致（128B `len=135, hash=11e694e0d757708d, marker=0, newline=1`；1KiB/8KiB/64KiB `len=1023, hash=21defb79fcde03af, marker=1, newline=1`）；异常：`throw_on=1` 四路径两轮均抛出且 Sink 无写入、`throw_on=2` 均丢失/无半条，`recover=1` 下一条恢复；`valid`/交付保持。差异仅在自定义 formatter 调用次数与 throw-on-second 行为：

| API/长度 | 调用次数 基线→B1/B2 | 基线 p50 ns Run1/Run2 | B1 p50 ns Run1/Run2 | B2 p50 ns Run1/Run2 | 稳态 alloc/msg 基线→B1/B2 | B1 TLS cap bytes | throw_on_2 行为 基线→B1/B2 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| old_macro / 128 | 1→1 | 131.81 / 93.34 | 370.59 / 175.14 | 336.67 / 334.74 | 0 → 0 / 0 | 0 | delivered 1 → 1 / 1（均不抛） |
| old_macro / 1024 | 1→1 | 709.70 / 500.6 | 1650.82 / 1197 | 1092.2 / 1034.7 | 0 → 0 / 0 | 0 | 均成功 |
| old_macro / 8192 | **2→1** | 11166.24 / 7808.6 | 8972.92 / 9051.4 | 8096.47 / 8115.1 | **6 → 0 / 3** | 8192 | **基线抛异常/未写出 → B1/B2 不抛/写出** |
| old_macro / 65536 | **2→1** | 85414.05 / 61329.1 | 71418.7 / 71913.4 | 64135.55 / 64989.4 | **9 → 0 / 6** | 65536 | **基线抛/未写出 → B1/B2 成功写出** |
| old_nomacro / 128 | 1→1 | 132.57 / 94.29 | 233.80 / 177.21 | 326.50 / 338.77 | 1 → 0 / 0 | 0 | 均成功 |
| old_nomacro / 1024 | 1→1 | 838.0 / 609.4 | 1646.95 / 1183 | 1053.17 / 1059.3 | 3 → 0 / 0 | 0 | 均成功 |
| old_nomacro / 8192 | 1→1 | 5734.52 / 4163.4 | 9015.05 / 9072 | 8131.03 / 8021.9 | 6 → 0 / 3 | 8192 | 均成功 |
| old_nomacro / 65536 | 1→1 | 44496.65 / 31958.6 | 71529.45 / 71924.5 | 64202.2 / 87931.2 | 9 → 0 / 6 | 65536 | 均成功 |
| public_macro / 128 | 1→1 | 153.24 / 109.8 | 264.25 / 181.34 | 381.14 / 171.60 | 0 → 0 / 0 | 0 | 均成功 |
| public_macro / 1024 | 1→1 | 731.46 / 525.9 | 1343.32 / 1208 | 1048.62 / 1054.3 | 0 → 0 / 0 | 0 | 均成功 |
| public_macro / 8192 | **2→1** | 10911.66 / 7972.8 | 9022.7 / 9050.3 | 8063.06 / 8097.5 | 6 → 0 / 3 | 8192 | **基线抛/未写出 → B 成功写出** |
| public_macro / 65536 | **2→1** | 85213.15 / 61329 | 71465.3 / 72286 | 64009.3 / 87982.4 | 9 → 0 / 6 | 65536 | **基线抛/未写出 → B 成功写出** |
| public_nomacro / 128 | 1→1 | 161.99 / 115.51 | 251.49 / 179.26 | 365.45 / 168.18 | 1 → 0 / 0 | 0 | 均成功 |
| public_nomacro / 1024 | 1→1 | 909.94 / 630 | 1176.43 / 1192 | 1050.66 / 1050.6 | 3 → 0 / 0 | 0 | 均成功 |
| public_nomacro / 8192 | 1→1 | 6234.22 / 4243 | 8999.97 / 9024 | 8051.59 / 8057.7 | 6 → 0 / 3 | 8192 | 均成功 |
| public_nomacro / 65536 | 1→1 | 44491.6 / 31989 | 71633.6 / 71951 | 64129.05 / 88297 | 9 → 0 / 6 | 65536 | 均成功 |

备注：基准旧/公开无宏在自定义 formatter 下 `std::format`/`std::vformat` 分配随字符串增长（基线 8192 alloc=6、65536 alloc=9，与普通内置 string 格式化 8KiB/64KiB=1 alloc 不同；B1 稳态 0、B2 3/6；B2 Run2 64KiB p50 异常升高到 87–88µs 属于宿主/分配波动，但分配数 6 一致）。B1 TLS 上限 1MiB；64KiB 场景每线程保留 65536B，退出释放（代码设计析构），线程长期驻留保留最大消息容量。

### 4.3 结论（未选）

1. **语义变化不可静默**：基线 >1024B 宏/公开无宏对自定义 formatter 调用 **2 次**，B1/B2 降为 **1 次**；`throw_on=2` 场景下基线会抛出且不写 Sink，而 B 成功写出（`delivered2=1`），这属于可观察的自定义 formatter 调用次数/异常行为改变，违反“不能为了减少分配而静默改变自定义 formatter 调用次数或日志内容”。（普通 output 字节/长度/marker/换行保持一致，但此副作用差异不可忽略。）
2. **短消息/无宏性能回退**：B1/B2 的自定义 iterator 对 ≤1KiB 显著慢于基线（如 128B 约 1.5–3×；1KiB 旧宏 1.6–2.4× 慢），且把旧无宏专用 `std::vformat`（64KiB 基线 32–44µs）改为 iterator 后反而更慢（B1/B2 约 64–72µs）；只有宏长消息 8KiB/64KiB（基线双遍）有 20–30% 收益，但代价覆盖所有路径且分配/TLS 有保留。
3. 因此 B **不选入实现，仅保留设计与基准**；若未来产品政策明确接受单次 formatter 语义（并更新兼容说明/测试），可再考虑把 B 限定到明确 opt-in/超长路径并重新设计快速短路径。B3 编译期特殊路径无通用收益。

## 5. 候选 C：RotatingFileSink 日期/时区（设计/基准，不改生产）

### 5.1 实测分解与原型数据

`rotating_breakdown.cpp`（`candidates/C_rotating/breakdown_run1.log`/`run2.log`，每轮 100 万次，两轮一致范围）：

| 操作 | 实测 ns/次（Run1/ Run2 范围） |
| --- | --- |
| `std::chrono::current_zone()` | **244.6–257.3** |
| 生产表达式 `floor<days>(zoned_time{current_zone(), now}.get_local_time())` | **281.4–288.0** |
| 缓存 `const time_zone*` 后 `zoned_time{zone, now}` | 27.4–28.5 |
| `zone->get_info(now)` | 27.5–28.5 |

`rotating_date_proto.cpp`（`candidates/C_rotating/date_proto_run{1,2}.log`）：原型使用缓存时区指针；
- 基准固定 zone 下 `exact_local_day` 约 34–52ns（vs 生产 `current_zone()` 表达式 ~281ns）；C1 hourly offset cache 1.9–3.3ns（12.4–17.8×）；C2 boundary cache 1.7–3.1ns（13–20×）；
- 12 个时区（UTC、Etc/UTC、America/New_York、Europe/Berlin、Asia/Tokyo、America/Sao_Paulo、America/Havana、Pacific/Apia、Australia/Lord_Howe、Asia/Kathmandu、America/St_Johns、Pacific/Chatham）2025–2027 逐分钟扫描（`date_proto_fine.log` + 两轮 30 分钟扫描）C1/C2 本地日期 vs 精确 `zoned_time` mismatch=0；时钟回退（前进/后退/再前进含 DST 边界）mismatch=0；`date_proto` 退出 rollback_total=0。
- `rotating_sink_checks.cpp`（两轮 `sink_checks_run1/2.log`）：ordinary write（大型 flush_interval 下 flush 前文件 0B、flush 后 10B、sync 不变）ok；size rotation `max_file_size=64, max_backup_files=3` 写 20×15B 保留 4 文件/240B/16 行（最旧按上限淘汰，符合保留策略）；flush_interval 1h 缓冲/显式 flush 可见；rotation failure recovery（chmod 目录只读触发轮转失败抛异常，恢复权限后下一写入/刷新成功）ok；multithread 4 线程×250 经 `ink_log::sync` 互斥串行化写 1000 行无错 ok。
- **额外发现（既有文档/实现不一致，记录待决策）**：`RotatingFileSink::Config::flush_interval` 注释写 `0 = 每次 write 后 flush`，但 `write_impl` 条件为 `config.flush_interval.count() > 0 && ...`，实测 `flush_interval=0` 时 `zero_after=0`（不自动 flush）；flushing 仅在 `>0` 间隔时自动或显式 flush。此问题与日期缓存无关，本阶段不改生产代码，列入后续单独决策/文档修复。

### 5.2 候选设计与风险

- **C0 仅缓存 `current_zone()` 指针**：实测 `current_zone()` ~250ns/写，缓存后 `zoned_time{zone,now}` ~28ns，可消除 Rotating 短消息主要额外成本（bench17 128B Rotating m_drain ~421ns vs File ~92ns，理论可降约 220–280ns/写，**推断**由 breakdown+bench17 差值得出；未改生产未做端到端修改后实测）。风险：tzdb reload/`TZ` 变化/库实现指针失效/跨平台。
- **C1 本地日期小时偏移缓存**（类似 `TimeFormatter` 小时缓存）：原型 Linux 多时区/回退 0 mismatch，但午夜 DST/时区变更小时内可能错误，不能保证所有时区/未来规则；依赖 `current_zone` 指针或每写调用。
- **C2 下一次本地午夜边界缓存**：`to_sys(local_midnight, choose::earliest)` 计算 `day_start/next_boundary`，时钟回退 (`now < last_seen`) 时失效重算；原型 0 mismatch；仍需处理 DST 午夜消失/重复、时区重载、跨平台 chrono tzdb 差异（MSVC/Apple/libc++ 未实测）。
- **C3 日期缓存与 flush interval 分离**：日期缓存只替换日期检查，flush 间隔继续使用 `now` 与独立 `last_flush`，不改 flush 语义；大小轮转每条继续精确 `written+len > max`。
- **结论**：C 的端到端/后端收益潜力最高（短消息 Rotating 有望降约 200–280ns/写、显著接近 FileSink），但跨 Linux 之外无法证明正确、tzdb 生命周期/时区规则风险高；遵照要求**本阶段仅形成设计/基准，不修改生产代码**，不进入首轮实现。后续需增加跨平台时区矩阵/`reload_tzdb`/`TZ` 变化/回滚测试与可验证失效策略，再评估是否加回滚宏 `INK_LOG_ENABLE_ROTATING_DATE_CACHE`（未来设计）。

## 6. 候选 D：Async Core TLS 缓存残留（D1 选中，D2 仅设计）

基准 `bench_d_tls.cpp`（`prototypes/bench_d_tls.cpp`，自定义 `operator new/delete` 追踪净字节；两轮 `candidates/D_tls/baseline_run{1,2}.log`、`d1_mru_run{1,2}.log`）：

| 历史短 Runtime 数 N | 基线周期后保留堆字节 | D1 保留 | 线程退出保留 | 基线 front p50 ns Run1/Run2 | D1 front p50 ns Run1/Run2 | drain p50 ns（基线/D1） | 稳态 alloc | delivered |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 128B（含固定每线程约 112B + vector 16B） | 128B | 0 | 43.38 / 20.53 | 20.30 / 20.63 | 66.2/43.6 vs 43.6/43.8 | 0 | ok |
| 4 | 176B（vector 64B） | 176B | 0 | 20.78 / 20.71 | 20.84 / 43.34* | 41.8/44.3 vs 43.2/88.2* | 0 | ok |
| 16 | 368B（vector 256B） | 368B | 0 | 21.77 / 21.74 | 20.24 / 20.20 | 43.1/44.8 vs 44.4/41.6 | 0 | ok |
| 64 | 1136B（vector 1024B） | 1136B | 0 | 30.00 / 30.01 | 20.53 / 20.52 | 44.8/45.0 vs 45.1/44.6 | 0 | ok |
| 256 | 4208B（vector 4096B） | 4208B | 0 | 88.64 / 87.72 | 20.69 / 20.55 | 45.1/44.5 vs 44.5/44.1 | 0 | ok |

\* D1 4-runtime run2 的 p50=43.34、drain=88.15 为宿主单轮频率/调度异常（其他 D1 与 1/16/64/256 均 ~20ns / ~44ns；两轮其它场景稳定）；不据此声称 4-runtime 回归。

- **实测结论**：当前每线程每 `AsyncLoggerCore<SinksType>` 模板实例化缓存 vector 每条 16B，容量随历史 Core 数按 2 的幂增长；条目在 Core 销毁后不清理，仅随线程退出释放（所有 N 退出后净字节=0）；顺序 256 短 Runtime 后保留 4KiB/线程/模板，front p50 由 ~21ns 涨到 **88ns（~4.2×）**，Linear scan 成本稳定可重复（两轮一致）。Steady path 0 alloc/msg；drain unchanged；sync ~0.17–1.84µs（基线）/0.62–7.25µs（D1，含宿主波动）；construct 波动大但无分配回归；交付 input_bytes=135/条 ok。
- **D1 实测收益**：在长命线程曾用 N=256 个短 Runtime 后，后续同一 Core 的 front p50 由 88ns 降到 20.6ns（**-76.7%，4.2×**）；N=64 由 30.0 降到 20.5ns（-31.5%）；N<=16 无回归；保留字节/线程退出释放不变；仅新增每线程 16B 快速槽（非堆，不计入 new 追踪；推断静态 TLS ~16B）与每 post 一次 `uint64` 比较/分支；无锁、无 shared_ptr 拷贝、无新分配、无全局表。**语义风险极低**（core_id 单调唯一；快速槽与条目同源；回滚只需退回线性扫描）。
- **D2 清理设计（不选）**：`CoreLiveness token + 注册时压缩` 可在顺序短 Runtime 场景把后续残留 vector 容量从 4KiB/256 降到常数/活 Core 数，但需要 token/shared_ptr 或额外间接层、注册期原子/内存开销，且 Core 析构无法无全局表/热锁地通知其他线程缓存；残留内存本身在 N=256 仅 4KiB/线程/SinkList（线程退出归零），而 D1 已解决延迟主问题；收益小/复杂度高，不选。`固定上限清空` 会丢失活跃 Core→ThreadContext 映射并产生重复队列/顺序语义风险，拒绝。

## 7. 候选排序（按任务指定 9 项指标）

定性等级 + 关键实测/推断依据（端到端/前端/后端/内存/编译体积/复杂度/语义风险/跨平台风险/回滚难度）：

| 候选 | 端到端收益 | 前端收益 | 后端收益 | 内存收益 | 编译体积收益 | 实现复杂度 | 语义风险 | 跨平台风险 | 回滚难度 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| **A2 统一 mixed（24→8）** | 中性（bench17 同字节多数 ±2–5%；raw-only 1KiB +5–6% 潜在回退） | 中性（128B 21–22ns 同基线） | 中性（JSON/Rotating/File 在 host 噪声内；需修 raw-only skip） | 中性（0 新增内存；0 steady alloc） | **最高：编译 -32~-35%，对象 -67%，可执行 -59%**（相对旧 API 仍 ~1.7–2.1×） | 中高（需保留 raw-only skip/桥接状态与计划契约） | 中（当前原型 test39 Pattern 计数失败；其余 36/39disabled/40/41 通过，输出字节一致） | 低（纯配置/模板布局，无平台 API） | 易（编译期宏选择旧/新 EngineVariant 路径） |
| **D1 TLS MRU 快速槽** | 高（N≥64 场景；N=256 front -76.7%） | **高（N=256 88→20.6ns；N=64 30→20.5ns）** | 无（drain 不变） | 无（残留字节相同；新增约 16B/线程静态槽） | 可忽略 | **低**（~15 行缓存快速槽 + 回退扫描） | **极低**（同核心缓存、无 API/输出变化） | 低（已有 thread_local；Linux/Windows 语义一致） | 极易（宏 `INK_LOG_ENABLE_TLS_MRU_FASTPATH=0` 回退线性扫描） |
| C Rotating 时区/日期缓存 | 潜力高（Rotating 短消息理论 -200–280ns/写，推断） | 无 | **潜力高（后端写路径；128B drain 421→可能 ~150–200ns 推断）** | 小（每 Sink 数十字节） | 可忽略 | 中（C0/C1/C2 设计） | **高**（tzdb 指针失效/时区规则/DST 午夜/时钟回退/flush_interval 既有不一致） | **高**（跨平台 chrono tzdb 未证明） | 易（未来宏；本阶段无代码） |
| B 同步单遍溢出（B1/B2） | 混合（长消息宏 8K/64K -16~-25% 收益，但短消息/无宏回退 1.5–3×） | **负收益（≤1KiB 宏迭代器慢 1.5–3×；无宏 64K 亦变慢）** | 高仅限长宏消息 | B1 TLS 保留最大 64KiB/线程（0 steady alloc）；B2 3–6 alloc/长消息；基线自定义 formatter 6–9 alloc | 轻微/中性 | 中 | **高**（formatter 调用次数 2→1；throw_on_2 行为反转；不能静默改） | 低 | 中（需双格式路径） |
| A1 拆分 sync/async（理想隔离） | 中性理想 | 中性理想 | 中性 | 中性 | **高但 API 不可达**：async 对象 -39%/可执行 -34%，sync -55%/-50% | **很高**（单 Logger 类型/单头文件无法同时隔离两组引擎；需虚擦除或 API 改动） | 中高（跨模式 type erasure 热路径开销/兼容） | 低 | 难（API/架构分裂需大 revert） |
| D2 TLS token+压缩 | 无额外延迟收益（D1 已解决查找） | 无额外 | 无 | 小（256 条 4KiB/线程/SinkList；退出已 0） | 可忽略 | 高（token/shared_ptr/ compaction/注册期原子） | 中（活跃 Core 缓存一致性/重复上下文风险） | 低 | 中 |
| A3 控制面瘦身 | 无 | 可能负（虚边界） | 无 | 无 | 低（控制符号仅 3–4%；上限推断 <10%） | 中 | 低-中 | 低 | 中 |
| B3 编译期已知长度特判 | 极低/有限 | 低 | 极低 | 低 | 低 | 中 | 低 | 低 | 中 |

按“工程成本降低 + 稳态无新增开销 + 低语义风险”的 0.2 优先序：**A2（体积收益最高，但以修好 raw-only skip 为硬条件）≈ D1（低风险、明确延迟收益） > C（高收益但高风险，设计待证明） > B（语义与短消息回退，拒绝） > A1（API 不可达） > A3/D2（低收益/高复杂度）**。按纯端到端/后端收益：C > D1 > B > A2 > A1/ A3/D2；按编译体积：A2 > A1 > 其他。

## 8. 选中进入下一轮实现的项目（本轮不修改生产代码）

严格遵循“第一轮最多选择两个候选进入实现”“先根据基准选择”：本阶段选择 **2 个** 进入下一轮 0.2 实施（本轮仅完成设计/基准/选择；不自动修改生产代码）：

1. **A2 统一 mixed 公共桥接（24→8 EngineVariant）— 条件选中**
   - 收益：编译时间约 -32~-35%，对象 -67%，最小可执行 -59%（两轮探针）；运行时同输出场景多数中性，0 新增稳态分配；相对旧 API 仍约 1.7–2.1×（优于当前 4–6×）。
   - **进入实现前的硬前提**：必须恢复/保持 `test/39` raw-only Pattern 跳过契约（当前原型唯一失败 `pattern_calls()==0` 实际 4）且不改变 SPSC 帧布局/默认输出字节/异常/valid 语义；建议方案：在配置期 plan/bridge 提供运行期 `needs_rendered_sinks` 标志，使统一桥接引擎可在 raw-only plan 时走 raw skip 分支而不构造 RenderedLine/不触发 Pattern；实现时必须先提交该设计并证明帧布局/热路径无新增每消息分配/锁/shared_ptr；若无法证明则 A2 退回设计保留，本轮不实施。
   - 回滚开关设计：`INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE`（默认 1；0 保留当前 24-variant 路径；实现时同时保留旧路径仅用于回滚测试/宏，并测量默认关闭路径体积影响）。新增/复用回归：`test39 enabled/disabled`、公开 API/Runtime 生命周期/输出字节差分/编译探针；全套 Release/Debug/ASan+UBSan/TSan/单头文件/模块化/示例 + 关键测试 50 轮。
2. **D1 TLS MRU 快速槽 — 选中**
   - 收益：N=256 历史短 Runtime 后 front p50 88→20.6ns（-76.7%），N=64 30→20.5ns；残留内存/线程退出释放不变，稳态 0 alloc；复杂度极低、语义/跨平台风险极低。
   - 回滚开关设计：`INK_LOG_ENABLE_TLS_MRU_FASTPATH`（默认 1；0 恢复原始 vector 线性扫描）。实现时保持 `ThreadLocalCache`/条目布局最小变化（建议将 `last_core_id/last_ctx` 与 entries 合并，避免额外模板实例；验证无每条日志分配、无锁、无 shared_ptr 拷贝）；新增回归覆盖 1/4/16/64/256 顺序 Runtime、线程退出净字节、key64/65/256 边界、多 Core 交替/并发线程、`flush/sync/stop/构造`、零分配；50 轮关键测试 + sanitizer/单头/模块化/示例。

**未选入实现（保留设计/基准/文档）**：

- **A1 拆分 sync/async RuntimeState**：理想上界收益明确，但单 `Logger`/单头文件 API 约束下无法在不改变 API 或引入每消息类型擦除的情况下实现；先保留上界原型与设计，除非 0.2 后续允许独立模式类型/编译库分发。
- **B（B1/B2/B3）**：短消息/无宏性能回退 + 自定义 formatter 调用次数/throw-on-second 语义不可静默改变；不修改生产代码；等待产品级兼容决策/opt-in 设计。
- **C（C0/C1/C2/C3）**：高后端潜力但跨 Linux 之外未证明时区/tzdb 指针/重载正确性；本阶段仅设计/原型基准，不改生产代码；先补跨平台验证/失效策略。
- **D2 token+压缩**：内存残留仅数 KB 且线程退出已释放；复杂度高、需 token/注册期成本，D1 已覆盖主要延迟收益；只保留设计。
- **A3 控制面类型擦除 / B3 编译期特判**：收益上界低/覆盖有限，仅设计记录。

## 9. 兼容性、分配与回滚摘要

- **本轮生产兼容性证据**：根 `log.hpp` 未修改（sha256 `30bf...`, 362,276B）；Release CTest 40/40 通过（`baseline/ctest_release_confirm.log`）；基线 bench 全场景两轮输出字节一致/交付通过；旧/新 API 与 CTest/示例未变（Step10 冻结验证仍有效）。
- **A2 原型兼容性**：`bench17` 49 个 `sink_input_bytes_per_msg` 与基线一致、50/50 delivered ok，稳态 0 alloc；`test36`、`test40`、`test41`、`test39 disabled` 全部通过；`test39 enabled` 98/99 assertions 通过，唯一失败 Pattern 调用次数（raw-only skip 契约）——进入实现前必须修复，不得放宽断言。
- **D1 原型兼容性/分配**：1/4/16/64/256 场景 delivered bytes=135/条 ok，稳态 0 alloc，drain/sync/构造语义不变；保留 TLS 字节与基线相同（每线程固定 128B + vector 16B/条目按容量增长；N=256 4208B），线程退出后净字节 0；D1 新增静态线程槽约 16B（不新增堆/锁/shared_ptr 拷贝）。
- **B 原型的分配/TLS**：B1 稳态 0 alloc/msg，但 TLS cap 8192B/65536B 分别保留在 8192/65536 场景；B2 3/6 alloc/msg；普通输出 hash 一致但 formatter 调用/异常行为差异已记录，未实施。
- **C**：未涉及生产分配/TLS；设计缓存会增加每 Sink 少量固定字段（offset/zone pointer/day boundary，推断约 48–64B/实例，相对 Sink 本身体量很小）；不修改生产代码，回滚宏为未来设计。
- **回滚开关**：已存在的 Step08 `INK_LOG_ENABLE_LEGACY_RAW_SKIP=0` 保持；A2/D1 未来实现分别新增 `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0`、`INK_LOG_ENABLE_TLS_MRU_FASTPATH=0`；B/C 不新增生产宏（未实施）。所有实现阶段要求保留旧路径可用并通过回滚目标测试。
- **额外发现**：`RotatingFileSink::Config::flush_interval=0` 文档注释“每次 write 后 flush”与实现不符（实测不自动 flush），记录待单独修复文档/实现一致性；不在本阶段修改。

## 10. 后续 0.2 阶段与仍不属于 0.2 的功能

后续：Phase 0.2-2 实施 A2（先修 raw-only skip 契约/设计）与 D1，新增回归/宏/全套验证；Phase 0.2-3 完成 C 跨平台证明与 B 语义政策/ D2/实验模式清理评估；Phase 0.2-4 更新 0.2 版本/文档/兼容说明并最终全量验证。**仍不属于 0.2**：native `raw_message`/任意 Pattern Pattern-free raw、运行中动态 Sink/版本化 DispatchPlan、跨进程消费者、新批处理 DSL、新 Polling 策略/切换 fmt、Windows/macOS 全面原生重写、新 Sink/新公开配置选项、无稳定收益的 `writev`/`ofstream`/`std::println` 替代。

## 11. 原始证据索引

- 统一基线：`/home/firma/ink_log_step11_work/baseline/{bench14_run1,bench14_run2,bench15_run1,bench15_run2,bench16_new_run1,bench16_new_run2,bench16_legacy_run1,bench16_legacy_run2,bench17_run1,bench17_run2}.log`、`compile_baseline.log`、`ctest_release_confirm.log`
- A1/A2：`candidates/A1_split_ideal/{compile.log,sync_*,async_*_run*.log}`；`candidates/A2_universal/{compile.log,bench17_run*.log}`；原型 `prototypes/a1_{async,sync}`、`prototypes/a2_universal`；A2 套件结果 `prototypes/a2_universal/test_suite/*.log`
- B：`candidates/B_sync_format/{baseline,b1_tls,b2_owned}_run{1,2}.log`；原型 `prototypes/b_proto`、`prototypes/bench_b_sync_format.cpp`
- C：`candidates/C_rotating/{breakdown_run1,breakdown_run2,date_proto_run1,date_proto_run2,date_proto_fine,sink_checks_run1,sink_checks_run2}.log`；原型 `prototypes/rotating_date_proto.cpp`、`rotating_breakdown.cpp`、`rotating_sink_checks.cpp`
- D：`candidates/D_tls/{baseline_run1,baseline_run2,d1_mru_run1,d1_mru_run2}.log`；原型 `prototypes/d1_mru`、`prototypes/bench_d_tls.cpp`
