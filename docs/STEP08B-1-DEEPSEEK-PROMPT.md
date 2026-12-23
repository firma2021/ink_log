# Step 08B-1 给 DeepSeek 的提示词

处理 `/home/firma/Documents/my_cpp_projects/ink_log` 的 Step 08B-1。先阅读：

- `docs/STEP08A-RESULT.md`
- `docs/STEP08A-RAW-ONLY-PLAN.md`
- `src/async_format.hpp`
- `src/async_logger.hpp`
- `src/async_core.hpp`
- `src/trampoline.hpp`
- `src/sync_logger.hpp`
- `src/dispatch_plan.hpp`
- `src/public_api.hpp`
- `src/sink_requirements.hpp`
- `test/38_raw_only_design_test.cpp`
- `bench/15_raw_only_design.cpp`

本阶段仅实现保持当前 `LogRecordView.message` 与 `JsonEventSink` 输出逐字节一致的 legacy-compatible raw-only Pattern 跳过。禁止增加 `LogRecordView.raw_message`、改变 JsonEventSink 语义、支持无/多 Message 或 Message 后 Literal/自定义 Field 的 Pattern-free raw、改变 SPSC 帧布局/flush/stop/票据/Sink 生命周期、动态 Sink 配置、或引入每条日志 mutex/shared_ptr/动态分配。

## 任务

1. 在生产代码建立唯一 Pattern 安全分类 trait/机制（不能被测试原型复制成两套）：至少给出 legacy raw-only skip 支持、固定 header 长度、Message 可用空间、是否需要完整 Pattern、是否需要共享 Pattern 时间；支持 `MinimalPattern`/`DefaultPattern` 及 Message 前只有安全 Literal/LogLevelField/Time 的 Pattern；无 Message、多 Message、Message 后字段、自定义/未知 Field、读取 ctx.msg/依赖 header_len、TimeFmt/SourceLocation/ThreadId/ThreadName/ProcessId/LoggerName、header 超预算必须回退。
2. 异步路径：修改 lambda/trampoline/Core 配合，safe raw-only 解码一次闭包/变长参数、格式化消息一次、跳过 `format_pattern`、写消费端 `FormattedMsg` 缓冲并复刻当前 `Message::format_to` 截断/换行规则；message 在 Sink 回调期间有效（不能用 lambda 局部缓冲返回后引用）；格式化异常 valid=false 不写半条、闭包析构；帧头/大小/闭包布局/SPSC 不变。
3. 混合 raw+rendered 不得 skip：消息只解码/格式化一次、Pattern 最多一次、raw message 语义不变、rendered 收 RenderedLine、颜色隔离、多 raw 共享内容；计划标志配置期计算。
4. 同步 `SyncLogger`/`ink_log::sync()`：safe raw-only 跳过 Pattern，栈缓冲当前截断规则；短消息零分配；长消息不因优化新增分配；unsafe 回退；sync raw+rendered 走完整 Pattern。既有同步宏超 1024B 堆回退行为与 Pattern skip 收益分开记录。
5. 公开 Runtime：按配置阶段 DispatchPlan 选择 raw-only/rendered-only/mixed 编译期引擎组合；覆盖 Default/Minimal、sync/async、事件元数据开关、三组合共 24 `EngineVariant` 并加编译期静态检查；复用现有引擎/Core/SPSC/RuntimeSink，不创建第二套引擎、raw-only 不无条件构造 RenderedLine、requirements 只配置阶段一次、无每消息分配。
6. 新增/扩展测试（建议 39）：Minimal/Default raw-only 逐字节 parity；short/long/multiline/control/header 边界/超预算回退；unsafe Pattern 回退；自定义 Field ctx.msg/header_len 回退；raw+rendered 一次 Pattern；多 raw 共享；JsonEventSink 字节兼容；生产者元数据/event_time/source/logger_name；格式化异常恢复；ManualPump/后台/同步；公开 Runtime 三组合；requirements 一次；视图不保存；测试专用计数证明 safe raw-only 不调用 Pattern Field（计数不可进入正式热路径）。
7. 基准 `bench/15` 扩展或 `bench/16_raw_only_implemented.cpp`：旧 raw-only、新 raw-only safe、rendered-only、raw+rendered、sync/async raw-only，128B/1KiB/8KiB/64KiB，前端提交/后端 drain/e2e/稳态分配/Pattern 计数；同 Sink 工作量/队列/flush；冷热分离；两轮原始结果；不同输出语义不直接当结论。
8. 编译期/配置期回滚点：关闭优化后 safe Pattern 回完整 Pattern，帧布局/API 不变，JsonEventSink 差分仍通过。
9. 验证：Release/Debug 全量 CTest、ASan+UBSan、TSan（保留 17_pipeline_test 历史线程数断言说明）、新增测试连续≥50 轮、示例、模块化、单头文件重新生成并 cmp、bench 07A/07B/08A/08B 运行。
10. 生成 `docs/STEP08B-1-RAW-SKIP-PLAN.md`、`docs/STEP08B-1-DEEPSEEK-PROMPT.md`、`docs/STEP08B-1-RESULT.md`，报告区分实际修改的生产代码、逐字节兼容证据、Pattern 调用次数、分配/性能、unsafe 回退证据、公开 Runtime 三组合、未实现的 native raw_message 设计与回滚。
