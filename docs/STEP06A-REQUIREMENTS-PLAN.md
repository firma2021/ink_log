# ink_log Step 06A 计划：字段需求分析与按需元数据

## 背景

Step 05A 和 Step 05B 已经分别优化了同步和异步格式化路径。下一阶段进入架构层，处理此前讨论的 `LogRecord`、`Sink::requirements()` 和按需元数据采集。

当前异步核心即使使用 `MinimalPattern`，也会在每轮消费开始时获取一个 `system_clock::now()` 作为共享时间。当前 Pattern、Sink 和 JSON 输出还没有统一声明自己需要哪些字段，因此无法可靠判断哪些元数据可以省略。

## 目标

先实现一个不破坏现有 API 和 Sink 架构的字段需求原型。

- 给 Pattern 建立编译期字段需求描述
- 让后端只在 Pattern 确实需要时采集共享事件时间
- 为线程 ID、线程名、源码位置、logger 名称预留统一的需求表示
- 为未来的 `Sink::requirements()` 和 `LogRecord` 建立清晰边界
- 用测试和基准证明省略字段没有改变输出和语义

本阶段不把当前模板 SinkList 一次性重写成虚函数 Sink，也不直接引入完整 LogRecord。

## 设计范围

### 1. 字段掩码

建议先定义内部 `FieldMask` 和 `PatternRequirements`。

```cpp
enum class LogField : std::uint32_t
{
    none = 0,
    time = 1u << 0,
    thread_id = 1u << 1,
    thread_name = 1u << 2,
    source_location = 1u << 3,
    process_id = 1u << 4,
    logger_name = 1u << 5,
    message = 1u << 6,
};

template <typename Pattern>
inline constexpr FieldMask pattern_fields_v = /* compile-time result */;
```

字段需求应根据 Pattern 的字段类型递归计算。未知自定义 Field 默认采取保守策略，声明“需要完整消息和全部可用上下文”，不能因为无法识别而错误省略数据。

### 2. 共享时间的按需采集

在 `poll_once()` 和 `flush_all_locked()` 中，只有当 Pattern 或明确的后端功能需要时间时，才调用 `system_clock::now()`。不需要时间时向 trampoline 传递 `nullptr`，并保证任何不使用 `Time` 的 Pattern 不会解引用它。

JSON 和轮转文件当前自行取时间。它们在本阶段先保留现有行为并记录为遗留问题，不能假装已经共享事件时间。

### 3. Sink 需求的非破坏性适配

当前 Sink 是编译期 `SinkList`，只有 `write()` 和 `flush()`。本阶段可以增加内部 traits 或自由函数，用于描述内置 Sink 的需求，但不要替换现有 concept 和调用方式。

未来目标接口仍记录为：

```cpp
virtual SinkRequirements requirements() const noexcept = 0;
```

它属于后续 Step 06B 或更晚的运行时 Sink 架构，不应与本阶段的 Pattern trait 混在一起。

## 必须验证的内容

- MinimalPattern 不执行时间格式化，也不调用共享时钟
- DefaultPattern 和 FullPattern 的输出完全保持一致
- 自定义 Pattern 或未知 Field 走保守完整路径
- 线程名、线程 ID、源码位置和 logger 名称的现有输出不变
- `flush_async()`、`flush_all()`、`stop()`、ManualPump 使用同一需求语义
- ConsoleSink 颜色、多行重放、FileSink、RotatingFileSink 和 JsonSink 不回归
- 宏和无宏路径的消息、异常、过滤和快照语义不变
- 现有 29 个测试继续通过，单头文件一致

## 基准要求

新增或扩展基准，对比以下场景：

- MinimalPattern 与 DefaultPattern
- 单生产者和多生产者
- NullSink 和文件 Sink
- 后端排空、flush 和完整 stop
- 冷启动与稳态

目标是测量省略批次时钟和无用字段后的端到端影响。只测 `system_clock::now()` 微基准不足以决定是否合入。

## 不在本阶段处理

- 不引入完整 `LogRecord` 对象并传入所有 Sink
- 不把 SinkList 改为 `std::vector<std::unique_ptr<Sink>>`
- 不实现 OutputGroup 或相同 Pattern 分组
- 不修改 SPSC 帧布局
- 不修改 notify、flush 票据和生命周期状态机
- 不改变 JsonSink 的事件时间语义
- 不切换 fmt

## 通过标准

只有在需求 trait 的编译期结果可测试、MinimalPattern 确实省略无用时间采集、Default/Full 输出和生命周期语义完全不变时，才保留生产代码改动。若时钟采集占比不足或实现增加了明显复杂度，应保留测量和设计报告，撤回运行时改动。
