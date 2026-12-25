# Step16B 结果：异常路径修复、POSIX 本地时间后端与平台 RC 验证

状态：Step16B 已实现、自测并完成真实 GitHub Actions 六 job 验证。最终运行：

- **run `51709506062`**（https://github.com/firma2021/ink_log/actions/runs/51709506062），head `3bcbaa1c9d21b648d13801a4cb496ea4ddd059c4`，`conclusion=success`
- 六个 job 全部 `success`：`ubuntu-gcc`、`ubuntu-clang`、`ubuntu-clang-libcxx`、`ubuntu-gcc-sanitizers`、`windows-msvc`、`macos-appleclang`
- 五个主矩阵 job 均实际完成 Release + Debug **46/46 CTest**、示例 13–22、安装/消费者校验、库-only、平台探针；`ubuntu-gcc-sanitizers` 完成 ASan+UBSan **46/46** 与 TSan **46/46**，未排除 `17_pipeline_test`
- **macOS/AppleClang 21.0.0 arm64 与 Linux Clang 21.1.8 + libc++ 整库均已真实 runner 通过**，`time_backend=posix-localtime_r`；Windows MSVC 19.52.37032 x64 完整通过，`time_backend=chrono-tzdb`
- 版本保持 **0.2.0**；未打标签、未创建 GitHub Release。最终单头文件 `log.hpp`：**417,784 B**，SHA-256 `d5fca65c95023559bcf5bc9f2c4dcf9006bc102c2cdacf3dc1b9677fd68ae600`

## 1. 提交与发布过程

| 提交 | 内容 |
| --- | --- |
| `2dc004c` | `docs: record Step16B platform RC fixes and local validation`（初版交付文档；随后真实 CI 暴露下方兼容性问题） |
| `2adb9b5` | `fix(portability): support libc++ atomics/format allocation differences and MSVC chrono time points`：libc++ 无 `std::atomic<std::shared_ptr>` 时的互斥量回退；Rotating 测试钩子 `duration_cast` 适配 MSVC 100ns 时钟周期；test26 对 libc++ 帧布局自适应；test29/31 对 libc++ 标准库内部浮点/自定义输出迭代器分配建立基线对照；重新生成 `log.hpp` |
| `2ffa40a` | `fix(ci): accept MSVC -std:c++23 flag in consumer validation`（首版缺少连字符形式的 `-std:c++23`，真实 Windows runner 仍报错） |
| `3bcbaa1` | `fix(tests,ci): guard Linux thread_id digits check and accept hyphenated MSVC std flag`：补齐 `-std:c++23`；test14 Linux 数字断言加 `#ifdef __linux__`，Darwin/Windows 保留非空/无空白字符检查；**最终全绿提交** |

CI 迭代（日志保存在 `build/step16b_work/ci_run_51703597811/`、`ci_run_51706908070/`、`ci_run_51708287551/`、`ci_run_51709506062/`）：

1. `51703597811`（`2dc004c`）：macOS/libc++ 编译失败于 `std::atomic<std::shared_ptr<...>>`（libc++ 未实现该 C++20 特化）；Windows 编译失败于 Rotating 测试钩子用 `nanoseconds` 直接构造 MSVC `system_clock::time_point`（MSVC 周期为 100ns，需 `duration_cast`）。
2. `51706908070`（`2adb9b5`）：Ubuntu Clang、Clang+libc++、GCC 通过；Windows 已编译通过但消费者校验脚本不识别 CMake 生成的 `-std:c++23`；macOS 尚未运行完成。
3. `51708287551`（`2ffa40a`）：macOS 整库已编译完成并 45/46 CTest，仅 test14 的 Linux 专属数字断言未加 `#ifdef __linux__`；Windows 仍因漏加连字符 `-std:c++23` 失败。
4. `51709506062`（`3bcbaa1`）：**六 job 全部成功**。

## 2. 两项异常路径：反例修复前后

### 2.1 RotatingFileSink 轮转失败后的空流写入

