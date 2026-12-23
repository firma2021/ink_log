# Step 10 提示词：发布前收尾、文档、打包和最终验证

请在 `/home/firma/Documents/my_cpp_projects/ink_log` 执行 Step 10。本阶段**不再增加日志功能**，不实现 native `raw_message`、动态 Sink、版本化 DispatchPlan 或新的复杂性能优化；目标是把已冻结的 Step 09 版本整理成可安装、可验证、文档齐全的 0.1.0 发布候选。

## 必读

`docs/STEP09-RESULT.md`、`docs/INK_LOG-DESIGN-ROADMAP.md`、`README.md`（若尚未存在则先审计旧 `readme.md`）、`CMakeLists.txt`、`test/CMakeLists.txt`、`bench/CMakeLists.txt`、`examples/`、`src/log.hpp`、根 `log.hpp`、全部公开 API 与示例。

## 1. 发布结构审计与修复

- 项目名统一 `ink_log`；版本号唯一定义（`CMakeLists.txt` `project(VERSION ...)`，当前 0.1.0），ConfigVersion/CHANGELOG/README 引用同一来源；
- CMake 项目/目标/安装/导出命名一致：`ink_log`、alias `ink_log::ink_log`、export `ink_logTargets`、Config `ink_logConfig.cmake` + ConfigVersion；
- 最小可用 install/export：根 `log.hpp` 安装到 `<prefix>/include/ink_log/log.hpp`；不安装内部 `src/` 模块头；添加 `cmake/ink_logConfig.cmake.in` 并正确处理 Unix `Threads::Threads` 依赖；安装 LICENSE/README/CHANGELOG；
- 明确 `src/log.hpp`（模块化源码根）与根 `log.hpp`（`amalgamate.py` 生成单头文件分发产物）职责；不在安装中混淆；
- 测试、基准、示例不可被默认库使用者（尤其 `add_subdirectory` 子项目）强制构建：测试/示例默认 `${PROJECT_IS_TOP_LEVEL}`，基准/参考默认 OFF；`find_package(Catch2)` 仅测试开启时执行；
- 明确 C++23 标准要求（`CXX_STANDARD 23`、`CXX_EXTENSIONS OFF`、导出 `cxx_std_23`）；
- 依赖项/平台条件写入 README/兼容文档；新增 MIT LICENSE、现代 README、CHANGELOG、版本兼容说明；旧 `readme.md` 归档并标注历史说明。

## 2. 公开 API 文档

完善 README/文档，至少覆盖：`ink_log::sync()`/`async()`；`Runtime`/`Logger` 职责；Logger 复制/移动/析构；Runtime 析构、显式 stop、flush/sync/poll；flush vs sync；Console/File/RotatingFile/Json/JsonEvent Sink；SinkConfig 所有权和唯一 Runtime 绑定；RuntimeSink::requirements() 配置期语义；raw-only/rendered-only/mixed；默认级别/队列容量/Block-Drop 默认值；ManualPump；旧模板 API 兼容范围；长消息截断；同步长消息既有分配；公开 API 相对旧 API 的运行/编译/二进制开销；只在 Linux x86_64/GCC 完整验证。文档必须区分已实现并测试、已接受成本、尚未实现、未来可选工作。

## 3. 示例与编译验证

新增直接可编译示例：最小同步、最小异步、显式 Runtime + 多 Logger、文件+控制台多 Sink、JsonEventSink、ManualPump、flush/sync/stop 区别；均使用当前真实 API（新示例通过 `#include <ink_log/log.hpp>`）。保留旧示例 1–12 兼容。新增公开 API 编译测试（CTest，如 `test/41_public_api_compile_test.cpp`），只包含 `<ink_log/log.hpp>`，验证旧模板 API、旧管道 API、新 Runtime/Logger API、单头文件 API；发布脚本再验证安装后的 `<ink_log/log.hpp>` 与 `find_package` 消费者。

## 4. 发布脚本

新增 `scripts/verify_release.sh`（路径全部从项目根目录推导，不依赖未声明本机路径），至少完成：
单头文件重新生成两次 + `cmp` + SHA-256/大小；正式预处理测试钩子符号全 0；Release/Debug/ASan+UBSan/TSan 全量构建与 CTest（17_pipeline_test 使用测试钩子统计后台线程，TSan 全量包含 17、不排除）；示例构建/运行；模块化头编译；安装/导出与公开头/find_package 探针；测试 39 enabled/disabled 与 40 各连续 50 轮，以及 17_pipeline_test 连续 100 轮；可用时 Clang 编译探针并如实记录 libc++/Windows 未实测。脚本至少运行两次。

## 5. 跨平台准备（未实测必须如实标注）

静态检查/修复明显可移植性问题：Windows `_fwrite_nolock`/`_fflush_nolock`/`_commit`/`_fileno`、Windows 线程名与线程 ID（best-effort `SetThreadDescription`/回退）、Windows 内存映射 handle 所有权/64 位大小/失败清理、`NOMINMAX`/`WIN32_LEAN_AND_MEAN`；POSIX `fsync`/`isatty`/线程名 API 与条件；非 Linux POSIX 非镜像 mmap 回退；Clang/libc++ C++23 语法与标准库接口探针。当前环境无法实机运行 Windows/MSVC 或 Clang+libc++ 时只能做静态检查/可用编译探针，报告必须明确“未实测”，不得声称平台验证通过。

## 6. 可选性能项（仅评估）

24 EngineVariant 编译体积、RotatingFileSink 日期/时区缓存、同步长消息探测+回退重复格式化、长命线程多 Core TLS 缓存淘汰、删除实验格式化模式：只有独立稳定可重复基准收益且不改语义才可修改生产代码；否则保留当前实现并写入后续路线。

## 7. 最终验证与交付物

运行 Release/Debug/ASan+UBSan/TSan 全量 CTest、示例构建、模块化编译、单头文件一致性、测试 39/40 各 50 轮、17 测试 100 轮、公开 API 编译测试、发布检查脚本至少两次。

生成：
- `docs/STEP10-RELEASE-CHECKLIST.md`
- `docs/STEP10-DEEPSEEK-PROMPT.md`
- `docs/STEP10-RESULT.md`
- 必要的 README/API 文档、LICENSE、CHANGELOG、兼容说明
- 新示例与公开 API 编译测试
- 安装/导出配置与可重复发布验证脚本

最终报告记录：实际修改文件；发布目录与安装方式；公开 API 示例；版本和兼容策略；验证命令与结果；未实测平台；已接受性能成本；保留的可选后续工作。全部通过后标记当前版本基本完成。
