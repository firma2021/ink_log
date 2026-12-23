# Step 11 / 0.2-4 发布收敛计划

状态：0.2 实现（D1/A2）已在 0.2-2 完成并通过验证；本阶段把当前实现收敛为可发布的 **0.2.0**，处理 `flush_interval=0` 语义一致性，更新版本/文档/示例/发布脚本，并完成最终发布验证。禁止实现 Rotating 日期缓存、同步长消息策略改动、native `raw_message`、动态 Sink、SPSC 帧布局改动或 JsonEventSink 语义改动；保留 A2/D1 回滚开关与旧模板 API。

## 1. 版本更新

- `CMakeLists.txt`：`project(ink_log VERSION 0.1.0)` → `0.2.0`；安装 `ink_logConfigVersion.cmake` 由 `PROJECT_VERSION` 生成，`SameMinorVersion`；
- 同步更新 `README.md`、`CHANGELOG.md`、`docs/COMPATIBILITY.md`、`scripts/verify_release.sh`、消费者版本探针到 0.2.0；
- 文档明确记录：
  - A2 `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE` 默认 1，公开 Runtime 内部 8 个 EngineVariant，旧模板 API 不使用 Universal Bridge，回滚宏 0 恢复 24 变体；
  - D1 `INK_LOG_ENABLE_TLS_MRU_FASTPATH` 默认 1，回滚宏 0 恢复线性扫描；
  - 0.2 仍不包含 native `raw_message`、动态 Sink、版本化 DispatchPlan；
  - 公开 API 相对旧 API 的延迟/编译/体积成本，以及未实测平台边界。

## 2. flush_interval=0 独立决策

现有文档/Config 注释声明：`flush_interval = 0` 表示每次 write 后 flush；但生产代码只执行 `count() > 0 && elapsed >= interval`，0 实际不自动 flush。

**决策：采用文档已声明的语义**：

- `flush_interval > 0`：按时间间隔自动 flush；
- `flush_interval == 0`：每次 write 后自动 flush；
- 不采用“0 禁用自动 flush”兼容方案，因为现有 Config 注释、README、既有测试示例均以 0=每次写后 flush 为公开说明；反向改文档会破坏已声明契约。

实现：`RotatingFileSink::write_impl` 条件改为
`count() == 0 || now - last_flush >= flush_interval`，并同步更新注释/README/COMPATIBILITY/CHANGELOG。不实现日期/时区缓存。

### 测试计划（不新增 CTest 目标，保持 45 个测试）

在现有 `test/34_producer_metadata_test.cpp`（`INK_LOG_ASYNC_TEST_HOOKS`）中增加测试用例，覆盖：

- `flush_interval = 0`、`1ms`、较大非零（1h）；
- 同步写入、后台异步写入、ManualPump；
- 显式 `flush()`、`sync()`；
- 文件轮转（interval=0 与较大间隔）；
- 写入/轮转异常恢复（只读目录造成 rotate/open 失败抛 `LogError`，恢复权限后下一次 write/flush 成功）；
- 以独立读句柄观察 writer 尚未关闭/未显式 flush 时的文件可见性与字节数，验证实际自动 flush 行为，而不是只检查最终文件内容。

## 3. 文档与示例更新

- `README.md`：更新版本 0.2.0、安装 ConfigVersion、45 测试、A2/D1 默认与回滚、8 EngineVariant、raw-only skip、公开 Runtime/Logger 生命周期、SinkConfig 唯一 Runtime 绑定、公开 API 延迟/编译体积成本、未实现项、平台验证边界（Linux x86_64+GCC 完整实测、Clang+libstdc++ 探针、Windows/macOS/ARM/Clang+libc++ 未实测）、同步长消息既有分配/二次格式化；
- `docs/COMPATIBILITY.md`：更新 0.2.0 版本策略、宏表（A2/D1/legacy raw skip）、输出/flush 语义、成本与未实现/未来可选工作；
- `CHANGELOG.md`：新增 `[0.2.0]` 段记录 A2/D1/`flush_interval=0` 修复、验证与兼容边界；
- 确认公开示例 13–20 使用当前真实 API；新增 `examples/21_rotating_flush_interval.cpp` 展示 `flush_interval=0` 语义并纳入示例构建运行。

## 4. 发布检查脚本

更新 `scripts/verify_release.sh`：

- 版本 `0.2.0`（检查 CMakeLists、安装 ConfigVersion、安装 README/CHANGELOG 引用）；
- 增加默认宏探针（A2=1、D1=1、legacy_raw_skip=1、variant_size=8）与回滚宏探针（A2=0/D1=0、variant_size=24、trait=false）；
- 保留单头文件两次生成+`cmp`+SHA-256、正式预处理 10 项测试钩子符号 0；
- Release/Debug/ASan+UBSan/TSan 全量 45 个 CTest（含 17，不排除）；
- 示例构建（含 21）与 13–21 运行；
- 模块化头编译、安装/`find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者与版本探针；
- 显式运行 test34 验证 `flush_interval=0` 语义；
- 39 enabled/disabled、40、42、43 各 50 轮（同时跑 A2/D1 回滚目标），17 100 轮；
- Clang+libstdc++ 探针，libc++ 无头时记录 NOT TESTED；
- 所有路径由脚本位置推导，不依赖项目外绝对路径。

## 5. 最终验证与交付

- 发布脚本连续完整运行两次，保存全部原始日志（`build/step11_0_2_4_work/verify1`、`verify2`）；
- 交付文档：`docs/STEP11-0.2-4-PLAN.md`、`docs/STEP11-0.2-4-DEEPSEEK-PROMPT.md`、`docs/STEP11-0.2-4-RESULT.md`；
- 若全部通过则冻结 **0.2.0**。