**修复前（复审基线，Codex 独立探针）**：同一 sink，`max_file_size=20`、`max_backup_files=3`、`flush_interval=0`，写 `first`（12 B）后注入下一次 `open` 失败，写 `second`（13 B）关闭旧文件且 `open_file` 失败；旧代码下一次写 8 B 短消息时 `12+8==20` 不进入旧 `>` 重轮转分支，Linux `-O0 -Wl,--wrap=fwrite_unlocked` 拦截到 `stream==nullptr, bytes=8`。

**修复后**：
- 轮转关闭旧文件后立即进入 `reopen_pending=true`；失败保持待重开与 `file==nullptr`。
- `write_impl()` 每次先计算本地日期（失败显式 `LogError` 且不改文件），pending 时仅按原目标重开，不重复备份迁移/递增索引；成功后再按当次日期和大小条件判断轮转；`file==nullptr` 防御性抛 `LogError`。
- `open_file()` 保存 `errno` 再构造诊断；`open_append()` 移除错误 `noexcept`；持续失败继续报 `LogError`，`flush()/sync()` 空流状态安全。
- `test/34_producer_metadata_test.cpp` 新增确定性大小轮转（12 B→失败 13 B→持续失败文件快照不变→8 B 恢复）与 `max_file_size=0` 日轮转失败/重试/恢复两个回归。

**修复后探针**（`build/step16b_work/probes/rotating_probe_after.log`）：

```text
rotating_probe threw=1 null_fwrite_calls=0 first_count=1 second_count=0 x_count=1 x_file=INFO: x
```

`test34` 最终输出 `All tests passed (7281 assertions in 15 test cases)`；最终真实 CI 中 Windows/macOS/Linux 全部通过该目标（含新增两个回归）。

### 2.2 镜像映射构造期资源所有权与诊断期异常

**修复前（复审基线，Codex 独立探针）**：Linux 独立进程置 `FailurePoint::linux_map_mirror` 并在已持有 fd+预留映射后让诊断分配失败，捕获后 `live=2 acquired=2 released=0`，`/proc/self/fd` 增加 1。

**修复后**：
- 新增无分配、析构不抛的 `ScopeExit` 守卫；Linux fd/预留/部分视图、Windows 占位符/拆分/section/视图、macOS 分配校验/remap 在获得时立即绑定所有权，失败或诊断期异常自动清理，成功时显式 `release()`。
- 原生错误码（`errno=`/`winerror=`/`kr=`）在清理前捕获保留；不切换普通缓冲。
- `test/44_mapping_failure_test.cpp` 在所有平台失败点注入诊断期一次性 `std::bad_alloc`，断言捕获 `std::bad_alloc`、`live()==0`、`acquired()==released()`、Linux fd/maps 不变、清理后重建可用。

**修复后探针**（`build/step16b_work/probes/mapping_probe_after.log`）：

```text
mapping_probe bad_alloc=1 live=0 acquired=2 released=2 fd_before=4 fd_after=4 map_before=0 map_after=0
```

`test44` 最终输出 `All tests passed (259 assertions in 4 test cases)`；**该目标已在真实 Linux、Windows、macOS CI runner 全部通过**（不再只是本地桩头检查）。

## 3. 时间后端：编译期选择与 POSIX localtime_r

### 3.1 选择规则与实现

- 新增内部头 `src/time_backend.hpp`：
  - `INK_LOG_TIME_FORCE_POSIX || (defined(__linux__) && defined(_LIBCPP_VERSION)) || (defined(__APPLE__) && defined(_LIBCPP_VERSION))` → `posix-localtime_r`
  - 其余（Linux libstdc++、Windows MSVC）→ `chrono-tzdb`
  - 依据 `<version>` 提供的 `_LIBCPP_VERSION` 与平台宏，不单独用 `__clang__`，不依赖 libc++ 私有 tzdb 宏。`INK_LOG_TIME_FORCE_POSIX` 仅测试/本地开关。
