# Step 11 / 0.2-4 提示词：发布收敛为 0.2.0

请在 `/home/firma/Documents/my_cpp_projects/ink_log` 执行 0.2-4。先阅读
`docs/STEP11-0.2-2-RESULT.md`、`docs/STEP11-0.2-BASELINE-RESULT.md`、`docs/STEP10-RESULT.md`、`README.md`、`docs/COMPATIBILITY.md`、`CHANGELOG.md`、
`CMakeLists.txt`、`scripts/verify_release.sh`、`src/rotating_file_sink.hpp`、`test/34_producer_metadata_test.cpp`、`test/36_public_api_test.cpp` 以及当前全部测试、示例和基准。

目标：把当前 0.2 实现收敛为可发布版本 **0.2.0**。不实现 Rotating 日期缓存、同步长消息策略改动、native `raw_message`、动态 Sink、SPSC 帧布局改动或 JsonEventSink 语义改动；不删除 A2/D1 回滚开关或旧模板 API；不引入新的每条日志锁或动态分配。

## 一、版本更新

- CMake `project(VERSION 0.2.0)`、安装 ConfigVersion、README、CHANGELOG、`docs/COMPATIBILITY.md`、发布脚本输出、版本探针更新到 0.2.0；
- 明确记录：A2 Universal Public Bridge 默认开启、D1 TLS MRU 快速槽默认开启、两个回滚宏及用途、旧模板 API 不使用 Universal Bridge、0.2 仍不包含 native `raw_message`/动态 Sink/版本化 DispatchPlan。

## 二、先解决 flush_interval=0 语义不一致

当前 Config 注释与 README 声明 `flush_interval=0` 每次 write 后 flush，但代码实际 `>0` 才自动 flush。优先采用文档声明语义：

- `flush_interval > 0` 按时间间隔自动 flush；
- `flush_interval == 0` 每次 write 后自动 flush。

如选择兼容保留 0 禁用，必须同步改代码注释、README、示例和兼容文档，不得保留矛盾。无论选择哪种语义都必须新增测试覆盖：0、1ms、较大非零间隔、同步写入、异步写入、ManualPump、`flush()`、`sync()`、文件轮转、写入/轮转异常恢复；测试必须验证实际 flush 调用次数或等价可观察行为（不能只检查最终文件内容）。本阶段不实现日期/时区缓存。

## 三、更新 0.2 文档

README 与 COMPATIBILITY 需说明：0.2 公开 API、Runtime/Logger 生命周期、SinkConfig 唯一 Runtime 绑定、A2 公开 Runtime 8 个内部引擎变体、D1 TLS MRU 快速槽、回滚宏、公开 API 相对旧 API 的延迟/编译/二进制体积成本、raw-only legacy-compatible skip、未实现 native raw_message/动态 Sink、只完整验证 Linux x86_64+GCC、Clang+libstdc++ 探针、Windows/macOS/ARM/Clang+libc++ 未实测、同步长消息既有分配与二次格式化。不把可选设计写成已实现功能。

## 四、更新示例

确认公开示例使用当前真实 API（同步、异步、Runtime 多 Logger、多 Sink、JsonEventSink、ManualPump、flush/sync/stop）；适合时增加 `flush_interval=0` 的 RotatingFileSink 示例或注释。

## 五、最终发布验证（保存完整日志）

- Release、Debug、ASan+UBSan、TSan 全量 CTest，**45 个测试通过**；
- `39` enabled/disabled 各 50 轮；`40`、`42`、`43` 各 50 轮；
- 示例构建与运行、模块化头编译、单头文件两次生成并 `cmp`、正式预处理测试钩子符号全部 0；
- 安装后 `<ink_log/log.hpp>` 探针、`find_package(ink_log CONFIG REQUIRED)` 消费者与版本探针；
- Clang+libstdc++ 探针；
- TSan `17_pipeline_test` 使用后端线程测试钩子，不用 `/proc/self/task` 绝对线程数作为正式断言，也不排除该测试。

## 六、发布检查脚本

更新 `scripts/verify_release.sh`：0.2.0 版本检查、A2/D1 默认宏状态检查、两个回滚宏构建检查、`flush_interval=0` 语义测试检查、安装目录/头文件/Config/ConfigVersion/README/CHANGELOG/LICENSE 检查；保留两次完整运行的原始日志；不依赖项目外绝对路径。

## 七、交付物

生成 `docs/STEP11-0.2-4-PLAN.md`、`docs/STEP11-0.2-4-DEEPSEEK-PROMPT.md`、`docs/STEP11-0.2-4-RESULT.md`。报告必须明确：0.2.0 最终版本号、flush_interval=0 最终语义与理由、A2/D1 默认状态与回滚验证、最终测试矩阵、单头文件 SHA-256、安装与消费者验证、未实测平台、0.2 之后保留的可选工作；全部通过即冻结 0.2.0。
