# ink_log Step 05A 计划：同步格式化快速路径

## 背景

Step 04 的基线显示，同步日志的主要成本来自格式化。超过 SSO 的同步字符串场景会出现每条日志的堆分配，`int+double` 和较长字符串也明显高于简单整数。Sink 的单条热路径差异较小，文件的主要成本出现在打开、flush 和关闭。

## 目标

在不改变公开 API、日志文本、过滤语义、flush 语义和异常语义的前提下，验证并尽量减少同步路径的临时 `std::string` 和重复复制。

本阶段只处理同步格式化。暂不修改异步后端、SPSC、Sink requirements、LoggerPipe、notify 或 `log.hpp` 的发布结构。

## 当前路径

宏同步路径大致是：

```text
LOG_* -> should_log -> std::format(...) -> std::string
      -> SyncLogger::impl -> FormatContext::msg
      -> Pattern -> FormattedMsg -> Sink
```

无宏同步路径大致是：

```text
logger.info(...) -> should_log -> std::vformat(...)
                   -> std::string -> impl -> Pattern -> Sink
```

目标是让格式化结果直接进入可复用的消息缓冲或安全的非拥有视图，避免每条日志构造新的返回字符串。

## 推荐的实验顺序

### A. 先建立隔离基准

对同步路径分别测量以下实现。

1. 当前 `std::format` 返回 `std::string`
2. 复用的格式化缓冲区加 `std::format_to`
3. 固定缓冲区的直接格式化，带明确的容量检测和长消息回退
4. `std::println(FILE*, ...)` 仅作为单 Sink 对照，不作为默认实现

每项至少覆盖整数、整数加浮点、短文本、64 字节字符串、256 字节字符串、MinimalPattern、DefaultPattern 和 FullPattern。必须同时记录分配次数、完整输出、P50、P99、异常行为和长消息行为。

### B. 选择最小生产改动

优先考虑增加一个内部的消息视图入口，例如让 `impl` 可以接收 `std::string_view`，并保证 Sink 写出和 Pattern 渲染完成前视图保持有效。

可以使用线程局部复用缓冲，但必须记录其容量、线程内存成本和重入限制。若使用固定缓冲区，必须保留超过容量时的明确回退或拒绝行为。

不要为了消除一次分配而借用用户传入的 `std::string`、`std::string_view` 或 `const char*`。

### C. 加入回归测试

- 宏和无宏接口输出逐字节一致
- 所有日志等级和过滤器行为一致
- `ThreadSafe::True` 并发同步输出没有交错
- `ThreadSafe::False` 单线程输出完整
- 短消息和长消息输出完整，不能静默截断
- 格式化异常仍通过现有错误语义传播
- `flush_on` 和 `flush_every` 行为不变
- `ConsoleSink` 的颜色和多行处理不变
- ASan、UBSan、TSan 和单头文件一致性通过

## 不在本阶段处理

- 不引入完整 `LogRecord` 或 `Sink::requirements()` 生产实现
- 不删除现有 `FormattedMsg`
- 不重写 Pattern 系统
- 不将 `std::println` 直接接入全部 Sink
- 不切换 fmt
- 不改变异步格式化路径
- 不修改日志格式、公共 API、队列策略和生命周期状态机

## 通过标准

只有在至少一个同步长字符串场景中稳定减少分配或端到端延迟，并且所有回归测试保持通过时，才保留生产改动。短整数场景没有稳定收益时，不要求强行优化。

报告必须区分微基准收益、同步完整调用收益和未验证的推断。若直接格式化到固定缓冲区没有稳定收益，应保留基准和结论，撤回生产代码实验。
