# ink_log Step 13 / 0.3-2 结果：RotatingFileSink 日期/时区缓存设计与实现验证

状态：**设计、原型、测试与两轮基准完成；未修改生产代码**。结论：候选 A/B/C 均无法在保持当前日期/时区语义的前提下可靠合入（详见第 4-6 节），按规则保留当前 `src/rotating_file_sink.hpp`，不新增 `INK_LOG_ENABLE_ROTATING_TIME_CACHE`（未来若重做只能作为默认 0/opt-in 设计并补跨平台证明）。0.2.0 生产源码、测试、示例、基准与单头文件均未变（`log.hpp` 仍 374,952B，SHA-256 `da4593ad3dc3183d7ff4413b65059625e79967a6da8050faa1cd14e2ef3c47a1`）。

## 1. 实际运行命令与修改文件

### 1.1 原型/探针/基准命令

```bash
cd /home/firma/Documents/my_cpp_projects/ink_log
# 独立时钟/时区成本探针（两轮）
g++ -std=c++23 -O3 -I. build/step13_0_3_2_work/time_probe.cpp -o build/step13_0_3_2_work/time_probe
build/step13_0_3_2_work/time_probe | tee build/step13_0_3_2_work/time_probe_run1.log
build/step13_0_3_2_work/time_probe > build/step13_0_3_2_work/time_probe_run2.log
g++ -std=c++23 -O3 -I. build/step13_0_3_2_work/time_probe2.cpp -o build/step13_0_3_2_work/time_probe2
build/step13_0_3_2_work/time_probe2 | tee build/step13_0_3_2_work/time_probe2_default.log
g++ -std=c++23 -O3 -I. build/step13_0_3_2_work/tzdb_probe.cpp -o build/step13_0_3_2_work/tzdb_probe
build/step13_0_3_2_work/tzdb_probe | tee build/step13_0_3_2_work/tzdb_probe.log

# 原型测试（正常/ASan+UBSan/TSan；两轮）
g++ -std=c++23 -O2 -I. build/step13_0_3_2_work/prototypes/proto_tests.cpp \
  -o build/step13_0_3_2_work/prototypes/proto_tests -pthread
build/step13_0_3_2_work/prototypes/proto_tests > build/step13_0_3_2_work/proto_tests_run1.log
g++ -std=c++23 -O2 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I. \
  build/step13_0_3_2_work/prototypes/proto_tests.cpp \
  -o build/step13_0_3_2_work/prototypes/proto_tests_asan -pthread
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  build/step13_0_3_2_work/prototypes/proto_tests_asan > build/step13_0_3_2_work/proto_tests_asan.log
g++ -std=c++23 -O2 -g -fsanitize=thread -I. \
  build/step13_0_3_2_work/prototypes/proto_tests.cpp \
  -o build/step13_0_3_2_work/prototypes/proto_tests_tsan -pthread
TSAN_OPTIONS=halt_on_error=1 build/step13_0_3_2_work/prototypes/proto_tests_tsan \
  > build/step13_0_3_2_work/proto_tests_tsan.log

# 两轮原型基准
g++ -std=c++23 -O3 -I. build/step13_0_3_2_work/prototypes/proto_bench.cpp \
  -o build/step13_0_3_2_work/prototypes/proto_bench -pthread
build/step13_0_3_2_work/prototypes/proto_bench --run 1 \
  > build/step13_0_3_2_work/proto_bench_run1.log
build/step13_0_3_2_work/prototypes/proto_bench --run 2 \
  > build/step13_0_3_2_work/proto_bench_run2.log

# 生产代码未变，快速复核现有 Release 45 CTest
ctest --test-dir build/step12_0_3_1_work/verify1/release --output-on-failure \
  > build/step13_0_3_2_work/ctest_release_unchanged.log
sha256sum log.hpp
find src test bench scripts -type f -newermt '2026-12-22 22:34' -print
```

### 1.2 修改/新增文件

- 新增交付文档：`docs/STEP13-0.3-2-PLAN.md`、`docs/STEP13-0.3-2-DEEPSEEK-PROMPT.md`、`docs/STEP13-0.3-2-RESULT.md`；
- 原型/探针/基准全部位于 `build/step13_0_3_2_work/`（不属生产源码）：
  - `time_probe.cpp`、`time_probe2.cpp`、`tzdb_probe.cpp`、`boundary_test.cpp` 及原始日志；
  - `prototypes/rotating_proto.hpp`（Mode 0 当前算法模型、A 缓存 zone、B 缓存日期+午夜边界、C zone+边界+tzdb generation 检查）、`fake_env.hpp`（测试专用注入时钟/时区/DST/世代）；
  - `prototypes/proto_tests.cpp`、`prototypes/proto_bench.cpp` 及两轮原始日志/ sanitizer 日志；
  - `proto_runs/`、`bench_runs/` 原型输出文件；
