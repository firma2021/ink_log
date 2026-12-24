# Step 16B 结果：异常路径修复、POSIX 本地时间后端与平台 RC 验证门禁

状态：按 `docs/STEP16B-PLATFORM-RC-DEEPSEEK-PROMPT.md` 完成本地实现与验证；版本保持 **0.2.0**，未打标签、未发布、**未推送、未触发远程工作流**（等待独立复审与单独授权）。本地 Linux x86_64（GCC 16.2.1、Clang 23.1.7 + libstdc++）最终通过 `ci_check.sh`、`verify_release.sh`（Release/Debug/ASan+UBSan/TSan 各 46/46 CTest）；真实 macOS/AppleClang、Linux Clang+libc++ 整库与 Windows Step16B 重跑仍待获授权后的 runner 实测，本报告不把它们计为通过。

## 1. 提交与基线

Codex 独立复审确认 Step16A 三平台原生双镜像架构验收完成；本轮实施按独立逻辑单元提交（均未推送）：

| 提交 | 内容 |
| --- | --- |
| `bd59a76` | 修复 RotatingFileSink 轮转打开失败后空 `FILE*` 写入（pending reopen 状态、open_append 去除错误 noexcept、错误码捕获），新增确定性回归 |
| `e8fecea` | MirroredMemoryMapping 构造期 RAII 资源守卫（Linux/Windows/macOS），诊断期 `bad_alloc` 注入钩子与回归；失败路径不泄漏 fd/映射/占位符/section/视图 |
| `8cbc97b` | 编译期时间后端选择 + `src/time_backend.hpp` POSIX `localtime_r` 实现；覆盖 TimeFormatter、RotatingFileSink init/write_impl；新增 `45_posix_time_backend_test`；示例 22 输出实际时间后端 |
| `4137cd8` | Darwin 测试兼容性：`__unix__ || __APPLE__` 标准输出捕获/unistd 守卫；test34 改用跨平台 `process_id()` |
| `c0258dc` | 能力探针分阶段日志与错误分类重构、必测矩阵门禁、消费者构建类型/安装头/编译命令/运行结果校验、workflow 删除能力不足跳过规则 |
| `516d9aa` | 可选 benchmark 01 的 `std::format_to zoned_time` 独立 chrono-tzdb 依赖在 POSIX 后端下跳过并打印说明 |

本轮开始时复审基线：GitHub Actions run `51493027176`（代码提交 `00cf824`，六 job；文档提交 `1bb5f7f` 仅文档）与 `docs/STEP16A-WINDOWS-SPSC-RESULT.md`；仓库原有 45 个 CTest 目标全部保留，新增 `45_posix_time_backend_test`（总 46；非 POSIX 平台该目标只执行跳过用例）。

## 2. 两项异常路径：反例修复前后

### 2.1 RotatingFileSink 轮转失败后的空流写入

**修复前（复审基线，Codex 独立探针）**：同一 sink，`max_file_size=20`、`max_backup_files=3`、`flush_interval=0`，写 `first`（12 B）后注入下一次 `open` 失败，写 `second`（13 B）关闭旧文件且 `open_file` 失败；旧代码下一次写 8 B 短消息时 `12+8==20` 不进入旧 `>` 重轮转分支，Linux `-O0 -Wl,--wrap=fwrite_unlocked` 拦截到 `stream==nullptr, bytes=8`；原有测试第三条消息为 12 B，恰好再次触发轮转打开而掩盖了错误。

