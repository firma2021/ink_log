# ink_log Step 15 / 0.3-4 结果：跨平台 CI 与发布包一致性验收

状态：完成本地可复现验收。Linux x86_64 + GCC 16.2.1/libstdc++ 与 Linux x86_64 + Clang 23.1.7/libstdc++ 的更新后 CI 检查/发布检查全部通过（含 Release/Debug/ASan+UBSan/TSan 各 45/45 CTest、示例 13–22、三项回滚宏、模块化头、固定 Catch2、单头文件只读一致性、安装/独立消费者、平台探针）。单头文件过期负向测试在两个脚本（`ci_check.sh`/`verify_release.sh`）均在配置前失败、保留原文件并打印更新命令；恢复后通过。Windows/MSVC、macOS/AppleClang、Linux Clang+libc++ 与 ARM 仍未有真实 runner/实机结果（标记未实测/本机能力不足），未擅自创建远程仓库、推送、触发外部工作流、打标签或发布。版本保持 `0.2.0`，未新增日志功能、未改公开 API/日志字节/SPSC 帧布局/三个回滚开关。

## 1. 修改文件

### 1.1 单头文件生成与只读一致性
- **`amalgamate.py`**：统一路径输出为 `/`；文件输出使用 `encoding="utf-8", newline="\n"` 固定 LF；`-o -` stdout 使用 `sys.stdout.buffer` 输出原始 UTF-8+LF 字节，避免 Windows 文本模式换行翻译导致字节差异（Linux 生成内容不变）。
- **`.gitattributes`**（新增）：`* text=auto eol=lf`、`log.hpp -text`、`*.sh`/`*.py` LF，明确 Windows/POSIX Git 检出与 Python 生成字节比较策略。
- **`scripts/check_single_header.py`**（新增）：只读检查入口。使用 `amalgamate.py src/log.hpp -o -` 独立生成两次（写入构建目录比较），检查两次一致、LF 无 CR、仓库 `log.hpp` 逐字节一致；`--expected-out` 写期望文件供安装比较，`--check-installed` 比较安装后 `include/ink_log/log.hpp`；失败打印仓库/期望文件 SHA-256、字节数与更新命令 `python3 amalgamate.py src/log.hpp -o log.hpp --force`；**检查模式不改写仓库文件**。
- **`scripts/ci_check.sh` / `scripts/verify_release.sh`**：在 CMake 配置前调用同一 `scripts/check_single_header.py`；移除旧“生成两次覆盖仓库 `log.hpp`”逻辑；安装后调用 `--check-installed` 逐字节比较安装头与本次验收期望头；确认安装 `ink_log` CMake 导出不引用 Catch2。

### 1.2 Catch2 v3 干净环境依赖
- **`CMakeLists.txt`**：新增测试专用选项/固定版本常量（仅 `INK_LOG_BUILD_TEST=ON` 使用）：`INK_LOG_FETCH_CATCH2`（默认 OFF）、`INK_LOG_CATCH2_VERSION=3.8.1`、`INK_LOG_CATCH2_SOURCE_DIR`、`INK_LOG_CATCH2_URL`、`INK_LOG_CATCH2_SHA256`；`ink_log::ink_log` 导出接口不包含 Catch2。
- **`test/CMakeLists.txt`**：`INK_LOG_FETCH_CATCH2=ON` 时用 FetchContent（本地 `INK_LOG_CATCH2_SOURCE_DIR` 或固定 tarball URL+SHA256）准备 Catch2 v3.8.1；否则 `find_package(Catch2 3 REQUIRED)`；`INK_LOG_BUILD_TEST=OFF` 时完全不查找/下载 Catch2。
- **`scripts/prepare_catch2.sh`**（新增）：为启测试的构建准备固定版本 Catch2 **v3.8.1**：来源 `https://github.com/catchorg/Catch2/archive/refs/tags/v3.8.1.tar.gz`，SHA-256 `18b3f70ac80fccc340d8c6ff0f339b2ae64944782f8d2fca2bd705cf47cadb79`，Python 下载校验、解包、标记缓存；不依赖 runner 预装 `/usr/lib/cmake/Catch2`。
- **`scripts/ci_check.sh`**：默认 `pinned-fetch`，所有启测试的 Release/Debug 配置均传入 `-DINK_LOG_FETCH_CATCH2=ON -DINK_LOG_CATCH2_SOURCE_DIR=<prepared>`；并额外运行库-only（测试 OFF、`INK_LOG_FETCH_CATCH2=OFF`、`CMAKE_DISABLE_FIND_PACKAGE_Catch2=TRUE`）配置/构建/安装/消费者；打印 compiler、compiler_version、CMake、generator、Catch2 provider/version/source。
- **`.github/workflows/ci.yml`**：所有启测试任务（Ubuntu GCC、Ubuntu Clang、Clang+libc++ 能力满足后、macOS AppleClang、Windows MSVC、Ubuntu sanitizer）通过 `ci_check.sh`/`prepare_catch2.sh` 使用固定 Catch2 v3.8.1 并隔离系统包；sanitizer job 显式准备同一 Catch2 源；不依赖 runner 碰巧预装的 Catch2。

