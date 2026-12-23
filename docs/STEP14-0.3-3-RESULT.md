# ink_log Step 14 / 0.3-3 结果：跨平台编译与运行验证

状态：Linux x86_64 上 **GCC 16.2.1 + libstdc++** 与 **Clang 23.1.7 + libstdc++** 的完整发布验证均通过（各 45/45 CTest × Release/Debug/ASan+UBSan/TSan）；平台探针、三个回滚宏、示例 1–22、模块化头、单头文件、安装/消费者、预处理钩子 0 均通过。Linux **Clang + libc++** 当前无 libc++ C++23 头文件，明确未实测；Windows/MSVC、macOS/AppleClang、ARM 仅完成静态审计与 CI 配置，未在真实平台运行（标注未实测）。版本保持 **0.2.0** 冻结，无公开日志语义/API/SPSC 变更。

## 1. 实际环境与平台编译器/标准库

| 平台 | 实际工具链/标准库 | 本阶段实际状态 |
| --- | --- | --- |
| Linux x86_64（CachyOS，kernel 7.3.9） | GCC `16.2.1` + libstdc++（C++23） | **实际完整运行**：`verify_release.sh` 全矩阵 + `ci_check.sh` |
| Linux x86_64 | Clang `23.1.7` + libstdc++（C++23） | **实际完整运行**：`verify_release.sh` 全矩阵 + platform probe |
| Linux x86_64 | Clang `23.1.7` + libc++ | **未实测/能力缺失**：本机无 libc++ C++23 头文件（`fatal error: 'array'/'format' file not found`），未伪造通过 |
| macOS | AppleClang + libc++（预期 CI） | **未实测**：本机无 macOS 工具链；仅静态审计 + `.github/workflows/ci.yml` |
| Windows | MSVC + MSVC STL（预期 CI） | **未实测**：本机无 Windows/MSVC/交叉工具链；仅静态审计 + `.github/workflows/ci.yml` |
| ARM/其他架构 | 无交叉编译器 | **未实测**（可选矩阵，CI 未含 ARM） |

## 2. 实际运行命令与原始日志

所有日志位于 `build/step14_0_3_3_work/`：

```bash
cd /home/firma/Documents/my_cpp_projects/ink_log
# 平台探针（GCC / Clang libstdc++）
CXX=g++ PYTHON=python3 INK_LOG_PLATFORM_BUILD_ROOT=$PWD/build/step14_0_3_3_work/probe_gcc \
  scripts/platform_probe.sh > build/step14_0_3_3_work/platform_probe_gcc.log 2>&1
CXX=clang++ PYTHON=python3 INK_LOG_PLATFORM_BUILD_ROOT=$PWD/build/step14_0_3_3_work/probe_clang \
  scripts/platform_probe.sh > build/step14_0_3_3_work/platform_probe_clang.log 2>&1
# libc++ 能力尝试（明确失败）
clang++ -stdlib=libc++ -std=c++23 -O2 -I.../probe_clang/include \
  examples/22_platform_probe.cpp -o .../probe_libcxx -pthread \
  > build/step14_0_3_3_work/probe_libcxx_compile.log 2>&1

# GCC 完整发布验证
CXX=g++ PYTHON=python3 INK_LOG_BUILD_ROOT=$PWD/build/step14_0_3_3_work/verify_gcc \
  scripts/verify_release.sh > build/step14_0_3_3_work/verify_gcc_console.log 2>&1
# Clang(libstdc++) 完整发布验证（首次因 Clang TSan 链接冲突失败，见第 4 节修复后重跑）
CXX=clang++ PYTHON=python3 INK_LOG_BUILD_ROOT=$PWD/build/step14_0_3_3_work/verify_clang \
  scripts/verify_release.sh > build/step14_0_3_3_work/verify_clang_console.log 2>&1

# CI 脚本本地验证（Linux GCC）
CXX=g++ CC=gcc PYTHON=python3 INK_LOG_CI_BUILD_ROOT=$PWD/build/step14_0_3_3_work/ci_check_gcc \
  scripts/ci_check.sh > build/step14_0_3_3_work/ci_check_gcc.log 2>&1

# 静态审计与能力错误探针
# 见 build/step14_0_3_3_work/static_audit.log、capability_error_probe.log
g++ -std=c++23 -I. -D_LIBCPP_HAS_NO_TIME_ZONE_DATABASE \
  -fsyntax-only build/step14_0_3_3_work/capability_guard_probe.cpp
```