**修复后设计**：
- `rotate()` 关闭旧文件后立即进入 `reopen_pending=true`；任何备份迁移或 `open_file` 失败均保持待重开状态与 `file==nullptr`。
- `write_impl()` 每次先计算本地日期（失败显式 `LogError` 且不改文件），若 pending 则只按原目标调用 `open_file()` 重新打开，不重复备份迁移/不递增轮转索引/不重复计数；打开成功后再按当次日期和原大小条件判断是否轮转；`file==nullptr` 防御性抛 `LogError`，绝不调用 `write_stream_unlocked(…, nullptr, …)`。
- `open_file()` 捕获 `errno` 后构造诊断；`open_append()` 移除 `noexcept`，`path.string()` 抛异常时正常传播而非 `std::terminate`；持续失败继续报 `LogError`，`flush()/sync()` 在空流状态安全返回；打开成功后按原 `flush_interval`/大小/日期语义写出。
- `test/34_producer_metadata_test.cpp` 在原 `third` 用例之外新增两个 `TEST_CASE`：
  1. 精确 12 B→失败 13 B→持续失败文件快照不变→8 B 短消息恢复：首条 1 次、失败消息 0 次、短消息 1 次，期间 `flush/sync` 安全；
  2. `max_file_size=0` 的日轮转失败（测试时钟覆盖本地正/反向日期，用 `TZ` 固定本地日）：日切打开失败→持续失败不迁移→短消息恢复，文件内容正确且 `first` 一次、失败消息 0 次、恢复消息 1 次。

**修复后探针（本地 Linux，独立运行，`build/step16b_work/probes/rotating_probe_after.log`）**：

```text
rotating_probe threw=1 null_fwrite_calls=0 first_count=1 second_count=0 x_count=1 x_file=INFO: x
```

探针使用 `-O0 -Wl,--wrap=fwrite_unlocked` 统计空流写入；`null_fwrite_calls=0`，日志文件内容为 `INFO: x\n`。`test34` 最终输出 `All tests passed (7281 assertions in 15 test cases)`（`build/step16b_work/final_verify_gcc/release/test/34_producer_metadata_test`）。

### 2.2 镜像映射构造期资源所有权与诊断期异常

**修复前（复审基线，Codex 独立探针）**：本地 Linux 独立进程开启 `INK_LOG_MIRRORED_MAPPING_TEST_HOOKS`，置 `FailurePoint::linux_map_mirror`，构造 `SpscRingBuffer(4096)`，在已持有 fd 与预留映射两资源后让下一次诊断分配失败：捕获后 `live=2 acquired=2 released=0`，`/proc/self/fd` 增加 1；原因是失败分支先构造 `std::string detail`，之后才手动关闭 fd/解除映射，而构造未完成时外层析构不会执行。Windows/Mach 分支存在同样顺序风险。

**修复后设计**：
- `src/memory.hpp` 增加无分配、析构不抛的局部 `ScopeExit` 守卫；获得每个资源后立即绑定真实所有权：
  - Linux：fd（`shm_open` 后立即绑定）、预留 `2*M`（`mmap(PROT_NONE)` 后立即绑定），部分/错误 primary/mirror 映射立即卸载；成功时显式 `release()` 移交对象；`shm_unlink` 失败先 best-effort 删除再清理；保留原始 `errno`；
  - Windows：`VirtualAlloc2` 占位符预留、拆分后的两个独立占位符、`CreateFileMappingW` section、primary view、mirror view 分别绑定守卫；视图替换占位符时释放占位符守卫并建立视图守卫；失败/诊断异常时按 `VirtualFree`/`UnmapViewOfFileEx`/`CloseHandle` 真实所有权清理，捕获 `GetLastError` 为 `winerror=`；
  - macOS：`mach_vm_allocate` 成功后立即绑定 `2*M` 分配守卫，随后才做地址/对齐校验与 `mach_vm_remap`；失败/诊断异常时按持有区间 `mach_vm_deallocate` 一次，保留 `kr=`/Mach 描述；
  - 诊断注入钩子（仅 `INK_LOG_MIRRORED_MAPPING_TEST_HOOKS`）：在 `native_error`、`native_error_win`、`mach_error_detail`、`format_error` 及诊断失败入口检查一次性 `throw bad_alloc`；生产预处理中 `ink_log_mapping_test_hook=0`。
