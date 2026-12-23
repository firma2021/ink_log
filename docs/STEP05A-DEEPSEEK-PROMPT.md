# Step 05A 给 DeepSeek 的提示词

你现在处理 `/home/firma/Documents/my_cpp_projects/ink_log` 的 Step 05A。请先阅读：

- `docs/STEP04-RESULT.md`
- `docs/STEP05A-SYNC-FORMAT-PLAN.md`
- `docs/INK_LOG-DESIGN-ROADMAP.md`
- `src/sync_logger.hpp`
- `src/macros.hpp`
- `src/format.hpp`
- `src/sink_list.hpp`
- `bench/06_async_perf.cpp`
- `bench/07_backend_breakdown.cpp`
- `bench/02_sink_write.cpp`

这是普通 C++ 日志库的同步性能优化。不要把任务扩展成网络、安全或无关的审查。

## 任务目标

Step 04 证明当前同步路径的主要可疑点是 `std::format` / `std::vformat` 返回临时 `std::string`，特别是超过 SSO 的字符串和多参数场景。请围绕这一点做一次可回滚、可测量的 Step 05A。

## 执行要求

1. 先审计当前宏同步路径和无宏同步路径，明确格式化发生的位置、字符串所有权、`FormattedMsg` 写入位置、Sink 写出时机和异常传播。
2. 先增加或修正隔离 benchmark，比较当前实现、复用缓冲区、固定缓冲直接格式化和 `std::println(FILE*, ...)` 对照。不要用单独微基准替代完整同步日志基准。
3. 测量整数、整数加浮点、短文本、64 字节字符串、256 字节字符串，至少覆盖 MinimalPattern、DefaultPattern、FullPattern。记录 P50、P99、分配次数、输出校验和样本数。
4. 只有基准确认有稳定收益后，才修改生产代码。生产改动必须保持当前公开 API，并优先增加一个接收 `std::string_view` 的内部路径，避免复制已经格式化的消息。
5. 如果使用 `thread_local` 缓冲区，报告每个缓冲区的大小、最大容量、每线程内存成本、模板实例数量和重入限制。不能用 TLS 掩盖生命周期问题。
6. 如果使用固定缓冲区，必须处理容量不足。长消息要么安全回退到拥有字符串，要么沿用当前明确的截断/错误策略，不能静默丢失内容，也不能越界。
7. 不要在本阶段引入 `LogRecord`、`Sink::requirements()`、OutputGroup、fmt、异步后端改动、SPSC 改动、notify 改动或完整 API 重构。
8. 增加回归测试，验证宏和无宏输出逐字节一致，过滤和关闭等级行为一致，ThreadSafe 同步输出不交错，长消息和格式化异常行为不变，`flush_on` / `flush_every` 不变，颜色和多行输出不变。
9. 运行 Release、Debug、ASan+UBSan、TSan 以及单头文件一致性检查。重新运行 Step 04 相关同步基准，不能只报告微基准。
10. 若收益不稳定或风险高，保留 benchmark 和报告，撤回生产代码实验，不要为了得到一个优化结果而强行合入。

## 特别注意

- 不要直接把用户的 `string_view`、`const char*` 或 `std::string` 引用保存到延迟路径。
- 不要改变日志文本、换行、颜色、多行重放、错误处理和 flush 语义。
- `std::println(FILE*, ...)` 只能作为对照实验。除非完整同步场景稳定优于当前路径，否则不要接入默认实现。
- 检查同步 logger 的锁范围。格式化缓冲在 Sink 写出完成前必须有效，Sink 回调发生重入时不能破坏当前消息。
- 只允许修改与本阶段直接相关的 `src/`、`test/`、`bench/` 和 `docs/` 文件。不要手工修改生成的 `log.hpp`，最后用 amalgamation 重新生成。

## 交付物

生成 `docs/STEP05A-RESULT.md`，包含：

- 修改文件和未修改的生产范围
- 当前路径审计
- 每个 A/B 方案的完整结果
- 分配计数、P50、P99、样本数和输出校验
- 长消息、异常、过滤、并发和 flush 回归结果
- 生产改动的收益、成本和风险
- 未覆盖平台和仍需验证的假设

完成后回复修改文件、完整测试命令、关键结果和 `docs/STEP05A-RESULT.md` 路径。
