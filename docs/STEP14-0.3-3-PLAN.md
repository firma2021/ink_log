# ink_log Step 14 / 0.3-3 计划：跨平台编译与运行验证

状态：0.2.0 保持冻结（`docs/STEP11-0.2-4-RESULT.md`）；0.3-1 API 基线审计与 0.3-2 Rotating 缓存设计/原型验证已完成（`docs/STEP12-0.3-1-RESULT.md`、`docs/STEP13-0.3-2-RESULT.md`）。本阶段只做跨平台编译/运行验证、平台静态审计、探针与 CI，不实现 Rotating 日期缓存、不改变 `flush_interval`、不实现 native `raw_message`/动态 Sink、不改变 SPSC 帧布局/日志输出语义、不引入 Linux-only 热路径优化。

## 1. 目标矩阵

| 平台/工具链 | 目标 |
| --- | --- |
| Linux + GCC + libstdc++ | 实际完整编译/运行验证（Release/Debug/ASan+UBSan/TSan、CTest、示例、安装消费者、单头文件、平台探针） |
| Linux + Clang + libstdc++ | 实际完整编译/运行验证（同上；Clang 23.1.7） |
| Linux + Clang + libc++ | 实际探针；当前环境若无 libc++ C++23 头文件，明确记录失败/未实测，不伪造通过 |
| macOS + AppleClang + libc++ | 当前环境无 macOS，静态审计 + CI 工作流配置，明确标记未实测 |
| Windows + MSVC | 当前环境无 MSVC/Windows，静态审计 + CI 工作流配置，明确标记未实测 |
| ARM/其他架构 | 可选；当前环境无交叉工具链，明确标记未实测 |

## 2. 重点静态审计

- Windows：`_fwrite_nolock`/`_fflush_nolock`/`_fileno`/`_commit`、`NOMINMAX`/`WIN32_LEAN_AND_MEAN`、`SetThreadDescription` 动态解析、Windows 线程 ID/name、`CreateFileMappingW`、`VirtualAlloc`、`CloseHandle`、映射失败清理、64 位映射 high/low DWORD、`_isatty(_fileno)`；
- macOS/其他 POSIX：非 Linux `mmap` 匿名单映射回退、`munmap`、`fsync`/`fileno`、`isatty`、`pthread_setname_np` API 差异、线程 ID 回退、`process_id`、`current_zone`/时区/tzdb、C++23 chrono 支持、libc++ `std::format`/`std::println`/`std::chrono` 支持；
- Clang/libc++：公开头/单头文件、format/chrono tzdb/concepts/requires/source_location/variant/span/bit_ceil、模板实例化/异常路径。

## 3. 构建探针与 CI 计划

新增 `examples/22_platform_probe.cpp`（通过 `<ink_log/log.hpp>`），覆盖：只包含公开头、旧模板同步/异步、新 Runtime/Logger、File/Rotating/Json(legacy)/JsonEvent/Console Sink、ManualPump、raw-only/rendered-only/mixed、Block/Drop、flush/sync/stop、线程名/ID/process_id/Time 时区、SPSC 映射、异常恢复；另加：
- `scripts/platform_probe.sh`：只包含头、平台探针（默认宏 + 三个回滚宏）、模块化头、C++23 能力探针；
- `scripts/ci_check.sh`：Release/Debug CTest、示例、单头文件双生成 cmp、安装/`find_package` 消费者、公开 API/平台探针；
- `.github/workflows/ci.yml`：Ubuntu GCC（Release/Debug/CTest/示例/单头文件/消费者/探针 + Linux sanitizer job）、Ubuntu Clang（libstdc++；另含 continue-on-error 的 libc++ 能力探测 job）、macOS AppleClang、Windows MSVC；
- 更新 `scripts/verify_release.sh` 纳入 `/examples/22_platform_probe.cpp`、平台探针脚本与 Clang 22 探针。

## 4. 运行时验证与兼容

- 在实际可用平台运行全量 45 CTest、公开 API 示例、File/Json/JsonEvent/Rotating/ManualPump/Block/Drop/flush/sync/stop/线程名/ID/控制台颜色构造/SPSC 映射/异常恢复；
- 验证 `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=0`、`INK_LOG_ENABLE_TLS_MRU_FASTPATH=0`、`INK_LOG_ENABLE_LEGACY_RAW_SKIP=0` 均可编译运行；
- 保持 Minimal/Default/Json/JsonEvent/raw-only/rendered-only/mixed 输出逐字节不变（现有测试 + 平台探针）；
- 不修改 A2/D1 默认值或旧模板 API。

## 5. 平台专用修复原则与交付

只修复明确、局部、Linux 语义不变的问题；每个修复有编译探针/回归测试或 CI 入口。若平台缺少完整 C++23 chrono tzdb 支持，不静默降级/伪造通过：在 `src/time.hpp` 给出清晰编译错误说明受限功能（TimeFormatter/DefaultPattern/RotatingFileSink/Json 时间字段等），保持 Linux 当前行为不变。

交付：`docs/STEP14-0.3-3-PLAN.md`、`docs/STEP14-0.3-3-DEEPSEEK-PROMPT.md`、`docs/STEP14-0.3-3-RESULT.md`；报告必须列出每平台实际编译器/标准库、实际运行的测试、只做静态检查/未实测的平台、未测试功能、平台专用修改、公开行为变化与否、剩余问题及是否具备进入 1.0 发布准备条件。