- `test/44_mapping_failure_test.cpp` 新增回归：三端适用的全部失败点（Linux 6、Windows 5、macOS 2）逐一注入“诊断期一次 `std::bad_alloc`”，断言捕获 `std::bad_alloc`、`live()==0`、`acquired()==released()`、Linux 额外断言 `count_open_fds()` 前后相同且 `/proc/self/maps` 中 `ink_log_mirror_` 映射数相同，清理后重新创建成功并验证双向可读写；保留原有 native 错误文本/资源计数/惰性异常/并发测试。

**修复后探针（本地 Linux，独立进程，`build/step16b_work/probes/mapping_probe_after.log`）**：

```text
mapping_probe bad_alloc=1 live=0 acquired=2 released=2 fd_before=4 fd_after=4 map_before=0 map_after=0
```

`test44` 最终输出 `All tests passed (259 assertions in 4 test cases)`；故障点普通 API 错误仍保留 `errno=/winerror=/kr=` 原生错误码与 `platform/api/Q/M` 文本。Windows/macOS 的守卫代码已用本地桩头做 `-fsyntax-only` 通过（`build/step16b_work/stubs/{win,mac}_check.log`，非真实平台运行证据）。

## 3. 时间后端：编译期选择与 POSIX localtime_r

### 3.1 选择规则与实际实现

- 新增内部头 `src/time_backend.hpp`（单头文件生成包含，安装的 `log.hpp` 与 CMake 目标一致使用编译器/标准库宏自动选择）：
  - `#if INK_LOG_TIME_FORCE_POSIX || (defined(__linux__) && defined(_LIBCPP_VERSION)) || (defined(__APPLE__) && defined(_LIBCPP_VERSION))` 选择 **`posix-localtime_r`**；
  - 否则（已实测的 Linux libstdc++、Windows MSVC 等）保留 **`chrono-tzdb`** 的 `std::chrono` 路径。
  - `_LIBCPP_VERSION` 由标准库 `<version>`/标准头提供，选择不依赖 `__clang__` 单独判断，也不依赖 `_LIBCPP_HAS_NO_TIME_ZONE_DATABASE` 私有开关。
  - `INK_LOG_TIME_FORCE_POSIX` 是仅用于本地/测试的强制开关（test45 编译定义）；不是公开配置。
- `src/time.hpp`：
  - `TimeFormatter::format_to` 按后端分支：chrono-tzdb 分支保持原偏移/小时缓存与非负毫秒语义；POSIX 分支使用 `floor<seconds>` 向下取整、检查 `time_t` 范围、`::localtime_r` 返回值与 `tm` 字段范围、校验日历日期，用本地 `tm` 字段 + 原时间点非负毫秒余数生成固定 23 字节 `YYYY-MM-DD HH:MM:SS.mmm`，同一 UTC 秒内复用已格式化前缀；不引用 `current_zone`/`zoned_time`/`get_info`。
  - `noexcept` 接口失败约定：定长 23 字节哨兵 **`INVALID-TIME-VALUE-0000`**（与所有有效 `YYYY-MM-DD HH:MM:SS.mmm` 可区分，测试逐字节断言）；下一次有效调用重新计算前缀。
- `src/rotating_file_sink.hpp`：
  - `init()` 与每次 `write_impl()` 都调用 `local_date_from_time_point(now, log_day)`（POSIX 走 `localtime_r` 当前本地年月日；chrono-tzdb 走原 `zoned_time`），不缓存到下一个午夜，不按生产者事件时间；每次 local date 转换失败显式抛 `LogError`，且在改动 `FILE*`/目录/内容之前抛出，原文件保持可用。
  - `write_impl` 每个写入当次 `now` 判断日期变化（含向前/向后日期、DST、时钟回退）与大小/flush 逻辑；`TZ` 相关语义由 libc `localtime_r` 决定，测试每个时区使用独立 fork 子进程 `setenv("TZ", ...); tzset()`。
