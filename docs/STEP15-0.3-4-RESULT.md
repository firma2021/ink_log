# ink_log Step 15 / 0.3-4 结果：跨平台 CI 与发布包一致性验收

状态：完成本地可复现验收，并已记录经授权的真实 GitHub Actions runner 首轮结果与问题修复。Linux x86_64 本机 GCC 16.2.1/libstdc++ 与 Clang 23.1.7/libstdc++ 的更新后 CI 检查/发布检查全部通过（Release/Debug/ASan+UBSan/TSan 各 45/45 CTest、示例 13–22、三项回滚宏、模块化头、固定 Catch2、单头文件只读一致性、安装/独立消费者、平台探针）；真实 CI 中 Ubuntu GCC 15.2.0、Ubuntu Clang 21.1.8+libstdc++ 与 Ubuntu GCC sanitizers 也全部通过。真实 CI 暴露两项未完成证据：**Windows/MSVC 19.52.37032 Release 编译在示例 `examples/1_quick_start.cpp` 因 MSVC 旧预处理器不支持 `__VA_OPT__` 失败**（已在 `CMakeLists.txt` 为 `ink_log::ink_log` 增加 MSVC INTERFACE 编译选项 `/Zc:preprocessor`，本地导出/消费者/八套增量 CTest 45/45 验证修复配置，**仍待 Windows job 重跑确认全部编译/45 测试/示例/安装/探针**）；**macOS/AppleClang job 因 runner 容量 15 分钟未分配被取消，零步骤执行**；**Ubuntu Clang+libc++ job 能力探针返回 code=22 `missing-chrono-tzdb-api-current_zone`，正式构建被跳过，记录为“工具链能力不足、未验证”，不计为 libc++ 通过**。ARM 仍未实测。未擅自创建远程仓库、推送、触发外部工作流或发布；版本保持 `0.2.0`，未改公开 API/日志字节/SPSC 帧布局/三个回滚开关。

## 1. 修改文件

### 1.1 单头文件生成与只读一致性
- **`amalgamate.py`**：统一路径输出为 `/`；文件输出使用 `encoding="utf-8", newline="\n"` 固定 LF；`-o -` stdout 使用 `sys.stdout.buffer` 输出原始 UTF-8+LF 字节，避免 Windows 文本模式换行翻译导致字节差异（Linux 生成内容不变）。
- **`.gitattributes`**（新增）：`* text=auto eol=lf`、`log.hpp -text`、`*.sh`/`*.py` LF，明确 Windows/POSIX Git 检出与 Python 生成字节比较策略。
- **`scripts/check_single_header.py`**（新增）：只读检查入口。使用 `amalgamate.py src/log.hpp -o -` 独立生成两次（写入构建目录比较），检查两次一致、LF 无 CR、仓库 `log.hpp` 逐字节一致；`--expected-out` 写期望文件供安装比较，`--check-installed` 比较安装后 `include/ink_log/log.hpp`；失败打印仓库/期望文件 SHA-256、字节数与更新命令 `python3 amalgamate.py src/log.hpp -o log.hpp --force`；**检查模式不改写仓库文件**。
- **`scripts/ci_check.sh` / `scripts/verify_release.sh`**：在 CMake 配置前调用同一 `scripts/check_single_header.py`；移除旧“生成两次覆盖仓库 `log.hpp`”逻辑；安装后调用 `--check-installed` 逐字节比较安装头与本次验收期望头；确认安装 `ink_log` CMake 导出不引用 Catch2。

### 1.2 Catch2 v3 干净环境依赖
- **`CMakeLists.txt`**：新增测试专用选项/固定版本常量（仅 `INK_LOG_BUILD_TEST=ON` 使用）：`INK_LOG_FETCH_CATCH2`（默认 OFF）、`INK_LOG_CATCH2_VERSION=3.8.1`、`INK_LOG_CATCH2_SOURCE_DIR`、`INK_LOG_CATCH2_URL`、`INK_LOG_CATCH2_SHA256`；`ink_log::ink_log` 导出接口不包含 Catch2。**真实 CI 首轮后补充**：为 `ink_log::ink_log` 增加 `INTERFACE` 编译选项 `$<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>`，使 MSVC 测试、示例与安装后消费者统一启用符合标准的预处理器（日志宏依赖 C++20 `__VA_OPT__`），不改变 Linux/Clang 编译选项与头文件内容。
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
  - 移除可选 libc++ job 的整个 job `continue-on-error`；改为先独立能力探针步骤，只有返回 20/21/22/23/24 才显式跳过构建（记录 `supported=false`）；真实 CI 首轮后该分支改为输出 `::warning` + `GITHUB_STEP_SUMMARY` 明确标注 **NOT VERIFIED（toolchain/stdlib unsupported，skipped build 不代表 libc++ 通过）**；能力满足后 `ci_check.sh` 的构建/测试/安装/消费者任何失败都会使 job 失败；
  - 每个 job 添加独立名称的 `actions/upload-artifact@v4`（`if: always()`），只上传日志目录（`build/ci/logs` 或 `build/logs`；不把整个构建树上传）；libc++ job 额外上传 capability 日志；
  - workflow 已通过 PyYAML 语法解析（6 jobs：ubuntu-gcc、ubuntu-clang、ubuntu-clang-libcxx、macos-appleclang、windows-msvc、ubuntu-gcc-sanitizers）；真实 CI 首轮由用户提供的授权 runner 结果记录在本文件 §2.3/§2.5（未提供 revision/run URL，未虚构链接），后续 Windows/macOS/libc++/ARM 仍需重跑或保持未验证。