- `src/time.hpp`：POSIX 分支 `floor<seconds>` + `time_t` 范围检查 + `::localtime_r` 返回值/tm 字段/日历合法性/非负毫秒余数检查，输出固定 23 字节 `YYYY-MM-DD HH:MM:SS.mmm`，同秒复用前缀；失败返回固定 23 字节 **`INVALID-TIME-VALUE-0000`**，不抛异常；不引用 `current_zone`/`zoned_time`/`get_info`。chrono-tzdb 分支保持原逻辑。
- `src/rotating_file_sink.hpp`：`init()` 与 `write_impl()` 均通过 `local_date_from_time_point` 按当次 `now` 计算本地日期，不缓存到午夜、不按生产者事件时间；转换失败在改动任何文件状态之前抛 `LogError`，原文件保持可用。
- `test/45_posix_time_backend_test.cpp` 固定 TZ 子进程测试 UTC/毫秒/回退/午夜/负时间戳/`IST-5:30`/DST/转换失败/正向与反向日期轮转/初始化失败写入失败恢复；结果 `All tests passed (45 assertions in 4 test cases)`（Linux/macOS 本地强制 POSIX 测试运行；实际自动选择由 capability、示例 22 和安装消费者验证）。
- 预处理器项目来源检查：`current_zone_refs=0 zoned_time_refs=0 get_info_refs=0`（`build/step16b_work/probes/posix_preprocessed_check.log`）。
- 可选 benchmark `bench/01_time_format.cpp` 的直接 `zoned_time` 对比路径仅在 `INK_LOG_TIME_BACKEND_CHRONO_TZDB` 下编译，POSIX 后端跳过并打印说明；未计为 libc++ 性能证据。
- POSIX 遵循 libc `TZ`/`tzset()`，不宣称与 libstdc++ `current_zone()` 在任意 TZ/运行时切换下等价。

### 3.2 验证中发现的 libc++ 额外兼容问题与处理

1. **`std::atomic<std::shared_ptr<T>>` 在 libc++ 缺失**：Ubuntu Clang+libc++ 21 与 Apple libc++ 21 均落下主模板 `static_assert(is_trivially_copyable)`。`src/async_core.hpp` 现按 `__cpp_lib_atomic_shared_ptr >= 201711L` 选择原生 `std::atomic<std::shared_ptr<const ErrorHandler>>`，否则使用 `AtomicSharedPtr<T>`（互斥量保护 `shared_ptr` 的 `load/store`）。`error_handler` 只在配置与每批/控制路径读取快照，不在每消息热路径；Linux libstdc++/Windows MSVC 保持原无锁实现。真实 libc++ CI 的 `09_multithread_test`、`17_pipeline_test`、`23_shared_backend_test`、`26_overflow_policy_test`（错误处理回调）等全部通过。
2. **MSVC `system_clock::time_point` 精度**：`src/rotating_file_sink.hpp` 测试钩子 `now_override_value()` 使用 `duration_cast<std::chrono::system_clock::duration>`，修复 MSVC 100ns 周期编译错误；不改变生产时钟路径。
3. **libc++ `post_formatted` 帧布局恰好 64B**：libc++ 上 `FormatWithLocation{"plain text"}` 帧大小为 64（libstdc++ 为 80）。`test/26_overflow_policy_test.cpp` 现动态测量帧大小：非 libc++ 布局保持原 64B 队列拒绝断言；libc++ 布局在 32B 队列上验证 Block 抛 `length_error`/Drop 计数与 `writes==0`，并在独立 64B 队列验证正常交付（注释明确不是同一队列恢复，32B 无帧可容纳）。拒绝/丢弃/错误断言未删除。
4. **libc++ 标准库内部堆分配**（非 ink_log 分配）：
   - libc++ `std::formatter<double>` 默认精度会为 1390B 临时缓冲分配堆内存（float 不分配）；
   - libc++ `std::vformat_to` 对非连续 `BoundedCharOutput` 在输出超过内部 256B 小缓冲时创建一个临时缓冲。
   `test/29_sync_allocation_test.cpp` 与 `test/31_async_format_alloc_test.cpp` 在 `_LIBCPP_VERSION` 下以**直接同一标准库调用**作为基线，断言 ink_log 路径的分配次数等于基线、无任何额外分配；其他平台继续断言 0。int/字面量/string_view 的零分配断言保持；该对照不把标准库内部缓冲算作 ink_log 行为，但保留了对 ink_log 自身新增分配的检测力。