- **生产源码/测试/示例/基准/脚本/CMake：未修改**（`find src test bench scripts -newermt ...` 无输出；`log.hpp` 未变）。

## 2. 当前实现分析与独立成本实测

### 2.1 当前每条 write 的时钟/时区调用

`src/rotating_file_sink.hpp::write_impl` 当前每写：

1. `std::chrono::system_clock::now()`（一次；用于日期判断、flush_interval 与 rotate/open 的 `last_flush`）；
2. `std::chrono::current_zone()`（一次；获取当前时区）；
3. 构造 `std::chrono::zoned_time{current_zone(), now}`，调用 `get_local_time()`（内部按时区规则转换，涉及 `get_info` 等）；
4. `std::chrono::floor<std::chrono::days>(local_time)` 得到本地日期 `local_now`（`std::chrono::local_days`）；
5. 比较 `local_now != log_day`；相同则比较 `max_file_size > 0 && written + len > max_file_size`；
6. 写完后用同一个 `now` 判断 `flush_interval.count()==0 || now - last_flush >= flush_interval`。

`init()` 另做一次 `now()` + `current_zone()` + local day 计算；`open_file()` 在打开/轮转后设置 `last_flush=tp`。

**日期轮转依赖字段**：`log_day`（本地日历日）、`rotation_index`（日期变化重置为 1）、`written`（大小轮转）、`last_flush`（flush 间隔）。大小轮转与日期轮转的备份移动/打开顺序完全依赖 `rotate()` 现有顺序。

**flush_interval 与日期可完全分离**：`flush_interval` 使用绝对系统时间差 `now - last_flush`，不依赖时区/本地日期；测试已验证 `flush_interval=0` 每写 flush、`>0` 按间隔 flush、显式 `flush()`/`sync()` 独立可观察。日期缓存候选均保持该逻辑不变。

### 2.2 独立成本（本机 Linux x86_64 + GCC 16.2.1，`time_probe*`/`tzdb_probe.log`）

| 操作 | 实测近似成本（两轮/多探针范围） |
| --- | --- |
| `current_zone()` | **246–298 ns/次** |
| `zoned_time{current_zone(), now}.get_local_time()`（含 current_zone） | **247–288 ns/次** |
| `current_zone()->get_info(now)` | **283–297 ns/次** |
| `zoned_time{cached_zone*, now}.get_local_time()`（cached 指针） | **27.9–38.2 ns/次**（典型约 28ns） |
| `cached_zone->get_info(now)` | **27.5–28.2 ns/次** |
| `floor<days>(local_time)`（cached zone 内） | **28.2–33.3 ns/次** |
| `&std::chrono::get_tzdb()` / `get_tzdb().version.size()` | **约 1.4–2.0 ns/次**（libstdc++ 实现细节） |
| `get_tzdb().current_zone()` | **234–268 ns/次** |

结论：当前普通写的主要额外成本是每写 `current_zone()`（约 250ns）；缓存 `time_zone*` 后单次 `zoned_time` 可降至约 28ns；按边界缓存日期（B/C）可进一步把普通写降到仅 `now()` + 比较（约几十 ns 级，基准见第 5 节）。但收益必须与语义保持同时成立。

### 2.3 `time_zone*` 生命周期、reload_tzdb 与系统时区变化（实测与标准边界）

- 本机 libstdc++ 探针：`reload_tzdb()` 在 tzdb 版本未变化时返回同一 `current_zone()` 指针（`time_probe_run1/2.log`：`ptr_before == ptr_after`）；但 C++ 标准只保证 `get_tzdb()` 返回当前 tzdb 引用，`tzdb_list` 可通过 `reload_tzdb()` 增补新节点/通过 `erase_after` 移除旧节点；**不能保证旧 `time_zone*` 永久有效或跨平台一致**，因此候选 A 长期缓存裸指针存在失效/陈旧风险；
- 本机 libstdc++ 中运行时 `setenv("TZ", "America/New_York")` + `tzset()` 以及新进程 `TZ=...` 实测 `current_zone()` 仍返回 `Asia/Shanghai`（该 libstdc++ 在此系统上按 `/etc/localtime` 行为；日志 `time_probe_run1.log`）；这本身说明**时区变化可见性高度依赖实现/平台**（TZ、`/etc/localtime`、Windows 时区 API、macOS 行为可能不同）；
- 当前实现每写调用 `current_zone()`，在支持即时反映系统时区变化的平台上能看到变化；任何缓存 zone/日期方案若不能用低成本可靠检测系统时区变化，就会改变“时区切换后立即按新时区判断本地日期”的语义；
- `&get_tzdb()` 地址变化只能检测“新 tzdb 节点/显式 reload”这一类 libstdc++ 细节，不能检测非 tzdb 来源的时区切换，也不能保证其它标准库实现（libc++/MSVC/macOS）有相同表现；不能作为跨平台安全依据。