- **`scripts/verify_release.sh`**：配置前增加能力探针；测试 ON 配置使用固定 Catch2 v3.8.1；所有 `ctest` 增加 `--no-tests=error`；安装后逐字节核对安装头；平台探针脚本更新。

### 1.4 测试/示例 `/tmp/` 平台路径迁移
- **`test/test_temp_path.hpp`**（新增）：基于 `std::filesystem::temp_directory_path()` 的每次运行唯一子目录/文件路径（`ink_log_test_<tag>_<steady_clock>_<counter>`）；进程退出 RAII 清理注册目录；`cleanup_temp_path` 清理文件/父目录；`trailing_separator_temp_path` 用于“无文件名路径”回归。
- 修改 **`test/05_sync_logger_test.cpp`、`16_sink_advanced_test.cpp`、`20_features_test.cpp`、`34_producer_metadata_test.cpp`、`35_logrecord_dispatch_test.cpp`、`36_public_api_test.cpp`、`37_runtime_ownership_test.cpp`、`38_raw_only_design_test.cpp`、`39_raw_only_skip_test.cpp`、`42_step11_runtime_optimizations_test.cpp`**：全部硬编码 `/tmp/` 移除；每个测试使用平台临时目录内独立子目录；FileSink move/rotate 测试先关闭 sink 再读/清理；`FileSink` 缺父目录测试与 `RotatingFileSink` 无文件名测试改为平台临时目录派生路径；保留缺目录、轮转、字节断言与失败恢复原意。
- 修改 **`examples/2_sink.cpp`、`4_sync_logger.cpp`、`10_pipeline.cpp`、`11_production.cpp`**：`/tmp/` 改为 `std::filesystem::temp_directory_path()` 下每次运行唯一目录；关闭 Sink 后清理（example10 保留其运行中 Logger 作用域并清理临时目录中的文件目录）。
- 清点结果：`grep -Rn '"/tmp\|/tmp/' test/*.cpp examples/*.cpp` 输出 **0 行**（`build/step15_0_3_4_work/tmp_grep_after.log`）；运行迁移后的 `05/16/20/34` 后 `/tmp` 下新测试目录残留为 **0**（`tmp_cleanup_check.log`）。

### 1.5 真实 CI 首轮结果后的修复

- **Windows/MSVC 编译失败最小修复（`CMakeLists.txt`）**：MSVC 19.52.37032 在 `examples/1_quick_start.cpp` 编译 `LOG_*` 宏时报 `error C2146`/`C3861: '__VA_OPT__' identifier not found`，根因是 MSVC 默认旧预处理器未启用标准预处理器；已给 `ink_log::ink_log` 增加 `INTERFACE_COMPILE_OPTIONS`：`$<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>`，自动传播到测试、示例和 `find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者，并在安装导出中保留该条件表达式；直接手写 MSVC 编译命令的消费者需自行加 `/Zc:preprocessor`（不影响 `ink_log::ink_log` CMake 消费者）。该改动不触碰 `src/` 与 `log.hpp`。
- **libc++ 记录语义与 workflow 提示（`.github/workflows/ci.yml`）**：capability code 20–24 分支增加 `::warning` + `$GITHUB_STEP_SUMMARY` 的 **NOT VERIFIED** 说明，明确 libc++ 正式构建/测试/安装流程被跳过且 job 绿色不代表 libc++ 通过；能力满足时任何构建/测试/安装失败仍使 job 失败。`CI` 首轮 `ubuntu-clang-libcxx` 结果为“能力不足、未验证（code=22 missing-chrono-tzdb-api-current_zone）”，不纳入通过平台。
- **本地修复验证**：`build/step15_0_3_4_work/msvc_flag_probe/` 配置/构建/安装库-only（tests OFF、禁用系统 Catch2）+ 独立消费者通过；安装 `ink_logTargets.cmake` 包含 `INTERFACE_COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>"`；修复后 GCC/Clang 共 8 套既有构建重新配置/构建/`ctest --no-tests=error` 各 45/45（日志 `post_msvc_flag_gcc_{release,debug,asan-ubsan,tsan}.log`、`post_msvc_flag_clang_{release,debug,asan-ubsan,tsan}.log`）。Windows 真机编译/测试仍需重跑，不能以本地验证替代。