原始日志索引：`verify_gcc_console.log` + `verify_gcc/logs/`；`verify_clang_console.log` + `verify_clang/logs/`；`platform_probe_gcc.log`、`platform_probe_clang.log`；`ci_check_gcc.log`；`static_audit.log`；`capability_error_probe.log`；`probe_clang/logs/`、`probe_gcc/logs/`。

## 3. 修改/新增文件（平台专用修复与探针/CI）

生产源码仅两处局部平台修复：

1. **`src/time.hpp`**
   - 增加 C++23 chrono tzdb 能力保护：若 `__cpp_lib_chrono` 未定义/低于 `201907L` 或定义 `_LIBCPP_HAS_NO_TIME_ZONE_DATABASE`，给出明确 `#error`，说明 `TimeFormatter/DefaultPattern/RotatingFileSink/Json 时间字段`依赖 `current_zone/zoned_time/get_info`；Linux 支持 tzdb，行为不变。能力错误探针 `-D_LIBCPP_HAS_NO_TIME_ZONE_DATABASE` 已见该明确错误；
   - `process_id()`：`#elif _WIN32` 改为 `defined(_WIN32)` 并使用 `:_getpid()`；新增 `__APPLE__/__unix__` 分支使用 `::getpid()` 并补充非 Linux POSIX 的 `<unistd.h>` include；Linux 分支保持 `::getpid()` 不变。平台探针 `ProbePattern` 检查 pid 非 0，GCC/Clang 均通过。
2. **测试平台兼容修复**（不改变正常构建行为）：`test/21_allocation_test.cpp`、`test/29_sync_allocation_test.cpp`、`test/31_async_format_alloc_test.cpp`、`test/33_sink_requirements_test.cpp`、`test/35_logrecord_dispatch_test.cpp`、`test/36_public_api_test.cpp` 的全局 `operator new/delete` 替换保护从仅 `__SANITIZE_ADDRESS__` 扩展为 `__SANITIZE_ADDRESS__ || __SANITIZE_THREAD__`，与 `test/43` 一致。原因：Clang 23 TSan 链接时 `libclang_rt.tsan_cxx.a` 已定义 `operator new`，测试自定义替换会 `multiple definition` 链接失败（见 Clang 首次 TSan 构建日志），这是测试分配器与 sanitizer 运行时的兼容问题，不是库代码问题；修复后在 Clang TSan 下这些分配计数测试按既有 ASan 策略 SKIP，普通构建仍完整执行。

新增/更新探针、示例、CI 与脚本：

