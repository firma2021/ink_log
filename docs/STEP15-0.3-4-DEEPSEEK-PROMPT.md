# Step 15 · 0.3-4 跨平台 CI 与发布包一致性验收

请在 `/home/firma/Documents/my_cpp_projects/ink_log` 执行本轮工作。先读 `docs/STEP14-0.3-3-RESULT.md`、`.github/workflows/ci.yml`、`scripts/{ci_check,platform_probe,verify_release}.sh`、`CMakeLists.txt`、`test/CMakeLists.txt`、`examples/22_platform_probe.cpp`。本轮以干净环境能复现、过期单头文件能被拒绝、各平台结论可核查为验收目标。

## 已有证据

- `build/step14_0_3_3_work/verify_{gcc,clang}/logs/ctest_*.log` 记录了 Linux x86_64 两套编译器搭配 libstdc++，各自 Release、Debug、ASan+UBSan 和 TSan 均为 45/45。部分分配计数用例在 Sanitizer 下会 SKIP，普通构建应实际执行。
- 本机 CMake 缓存使用 `/usr/lib/cmake/Catch2`。测试使用 Catch2 v3，现有 workflow 未显式准备它。Clang + libc++ 在本机缺头文件，macOS、Windows 和 ARM 缺实机结果。
- 根目录 `log.hpp` 目前与 `src/log.hpp` 生成结果一致。两个校验脚本都会覆盖它，只比较两次新生成的文件。`ci_check.sh` 还会先构建再改写安装输入文件，存在测试版本与安装版本分离的可能。

## 1. 先让单头文件检查能发现过期内容

- 复用一个检查入口，供 `scripts/ci_check.sh` 和 `scripts/verify_release.sh` 在 CMake 配置前调用。将两次独立生成结果写入构建目录，比较两次输出，再逐字节比较仓库自带的 `log.hpp`。可以使用 `python3 amalgamate.py src/log.hpp -o -` 捕获输出。检查模式不得改写仓库文件。失败时打印更新命令。
- 明确 Git 检出与 Python 生成的换行策略，保证 Windows 也能进行字节比较。安装后比较 `include/ink_log/log.hpp` 和本次验收的文件，运行仅依赖安装前缀的独立 `find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者。
- 做一次负向测试。只在临时副本里让根单头文件过期，两个脚本均应在构建前失败且保留原文件。恢复后一致性检查通过。记录三份文件的 SHA-256 和失败日志。

## 2. 在干净环境准备测试依赖

- 显式声明测试依赖 Catch2 v3。给所有启用测试的 CI 任务准备固定版本的 Catch2，包括 Sanitizer、MSVC 和 libc++。确保编译器、标准库、架构和 Debug/Release 运行库匹配。避免依赖 runner 碰巧预装的包。
- 使用 Ninja 单配置或完整处理多配置生成器，构建、CTest、运行示例、安装和消费者使用同一配置。打印编译器、标准库、CMake、生成器及 Catch2 的版本和来源。
- 默认库用户、仅安装和独立消费者不应下载或要求 Catch2。隔离系统 Catch2 后分别验证测试开启和关闭两种配置。不得让测试依赖进入 `ink_log::ink_log` 的导出接口。
- 检查所有平台的日志可见性。构建失败时在控制台保留首个有效错误和上下文，使用 `if: always()` 归档必要日志，每个任务使用不同名称。禁止把整个构建树上传。

## 3. 使平台结果可解释

- 在完整构建前，用同一工具链和编译选项独立编译并运行 `<format>`、`std::format`、`std::chrono::current_zone()`、`zoned_time` 和 `get_info` 探针。区分缺工具链、缺标准库功能、运行时缺时区数据、项目编译错误和测试失败。`platform_probe.sh` 目前把能力探针放在末尾，项目头先编译失败时拿不到诊断。
- 对可选 libc++ 任务，只有确认工具链能力不足才能报告为不支持。能力满足后正式构建、测试和安装失败必须可见，不能用整个 job 的 `continue-on-error` 掩盖。保留 Windows、macOS 的独立结果。
- 清点 `test/` 内硬编码 `/tmp/` 的用例。迁移到平台临时目录和每次运行独立的子目录，保持缺目录、目录误作文件、轮转、失败恢复、字节断言的原意。关闭文件再清理，避免并行测试共用路径。检查示例中的同类路径。
- 在 Windows 上优先实测 `examples/22_platform_probe.cpp` 和 `25_spsc_wrap_test`。若初始化失败，记录 Windows 原生错误、映射容量与系统分配粒度，再判断 `VirtualAlloc` 保留区和 `MapViewOfFileEx` 的实际行为。没有实测证据时保留为待验证项。
- `25_spsc_fallback_test` 仅在 `UNIX AND NOT APPLE` 注册。按 `ctest -N` 清点平台预期目标，检查必需目标和回滚目标存在，并使用 `ctest --no-tests=error`。禁止用固定 Linux 数量判断 Windows/macOS，禁止排除失败测试或弱化断言。

## 4. 验收与交付

1. 本机 GCC 和 Clang + libstdc++ 分别运行更新后的 CI 检查，覆盖 Release、Debug、CTest、示例 13–22、三项回滚宏、模块化头、单头文件和安装消费者。若改动了 C++ 测试或生产代码，在支持的 Linux 环境补跑 ASan+UBSan 与 TSan，保留 `17_pipeline_test`。
2. 检查 workflow 语法。若已有经授权的 CI 结果，记录对应 revision、运行链接、工具链、实际用例与首个失败原因。没有可用 runner 时完成本地验证，给出复现命令并标注未实测。不要擅自创建远程仓库、推送、触发外部工作流、打标签或发布。
3. 仅修复本轮确认的测试、构建与平台兼容问题。保持 `0.2.0` 版本号、公开 API、日志字节、SPSC 帧布局和三个回滚开关不变。若需重新设计 Windows 映射或时区兼容层，单独记录证据与最小复现，留给下一轮。
4. 生成 `docs/STEP15-0.3-4-RESULT.md`，列出修改文件、命令、依赖来源、过期头负向测试、消费者运行结果、各平台通过/失败/跳过/未实测和剩余阻塞项。按证据更新 `docs/COMPATIBILITY.md`。最终只推荐一个下一步，明确是否具备 0.3.0 候选版条件。本轮不冻结 1.0。