### 1.6 文档
- **`docs/COMPATIBILITY.md`**：按本地与真实 CI 首轮证据更新平台表（Ubuntu runner GCC 15.2.0 / Clang 21.1.8+libstdc++ / sanitizer 通过；Clang+libc++ code=22 未验证；Windows MSVC 首轮失败与 `/Zc:preprocessor` 修复待重跑；macOS runner cancelled 无证据；ARM 未实测）、Catch2 v3.8.1 隔离边界、只读单头文件检查与 LF 策略、0.3-4 可复现构建条目。
- **`docs/STEP15-0.3-4-RESULT.md`**（本文件，含真实 CI 首轮结果、Windows 修复与待重跑状态）。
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

#### 2.3.1 本地（本机 Linux x86_64，修复前后）

| 平台 | 工具链/标准库（实际） | 实际执行结果 |
| --- | --- | --- |
| Linux x86_64（本机） | GCC `16.2.1`, libstdc++, CMake `4.5.2`, Ninja | `ci_check.sh`（pinned Catch2 3.8.1）：Release/Debug 各 45/45 CTest (`--no-tests=error`)、示例 13–22、模块化/回滚/平台探针、单头文件只读检查、安装头/消费者通过；`verify_release.sh`（pinned Catch2）：Release 45/45、Debug 45/45、ASan+UBSan 45/45、TSan 45/45、50 轮关键/回滚测试、17 100 轮、安装/消费者、钩子 0、Clang 探针通过 |
| Linux x86_64（本机） | Clang `23.1.7`, libstdc++ | 同上 `ci_check.sh` Release/Debug 各 45/45、示例 13–22、安装/消费者/探针/单头文件全部通过；`verify_release.sh` Release/Debug/ASan+UBSan/TSan 各 45/45、50 轮/17 100 轮等全部通过 |
| Linux x86_64（本机） | Clang `23.1.7`, libc++ | **能力不足，未构建项目**：独立能力探针 code=21 `missing-stdlib-or-compiler-support`（本机缺 libc++ C++23 头/库 `-lc++` 缺失）；完整构建前即分类退出，不伪造通过 |
| Windows/MSVC（本机） | 无 MSVC | **本机不可执行**：无 Windows/MSVC 工具链，仅静态审计与 CMake 导出/本地消费者检查 |

#### 2.3.2 经授权的真实 GitHub Actions runner 首轮结果（用户提供；无 run URL/revision）

| CI job | 工具链（实际） | 结果与实际情况 |
| --- | --- | --- |
| `ubuntu-gcc` | G++ `15.2.0`（libstdc++） | **✅ 通过**：Release 与 Debug CTest 均 45/45；示例 13–22、单头文件只读检查、安装/消费者、平台探针通过 |
| `ubuntu-clang` | Clang `21.1.8` + libstdc++ | **✅ 通过**：Release 与 Debug CTest 均 45/45；示例、单头文件、安装/消费者、平台探针通过 |
| `ubuntu-gcc-sanitizers` | G++ `15.2.0` | **✅ 通过**：ASan+UBSan 45/45，TSan 45/45 |
| `ubuntu-clang-libcxx` | Clang `21.1.8` + libc++（Ubuntu runner） | **⚠️ 未验证（不可计为通过）**：capability probe 返回 `missing-chrono-tzdb-api-current_zone (code=22)`；正式构建/CTest/安装/消费者步骤被 skipped，未编译项目；workflow 首轮 job 显示绿色但已改为 warning+NOT VERIFIED 摘要；记录为“当前 runner 的 libc++ 缺 C++23 tzdb API，未验证” |
| `windows-msvc` | MSVC `19.52.37032` | **❌ 失败（已定位并修复配置，待重跑）**：configure 正常、Catch2 v3.8.1 已准备；Release 构建到 `[108/244]` 编译 `examples/1_quick_start.cpp` 失败：`warning C5109: __VA_OPT__ use in macro requires '/Zc:preprocessor'`、`error C2146: syntax error: missing ')' before identifier '__VA_OPT__'`、`error C2672: 'log_dispatch': no matching overloaded function found`、`error C3861: '__VA_OPT__': identifier not found`；测试/示例/安装/消费者/平台探针未执行；本轮已加 `/Zc:preprocessor` INTERFACE 选项，**Windows job 需重跑验证** |
| `macos-appleclang` | AppleClang（GitHub runner 计划） | **⛔ 取消（无证据）**：`The job was not acquired by Runner of type hosted even after multiple attempts`（macOS arm64 容量限制），约 15 分钟后被取消；零步骤执行、无产物，因此 macOS/AppleClang 未实测，需单独/稍后重跑 |
| ARM/其他架构 | 无交叉编译器 | **未实测**（可选） |

