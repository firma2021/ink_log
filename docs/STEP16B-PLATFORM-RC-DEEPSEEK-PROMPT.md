# Step 16B · 修复异常清理，打通 macOS 和 Linux libc++ 整库验证

请直接在 `ink_log` 实施。本轮合并原 Step 16 的两项验证修复，交付一份 `docs/STEP16B-PLATFORM-RC-RESULT.md` 即可。先读 `docs/STEP16A-WINDOWS-SPSC-RESULT.md`、`docs/STEP16-0.3-RC-DEEPSEEK-PROMPT.md` 和 `docs/STEP13-0.3-2-RESULT.md` 中的时区反例。以本轮的时间后端决策和验收要求为准。保留 header-only、C++23、两个公开 API、日志字节格式、三端原生双镜像、Q/M、SPSC 帧和生命周期语义、三个回滚宏以及版本 `0.2.0`。不要加入单映射回退，不改队列热路径，不引入第三方时区库，不做无关优化。

## 复审基线

- [Actions 51493027176](https://github.com/firma2021/ink_log/actions/runs/51493027176) 的六个 job 均指向 `00cf8248ba40679f776e78766294f1e4b94695e6`。`1bb5f7f` 只改文档。公开 jobs API 确认六个独立映射步骤成功，Windows、Ubuntu GCC、Clang + libstdc++ 和 Sanitizer 的整库任务成功。macOS 整库步骤失败，Ubuntu libc++ 正式构建步骤跳过。具体页大小、45/45 和 `current_zone` code 22 来自本轮 runner 报告。原 Windows 映射故障已解除。
- Codex 在 Linux 对 `build/step16a_work/verify_{gcc,clang}/{release,debug,asan-ubsan,tsan}` 检查增量构建均为最新，再逐组复跑 CTest，八组各 45/45。两个 Linux 映射探针的四组容量全部通过。`python3 scripts/check_single_header.py` 通过，403818 B，SHA-256 `bcdfb7c7bd6951eba303836695c849bb1d9c543eb2d87f38c0d7ce486f55e9c8`。下列两个额外故障实验都能突破现有测试覆盖，需先补回归再修复。

## 1. 优先修复 RotatingFileSink 轮转失败后的空流写入

`src/rotating_file_sink.hpp` 的 `rotate()` 先关闭旧文件，`open_file()` 失败后 `file == nullptr`。`write_impl()` 仍按旧的 `written` 和新一条消息长度判断是否轮转。如果碰巧再次超限，会触发另一次打开，掩盖错误。短消息可直接将空 `FILE*` 传入 `write_stream_unlocked()`。按日轮转且关闭大小限制时也应考虑同一状态。

1. 在 `test/34_producer_metadata_test.cpp` 原有 `third` 用例之外追加确定性反例。使用同一个 sink，`max_file_size=20`、`max_backup_files=3`、`flush_interval=0`。先成功写 `INFO: first\n`（12 B），调用 `ink_log_rotating_test_hook::fail_next_open_once()`，再写 `INFO: second\n`（13 B），要求抛 `LogError`。清除注入后写 `INFO: x\n`（8 B）。`12+8==20` 不会进入原来的 `>` 分支。Linux 临时探针以 `-O0 -Wl,--wrap=fwrite_unlocked` 在实际写入前拦截到 `stream==nullptr, bytes=8`。原测试第三条是 12 B，恰好再次触发轮转。
2. 任何写入前都要有有效文件。打开失败留下明确的待重试状态，下一次写按应有的目标重新打开，反复失败仍可报告错误。避免无意义的重复备份迁移、重复计数、覆盖已有日志或转而静默丢弃。保留正常路径轮转次序、日切、大小限制和 `flush_interval`。验证首条一次、失败消息零次、短消息一次，失败期间 `flush/sync` 安全，持续失败后仍可恢复。清理 `open_append()` 新增的错误 `noexcept` 边界，`path.string()` 可能抛出，不能因此终止进程。

## 2. 映射构造期间也要有资源所有权

`src/memory.hpp` 当前在多个失败分支先构造 `std::string detail`，之后才手动关闭 fd、解除映射或释放占位符。错误描述本身也可能分配失败。对象构造未完成时不会调用外层析构函数。

- 本地独立进程启用 `INK_LOG_MIRRORED_MAPPING_TEST_HOOKS`，置 `FailurePoint::linux_map_mirror`，构造 `SpscRingBuffer(4096)`。在已持有两个资源后让下一次 `operator new` 一次性抛 `std::bad_alloc`。捕获后得到 `live=2 acquired=2 released=0`，`/proc/self/fd` 数量增加 1。Windows 与 Mach 代码也存在先生成文本再释放的顺序风险，其他系统尚未做该实验。
- 三端在资源获得时立即绑定无分配、析构不抛的局部所有权守卫，或在提取原始错误码后先可靠清理再构造任何诊断。成功时明确移交所有权。覆盖 Linux 创建、unlink、预留及部分映射，Windows 占位符拆分和替换、section、视图，macOS 分配成功后的校验及 remap。保留普通 API 失败时的原生错误码。不能仅修测试计数。
- 增加针对诊断期异常的确定性回归。可在测试专用的诊断入口一次性抛 `std::bad_alloc`，避免全局替换分配器影响 Catch2 或 Sanitizer。验证各平台适用的失败点、资源计数和后续重试，Linux 独立复核 fd 与残留映射。钩子不进入生产预处理结果。保持真实镜像的双向别名、跨尾、移动和析构测试。

## 3. 让 macOS 和 Linux libc++ 使用原生本地时间

本轮选择按平台和标准库在编译期确定唯一时间实现。当前已验证的 Linux libstdc++ 和 Windows MSVC 保留现有 `std::chrono` tzdb 路径。macOS AppleClang + libc++ 与 Linux Clang + libc++ 使用 POSIX `localtime_r`。在标准库头已提供相关宏后选择，不能仅以 `__clang__` 区分。没有运行时试错切换、静默 UTC、固定时区偏移或额外链接依赖。安装的 `log.hpp` 直接包含和 CMake 目标必须作出一致选择。探针打印实际时间实现。

- 集中在小型内部时间辅助层，覆盖 `src/time.hpp` 的 `TimeFormatter::format_to` 和 `src/rotating_file_sink.hpp` 的 `init()`、`write_impl()`。三个调用点都要处理。POSIX 分支预处理后不得引用缺失的 `current_zone`、`zoned_time` 或 `get_info`。保留现有已验证平台的编译检查。避免依赖 libc++ 私有的 tzdb 开关。检查可选 benchmark 的独立依赖，明确未验证范围。
- POSIX 路径用输入时间点向下取整到秒，检查 `time_t` 转换及 `localtime_r` 返回值。用本地 `tm` 字段及原时间点非负毫秒余数生成固定 23 字节 `YYYY-MM-DD HH:MM:SS.mmm`，同一秒内可复用已格式化前缀。禁止把时区偏移按整小时固定。`TimeFormatter` 是 `noexcept`，失败时保持现有接口，使用明确可辨、定长、可测试的无效时间表示并记录约定。轮转计算失败需显式报错，保持原文件状态可用。
- 轮转继续在初始化及每次写入时，以当次 `now` 的本地年月日决定是否日切。不要把本地日期缓存到下一个午夜，不要改成按生产者事件时间轮转。保留日期向前或向后改变、DST、时钟回退及 size/flush 的原语义。POSIX 的 `TZ` 行为可能和 libstdc++ 的 `current_zone()` 不同，文档写清楚。禁止宣称两个实现对任意 `TZ` 设置都等价。
- 为 POSIX 实现增加确定性验证，即使本机只有 libstdc++ 也可用测试目标单独编译同一套生产辅助函数。每个时区用独立进程设置 `TZ` 并 `tzset()`，不要让并发测试争用进程级时区。至少覆盖 UTC、非整小时偏移、DST 切换前后、同秒不同毫秒、毫秒跨秒、时间倒退、本地午夜、负时间戳。用固定输入和预期字节验证 `TimeFormatter` 及轮转日期，验证转换失败行为。若通过测试开关强制 POSIX，不能计为宿主 libc++ 实测。
- 检查 `test/36_public_api_test.cpp` 的 `capture_stdout`。本地 `clang++ -target arm64-apple-macos14 -std=c++23 -dM -E -x c++ /dev/null` 定义 `__APPLE__` 和 `__MACH__`，没有 `__unix__`。当前该分支会运行回调后返回空串，后面的输出断言要求非空。显式支持 Darwin 的 POSIX 管道捕获并检查 `test/28_sync_format_test.cpp` 等相同守卫。该预处理实验只提示风险，实际结果由 AppleClang runner 确认。不得弱化输出断言。

## 4. 将原 Step 16 验证缺口一次关掉

- `scripts/capability_probe/CMakeLists.txt`、`scripts/capability_probe.sh`、`scripts/ci_check.sh`、`scripts/platform_probe.sh`、`scripts/verify_release.sh`、`.github/workflows/ci.yml` 使用一致的编译器、标准库、参数与时间后端。保留映射探针前置。先编译、链接并运行基础程序、`std::format` 和实际选用的时间接口。POSIX 检测本地转换及日历能力，缺少未使用的 chrono tzdb 只作信息记录。保存各阶段编译诊断和运行输出，避免不同探针重复使用同一缓存结果。
- 将 Ubuntu libc++ 和 macOS 的正式整库矩阵都作为本轮验收项。删除 `20|21|22|23|24` 一律绿灯跳过的规则。明确采用必测矩阵时，任一所需能力缺失、配置错误、运行失败或正式构建失败都应使任务失败。可靠区分工具链、缺少特性、运行时与项目错误。本机用原 Step 16 的 `-fink-log-nonexistent-flag` 再次复现 Clang `unknown argument` 却返回 21。修复后在 workflow 判定层验证非法参数、工具链缺失、缺少必需特性、程序运行错误和项目编译失败都不可跳过。
- 本轮 `build/step16a_work/ci_{gcc,clang}/consumer-build-{test_Release,test_Debug,library_off}` 及 `verify_{gcc,clang}/consumer-build` 的 8 份缓存仍全部为 `CMAKE_BUILD_TYPE:STRING=`。按原 Step 16 第 2 节指定并核验实际配置、编译命令、安装前缀内的 `ink_log_DIR`、头文件和消费者运行结果。单配置生成器校验缓存，多配置用 `--config` 及实际构建产物验证。漏传或传错的负向用例要真实失败。
- 准确描述 `test/26_overflow_policy_test.cpp` 的 Windows 证据。64 B 队列无法承载最短宏帧时，原队列验证纯文本拒绝，另建的 256 B logger 验证正常写入。同队列超大变长帧拒绝后成功交付已有第 203、358 行附近的 Block/Drop 测试覆盖。保留这些断言，不要把新建 logger 的成功误写成原 64 B 队列恢复，也不用重复增加等效测试。

## 5. 验收与交付

按独立逻辑单元实施和提交，先处理两项异常路径，再完成时间后端和验证脚本。本地使用项目 `build/` 并保护 `build/step16a_work` 原始证据。重新生成 `log.hpp` 和清单，执行 `python3 scripts/check_single_header.py`，验证生产预处理无注入钩子。跑新增反例、完整 CTest、Sanitizer、三个回滚开关、示例 13–22、安装消费者、单头、模块化头和库-only。保留原 45 个目标，列明新增测试与跳过项。更新 README 和 `docs/COMPATIBILITY.md`，只声明有真实证据的范围。

报告应列出两个反例修复前后、时区实现与输出样例、消费者配置、非法参数分类、各 job 对应 SHA 与实际运行结果。只有获得单独授权后才能推送或触发远程工作流。缺少 runner 时先完成可执行部分，列出未运行项。不要把模拟、旧提交、仅映射层或跳过的 job 计为整库验证。完成后等待独立复审，不升版本、不打标签、不发布。