- **预处理器验证**：强制 POSIX 后对项目来源（`log.hpp`/`time*.hpp`/`rotating_file_sink.hpp` 段）统计 `current_zone=0 zoned_time=0 get_info=0`（`build/step16b_work/probes/posix_preprocessed_check.log`）；系统头文件内的声明不计入项目引用。
- **TZ 语义声明**：POSIX 后端遵循进程 libc `TZ`/`tzset()` 行为，可能和 libstdc++ `current_zone()`（读取系统 `/etc/localtime` 等）不同；不宣称两个实现对任意 `TZ` 设置等价。

### 3.2 确定性 POSIX 验证（test45）

`45_posix_time_backend_test.cpp` 在 POSIX 目标上以 `INK_LOG_TIME_FORCE_POSIX=1`、`INK_LOG_TIME_TEST_HOOKS`、`INK_LOG_ROTATING_TEST_HOOKS` 编译，固定输入/预期字节覆盖（每个时区独立子进程）：

| 场景 | 固定输入（UTC） | 预期输出/断言 |
| --- | --- | --- |
| UTC 基本/毫秒/同秒不同毫秒/跨秒/回退 | `2024-01-15 12:34:56.123/.789`、`12:34:57.000`、再回到 `12:34:56.500` | 逐字节 `2024-01-15 12:34:56.123`、`…789`、`2024-01-15 12:34:57.000`、`2024-01-15 12:34:56.500` |
| 本地午夜 | `2024-01-15 23:59:59.999` / `2024-01-16 00:00:00.000`（`UTC0`） | 日期 `…01-15`→`…01-16`，`local_days` 同步切换 |
| 负时间戳 | `-1 ms`、`-1000 ms`、`-1001 ms` | `1969-12-31 23:59:59.999`、`…59.000`、`…58.999`；本地日期 `1969-12-31` |
| 非整小时偏移 | `TZ=IST-5:30`，UTC `2024-01-15 06:30`、`18:29:59.999`、`18:30` | `2024-01-15 12:00:00.000`、`2024-01-15 23:59:59.999`、`2024-01-16 00:00:00.000`；本地日从 01-15 到 01-16 |
| DST 切换 | `TZ=EST5EDT,M3.2.0/2,M11.1.0/2`；春季 `2024-03-10 06:59:59.999`/`07:00:00`；秋季 `2024-11-03 05:59:59.999`/`06:00:00` | 春季 `01:59:59.999`→`03:00:00.000`；秋季 `01:59:59.999`→`01:00:00.000` |
| 转换失败 | 测试钩子注入一次 `localtime_r` 转换失败 | `TimeFormatter` 输出 23 字节 `INVALID-TIME-VALUE-0000`；下一调用恢复 `2024-01-15 12:00:01.000`；`local_date_from_time_point` 返回 false 后下一次返回 true |
| Rotating 日期轮转 | `TZ=IST-5:30`，本地 1 月 15 日 23:59:59.5 写 `first` → 本地 1 月 16 日 00:00 写 `second`（UTC 仍为 1 月 15 日）→ 本地日期回退到 1 月 15 日 23:30 写 `third` | 三次日期轮转均触发，三个文件各出现一次，当前 `app-1.log` 内容 `INFO: third\n` |
| Rotating 转换失败 | `TZ=UTC0`：init 注入失败；写 `first` 后 write 注入失败再写 `second` | init 抛 `LogError` 且不创建文件；write 抛 `LogError` 后原文件仍为 `INFO: first\n`；清除失败后写 `INFO: x\n` 得原文件追加 `INFO: first\nINFO: x\n` |
| 格式化缓存 | 同秒不同毫秒 | 复用前缀并正确更新毫秒（断言包含在上述序列中） |

