# ink_log Step 12 / 0.3-1 计划：0.3 API 整理基线与兼容审计

状态：0.2.0 已冻结（见 `docs/STEP11-0.2-4-RESULT.md`）。0.3 目标是设计路线图定义的 **API 整理版本**；0.3-1 是第一阶段，只建立 0.3 API/兼容/性能/工程成本基线并审计现状，不做破坏性公开 API 改动，不实现 native `raw_message`、动态 Sink、版本化 DispatchPlan、Rotating 日期缓存或同步长消息策略改动。

## 1. 工作目标

1. 确认当前工作目录与 0.3-1 文件状态：记录 `pwd`、`find docs -name 'STEP12*'`、`git status --short`、最近修改文件检查；
2. 对当前 0.2.0 实现做 API/兼容/文档/测试/示例/基准审计：
   - 稳定非模板 `Logger`/`Runtime`/工厂 API 是否已存在并文档化；
   - 旧模板 API/管道 DSL/宏接口是否为可选兼容路径；
   - Sink、Pattern、`flush`/`sync`/`stop`/`poll`、生命周期、`SinkConfig` 唯一 Runtime 绑定文档是否完整；
   - A2 `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE`（默认 1/回滚 0）与 D1 `INK_LOG_ENABLE_TLS_MRU_FASTPATH`（默认 1/回滚 0）状态；
   - 未实现项与未实测平台边界是否明确；
3. 在当前 0.2.0 代码上重新运行完整发布验证与基线：
   - Release/Debug/ASan+UBSan/TSan 全量 45 CTest；
   - 示例构建/运行、模块化、单头文件两次生成 `cmp`、预处理钩子符号 0、安装/消费者、Clang+libstdc++ 探针；
   - 45 tests 中关键 39 enabled/disabled、40、42、43 各 50 轮与 17 100 轮（通过发布脚本）；
   - 重新编译运行 `bench/17_step09_baseline.cpp` 两轮，记录 0.3 起点基线；
   - 重新运行 5 个编译探针两轮（include_only/old_sync/old_async/public_async/public_sync），记录 `.o`/最小可执行/编译时间/bridge 符号基线；
4. 输出 0.3-1 计划、提示词、结果文档，并明确后续 0.3 阶段候选与验收边界。

## 2. 0.3-1 范围与边界

本阶段不修改生产 `src/*.hpp`、测试、示例、基准、CMake/脚本或 0.2.0 兼容行为；不将可选设计（Rotating 日期缓存、同步长消息单遍、D2 TLS 清理、实验格式化模式清理、跨平台实现）写成已实现功能。若审计发现 API 整理候选，仅记录为 0.3 后续阶段候选，不在 0.3-1 合入。

## 3. 验证门禁

- 所有 45 CTest 在 Release/Debug/ASan+UBSan/TSan 通过；
- 0.2.0 版本/宏默认/回滚/`flush_interval=0` 语义测试通过；
- 单头文件 SHA-256 可复现；
- 安装后公开头探针与 `find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者/版本探针通过；
- Clang+libstdc++ 探针通过；libc++/Windows/macOS/ARM 明确标注未实测；
- 所有原始输出保存到 `build/step12_0_3_1_work/`。

## 4. 交付物

- `docs/STEP12-0.3-1-PLAN.md`（本文件）
- `docs/STEP12-0.3-1-DEEPSEEK-PROMPT.md`
- `docs/STEP12-0.3-1-RESULT.md`