### 2.4 系统时钟回退 / DST / 系统时区变化下当前行为

- **时钟回退**：当前每写按当前 `now` 计算本地日期；若回退到前一日，`local_now != log_day` → `log_day` 更新、`rotation_index=1`、触发日期轮转（向回切）；同日内回退不触发日期轮转；`flush_interval` 使用 `now - last_flush`，回退为负时非零 interval 不会自动 flush（`interval=0` 仍每写 flush），语义保持依赖 `now` 原样。
- **DST 转换**：当前每写直接由 `zoned_time` 取本地日期；常规 2am 春季前移/秋季回退跨日测试与候选模型一致；若时区在本地午夜附近发生回退导致“UTC 时间前进但本地日期倒退”（如 UTC+1→UTC+0 跨本地午夜），当前实现会在下一次写立刻看到 `local_now` 变回前一日并触发日期轮转；候选 B/C 的“缓存下一边界”不会把这种本地日期倒退视为边界到达，导致漏轮转（见测试 `midnight_fallback`）。
- **系统时区变化**：当前每写 `current_zone()` 重新获取并计算本地日期，因此平台返回新时区时可立即看到；候选 A 缓存旧指针/旧规则，B 在非边界/非回退时不做重算，C 仅在 tzdb generation 变化时更新且仍无法检测非 reload 时区变化（测试见下）。

## 3. 候选方案对比

| 方案 | 普通写时区/日期调用 | 语义保持情况 | 主要风险/结论 |
| --- | --- | --- | --- |
| 当前实现（基线） | 每写 `now` + `current_zone` + `zoned_time`/`local_day` | 基准语义 | 性能成本约 250ns/写，但行为完整；**保留** |
| A：缓存 `time_zone*` | 初始化 1 次 `current_zone`；每写仍 `zoned_time{cached_zone,now}` + local_day（约 28ns） | 时区切换/reload 后仍用旧 zone 规则；tzdb 节点移除后指针可能失效 | 原型 `tz_switch_no_reload` 与 `tz_switch_reload` 均与当前输出不同；不能合入 |
| B：缓存 `log_day` + 下一本地午夜边界 | 初始化/边界/时钟倒退时 `current_zone`+重算；普通写只 `now` 比较（约 43–44ns 直接写实测） | 常规日期/DST/闰年/跨年/时钟前后移动测试一致；但时区切换或本地日期倒退型 DST 不重算边界 | 原型 `midnight_fallback`、`tz_switch_no_reload`、`tz_switch_reload` 与当前输出不同；不能合入；另 `to_sys(..., choose::earliest)` 对无午夜/夜间 DST 规则与平台差异未完全证明 |
| C：zone+边界+tzdb generation 检查 | 初始化/边界/回退/generation 变化时重算；每写额外 generation 访问（libstdc++ ~2ns）；普通写仍约 43–48ns 直接写实测 | 对模拟 `tzdb_reload` 可通过（fake generation 更新后可重算并匹配当前）；但非 reload 的系统时区变化无法检测；本地日期倒退型 DST 仍不重算；依赖 `&get_tzdb()` 实现细节/指针生命周期 | 原型 `tz_switch_no_reload`、`midnight_fallback` 与当前输出不同；不能合入 |

## 4. 原型测试结果（测试专用时钟/时区辅助；不改公开 API）

原型位置 `build/step13_0_3_2_work/prototypes/`，测试二进制 `proto_tests`（`FakeEnv` 控制 `now`、`FakeZone` 规则/DST、`tzdb_generation`；`RealProtoEnv` 用实际 chrono 验证普通路径）。逐字节比较文件名+内容/hash；`FileSink` 与 Rotating 输出对比。