Capability 探针本地实测：GCC/libstdc++ `CAPABILITY_OK`；Clang/libstdc++ `CAPABILITY_OK`；Clang/libc++ 本机 code=21、真实 Ubuntu runner code=22（缺 chrono tzdb `current_zone`）；不存在的编译器 code=20（`capability_gcc.log`、`capability_clang.log`、`capability_libcxx.log`、`pp_libcxx.log`/`pp_missing.log`）。

#### 2.3.3 修复后本地配置/导出/回归验证

- `msvc_flag_probe`：库-only（tests OFF、禁用系统 Catch2）配置/构建/安装成功；安装 `ink_logTargets.cmake` 第 63 行保留 `INTERFACE_COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>"`；独立消费者 `find_package(ink_log 0.2 CONFIG REQUIRED)` 编译运行输出 `MSVC_FLAG_PROPAGATION_PROBE_OK`（`build/step15_0_3_4_work/msvc_flag_probe/`）。
- 修复 CMake 后，GCC/Clang 各 4 套既有构建重新配置/构建/CTest（`--no-tests=error`）：GCC 与 Clang 的 Release/Debug/ASan+UBSan/TSan 全部 45/45；日志 `build/step15_0_3_4_work/post_msvc_flag_{gcc,clang}_{release,debug,asan-ubsan,tsan}.log`；其中 TSan 仍包含 `17_pipeline_test` 且未排除失败测试。

### 2.4 更新后 CI 脚本与发布检查结果（Linux）

- `CXX=g++ CC=gcc PYTHON=python3 scripts/ci_check.sh`：`CI CHECK PASSED`（Release/Debug 各 45/45、示例 13–22、安装/消费者 Release+Debug+library_only、单头文件只读一致、固定 Catch2、平台探针含三项回滚/模块化）；日志 `build/step15_0_3_4_work/ci_gcc_console.log` 与 `ci_gcc/logs/`。
- `CXX=clang++ CC=clang PYTHON=python3 scripts/ci_check.sh`：`CI CHECK PASSED`（同上）；日志 `ci_clang_console.log` 与 `ci_clang/logs/`。
- `CXX=g++ scripts/verify_release.sh`：`ALL RELEASE CHECKS PASSED`；`verify_gcc/logs/ctest_{release,debug,asan_ubsan,tsan}.log` 各 45/45；单头文件/安装头 SHA-256 校验通过；日志 `verify_gcc_console.log`。
- `CXX=clang++ scripts/verify_release.sh`：`ALL RELEASE CHECKS PASSED`；四套配置各 45/45；日志 `verify_clang_console.log`。
- 示例 13–22 在 GCC/Clang 的 Release 与 Debug 构建中运行通过（含 `examples/22_platform_probe.cpp` 输出 `PLATFORM_PROBE_OK`、`mapping_mirrored=1`；平台探针 `platform_probe.sh` 默认宏 + 三个回滚宏 + 模块化 + capability 全部通过）；未排除 17_pipeline_test，TSan 保留 17 并 45/45。
- `/tmp/` 清点：`tmp_grep_after.log` 0 行；运行迁移测试后 `/tmp` 残留新目录 0。

## 3. 未实测平台与剩余阻塞项