### 1.3 能力探针与平台结果可解释
- **`scripts/capability_probe/CMakeLists.txt` + `scripts/capability_probe.sh`**（新增）：在项目头/完整构建之前用同一工具链/CMAKE_CXX_FLAGS/CMake 生成器独立探测 `<format>`、`std::format`、`std::chrono::current_zone()`、`zoned_time`、`get_info()` 并运行；退出码区分：
  - `0` OK；
  - `20` 缺工具链/编译器初始化失败；
  - `21` 缺标准库 `<format>`/`std::format` 或编译器标准库初始化失败（本机 Clang+libc++ 为 21：`-lc++` 缺失/无头）；
  - `22` 缺 chrono tzdb API；
  - `23` 运行时缺时区数据（tzdata）；
  - `24` 标准库 format 运行失败。
- **`scripts/platform_probe.sh`**：把能力探针移到最前（项目头之前）；能力不足直接以分类码退出，不再被后续项目头编译错误遮蔽；`run_compile` 区分 `PROJECT_COMPILE_FAILURE` 与 `PROJECT_RUN_FAILURE`；保留 include-only、默认/三回滚平台探针、模块化头；新增 `--capability-only`。
- **`scripts/ci_check.sh`**：配置前先运行能力探针；输出分类 `CAPABILITY_UNSUPPORTED code=N (not a project compile/test failure)`；失败时保留首个错误/上下文（build log 中匹配首错 + tail，配置失败输出 log）。
- **`.github/workflows/ci.yml`**：
  - 移除可选 libc++ job 的整个 job `continue-on-error`；改为先独立能力探针步骤，只有返回 20/21/22/23/24 才输出 notice 并显式跳过构建（记录 `supported=false`）；能力满足后 `ci_check.sh` 的构建/测试/安装/消费者任何失败都会使 job 失败；
  - 每个 job 添加独立名称的 `actions/upload-artifact@v4`（`if: always()`），只上传日志目录（`build/ci/logs` 或 `build/logs`；不把整个构建树上传）；libc++ job 额外上传 capability 日志；
  - workflow 已通过 PyYAML 语法解析（6 jobs：ubuntu-gcc、ubuntu-clang、ubuntu-clang-libcxx、macos-appleclang、windows-msvc、ubuntu-gcc-sanitizers），未在 GitHub runner 实际运行。
- **`scripts/verify_release.sh`**：配置前增加能力探针；测试 ON 配置使用固定 Catch2 v3.8.1；所有 `ctest` 增加 `--no-tests=error`；安装后逐字节核对安装头；平台探针脚本更新。

### 1.4 测试/示例 `/tmp/` 平台路径迁移
- **`test/test_temp_path.hpp`**（新增）：基于 `std::filesystem::temp_directory_path()` 的每次运行唯一子目录/文件路径（`ink_log_test_<tag>_<steady_clock>_<counter>`）；进程退出 RAII 清理注册目录；`cleanup_temp_path` 清理文件/父目录；`trailing_separator_temp_path` 用于“无文件名路径”回归。
- 修改 **`test/05_sync_logger_test.cpp`、`16_sink_advanced_test.cpp`、`20_features_test.cpp`、`34_producer_metadata_test.cpp`、`35_logrecord_dispatch_test.cpp`、`36_public_api_test.cpp`、`37_runtime_ownership_test.cpp`、`38_raw_only_design_test.cpp`、`39_raw_only_skip_test.cpp`、`42_step11_runtime_optimizations_test.cpp`**：全部硬编码 `/tmp/` 移除；每个测试使用平台临时目录内独立子目录；FileSink move/rotate 测试先关闭 sink 再读/清理；`FileSink` 缺父目录测试与 `RotatingFileSink` 无文件名测试改为平台临时目录派生路径；保留缺目录、轮转、字节断言与失败恢复原意。
- 修改 **`examples/2_sink.cpp`、`4_sync_logger.cpp`、`10_pipeline.cpp`、`11_production.cpp`**：`/tmp/` 改为 `std::filesystem::temp_directory_path()` 下每次运行唯一目录；关闭 Sink 后清理（example10 保留其运行中 Logger 作用域并清理临时目录中的文件目录）。
- 清点结果：`grep -Rn '"/tmp\|/tmp/' test/*.cpp examples/*.cpp` 输出 **0 行**（`build/step15_0_3_4_work/tmp_grep_after.log`）；运行迁移后的 `05/16/20/34` 后 `/tmp` 下新测试目录残留为 **0**（`tmp_cleanup_check.log`）。