5. **Darwin 测试兼容**：
   - `test/36_public_api_test.cpp` 等 stdout 捕获/`unistd` 守卫扩展为 `__unix__ || __APPLE__`；
   - `test/14_format_with_location_test.cpp` 的纯数字 `thread_id` 断言加 `#ifdef __linux__`；macOS/Windows 使用 `std::thread::id` 流表示（macOS 可为十六进制），保留非空、稳定性与无空白字符检查；
   - test34 临时路径唯一化使用公开 `process_id()`。
6. **消费者校验脚本**：`scripts/check_consumer_build.py` 接受 `-std:c++23`/`-std=c++23` 等单/双横线 MSVC/GCC/Clang C++23 标志，真实 Windows runner 消费者校验 `std_flag_ok=1`。

## 4. 能力探针、门禁与消费者配置

### 4.1 能力探针错误分类（本地负向实测）

| 场景 | 实测结果 | 日志 |
| --- | --- | --- |
| 非法参数 `-fink-log-nonexistent-flag` | **20** `invalid-compiler-flags`（修复前误报 21） | `build/step16b_work/cap_tests/badflag.log`；旧 `repro_badflag_console.log` |
| 工具链缺失 | 20 `missing-toolchain` | `build/step16b_work/cap_tests/missing_cc.log` |
| 缺必需标准库支持（本地 `-stdlib=libc++` 未装时） | 21 `missing-stdlib-or-compiler-support` | `build/step16b_work/cap_tests/libcxx_missing2.log` |
| 缺 `<format>` 模拟 | 21 `missing-stdlib-std-format` | `build/step16b_work/gates/missing_format.log` |
| 缺 chrono tzdb API 模拟（chrono 后端） | 22 `missing-chrono-tzdb-api-current_zone` | `build/step16b_work/gates/missing_chrono.log` |
| 运行时 POSIX 时间失败模拟 | 23 `runtime-posix-local-time-failure` | `build/step16b_work/gates/runtime_posix.log` |
| 运行时基础程序/std::format 失败模拟 | 24 `runtime-basic-program-failure` / `stdlib-format-runtime-failure` | `build/step16b_work/gates/runtime_basic.log`、`runtime_format.log` |
| 项目公开头编译失败模拟 | `platform_probe.sh` exit 1，`PROJECT_COMPILE_FAILURE target=include_only`（非 capability code） | `build/step16b_work/gates/project_compile.log` |
| 必测矩阵下 capability 失败 | `ci_check.sh` exit 1，`CAPABILITY_GATE_FAILURE code=22`（不跳过） | `build/step16b_work/gates/ci_missing_chrono.log` |

探针分阶段日志见 `scripts/capability_probe/`；回归后的 workflow 无 `20|21|22|23|24` 跳过规则、无 `continue-on-error`，映射探针在所有 job 能力检查之前运行。

### 4.2 最终真实 CI 能力/后端结果

| Job（ID） | Runner 工具链 | 时间后端（capability/示例 22/消费者） | 映射探针 |
| --- | --- | --- | --- |
| `ubuntu-gcc`（159850044294） | g++ 15.2.0 (Ubuntu) | `chrono-tzdb` | Linux x86_64 page=4096 gran=4096 |
| `ubuntu-clang`（159850044645） | Ubuntu clang 21.1.8 | `chrono-tzdb` | 同上 |
| `ubuntu-clang-libcxx`（159850044893） | Ubuntu clang 21.1.8 `-stdlib=libc++` | `posix-localtime_r` | 同上 |
| `ubuntu-gcc-sanitizers`（159850044626） | g++ 15.2.0 ASan+UBSan / TSan | `chrono-tzdb` | 同上 |
| `windows-msvc`（159850044741） | MSVC 19.52.37032 x64 | `chrono-tzdb` | Windows x86_64 page=4096 gran=65536 |
| `macos-appleclang`（159850044655） | Apple clang 21.0.0 arm64 | `posix-localtime_r` | macOS arm64 page=16384 gran=16384 |

