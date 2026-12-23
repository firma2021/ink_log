# Step 04 给 DeepSeek 的提示词

你现在处理 `/home/firma/Documents/my_cpp_projects/ink_log` 的 Step 04。请先阅读：

- `docs/STEP01-RESULT.md`
- `docs/STEP01.1-RESULT.md`
- `docs/STEP02A-RESULT.md`
- `docs/STEP02B-RESULT.md`
- `docs/STEP03-RESULT.md`
- `docs/STEP04-PERF-PLAN.md`
- `bench/06_async_perf.cpp`
- `bench/07_backend_breakdown.cpp`
- `bench/04_ink_log_vs_quill.cpp`
- `bench/CMakeLists.txt`

这是普通 C++ 日志库的性能基线工作。不要把它扩展成网络、安全或无关的审查。

## 任务

1. 审计现有 benchmark 的计时边界、消息交付确认、析构收尾、分配计数、样本统计和 CMake 编译选项。
2. 修正会导致错误结论的 benchmark 问题。只允许修改 `bench/`、`test/` 中与基准直接相关的文件以及必要的基准构建配置，不修改 `src/`、`log.hpp`、公共 API 或日志语义。
3. 增加或整理可重复的场景，至少覆盖同步、异步前端、异步后端、单生产者和 2/4/8 生产者。参数至少覆盖整数、浮点、短字符串和长字符串。Sink 至少覆盖 NullSink、`/dev/null` 和真实文件中的可行子集。
4. 前端时间和后端排空时间必须分开。任何异步结果都必须验证 Sink 实际收到的消息数量或字节数。不要只依赖循环次数。
5. 记录 CPU、内核、编译器、构建类型、完整命令、线程数、消息数、样本数和原始输出。区分冷启动与预热后的稳态。报告中给出中位数和尾部统计，并注明测量局限。
6. 运行 Release 基准至少两次。若修改了基准，运行对应测试并检查无 sanitizer 报告。不要把 sanitizer 的耗时拿来和 Release 性能比较。
7. 生成 `docs/STEP04-RESULT.md`。报告必须区分实测结论、由代码推断的结论和仍需验证的假设，并列出 Step 05 候选及其预期收益、成本和风险。

## 重要限制

- 本阶段先测量，不做生产代码优化。
- 不为了让数字好看而取单次最小值或删除异常样本。若报告最小值，必须同时给出中位数和样本数。
- 不把初始化、文件打开、线程创建、析构或 `flush()` 偷混进前端调用延迟。它们要单独报告。
- 不能使用会被编译器消除的空循环作为后端证据。
- 外部 Quill 对比只有在参数、Sink、收尾和构建条件一致时才可保留。条件不一致就明确标为不可比或暂不运行。
- 最后重新检查工作树，确认没有生产代码变更，并在报告中列出实际修改文件。

完成后请回复：修改文件、运行命令、关键结果、未覆盖平台和 `docs/STEP04-RESULT.md` 路径。