test45 最终输出 `All tests passed (45 assertions in 4 test cases)`；非 POSIX 平台（如 Windows）该目标仅执行一个明确的跳过用例。**说明**：本地宿主是 libstdc++，test45 使用测试开关强制 POSIX，仅证明 POSIX 辅助实现/调用点语义，**不能计为宿主 libc++ 实测**；libc++ 真实选择与整库需待 runner。

### 3.3 安装头/CMake 一致性与可选 benchmark

- 从 `verify_gcc/stage` 安装头配置独立消费者并加入 `-DINK_LOG_TIME_FORCE_POSIX=1`：运行输出 `PROBE_INFO time_backend=posix-localtime_r`、`PLATFORM_PROBE_OK`，`check_consumer_build.py` 校验安装 include/std 标志/后端通过（`build/step16b_work/consumer_checks/forced_posix_check.log`）。
- 示例 22 与 capability probe 均打印 `time_backend=`（如 `PROBE_INFO time_backend=chrono-tzdb`；capability 日志为 `TIME_BACKEND=chrono-tzdb` / `TIME_BACKEND=posix-localtime_r`）；`ci_check.sh`/`verify_release.sh`/`platform_probe.sh` 比较 capability 后端与示例/探针输出一致。
- 可选 benchmark `bench/01_time_format.cpp` 的“方式 3”直接调用 `zoned_time/current_zone`，属于独立 chrono-tzdb 依赖；已用 `#if INK_LOG_TIME_BACKEND_CHRONO_TZDB` 保护，POSIX 后端打印 `unavailable on posix-localtime_r backend (skipped independent chrono-tzdb dependency)`。本地 libstdc++/强制 POSIX 编译运行通过（`build/step16b_work/probes/bench01_posix.log`）；未在真实 libc++/macOS runner 运行，不计为 libc++ 验证。

## 4. Darwin 测试兼容与验证门禁

### 4.1 Darwin

- `test/28_sync_format_test.cpp`、`test/36_public_api_test.cpp`、`test/34_producer_metadata_test.cpp`、`test/39_raw_only_skip_test.cpp`、`test/42_step11_runtime_optimizations_test.cpp` 中 POSIX/unistd 守卫改为 `defined(__unix__) || defined(__APPLE__)`；test34 的临时目录唯一化改用公开 `process_id()`，避免 Darwin 不定义 `__unix__` 时 `capture_stdout` 返回空串或 `getpid` 缺声明；保留原有非空输出断言。
- 本机无 macOS SDK/runner，仅完成源码/预处理与本地 Linux 编译回归；真实 AppleClang 运行结果待 runner。

### 4.2 能力探针与分类（已修复非法参数误分类）

`scripts/capability_probe/CMakeLists.txt` 与 `.sh` 已重构为保存每阶段编译诊断/运行输出的独立探针（`logs/01_basic.log`、`02_std_format.log`、`03_time_backend_select.log`、`04_*required*.log`、`05_info_chrono_tzdb.log`），顺序：基础程序→`std::format`→实际时间后端选择→按后端检查必需时间接口；POSIX 后端下 `current_zone` 只做信息性编译记录（`INFO_CHRONO_TZDB=available/unavailable`），不影响必需能力结果。退出码与实测分类：