| 测试场景 | 结果（Mode0 当前算法模型 vs A/B/C） |
| --- | --- |
| 连续同一天写入 | 全部逐字节一致（hash 相同，输出字节一致） |
| 文件大小轮转（max_size=25/64、备份顺序） | 全部一致（文件列表+内容 hash 一致） |
| 日期轮转（午夜前后） | 全部一致（date_rotations=1） |
| 跨年（2024-12-31→2025-01-01） | 全部一致 |
| 闰年（2024-02-28→02-29→03-01） | 全部一致 |
| DST 春季前移/秋季回退（常规 2am 规则） | 全部一致 |
| 时钟前移多日 | 全部一致（一次日期轮转） |
| 时钟回退同日/回退前一日 | 全部一致（回退触发日期轮转） |
| 非整小时偏移（+05:45） | 全部一致 |
| `flush_interval=0/1ms/大间隔`、显式 flush/sync | 原型 Mode2 与当前语义一致：0 每写可见；大间隔未到期缓冲、flush/sync 可见；两次检查通过 |
| 打开/轮转失败恢复（只读目录抛 `LogError`，恢复权限后继续写） | 通过（首/末行存在、失败行未写出、恢复后 interval=0 自动 flush 生效） |
| 多线程串行写（public sync 4 线程×100 条） | 400 行、无撕裂、行前缀完整（Sink 回调串行） |
| FileSink vs Rotating 输出逐字节 | `INFO: alpha\nINFO: beta\n` 完全一致 |
| **本地日期倒退型 DST（midnight fallback）** | **B/C 与当前 model 输出不一致（MISMATCH midnight_fallback B/C）**：当前立即轮转回退日期，B/C 因未到缓存的下一午夜/未检测本地日期倒退而不轮转 |
| **时区切换（无 tzdb reload）** | **A/B/C 均与当前 model 不同**（`current_vs_A/B/C_same=0`）：当前按新时区立即判断，缓存方案使用旧 zone/旧边界 |
| **时区切换（模拟 tzdb reload 世代+1）** | A/B 仍不同；C 通过（`current_vs_C_same=1`），但它只依赖模拟 generation/`get_tzdb` 实现细节 |
| 计数器（2000 次写，128B；Fake/Real 模型） | Mode0：`now=2001, current_zone=2001, local_day=2001`；A：`now=2001, current_zone=1, local_day=2001`；B/C：`now=2001, current_zone=1, local_day=1, date_recomp=1, boundary_recomp=1` |

测试输出：`PROTO_TESTS failures=2`（两次正常运行均相同，仅 `midnight_fallback` 的 B/C 语义不一致；时区切换的不一致按预期记录；经检查原型代码/测试自身无逻辑错误，无内存越界）。ASan+UBSan 与 TSan 运行原型测试均未出现 sanitizer/数据竞争报告（退出码仍为 1  because 预期的语义 failure=2；这是原型不符合合入条件的证据）。生产代码未修改，因此现有 45 CTest 保持 **45/45** 通过（`ctest_release_unchanged.log`）。

## 5. 基准结果（两轮，原始日志 `proto_bench_run{1,2}.log`）

公共条件：Linux x86_64 + GCC 16.2.1 `-O3`，每个 variant×尺寸先做校验 batch 再计时 7 轮冷/稳态；`RT` 行通过公开 Runtime（ManualPump/bg）并加相同计数 Proxy 层；`DIRECT` 行直接写 Sink；输出文件在临时目录；`ok=1` 表示 delivered/bytes/requirements 校验通过。全部 54 个校验行/轮（RT 36 + DIRECT 18）`ok=1`，`allocs_per_msg=0.0000`。

### 5.1 直接写 Sink p50/p99（ns/msg，Run1/Run2 范围；单写稳态）

| 场景 | FILE | ROT_CURRENT | MODEL_CURRENT | CACHE A | CACHE B | CACHE C |
| --- | --- | --- | --- | --- | --- | --- |
| 128B p50 | 27–29 | 348–351 | 341–350 | 76–77 | 43 | 44–48 |
| 128B p99 | 28–33 | 360–361 | 358–381 | 78–253 | 45–60 | 46–85 |
| 1KiB p50 | 155–159 | 505–506 | 485–497 | 196–426* | 168–170 | 173–177 |
| 1KiB p99 | 173–220 | 533–545 | 495–509 | 210–656* | 179–200 | 191–423 |
| 8KiB p50 | 151–443* | 479–483 | 480–482 | 193–196 | 161–164 | 162–163 |
| 8KiB p99 | 155–458* | 490–498 | 500–539 | 198 | 164–499* | 187–406* |