所有 job 的 mapping probe 四组容量 `is_mirrored=1 alias_ok=1 cross_tail_ok=1`；所有 capability `CAPABILITY_OK (code=0)`；`example 22_platform_probe` 输出 `mapping_mirrored=1` 与对应 `time_backend=`。macOS/Ubuntu libc++ 的 capability 记录 `INFO_CHRONO_TZDB=unavailable` 仅作信息，不阻塞 POSIX 后端。

### 4.3 消费者配置实际校验

- 本地负向：漏传/错传 `CMAKE_BUILD_TYPE`、多配置缺产物均真实失败（`build/step16b_work/consumer_checks/`）；旧 8 份空 build type 缓存均被拒绝；最终 8 份本地缓存（`eight_caches_final.log`）通过，强制 POSIX 安装消费者输出 `time_backend=posix-localtime_r`。
- **最终真实 CI 消费者校验**：5 个非 sanitizer job 各执行 `test_Release`、`test_Debug`、`library_off` 三份单配置消费者，共 15 份全部 `consumer_check=PASS`，实际 `ink_log_DIR` 指向各自 `stage_*/lib/cmake/ink_log`，`std_flag_ok=1`、`run_ok=1`，后端分别为：
  - Ubuntu GCC / Ubuntu Clang / Windows MSVC：`backend=chrono-tzdb`
  - Ubuntu Clang+libc++ / macOS AppleClang：`backend=posix-localtime_r`
- Windows 使用 `-std:c++23` 编译并通过校验；macOS/Linux 使用 `-std=c++23`。
- 消费者校验同时覆盖实际产物存在、安装 include 路径、C++23 标志、`PLATFORM_PROBE_OK`、`mapping_mirrored=1` 与 time backend 匹配。

## 5. 最终验证汇总

### 5.1 最终真实 GitHub Actions（run 51709506062，head `3bcbaa1c...`）

| Job | 结果 | 关键实际输出 |
| --- | --- | --- |
| `ubuntu-gcc` | success | Release/Debug 各 **46/46 CTest**；示例 13–22；3 份消费者 PASS；平台/映射探针；`CI CHECK PASSED` |
| `ubuntu-clang` | success | Release/Debug 各 **46/46 CTest**；示例 13–22；3 份消费者 PASS |
| `ubuntu-clang-libcxx` | success | **Release/Debug 各 46/46 CTest**；示例 13–22（backend=posix-localtime_r）；3 份消费者 PASS；不再跳过 |
| `ubuntu-gcc-sanitizers` | success | **ASan+UBSan 46/46**；**TSan 46/46**（含 `17_pipeline_test`，未排除） |
| `windows-msvc` | success | **Release/Debug 各 46/46 CTest**；示例 13–22；3 份消费者 PASS（`-std:c++23`）；`chrono-tzdb`；映射 page=4096/gran=65536 |
| `macos-appleclang` | success | **Release/Debug 各 46/46 CTest**；示例 13–22（`time_backend=posix-localtime_r`）；3 份消费者 PASS；平台/映射探针（page=16384）全部通过 |

日志/artifact 已下载到 `build/step16b_work/ci_run_51709506062/`。各 job URL：`https://github.com/firma2021/ink_log/actions/runs/51709506062/job/<id>`。

### 5.2 本地 Linux 证据