| 场景 | 实测退出码/状态 | 日志 |
| --- | --- | --- |
| 非法参数（Clang `-fink-log-nonexistent-flag`） | **20** `invalid-compiler-flags`（修复前误报 21） | `build/step16b_work/cap_tests/badflag.log`（修复后 20）；`build/step16b_work/repro_badflag_console.log`（修复前误判 21） |
| 工具链缺失 `CXX=/nonexistent/ink_log_compiler` | 20 `missing-toolchain` | `build/step16b_work/cap_tests/missing_cc.log` |
| 缺失必需特性（本地 libc++ 头/库不可用 `-stdlib=libc++`） | 21 `missing-stdlib-or-compiler-support` | `build/step16b_work/cap_tests/libcxx_missing2.log` |
| 缺失 `<format>` 模拟 | 21 `missing-stdlib-std-format` | `build/step16b_work/gates/missing_format.log` |
| 缺失 chrono tzdb API 模拟 | 22 `missing-chrono-tzdb-api-current_zone` | `build/step16b_work/gates/missing_chrono.log` |
| 运行时 POSIX 时间失败模拟 | 23 `runtime-posix-local-time-failure` | `build/step16b_work/gates/runtime_posix.log` |
| 运行时基础程序/format 失败模拟 | 24 `runtime-basic-program-failure` / `stdlib-format-runtime-failure` | `build/step16b_work/gates/runtime_basic.log`、`runtime_format.log` |
| 项目编译失败（模拟公开头编译失败） | `platform_probe.sh` exit 1，`PROJECT_COMPILE_FAILURE target=include_only`（非 capability code） | `build/step16b_work/gates/project_compile.log` |
| 必测矩阵下 ci_check 遇缺失特性 | exit 1 / `CAPABILITY_GATE_FAILURE code=22`（不跳过） | `build/step16b_work/gates/ci_missing_chrono.log` |

- `.github/workflows/ci.yml` 已删除 `ubuntu-clang-libcxx` 的 capability `20|21|22|23|24` 跳过分支与条件构建；全部六个 job 保留映射探针前置；能力/配置/运行/构建/消费者任一失败均使 job 失败；无 `continue-on-error`。静态门禁校验日志：`build/step16b_work/gates/workflow_gate_static.log`（`jobs=6 mandatory_ci_jobs=5 mapping_probe_before_ci=1 skip_rules=0 continue_on_error=0`）。本地无法运行真实 GitHub workflow 的所有 job，实际 runner 结果待授权后验证。

### 4.3 消费者构建配置核验与负向用例

新增 `scripts/check_consumer_build.py`，在 `ci_check.sh`（test_Release/test_Debug/library_off）与 `verify_release.sh`（Release）中校验：单配置 `CMakeCache.txt` 的 `CMAKE_BUILD_TYPE` 必须等于目标配置（多配置用 `--config` 与实际产物路径）；`ink_log_DIR` 必须指向安装前缀内的 `.../cmake/ink_log`；`compile_commands.json` 源文件命令必须含安装前缀 `<stage>/include`、C++23 标准标志及要求的 `CXX_FLAGS`；消费者可执行文件存在且运行输出含 `PLATFORM_PROBE_OK`、`mapping_mirrored=1` 与预期 `time_backend=`。

- **Step16A 旧证据**：原 `build/step16a_work/verify_{gcc,clang}/consumer-build` 与 `ci_{gcc,clang}/consumer-build-{test_Release,test_Debug,library_off}` 8 份缓存均 `CMAKE_BUILD_TYPE:STRING=`；现在同一校验器对旧缓存均失败（`CMAKE_BUILD_TYPE is empty...`，日志 `build/step16b_work/negative_consumer/`）。
- **本轮最终 8 份缓存**（`build/step16b_work/final_*`）：`verify_gcc/clang consumer-build = Release`；`ci_gcc/clang test_Release = Release`、`test_Debug = Debug`、`library_off = Release`；全部 `ink_log_DIR=<build>/<stage>/lib/cmake/ink_log`、`compile_commands.json` 存在、校验 `PASS`（汇总 `build/step16b_work/consumer_checks/eight_caches_final.log`；最终控制台含 8 条 `consumer_check=PASS`）。
- **负向用例**：漏传 `CMAKE_BUILD_TYPE` 的配置被校验器拒绝（`consumer_check=FAIL: CMAKE_BUILD_TYPE is empty for single-config generator; expected 'Release'`）；传错 `Debug` 校验 `Release` 被拒绝（`CMAKE_BUILD_TYPE='Debug' does not match requested 'Release'`）；`Ninja Multi-Config` 用 `--config Release` 构建实际 `Release/consumer` 校验 `PASS`，而请求未构建的 `Debug` 被“实际产物缺失”拒绝（`build/step16b_work/consumer_checks/{neg_missing,neg_wrong,multi_pass,multi_missing_artifact}.log`）。均为真实非零退出。