- **`examples/22_platform_probe.cpp`**（新增）+ `examples/CMakeLists.txt`：通过 `<ink_log/log.hpp>` 覆盖公开头编译、旧模板 `SyncLogger`/`AsyncLogger` ManualPump、新 `Runtime`/`Logger`/`async` 工厂、FileSink、RotatingFileSink（`flush_interval=0`）、legacy JsonSink、JsonEventSink、Default/Time/ProcessId/ThreadId/ThreadName Pattern、raw-only/rendered-only/mixed 自定义 Sink、Block/Drop 选项、flush/sync/stop、异常恢复、ConsoleSink Auto/Never 颜色检测构造、SPSC 映射读写；输出 `PLATFORM_PROBE_OK`；
- **`scripts/platform_probe.sh`**（新增）：include-only、平台探针（默认宏 + 三个回滚宏 `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0`/`INK_LOG_ENABLE_TLS_MRU_FASTPATH=0`/`INK_LOG_ENABLE_LEGACY_RAW_SKIP=0`）、模块化 `src/log.hpp` include、C++23 chrono/format/能力探针；不依赖项目外路径；
- **`scripts/ci_check.sh`**（新增）：Release/Debug 构建与全量 CTest、示例 13–22 构建/运行、单头文件两次生成 cmp、安装与 `find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者、公开 API/平台探针；本地 GCC 运行通过；
- **`.github/workflows/ci.yml`**（新增）：Ubuntu GCC、Ubuntu Clang（+可选 continue-on-error 的 Ubuntu Clang+libc++ 能力 job）、macOS AppleClang、Windows MSVC（`ilammy/msvc-dev-cmd`）、Ubuntu GCC sanitizer（ASan+UBSan / TSan）job；**该工作流未在本机 GitHub runner 运行，CI 实际执行状态待验证**；
- **`scripts/verify_release.sh`**（更新）：纳入示例 `22_platform_probe`、调用 `scripts/platform_probe.sh`、Clang libstdc++ 探针增加 `22_platform_probe.cpp`，libc++ 分支若存在完整头则实际编译运行平台探针（本机无头文件时记录 NOT TESTED）；版本保持 0.2.0；
- **`log.hpp`** 重新生成：**375,764 B**，SHA-256 `6e24b3e500e38891458212792157a87776125425941a03a984ae08aa6abd0149`；两次生成 `cmp` 一致；
- **`docs/STEP14-0.3-3-PLAN.md`、`docs/STEP14-0.3-3-DEEPSEEK-PROMPT.md`、`docs/STEP14-0.3-3-RESULT.md`**（本文件）。

未修改：`CMakeLists.txt` 版本仍 `0.2.0`；`src/public_api.hpp`/`async_core.hpp`/Sink/format/SPSC 布局/JsonEventSink 语义；A2/D1 默认宏及回滚目标；旧模板 API；`README.md`/`docs/COMPATIBILITY.md`/`CHANGELOG.md` 保持 0.2.0 冻结内容。

## 4. 实际测试结果

### 4.1 Linux GCC 16.2.1 + libstdc++（`verify_gcc`）

| 验证项 | 结果 |
| --- | --- |
| Release CTest | **45/45**（0.30s） |
| Debug CTest | **45/45**（1.28s） |
| ASan+UBSan CTest（leaks=1/halt_on_error） | **45/45**（1.37s），无报告 |
| TSan 全量 CTest（含 17，不排除） | **45/45**（0.85s），无竞争报告 |
| 平台探针 `platform_probe.sh` | 默认 + 3 个回滚宏编译/运行通过；capability: `cpp_lib_chrono=201907`, `cpp_lib_format=202304`, `mapping_mirrored=1`, `PLATFORM_PROBE_OK` |
| 示例 | 1–22 全部构建；13–22 运行通过（含 22 平台探针） |
| 单头文件两次生成 `cmp` | 一致；375,764 B；SHA-256 `6e24b3e5...f3c47a1`（完整见上） |
| 预处理测试钩子符号 | 10 项全部 0 |
| 模块化头 | `src/log.hpp`、根 `log.hpp`、`src/public_api.hpp`、`src/raw_pattern.hpp`、Sink 独立头 5 TU 全部编译运行通过 |
| 安装/消费者 | 安装头/Config/ConfigVersion/Targets/LICENSE/README/CHANGELOG 检查通过；`find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者配置/构建/运行通过，版本 0.2.0 |
| 关键测试 50 轮 | 39 enabled/disabled + 40 + 42 + 43 + A2/D1 回滚目标全部通过；17 100 轮通过 |
| flush_interval 语义测试 | test34 13 cases / 7252 assertions 通过 |
| `ci_check.sh` 本地 GCC 运行 | `CI CHECK PASSED`（Release/Debug CTest 45/45、示例 13–22、单头文件 cmp、安装消费者、平台探针） |

### 4.2 Linux Clang 23.1.7 + libstdc++（`verify_clang`）