| 项目 | 结果 | 日志 |
| --- | --- | --- |
| 单头文件一致性 | **417,784 B**，SHA-256 `d5fca65c95023559bcf5bc9f2c4dcf9006bc102c2cdacf3dc1b9677fd68ae600`，两次生成/仓库逐字节一致 | `build/step16b_work/check_single_header_final.log`、CI artifact 同名日志 |
| 本地 GCC 16.2.1 `verify_release.sh` | `ALL RELEASE CHECKS PASSED`，`gcc_rc=0`；Release/Debug/ASan+UBSan/TSan 各 46/46、示例、模块化、安装/消费者、关键循环 50/100 轮、钩子符号 0（含 `ink_log_time_test_hook`） | `build/step16b_work/final2_verify_gcc_console.log`、`final2_verify_gcc/logs/` |
| 本地 Clang 23.1.7 `verify_release.sh` | 同上，`clang_rc=0` | `build/step16b_work/final2_verify_clang_console.log`、`final2_verify_clang/logs/` |
| 本地 libc++ 23.1.7 `ci_check.sh`（`-stdlib=libc++`） | Release/Debug 各 **46/46 CTest**、示例 13–22、3 份消费者 PASS（`backend=posix-localtime_r`）、库-only、platform probe `PROBE_OK`，`CI CHECK PASSED` | `build/step16b_work/local_libcxx/ci_console2.log`、`local_libcxx/ci/logs/` |
| 修复反例独立探针 | `null_fwrite_calls=0`；`bad_alloc=1 live=0 acquired=2 released=2 fd/maps 不变` | `build/step16b_work/probes/` |
| test34 / test44 / test45 | 15 cases/7281 assertions；4/259；4/45 | 本地与 CI CTest 日志 |
| 最终 `3bcbaa1` 上本地 test14 重新编译 | GCC/Clang 定向 100% 通过（Linux 断言未变） | `build/step16b_work/final2_verify_*_test14_rebuild.log` |
| 本地负向门禁 | capability 20/21/22/23/24/项目编译失败分类、消费者缺/错 build type 与多配置缺产物均真实失败 | `build/step16b_work/{cap_tests,gates,consumer_checks}` |
| 本地 macOS/Windows 桩头语法检查 | `win_rc=0 mac_rc=0`（仅辅助静态检查；真实平台已由最终 CI 覆盖） | `build/step16b_work/stubs/` |

说明：本地完整 `verify_release.sh` 日志产生于 `2adb9b5`；其后 `2ffa40a`/`3bcbaa1` 仅改消费者标志 token 列表与 test14 非 Linux 分支。test14 已在最终 `3bcbaa1` 上本地 GCC/Clang 定向重测；`3bcbaa1` 的全量 6 job 证据由真实 CI run `51709506062` 提供。本地 libc++ 23.1.7 `ci_check.sh` 运行于同一代码基线（2adb9b5 内容），最终 `3bcbaa1` 由真实 Ubuntu Clang+libc++ 21 与 macOS runner 全量重验。

## 6. 剩余未验证范围与结论

已由真实 runner 证据确认：Linux GCC/Clang + libstdc++、Ubuntu Clang + libc++、Windows MSVC x64、macOS AppleClang arm64 的 Release/Debug 完整 46/46、示例 13–22、安装/消费者、库-only、平台探针与映射探针；Ubuntu ASan+UBSan/TSan 完整 46/46；三端真实双镜像与 `test44` 异常清理回归。macOS 与 libc++ 整库不再是缺口，`NOT VERIFIED` 规则已随真实通过结果退役（workflow 已无跳过分支）。

仍未实测（明确边界）：
- **Intel macOS（4K 页）**：本次 runner 为 arm64 16KiB 页；无 Intel macOS runner 证据；
- **Linux ARM64 / 其他架构**：无实机/交叉工具链验证；
- **其他非 Linux/macOS Unix**：异步队列按设计抛 `platform=unsupported`，仅同步日志可编译；未实机验证；
- POSIX 后端遵循 libc `TZ`/`tzset()`，与 libstdc++ `current_zone()` 的任意 TZ 等价性未宣称；
- 性能/分配基线未做跨平台固定硬件复测（本轮仅测试/功能与已有本地基线）。

**结论**：Step16B 的六项要求（Rotating 空流修复、映射构造期 RAII、macOS/Linux libc++ POSIX 时间后端、Darwin 测试兼容、能力探针/必测矩阵/消费者构建类型校验、macOS 与 libc++ 整库打通）均已实现并由本地 + 最终真实 CI `51709506062` 验证；版本仍为 `0.2.0`，不打标签、不发布。等待最终独立复审。