### 4.4 test/26 Windows 证据的准确描述

`test/26_overflow_policy_test.cpp` 在 MSVC 闭包尺寸使 64 B 逻辑队列无法承载最短 `LOG_INFO("ok")` 宏帧时：
- 原来的 64 B 队列仍验证纯文本 `post_formatted` 超大帧被拒绝、无 Drop/半初始化，并在 256 B 新建 logger 上验证正常写入；
- **同一队列**的超大变长帧拒绝后成功交付由既有第 203、358 行附近的 Block/Drop 用例覆盖（`Block rejects an oversized frame and delivers the next message`、`Drop records pure oversized drops on flush and next small message succeeds` 等）；不把 256 B 新建 logger 的成功写成 64 B 原队列恢复，不重复添加等效测试；所有原断言保留。
已同步修订 `docs/STEP16A-WINDOWS-SPSC-RESULT.md` 的对应描述。

## 5. 本地实际运行证据

所有日志保存在项目内 `build/step16b_work/`（保留 `build/step16a_work/` 原始证据；未改写旧构建）：

| 项目 | 命令/配置 | 实际结果 | 日志 |
| --- | --- | --- | --- |
| 单头文件一致性 | `python3 scripts/check_single_header.py --expected-out …` | 两次独立生成 + 仓库 `log.hpp` 逐字节一致；**416,583 B**，SHA-256 **`b40da6e9fb23e4c391c65644347add7f7f4b619c6f4ce3e661ee4a8cb3dbc5e3`** | `build/step16b_work/check_single_header_final.log`、`final_verify_{gcc,clang}/logs/single_header_check.log` |
| GCC `ci_check.sh`（最终脚本） | `CXX=g++ CC=gcc … INK_LOG_CI_BUILD_ROOT=build/step16b_work/final_ci_gcc` | Release/Debug 各 **46/46 CTest**、示例 13–22、单头文件、安装/消费者、库-only、平台/映射探针全部通过；`CI CHECK PASSED` | `final_ci_gcc_console.log`、`final_ci_gcc/logs/*` |
| Clang `ci_check.sh`（最终脚本） | `CXX=clang++ CC=clang …` | Release/Debug 各 **46/46 CTest**、示例/安装/消费者/库-only/平台/映射探针通过；`CI CHECK PASSED` | `final_ci_clang_console.log` |
| GCC `verify_release.sh`（最终脚本） | `CXX=g++ CC=gcc … INK_LOG_BUILD_ROOT=…/final_verify_gcc` | Release/Debug/ASan+UBSan/TSan 各 **46/46 CTest**、示例 13–22、模块化、单头文件、安装/消费者、关键测试 50 轮（含 44）+ 17 100 轮、映射/平台探针全部通过；`ALL RELEASE CHECKS PASSED` | `final_verify_gcc_console.log`、`final_verify_gcc/logs/ctest_*.log` |
| Clang `verify_release.sh`（最终脚本） | `CXX=clang++ CC=clang … INK_LOG_BUILD_ROOT=…/final_verify_clang` | 同上四个配置各 **46/46 CTest** 等全部通过；`ALL RELEASE CHECKS PASSED` | `final_verify_clang_console.log` |
| 生产预处理钩子检查 | `verify_release.sh` | `ink_log_mapping_test_hook=0`、`ink_log_rotating_test_hook=0`、`ink_log_time_test_hook=0` 及其余全部 hook=0 | `final_verify_gcc/logs/hook_check.txt` |
| 新增回归测试 | test34 / test44 / test45 | test34 `7281 assertions / 15 test cases`；test44 `259 / 4`；test45 `45 / 4`（强制 POSIX，非 libc++ 证据） | 见 §2/§3 |
| 独立反例探针 | `-Wl,--wrap=fwrite_unlocked` / bad_alloc 钩子 | `null_fwrite_calls=0`；`bad_alloc=1 live=0 acquired=2 released=2 fd/maps 不变` | `probes/rotating_probe_after.log`、`probes/mapping_probe_after.log` |
| 消费与负向门禁 | `check_consumer_build.py`、`gates/*`、`consumer_checks/*` | 8 份最终缓存与多配置正例 PASS；缺/错 build type、多配置缺产物、非法参数/缺工具链/缺特性/运行时/项目编译失败均按预期失败 | `build/step16b_work/{consumer_checks,gates}/` |
| 可选 benchmark | `bench/01_time_format.cpp` 强制 POSIX 编译运行 | 编译/运行通过并打印跳过 tzdb 方法；仅本地 libstdc++/强制 POSIX 证据 | `probes/bench01_posix.log`、`probes/bench01_build.log` |