（`*` 为宿主/调度波动单轮异常；两轮原始日志保留。冷启动单次测量因首次文件/系统调用波动较大，见日志 `cold_ns`：128B ROT 349–513、MODEL 345–357、A 86–87、B 52–54、C 53–57；1KiB ROT 757–1078、MODEL 537–538、A 273–357、B 304–605、C 214–317；8KiB ROT 558–635、MODEL 567–577、A 241–275、B 246–659、C 488–553。）

**计数（以 128B 2000 次写为例，两轮一致；1KiB 1000 次/8KiB 200 次按比例）**：

| variant | writes | now_calls | current_zone_calls | local_day_calls | date_recomp | boundary_recomp |
| --- | --- | --- | --- | --- | --- | --- |
| MODEL_CURRENT | 2000 | 2001 | **2001** | 2001 | 0 | 0 |
| CACHE_A | 2000 | 2001 | **1** | 2001 | 0 | 0 |
| CACHE_B | 2000 | 2001 | **1** | **1** | 1 | 1 |
| CACHE_C | 2000 | 2001 | **1** | **1** | 1 | 1 |

普通写入 `current_zone()` 从 2001 次降到 1 次（B/C 进一步只做 1 次 local_day/边界初始化）；但见第 4 节的语义失败。

### 5.2 公开 Runtime ManualPump drain / 后台 e2e（p50 ns/msg 或 µs/flush；两轮 Run1/Run2）

| 场景 | FILE | ROT_CURRENT | MODEL_CURRENT | A | B | C |
| --- | --- | --- | --- | --- | --- | --- |
| Manual drain 128B p50 ns | 124.7 / 129.7 | 456.9 / 473.4 | 474.8 / 471.2 | 182.1 / 183.4 | 153.5 / 148.9 | 150.0 / 153.7 |
| Manual drain 1KiB p50 ns | 760.0 / 780.3 | 1171.8 / 1115.2 | 1134.9 / 1145.7 | 783.6 / 841.6* | 805.3 / 767.1 | 810.9 / 809.0 |
| Manual drain 8KiB p50 ns | 2873.5 / 2759.3 | 3222.6 / 3144.0 | 3169.4 / 3143.6 | 3047.9 / 2806.4 | 3059.9 / 2767.3 | 2964.9 / 2838.1 |
| bg e2e 128B p50 ns | 353.9 / 146.2 | 498.8 / 606.3 | 628.2 / 477.8 | 215.3 / 192.3 | 201.3 / 164.6 | 164.3 / 206.4 |
| bg e2e 1KiB p50 ns | 808.4 / 751.5 | 1247.0 / 1210.0 | 1238.3 / 1164.7 | 912.4 / 855.1 | 819.7 / 1854.6* | 819.0 / 1675.4* |
| bg e2e 8KiB p50 ns | 3129.8 / 3085.0 | 3196.4 / 3185.1 | 7294.6 / 4703.1* | 3157.7 / 2991.0 | 3025.5 / 6180.9* | 3308.3 / 4787.8* |

所有 `RT` 行 `flush_p50_us` 约 1.5–1.7µs（manual）/3–8µs（bg）；`sync_us` 在此宿主机约 4.6–25ms（含实际 fsync，文件/磁盘/调度主导，variant 间同范围）；`allocs_per_msg=0.0000`，输出字节逐条校验 128B=135、1KiB=1023、8KiB=1023，`delivered` 与 `requirements_calls=1` 全部通过。后台 e2e 受 powersave/调度/磁盘延迟影响大（日志中有更长尾），不作单点结论。

### 5.3 轮转、异常、构造与输出一致性