1. **Windows/MSVC（真实 runner 首轮失败，修复待重跑）**：`windows-msvc` 首轮已实际执行到 Release 构建，证实 configure/Catch2 准备正常，但 `examples/1_quick_start.cpp` 因 MSVC 默认旧预处理器不认识日志宏中的 `__VA_OPT__` 而失败（`C5109`/`C2146`/`C2672`/`C3861`）；本轮已通过 `ink_log::ink_log` 的 INTERFACE 选项添加 `/Zc:preprocessor` 并在本地验证导出/消费者/回归。**Windows runner 尚未在新配置下重跑**，因此 Windows 的示例、全部 45 个 CTest、Debug、安装消费者、平台探针以及 MSVC STL C++23 `std::format`/chrono tzdb、`VirtualAlloc`/`MapViewOfFileEx` 映射失败清理、`_isatty`/颜色、`SetThreadDescription`、Git-Bash 路径与 Catch2 下载/解包均仍待验证。`25_spsc_fallback_test` 仅在 Linux 注册，Windows/macOS 由 `ci_check.sh` 的 `ctest -N` 检查其不存在且必需/回滚目标存在。
2. **macOS/AppleClang+libc++（真实 runner 未取得）**：`macos-appleclang` 首轮因 GitHub hosted runner 容量限制等待约 15 分钟后 cancelled，没有任何步骤执行或产物；AppleClang 的标准库 `std::format`/chrono tzdb、POSIX 非镜像 `mmap` 回退、`fsync`/`isatty`、`pthread_setname_np`（当前 macOS 仅 TLS 线程名）、`process_id()` 等均未实测，需单独/稍后重跑。
3. **Clang+libc++（真实 runner 能力不足，未验证）**：Ubuntu runner 的 Clang 21.1.8 + libc++ capability probe 返回 `missing-chrono-tzdb-api-current_zone (code=22)`；正式构建/测试/安装/消费者步骤 skipped，job 首轮显示 success 但已按 workflow 修改为 warning + `GITHUB_STEP_SUMMARY` **NOT VERIFIED**，不得写成 libc++ 通过；需在提供 C++23 tzdb 的 libc++ runner 上再验证。本机 Clang 23.1.7 + libc++ 则因缺头/库 code=21 未构建。
4. **GitHub Actions 工作流**：YAML 语法解析通过，6 jobs/artifacts 与首轮实际执行结果已获得（用户提供；无 revision/run URL）；修复后的 Windows 配置、libc++ NOT VERIFIED 摘要与 macOS 重跑尚无新 runner 结果；后续不得擅自推送/触发或打标签。
5. **ARM/其他架构**：无交叉编译/实机，未实测。
6. **日志可见性**：`ci_check.sh`/`platform_probe.sh` 在 configure/build/probe 失败时保留首错与上下文并输出到控制台；workflow 每个 job 使用不同 artifact 名且 `if: always()` 只上传日志目录（Windows 失败日志可从 artifact 取得）；首轮 Windows 失败日志中首个错误已定位为宏预处理错误。修复后的 Windows/macOS 运行仍需确认 artifact 行为。

## 4. 结论与唯一下一步建议

- 本轮修复/验收：单头文件生成固定 UTF-8+LF、只读新鲜度检查与过期负向测试通过；Catch2 v3.8.1 固定版本准备与系统隔离（tests ON/OFF）通过；测试/示例 `/tmp/` 清零且迁移后无残留；能力探针提前分类（20/21/22/23/24）与 `platform_probe.sh` 诊断顺序完成；CI 工作流、安装消费者与独立头文件校验完成；公开 API/日志字节/SPSC 帧布局/三个回滚开关未改变，版本仍 `0.2.0`。真实 CI 首轮后已修复 Windows MSVC `/Zc:preprocessor` 传播并更新 libc++ NOT VERIFIED 标记。
- **0.3.0 候选版条件：仍不具备直接冻结条件**。已验证通过：Linux x86_64 GCC+libstdc++（本地 16.2.1 与 CI 15.2.0）、Linux x86_64 Clang+libstdc++（本地 23.1.7 与 CI 21.1.8）、Linux ASan+UBSan/TSan（本地与 CI G++ 15.2.0）。未通过/未验证：**Windows/MSVC 首轮 Release 编译失败（修复后待重跑）**、**macOS/AppleClang runner 取消无任何结果**、**Clang+libc++ 能力不足 code=22 未构建（不能算通过）**、ARM 无实机。因此当前没有充分证据冻结 0.3.0 候选版。
- **唯一下一步建议**：在获得授权的 CI runner 上重跑修复后的 `windows-msvc` 与 `macos-appleclang`（并复跑 Ubuntu 任务确认无回归），记录 revision/run URL、工具链与首个失败；确认 Windows `/Zc:preprocessor` 正常、全部 45 CTest/示例/安装/探针通过，且 macOS 有真实结果；libc++ 若仍缺 tzdb 则明确保持“不支持/未验证”，全部必需平台证据齐全后再评估冻结 0.3.0 候选版。本轮不冻结 1.0。