## 6. 未验证范围与等待项

1. **远程 CI 未运行**：按提示词“只有获得单独授权后才能推送或触发远程工作流”，本轮 7 个实现提交仅在本地仓库（`origin/main` 尚未更新），没有 Step16B 的真实 GitHub Actions job 结果；`ci.yml` 的六 job 改动已做 YAML/静态门禁校验，不得把本地 Linux 结果当作远程通过。
2. **macOS / AppleClang + libc++ 整库**：本机无 macOS SDK/runner；已实现 POSIX 后端并修复 Darwin 测试守卫，但真实 AppleClang 编译/运行/示例/消费者与完整 46 CTest 未执行，仍为**未验证**。此前 Step16A runner 仅证明映射探针通过；需授权后重跑确认整库。
3. **Linux Clang + libc++ 整库**：本地系统缺少 libc++ 头/库（capability code=21），无法本地实跑；`45_posix_time_backend_test` 是强制 POSIX 测试，不能替代 libc++ 宿主证据；实际 runner 整库矩阵待授权后运行。
4. **Windows Step16B**：Step16A runner 的整库证据仍有效但属于旧提交；本轮新测试/时间后端/能力探针/消费者校验未在 Windows runner 复跑；test45 在非 POSIX 平台按设计跳过（1 个跳过用例），Windows 全量目标数为 46。
5. **其他架构/平台**：ARM64（除已通过映射探针的 macOS arm64）、Intel macOS 4K 页、其他非 Linux/macOS Unix 未实测；Windows/macOS 的构造期 `bad_alloc` 故障注入未在真实 OS 运行（仅本地 Linux 实际注入；另两端守卫代码经本地桩头 `-fsyntax-only` 检查）；macOS `TZ`/`localtime_r` 语义、Windows MSVC 时间路径保持原 tzdb 未改。
6. **benchmark 未在 libc++/macOS 宿主实测**；`bench/01` 仅验证了编译与 POSIX 跳过路径。

## 7. 结论与唯一下一步

本地已完成 Step16B 要求的两个异常路径修复及确定性回归、编译期 POSIX 时间后端与 Rotating/TimeFormatter 三个调用点处理、Darwin 测试守卫修改、能力探针/必测矩阵/消费者构建配置/负向用例校验、可选 benchmark 依赖隔离、单头文件重新生成与全量本地测试（GCC/Clang Release/Debug/ASan+UBSan/TSan 各 46/46，示例/安装/消费者/库-only/模块化/钩子 0）。版本保持 `0.2.0`，未升级/未打标签/未发布。

**唯一下一步**：等待独立复审；获明确授权后再推送上述本地提交并触发 `.github/workflows/ci.yml` 六 job，重点核对 macOS/AppleClang POSIX 后端整库 46/46 与 Linux Clang+libc++ 整库 46/46、Windows Step16B 重跑结果及实际 capability/consumer 日志；在真实 runner 证据齐全前不得宣称 0.3 候选或 1.0 冻结完成。
