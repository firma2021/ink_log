# Step 14 / 0.3-3 提示词：跨平台编译与运行验证

请在 `/home/firma/Documents/my_cpp_projects/ink_log` 执行 0.3-3。先阅读 `docs/STEP13-0.3-2-RESULT.md`、`docs/STEP12-0.3-1-RESULT.md`、`docs/STEP11-0.2-4-RESULT.md`、`README.md`、`docs/COMPATIBILITY.md`、`CMakeLists.txt`、`cmake/ink_logConfig.cmake.in`、`src/memory.hpp`、`src/time.hpp`、`src/stream_io.hpp`、`src/console_sink.hpp`、`src/rotating_file_sink.hpp`、`src/async_core.hpp`、`src/public_api.hpp`、`scripts/verify_release.sh`。

阶段：0.3-3 跨平台编译与运行验证。0.2.0 保持冻结。不要实现 Rotating 日期缓存、改变 `flush_interval` 语义、实现 native raw_message/动态 Sink、改变 SPSC 帧布局/日志输出语义或引入新的 Linux-only 热路径优化。

## 目标矩阵

- Linux + GCC + libstdc++
- Linux + Clang + libstdc++
- Linux + Clang + libc++
- macOS + AppleClang + libc++
- Windows + MSVC
- ARM/其他架构（可选）

当前环境无法实际运行的平台只能静态检查、交叉编译探针或 CI 配置，报告中必须明确标记“未实测”。

## 重点审计

### Windows
`_fwrite_nolock`、`_fflush_nolock`、`_fileno`、`_commit`、`NOMINMAX`、`WIN32_LEAN_AND_MEAN`、`SetThreadDescription`、Windows 线程 ID、`CreateFileMappingW`、`VirtualAlloc`、`CloseHandle`、映射失败清理、64 位映射大小、控制台 `_isatty`。

### macOS/其他 POSIX
`mmap` 匿名非镜像回退、`munmap`、`fsync`、`fileno`、`isatty`、`pthread_setname_np` API 差异、线程 ID 回退、时区/`current_zone`、C++23 chrono 时区、libc++ 对 `std::format`/`std::println`/`std::chrono` 支持。

### Clang/libc++
所有公开头/单头文件、format/chrono tzdb/concepts/requires/source_location/variant/span/bit_ceil、模板实例化与异常路径。

## 构建探针
增加最小平台探针覆盖：只包含 `<ink_log/log.hpp>`、旧模板同步/异步 API、新 Runtime/Logger API、FileSink、RotatingFileSink、JsonEventSink、ManualPump、flush/sync/stop、单头文件、模块化头、CMake install/export、`find_package(ink_log CONFIG REQUIRED)`。

若平台缺少完整 C++23 chrono tzdb 支持：不要伪造通过；给出明确编译错误或能力说明，说明受限 Sink/功能，保持 Linux 当前行为不变。

## CI
无现有 CI 时新增最小工作流：至少覆盖 Ubuntu GCC Release、Ubuntu Clang、macOS AppleClang、Windows MSVC；CI 运行 Release/Debug 构建、全量 CTest、示例、单头文件 cmp、安装消费者、公开 API 编译探针；sanitizer 仅在支持平台启用并区分平台限制。

## 运行时验证
在可用平台运行全量 CTest、公开 API 示例、文件/JSON 输出、RotatingFileSink、ManualPump、Block/Drop、flush/sync/stop、线程名/ID、控制台颜色检测、映射回绕和普通映射回退；保持 Minimal/Default/Json/JsonEvent/raw-only/rendered-only/mixed 输出逐字节不变。

## 回滚/兼容
不修改 A2/D1 默认值/回滚宏；验证 `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0`、`INK_LOG_ENABLE_TLS_MRU_FASTPATH=0`、`INK_LOG_ENABLE_LEGACY_RAW_SKIP=0`；旧模板 API 与新 Runtime API 继续编译。

## 修复原则与交付
发现兼容问题只修复明确、局部、不改变 Linux 语义的问题；每个修复有编译探针或回归测试。生成 `docs/STEP14-0.3-3-PLAN.md`、`docs/STEP14-0.3-3-DEEPSEEK-PROMPT.md`、`docs/STEP14-0.3-3-RESULT.md`。报告列出：每平台实际编译器/标准库、实际测试、只做静态检查的平台、未测试功能、平台专用修改、是否改变公开行为、Windows/macOS/Clang+libc++ 剩余问题、是否具备进入 1.0 发布准备阶段的条件。
