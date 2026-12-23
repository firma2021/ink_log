# ink_log Step 06B 计划：SinkRequirements 与 LogRecord 边界

## 背景

Step 06A 已建立 `FieldMask` 和 `PatternRequirements`，可以判断 Pattern 是否需要时间、线程信息、源码位置和消息正文。当前 Sink 仍然只接收 `FormattedMsg`，JsonSink 和 RotatingFileSink 还各自获取时间，缺少统一的事件记录边界。

此前讨论的目标是让 Sink 声明需求，在配置阶段汇总一次，并让后端只准备必要字段。这个目标不能通过直接给每条日志构造一个包含所有字段的重量级 `LogRecord` 来实现。

## 本阶段目标

实现一个内部、非破坏性的 `SinkRequirements` 与 `LogRecordView` 原型。

- 明确事件时间与 Sink 本地操作时间的区别
- 明确 `raw_record` 和 `rendered_text` 两种 Sink 模式
- 让内置 Sink 可以声明需求并在配置阶段合并
- 让测试能够验证需求合并、未知 Sink 保守策略和字段生命周期
- 为未来虚函数 Sink 和 OutputGroup 提供稳定的数据契约

当前的 `SinkList`、`FormattedMsg`、公开 API 和现有 Sink 调用路径先保留。内置 Sink 不在本阶段全部改成 `LogRecordView` 接口。

## 1. 需求类型

建议定义以下内部类型。

```cpp
enum class SinkMode
{
    rendered_text,
    raw_record,
};

enum class TimeSource
{
    none,
    event_time,
    sink_local_time,
};

struct SinkRequirements
{
    FieldMask fields = 0;
    SinkMode mode = SinkMode::rendered_text;
    TimeSource time_source = TimeSource::none;
    bool needs_multiline_metadata = false;
    bool adds_color = false;
    LogLevel min_level = LogLevel::trace;
};
```

`event_time` 表示日志事件发生时的时间。`sink_local_time` 表示轮转、周期 flush 或 Sink 自己的维护操作使用的当前时间。两者不能混为一个字段。

### 需求合并规则

- `fields` 按位或
- 只要一个 Sink 需要 `event_time`，整个记录计划就需要事件时间
- `sink_local_time` 不应强迫生产者把时间写入日志帧
- 任意未知 Sink 或未知 Field 采用保守需求
- `raw_record` Sink 和 `rendered_text` Sink 可以同时存在
- `adds_color` 只影响 Sink 写出，不得把 ANSI 字节加入共享文本

## 2. LogRecordView 的建议边界

`LogRecordView` 只是一条已消费消息的非拥有视图。

```cpp
struct LogRecordView
{
    LogLevel level;
    std::string_view message;
    SourceLocData source;
    std::string_view logger_name;
    std::chrono::system_clock::time_point const* event_time;
    std::string_view producer_thread_name;
    std::uint64_t producer_thread_id;
};
```

实际实现可以删减字段或使用可选视图，但必须满足以下约束。

- 不拥有队列或字符串内存
- 只在当前消息分发期间有效
- 不直接放进 SPSC 帧
- 没有需求的字段可以为空或不初始化
- Sink 不得保存该视图或其中的 `string_view`

`RenderedLine` 仍然是文本 Sink 的输入。`LogRecordView` 用于原始记录 Sink、JSON 编码和未来的 Formatter。普通 FileSink 不必为了虚构的抽象而重新格式化消息。

## 3. 当前 Sink 的需求映射

| Sink | 模式 | 事件字段 | 本地时间 | 本阶段策略 |
| --- | --- | --- | --- | --- |
| ConsoleSink | rendered_text | Pattern 字段 | none | 保持 `FormattedMsg`，颜色只在写出阶段处理 |
| FileSink | rendered_text | Pattern 字段 | none | 保持批量文本写出 |
| RotatingFileSink | rendered_text | Pattern 字段 | sink_local_time | 轮转和周期 flush 使用本地维护时间，不作为事件时间 |
| JsonSink | raw_record | level、message、event_time、producer thread | sink_local_time 可选 | 先建立适配测试，再决定何时切换实现 |
| 未知自定义 Sink | conservative | all fields | conservative | 继续使用旧 `FormattedMsg` 路径 |

特别要检查当前 JsonSink 的时间和线程名语义。异步日志不能继续无说明地把消费者线程的信息当成生产者事件信息。

## 4. 实现分层

### 4.1 本阶段允许实现

- `SinkRequirements`、`SinkMode`、`TimeSource`
- 内置 Sink 的 compile-time traits 或非破坏性适配函数
- `LogRecordView` 的内部定义和构造测试
- `collect_sink_requirements<Pattern, Sinks...>()`
- 测试用 raw-record sink 和 rendered-line sink
- 需求合并的编译期和运行时测试

### 4.2 本阶段暂不实现

- `virtual Sink::requirements()` 取代当前 Sink concept
- `std::vector<std::unique_ptr<Sink>>` 运行时 Sink 容器
- OutputGroup 和相同 Pattern 分组
- 把现有 Console/File/Rotating/Json 全部改成新接口
- 改变 SPSC 帧布局以携带线程 ID、线程名或事件时间
- 修改公开 API

## 5. 必须测试的语义

- 需求合并是配置阶段一次完成，不在每条日志遍历 Sink
- MinimalPattern 不因为 JsonSink 的本地时间需求而错误省略事件字段
- RotatingFileSink 的轮转时间不被误当成日志事件时间
- 未知 Sink 走保守路径，不丢字段
- `LogRecordView` 在 Sink 写出完成前有效，写出之后不能被保存使用
- raw-record 和 rendered-text Sink 同时存在时，消息只解码一次
- ConsoleSink 的颜色不进入 FileSink
- 自定义 Pattern 的 `ctx.msg` 完整性保持
- flush、stop、ManualPump、异常和线程生命周期不变

## 6. 通过标准

本阶段重点是契约和生命周期正确性。若原型需要重写大量现有 Sink 或引入每条日志动态分配，应停止并退回设计。只有需求合并、视图生命周期和未知类型保守策略都被测试覆盖，才进入 Step 06C 的真实 LogRecord dispatch。