首次运行在 TSan 构建 `21_allocation_test` 处失败，错误为自定义 `operator new` 与 `libclang_rt.tsan_cxx.a` 的 `multiple definition`；按第 3 节修复测试保护后重跑：

| 验证项 | 结果 |
| --- | --- |
| Release CTest | **45/45**（0.34s） |
| Debug CTest | **45/45**（0.50s） |
| ASan+UBSan CTest | **45/45**（0.89s），无报告 |
| TSan 全量 CTest（含 17，不排除） | **45/45**（0.87s），无竞争报告 |
| 平台探针 | 默认 + 3 个回滚宏 + 模块化 + capability 全部通过；`PLATFORM_PROBE_OK` |
| 示例 | 1–22 全部构建；13–22 运行通过 |
| 单头文件/安装/消费者/50 轮/100 轮/钩子 0 | 全部通过；单头文件 SHA-256 与 GCC 相同 |
| Clang 安装公开头探针 | 20 + 22 编译运行通过 |
| Clang + libc++ 分支 | 本机缺 libc++ C++23 头文件：**NOT TESTED**（明确失败信息 `fatal error: 'array' file not found`） |

### 4.3 运行时验证覆盖

`examples/22_platform_probe.cpp` 在 GCC/Clang 实数运行并通过（`PLATFORM_PROBE_OK`）：文件输出、legacy Json/JsonEvent JSON 字段、RotatingFileSink + `flush_interval=0`、ManualPump、raw-only/rendered-only/mixed、Block/Drop、flush/sync/stop、线程名/线程 ID/process_id/Time 时区、ConsoleSink Auto/Never 构造、SPSC 映射读写、formatter 异常恢复（无半条、下一条恢复）；全量 CTest 45 个测试继续验证 Minimal/Default/Json/JsonEvent/raw-only/rendered-only/mixed 逐字节输出、线程名/ID、控制台颜色/多行、映射回绕（`25_spsc_wrap_test`）和强制非镜像回退（Unix/Linux `25_spsc_fallback_test`，GCC/Clang 均通过）。输出字节与既有 0.2.0 基线一致（平台探针校验期望字符串，CTest 逐字节断言全部通过）。

## 5. 静态审计结果（Windows / macOS / POSIX / Clang+libc++）

### 5.1 Windows/MSVC（静态检查，未实机编译/运行）

`static_audit.log` 核对：

- `src/stream_io.hpp`：MSVC 分支 `_fwrite_nolock`（写循环/短写/`ferror`/errno 报告）、`_fflush_nolock`、`_fileno`、`_commit` 均位于 `_WIN32` 分支且含 `<io.h>`；`sync()` 路径为 flush + `_commit`；Linux 路径保持 `fwrite_unlocked`/`fflush_unlocked`；
- `src/memory.hpp` / `src/time.hpp`：`NOMINMAX`、`WIN32_LEAN_AND_MEAN` 在包含 `windows.h` 前定义；`SetThreadDescription` 通过 `GetModuleHandleW`/`GetProcAddress` 动态解析（不可用时保留 TLS 线程名）；Windows `thread_id()` 使用 `std::ostringstream`，`thread_numeric_id()` 使用 `std::hash<std::thread::id>` 回退（不调用 `gettid`）；`process_id()` 修复为 `defined(_WIN32)` + `:_getpid()`；
- `src/memory.hpp`：`CreateFileMappingW` 使用 high/low DWORD 拆分 64 位容量（容量构造前检查 `<= SIZE_MAX/2`）；`VirtualAlloc` 保留 2× 空间；主/镜像 `MapViewOfFileEx` 失败路径均 `UnmapViewOfFile`/`VirtualFree`/`CloseHandle` 清理；析构按 mirror→primary→`CloseHandle`→`VirtualFree` 顺序；移动语义转移 `mapping_handle` 并清空源对象；
- `src/console_sink.hpp`：Windows 分支 `_isatty(_fileno(fp))` 并含 `<io.h>`；
- `CMakeLists.txt`/`cmake/ink_logConfig.cmake.in`：Windows 不链接 `Threads::Threads`（仅 `if(UNIX)` 查找），导出 target 带 `cxx_std_23`，安装头/Config/Targets/ConfigVersion/文档路径跨平台一致。