### 1.5 文档
- **`docs/COMPATIBILITY.md`**：按 0.3-4 证据更新平台验证表（GCC/Clang+libstdc++ 完整实测、Clang+libc++ 本机能力不足未实测、Windows/macOS/ARM CI 配置但未实测）、Catch2 v3.8.1 隔离边界、只读单头文件检查与 LF 策略、0.3-4 可复现构建条目。
- **`docs/STEP15-0.3-4-RESULT.md`**（本文件）。
- 未修改 `src/*.hpp`/公开 API/日志语义/SPSC 帧布局/A2/D1/legacy raw skip 默认值；`log.hpp` 保持 375,764B，SHA-256 `6e24b3e500e38891458212792157a87776125425941a03a984ae08aa6abd0149`；版本保持 `0.2.0`。

## 2. 实际运行命令与结果

### 2.1 单头文件一致性、负向测试与恢复

正常检查（只读）命令：

```bash
python3 scripts/check_single_header.py \
  --expected-out build/step15_0_3_4_work/log_expected.hpp
```

结果：`single_header_bytes=375764 sha256=6e24b3e500e38891458212792157a87776125425941a03a984ae08aa6abd0149`，两次独立生成一致；仓库 `log.hpp`、期望文件、安装后头文件均一致；仓库文件未被改写。

**过期负向测试**（临时副本 `build/step15_0_3_4_work/negative_single_header/repo`，不触碰仓库根文件）：在副本 `log.hpp` 末尾追加一行使其过期，然后运行副本内的 `scripts/ci_check.sh` 与 `scripts/verify_release.sh`：

- 原始 `src/log.hpp` SHA-256：`70888e20a24c78ef69a3d1be6b782cddef562abfcfcac0d6a516480d3e13af60`；
- 原始仓库 `log.hpp` SHA-256：`6e24b3e500e38891458212792157a87776125425941a03a984ae08aa6abd0149`（375,764 B）；生成期望 SHA-256 同此；
- 过期副本 `log.hpp` SHA-256：`1f4c4f97014df0b7f72a580f3f9ded25bebaa7dd3519966002f86677146d8a37`；
- `ci_check_negative.log`：退出码 1，在配置前失败，输出仓库/期望 bytes 与 SHA-256 及 `update with: python3 amalgamate.py src/log.hpp -o log.hpp --force`；`ci_configured=0`；
- `verify_release_negative.log`：退出码 1，在配置前失败，输出相同更新命令；`verify_configured=0`；
- 失败后副本 `log.hpp` 内容保留（前后 SHA-256 相同，`stale_preserved=1`）；
- 恢复（复制回原 `log.hpp`）后 `check_single_header.py` 退出 0，副本 `log.hpp` 与期望文件 SHA-256 均回到 `6e24b3e5...`（`restored_sha256.txt`）。

日志路径：`build/step15_0_3_4_work/negative_single_header/{ci_check_negative.log,verify_release_negative.log,ci_check_negative_rc.log,verify_release_negative_rc.log,originals_sha256.txt,stale_sha256.txt,restored_sha256.txt}`。

### 2.2 Catch2 v3.8.1 干净环境与系统隔离验证