| 场景 | 结果（两轮一致） |
| --- | --- |
| 文件大小轮转（60 条，max_file_size=64, backups=8，128B payload） | 两轮 `MODEL_CURRENT/A/B/C` 与 `ROT_CURRENT` 输出文件数=9、out bytes=540、目录 hash `15cc6e39e37c4a2b` 完全一致；旋转计数 `rotations=14, size_rotations=14`；每次旋转涉及文件系统 rename/open；平均每消息 p50 约 8.7–9.5µs（60 条含 14 次轮转；轮转主导，候选节省被掩盖） |
| 日期轮转（FakeEnv 20 条跨午夜，max_size=0） | 输出 bytes=300、files=2、目录 hash `80af8c82c7a59b88` 完全一致；`date_rotations=1`；普通写 p50 约 20–30ns，跨午夜一次写 p99 约 13–20µs（rotate 文件操作主导）；MODEL current `current_zone_calls=21`，A/B/C=1/2/1，日期重算 B/C=2，边界重算 B/C=2 |
| 轮转/写入异常恢复 | 原型测试通过：只读目录触发 `LogError`，恢复权限后写入成功；输出无失败行、首/末行保留；不产生半条/异常崩溃 |
| 首次构造（直接 Sink 构造成本） | FILE cold 4.4–6.0µs / p50 3.6–3.8µs；ROT/MODEL/A/B/C cold 6.0–11.1µs / p50 5.7–6.0µs（一次性文件打开/时区初始化，候选仅初始化阶段 1 次 current_zone，差别在噪声内） |
| 逐字节比较 | 原型测试中 current model、A/B/C 与 FileSink/Rotating 的普通输出/大小轮转/日期轮转/跨年/闰年/非整小时等字节一致；例外为第 4 节语义失败场景；基准校验行全部 `ok=1` |

## 6. 合入决定与理由（为何未修改生产代码）

候选缓存确实满足性能条件（普通写 `current_zone()` 调用从每写 1 次降到初始化 1 次；B/C 直接写 p50 128B 从约 348–350ns 降至 43–48ns，ManualPump drain 从约 457–473ns 降至约 149–154ns），但**不满足语义保持硬条件**：

1. **B/C 在本地日期倒退型 DST 下语义错误**：`midnight_fallback` 原型测试中当前实现会因 `local_now != log_day` 立即轮转，B/C 因仅比较“是否到达下一午夜边界”而不重算/不轮转，文件名/内容与当前不一致；
2. **A/B/C 在系统时区变化（非 tzdb reload）下语义错误**：当前每写 `current_zone()` 会在平台返回新时区时立即看到；A/B/C 缓存旧 zone/边界，原型 `tz_switch_no_reload` 均与当前输出不同；
3. **C 对 tzdb reload 的“检测”是 libstdc++ 实现细节**：通过 `&get_tzdb()`/generation 判断可捕获模拟 reload，但标准/其它标准库不保证指针/世代行为，且仍无法捕获非 reload 时区切换；A 的裸 `time_zone*` 还可能因 tzdb 节点移除/平台差异失效；B 的 `to_sys(..., choose::earliest)` 对午夜 DST/不存在的本地时间/跨平台规则未证明；
4. Windows/MSVC、macOS、Clang+libc++ 的 `current_zone`/tzdb/夏令时行为无法在此环境实测；把 Linux-only 行为固化为默认生产代码会违反跨平台语义保持要求；
5. 按 0.3-2 规则“无法在保持语义的前提下实现缓存则只保留设计、基准与结果报告，不修改生产代码”，因此**不合入**。

**结论/后续建议**：保留当前 `RotatingFileSink::write_impl`（每写 `current_zone()`/`zoned_time`）；若未来要重做缓存，需先提供跨平台时区变化/tzdb reload 的可靠低成本检测方案（或作为默认 0 的显式 opt-in 并修改语义承诺）、对午夜 DST/本地日期倒退/非整小时/不可判定本地时间的完整跨平台测试；届时再引入 `INK_LOG_ENABLE_ROTATING_TIME_CACHE`（0 完整回退当前实现，默认 1 仅在完整验证后）。

## 7. 验证/未实测平台

- 本阶段修改：仅新增文档 + `build/step13_0_3_2_work/` 原型/日志；生产 `src/test/bench/scripts/CMake` 无变更，因此 0.2.0 的 45/45 Release CTest 与 0.3-1 的完整 Release/Debug/ASan+UBSan/TSan/示例/模块化/单头文件/安装消费者验证仍有效；本阶段快速复核 Release CTest **45/45 通过**；
- 原型验证：正常/ASan+UBSan/TSan 均无 sanitizer 报告；语义失败=2 为预期捕获的 B/C 午夜回退 DST 差异（以及时区切换输出记录 A/B/C 偏差）；
- 已完整实测环境仅 Linux x86_64 + GCC 16.2.1；**Windows/MSVC、macOS/其他 POSIX、ARM、Clang+libc++ 均未实测**，尤其时区/tzdb 缓存跨平台行为未验证；
- 当前未实现：`INK_LOG_ENABLE_ROTATING_TIME_CACHE`（未添加生产宏）、Rotating 日期/时区缓存生产代码；仅保留原型与设计。