**未实测项/剩余风险**：MSVC 实际编译/运行、MSVC STL 对 `std::chrono` tzdb/`std::format` 支持版本、`windows.h` 实际宏/类型兼容、Windows 控制台 VT/ANSI 颜色实际表现、Windows 映射失败路径实际运行均未实测；CI 工作流已配置但尚未执行。若 MSVC 标准库缺少 tzdb，`src/time.hpp` 会给出明确编译错误，不静默降级。

### 5.2 macOS/AppleClang + libc++（静态检查，未实机编译/运行）

- `src/memory.hpp`：非 Linux POSIX/Apple 分支使用单映射 `mmap`（`MAP_ANON`/`MAP_ANONYMOUS` 兼容）并设置 `mirrored=false`；析构 `munmap(mapped_base, mapped_capacity)`；Linux 双映射分支不受影响；SPSC 非镜像回绕路径已有 Linux 强制 fallback 回归测试；
- `src/stream_io.hpp`：Unix/Apple 分支 `fileno` + `fsync`；`stream_io.hpp` 非 Linux/非 Windows 回退 `fwrite`/`fflush`；
- `src/console_sink.hpp`：`isatty`/`fileno` 分支适用于 Apple/Unix；
- `src/time.hpp`：`pthread_setname_np` **只在 Linux 分支调用**（避免 macOS 单参数 API 差异；macOS 仅保留 TLS 线程名，不调用 OS 线程名 API，为既有文档化行为）；`thread_id()` 使用 `std::ostringstream`，`thread_numeric_id()` 使用 `std::hash<std::thread::id>`；`process_id()` 本次新增 Apple/POSIX `::getpid()` 分支（原来非 Linux/非 Windows 返回 0），属局部修复并有平台探针 pid 非零检查；
- `src/time.hpp` chrono tzdb 能力保护：`__cpp_lib_chrono < 201907L` 或 `_LIBCPP_HAS_NO_TIME_ZONE_DATABASE` 时给出明确 `#error`，说明 TimeFormatter/DefaultPattern/RotatingFileSink/Json 时间字段受限；保持 Linux 行为不变；
- libc++ C++23 `std::format`/chrono/`std::println`：库生产代码不使用 `std::println`，依赖 `std::format` 与 `std::chrono` tzdb；当前本地无 libc++ 头文件，无法确认可用性，CI optional job 将实际探测（失败不伪造通过）。

**未实测项/剩余风险**：AppleClang 实机编译/运行、macOS 部署目标与 libc++ C++23 `format`/tzdb 可用性、`mmap` 单映射回退实机运行、`isatty`/`fsync` 实机行为、macOS OS 线程名同步（当前未实现，仅 TLS）均未实测；CI 工作流未执行。

### 5.3 Clang/libc++（本地能力结果）

- 本地 `clang++ -stdlib=libc++ -std=c++23` 无 libc++ 头文件（`'format' file not found` / `'array' file not found`），**NOT TESTED**，未伪造通过；
- 已提供 `__cpp_lib_chrono`/`_LIBCPP_HAS_NO_TIME_ZONE_DATABASE` 明确编译错误；Linux/CI 可在安装 libc++ 的 runner 上验证 `std::format`/tzdb/concepts/requires/source_location/variant/span/bit_ceil 与完整模板实例化/异常路径；若 runner libc++ 缺少上述支持，CI job 将失败并明确记录能力缺失，不静默降级。

## 6. 回滚/兼容验证与是否改变公开行为