- `scripts/prepare_catch2.sh` 从固定 URL 下载校验 `CATCH2_VERSION=3.8.1 CATCH2_SHA256=18b3f70ac80fccc340d8c6ff0f339b2ae64944782f8d2fca2bd705cf47cadb79`（日志 `prepare_catch2.log` / `catch2-cache/.ink_log_catch2_ready`）。
- **测试开启（隔离系统 Catch2）**：`cmake -DINK_LOG_BUILD_TEST=ON -DCMAKE_DISABLE_FIND_PACKAGE_Catch2=TRUE -DINK_LOG_FETCH_CATCH2=ON -DINK_LOG_CATCH2_SOURCE_DIR=<prepared>` → 配置显示 `Catch2 pinned v3.8.1`，构建并 `ctest --no-tests=error`：**45/45 通过**（`isolate_tests_configure.log`/`isolate_tests_build.log`/`isolate_tests_ctest.log`）。
- **测试关闭（隔离系统 Catch2）**：`INK_LOG_BUILD_TEST=OFF` + `CMAKE_DISABLE_FIND_PACKAGE_Catch2=TRUE` + `INK_LOG_FETCH_CATCH2=OFF` → 配置/构建/安装/独立消费者通过，未触发 Catch2 查找/下载；安装 `lib/cmake/ink_log` 下无 Catch2 引用（`ci_gcc/library_off/`、`ci_clang/library_off/` 与 `ci_check_*.log`）。
- **测试开启但既禁用系统 Catch2 又不启用 fetch** → 配置按预期失败并给出 `Catch2` 未找到错误（`isolate_no_provider_configure.log`，`no_provider_rc=1`），验证不会静默依赖系统/伪造成功。
- 默认库用户/仅安装/独立消费者：`find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者退出/运行 `PLATFORM_PROBE_OK`、版本输出 `ink_log consumer version=0.2.0`，安装头逐字节匹配，安装导出不含 Catch2。

### 2.3 平台/依赖/能力实际结果

| 平台 | 工具链/标准库（实际） | 实际执行结果 |
| --- | --- | --- |
| Linux x86_64 | GCC `16.2.1`, libstdc++, CMake `4.5.2`, Ninja | `ci_check.sh`（pinned Catch2 3.8.1）：Release/Debug 各 45/45 CTest (`--no-tests=error`)、示例 13–22、模块化/回滚/平台探针、单头文件只读检查、安装头/消费者通过；`verify_release.sh`（pinned Catch2）：Release 45/45、Debug 45/45、ASan+UBSan 45/45、TSan 45/45、50 轮关键/回滚测试、17 100 轮、安装/消费者、钩子 0、Clang 探针通过 |
| Linux x86_64 | Clang `23.1.7`, libstdc++ | 同上 `ci_check.sh` Release/Debug 各 45/45、示例 13–22、安装/消费者/探针/单头文件全部通过；`verify_release.sh` Release/Debug/ASan+UBSan/TSan 各 45/45、50 轮/17 100 轮等全部通过 |
| Linux x86_64 | Clang `23.1.7`, libc++ | **能力不足，未实测构建**：独立能力探针 code=21 `missing-stdlib-or-compiler-support`（本机缺 libc++ C++23 头/库 `-lc++` 缺失）；完整构建前即分类退出，不伪造通过；CI 配置为 capability preflight，能力满足才构建且构建/测试/安装失败可见 |
| Windows/MSVC | MSVC（GitHub runner 计划） | **未实测**：无本地 Windows/MSVC；CI workflow 配置 `ubuntu.../windows-msvc` job 与 pinned Catch2、Ninja、MSVC dev cmd、artifacts；无真实运行链接/结果 |
| macOS/AppleClang+libc++ | AppleClang（GitHub runner 计划） | **未实测**：无本地 macOS 工具链；CI workflow 配置 macOS job；无真实运行结果 |
| ARM/其他架构 | 无交叉编译器 | **未实测**（可选） |

Capability 探针实测：GCC/libstdc++ `CAPABILITY_OK`；Clang/libstdc++ `CAPABILITY_OK`；Clang/libc++ code=21；不存在的编译器 code=20（`capability_gcc.log`、`capability_clang.log`、`capability_libcxx.log`、`pp_libcxx.log`/`pp_missing.log`）。

### 2.4 更新后 CI 脚本与发布检查结果（Linux）

- `CXX=g++ CC=gcc PYTHON=python3 scripts/ci_check.sh`：`CI CHECK PASSED`（Release/Debug 各 45/45、示例 13–22、安装/消费者 Release+Debug+library_only、单头文件只读一致、固定 Catch2、平台探针含三项回滚/模块化）；日志 `build/step15_0_3_4_work/ci_gcc_console.log` 与 `ci_gcc/logs/`。
- `CXX=clang++ CC=clang PYTHON=python3 scripts/ci_check.sh`：`CI CHECK PASSED`（同上）；日志 `ci_clang_console.log` 与 `ci_clang/logs/`。
- `CXX=g++ scripts/verify_release.sh`：`ALL RELEASE CHECKS PASSED`；`verify_gcc/logs/ctest_{release,debug,asan_ubsan,tsan}.log` 各 45/45；单头文件/安装头 SHA-256 校验通过；日志 `verify_gcc_console.log`。
- `CXX=clang++ scripts/verify_release.sh`：`ALL RELEASE CHECKS PASSED`；四套配置各 45/45；日志 `verify_clang_console.log`。
- 示例 13–22 在 GCC/Clang 的 Release 与 Debug 构建中运行通过（含 `examples/22_platform_probe.cpp` 输出 `PLATFORM_PROBE_OK`、`mapping_mirrored=1`；平台探针 `platform_probe.sh` 默认宏 + 三个回滚宏 + 模块化 + capability 全部通过）；未排除 17_pipeline_test，TSan 保留 17 并 45/45。
- `/tmp/` 清点：`tmp_grep_after.log` 0 行；运行迁移测试后 `/tmp` 残留新目录 0。

## 3. 未实测平台与剩余阻塞项

1. **Windows/MSVC**：仅静态审计和 workflow 配置，未在 Windows runner 实测；待验证 MSVC STL C++23 `std::format`/chrono tzdb、`VirtualAlloc`/`MapViewOfFileEx` 映射与失败清理、控制台 `_isatty`/颜色、线程名 `SetThreadDescription` 动态解析、MSVC Ninja/Git-Bash 路径与 Catch2 下载/解包。`25_spsc_fallback_test` 仅在 Linux 注册，Windows/macOS 由 `ci_check.sh` 的 `ctest -N` 检查其不存在且必需/回滚目标存在。
2. **macOS/AppleClang+libc++**：仅静态审计和 workflow 配置，未实机；待验证 AppleClang 的标准库 `std::format`/chrono tzdb、POSIX 非镜像 `mmap` 回退、`fsync`/`isatty`、`pthread_setname_np`（当前 macOS 仅 TLS 线程名，未调用 OS API）、`process_id()` 等。
3. **Clang+libc++**：本机能力不足（缺 C++23 libc++ 头/库）未实测；CI optional job 以 capability preflight 分类，不会用整个 job `continue-on-error` 掩盖真实构建/测试/安装失败；需有可用 libc++ 的 runner 实测。
4. **GitHub Actions 工作流**：YAML 语法解析通过，6 jobs 与 artifacts 配置完成；但本机无授权 CI runner， workflow 未实际执行，无可报告的 revision/运行链接；后续不得擅自推送/触发。
5. **ARM/其他架构**：无交叉编译/实机，未实测。
6. **日志可见性**：`ci_check.sh`/`platform_probe.sh` 在 configure/build/probe 失败时保留首错与上下文并输出到控制台；workflow 每个 job 使用不同 artifact 名且 `if: always()` 只上传日志目录，不上传整个构建树；该行为需实际 runner 验证。

## 4. 结论与唯一下一步建议

- 本轮修复/验收：单头文件生成固定 UTF-8+LF、只读新鲜度检查与过期负向测试通过；Catch2 v3.8.1 固定版本准备与系统隔离（tests ON/OFF）通过；测试/示例 `/tmp/` 清零且迁移后无残留；能力探针提前分类（20/21/22/23/24）与 `platform_probe.sh` 诊断顺序完成；CI 工作流、安装消费者与独立头文件校验完成；公开 API/日志字节/SPSC 帧布局/三个回滚开关未改变，版本仍 `0.2.0`。
- **0.3.0 候选版条件：尚不具备直接冻结条件**。Linux GCC+libstdc++ 与 Clang+libstdc++ 本地证据已完整通过；但 Windows/MSVC、macOS/AppleClang、Clang+libc++、ARM 尚无真实 runner 结果，CI 工作流未实际执行，因此不能宣称跨平台候选版可冻结。
- **唯一下一步建议**：在获得授权的真实 CI runner 上执行 `.github/workflows/ci.yml` 六平台矩阵（Ubuntu GCC/Clang/libc++、macOS AppleClang、Windows MSVC、Ubuntu sanitizers），记录各平台 compiler/CMake/generator/Catch2 版本与测试/首个失败；全部必需平台通过后再评估冻结 0.3.0 候选版。本轮不冻结 1.0。