- `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0`、`INK_LOG_ENABLE_TLS_MRU_FASTPATH=0`、`INK_LOG_ENABLE_LEGACY_RAW_SKIP=0`：平台探针脚本分别编译/运行通过（GCC/Clang）；`verify_release.sh` 的默认/回滚宏探针与 50 轮回滚测试（39 universal disabled、42 disabled、43 disabled）全部通过；A2=8 / rollback=24，D1 default/rollback 均保持；
- 旧模板 `SyncLogger`/`AsyncLogger`/管道 DSL 与新 `Runtime`/`Logger`/工厂 API 在 GCC/Clang 均编译运行通过；平台探针覆盖二者；
- **公开行为是否改变**：否。Linux 下日志输出字节、异常语义、flush/sync/stop/Block/Drop、SPSC 帧布局、Sink 所有权/生命周期、A2/D1 默认值/回滚均不变；仅新增跨平台编译能力保护（缺 tzdb 时明确报错）与 macOS/POSIX `process_id()` 局部修正；测试删除/跳过逻辑仅在 TSan sanitizer 构建下启用，普通构建不变。版本仍 0.2.0；单头文件因 `src/time.hpp` 修复重新生成（SHA-256 `6e24b3e5...`，375,764 B）。

## 7. CI 与未实测/剩余问题汇总

- **CI 配置**：`.github/workflows/ci.yml` 已新增 Ubuntu GCC、Ubuntu Clang（libstdc++）、optional Ubuntu Clang+libc++、macOS AppleClang、Windows MSVC、Ubuntu GCC ASan+UBSan/TSan jobs；`scripts/ci_check.sh` 本地 GCC 运行通过；**GitHub Actions 本身无法在本机执行，CI 平台实际结果未实测**；
- **Windows 剩余**：真实 MSVC 编译/运行、MSVC STL tzdb/format 版本、控制台颜色/线程名 API 实机、Windows 映射路径运行；
- **macOS 剩余**：真实 AppleClang/libc++ 编译/运行、libc++ tzdb/format、iPhone/部署目标差异、OS 线程名同步（当前未调用 `pthread_setname_np`，仅 TLS；如需 OS 同步后续单独加分支并实机验证）、非镜像 `mmap` 实机运行；
- **Clang+libc++ 剩余**：本机缺头文件未实测；需能提供 C++23 `std::format` + chrono tzdb 的 libc++ 环境或明确能力失败；
- **其他未测试功能**：ARM/其他架构、Windows/macOS 的 console ANSI/VT 实际行为、Windows 映射 fallback（Windows 当前映射失败抛出而非 Linux 式回退）、外部 CI 运行；Sanitizer 仅在本地 Linux GCC/Clang libstdc++ 实际运行，macOS/Windows/Clang libc++ 未启用/未实测。

## 8. 是否具备进入 1.0 发布准备阶段的条件

**结论：可以进入 1.0 的发布准备/收敛阶段，但尚不具备直接冻结 1.0 的条件。**

- 已具备：Linux GCC 16.2.1 + libstdc++ 与 Linux Clang 23.1.7 + libstdc++ 两套完整 Release/Debug/ASan+UBSan/TSan、45 CTest、示例 1–22、平台探针、三个回滚宏、单头文件可复现（`cmp`）、安装/ `find_package` 消费者、预处理钩子 0 全部通过；Windows/macOS/POSIX/Clang+libc++ 已完成静态审计、明确 tzdb 能力错误与 CI 工作流；
- 尚未具备：Windows/MSVC、macOS/AppleClang、Linux Clang+libc++、ARM 均未在真实/CI 平台实际运行验证；`.github/workflows/ci.yml` 尚未在 GitHub runner 执行；上述平台的剩余问题需在 1.0 冻结前通过 CI 实测并修复；
- 建议后续：先用真实 GitHub Actions runner 运行 CI 矩阵（Ubuntu GCC/Clang/libc++、macOS、Windows），记录各平台编译器/标准库版本、45 CTest/示例/安装消费者/平台探针结果；确认 MSVC STL 与 Apple/libc++ 的 C++23 chrono tzdb/`std::format` 支持；仅在所有目标平台通过后再进入 1.0 版本/发布冻结。**0.2.0 实现保持不变并继续冻结。**
