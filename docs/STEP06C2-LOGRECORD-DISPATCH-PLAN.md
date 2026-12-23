# ink_log Step 06C-2 计划：真实 LogRecord dispatch 与 OutputGroup

## 背景

Step 06B 建立了 `SinkRequirements`、`RecordRequirements` 和 `LogRecordView` 原型。Step 06C-1 又确定了事件时间和生产者线程信息的来源，并为 `JsonEventSink` 增加了可选的帧元数据。

目前这些类型仍是测试和适配原型。生产路径依然主要是：

```text
trampoline -> FormattedMsg -> write_all_sinks_runtime
```

下一步把记录视图接入真实 dispatch，同时保留旧 Sink concept 的兼容路径。

## 目标

1. 将 `RecordMetadataView` 合并进真正的 `LogRecordView`
2. 统一 `SinkRequirementsTrait` 和 `SinkProducerMetadataTrait`，配置阶段只生成一个 `DispatchPlan`
3. 增加可选的虚拟 Sink 边界，包含 `requirements()` 虚接口
4. 用 `OutputGroup` 组织相同 Pattern 和相同渲染策略的文本 Sink
5. 迁移 `JsonEventSink` 到 raw-record dispatch
6. 让旧 Console/File/Rotating/legacy Json Sink 继续通过兼容适配器工作

本阶段不删除 `SinkList`，不强迫所有用户迁移到运行时 Sink。

## 1. 统一 DispatchPlan

### 建议结构

```cpp
struct DispatchPlan
{
    RecordRequirements requirements;
    bool needs_event_metadata = false;
    bool needs_producer_thread = false;
    bool needs_rendered_line = false;
    bool needs_raw_record = false;
    std::vector<OutputGroup> groups;
};
```

`DispatchPlan` 在 Logger/Runtime 配置时创建。生产者和消费者热路径只读取不可变计划，不重新遍历 Sink、不查类型名、不分配。

`SinkRequirementsTrait` 与 `SinkProducerMetadataTrait` 必须统一为一个来源，避免 `JsonSink` 在两套 trait 中拥有相互矛盾的模式。

## 2. 虚拟 Sink 边界

当前 `Sink` 是 concept，不要直接改名或破坏它。增加独立的内部/可选接口，例如：

```cpp
class RuntimeSink
{
public:
    virtual ~RuntimeSink() = default;

    [[nodiscard]] virtual SinkRequirements requirements() const noexcept = 0;
    virtual void write_record(LogRecordView const&, ErrorHandler const&) noexcept = 0;
    virtual void write_line(RenderedLine const&, ErrorHandler const&) noexcept = 0;
    virtual void flush(ErrorHandler const&) noexcept = 0;
};
```

接口可以采用不同命名，但必须满足：

- `requirements()` 只在配置阶段调用
- `write_record` 和 `write_line` 不保存非拥有视图
- raw-record Sink 不被迫接收完整文本
- rendered-text Sink 不被迫解码原始参数
- 未知或只实现旧接口的 Sink 通过保守适配器保留旧行为

## 3. OutputGroup

`OutputGroup` 在配置阶段按以下条件分组。

- 相同 Pattern 或 Formatter 实例
- 相同字段需求
- 相同截断和多行策略
- 相同文本输出语义

一个组只渲染一次，然后将同一个 `RenderedLine` 交给多个 rendered-text Sink。颜色只在 ConsoleSink 自己的 `write_line` 中处理。

raw-record Sink 可以和文本组同时存在。一次消息只解码一次，随后把 `LogRecordView` 分发给 raw Sink，把 `RenderedLine` 分发给文本组。

首版可以让现有一个 Logger 的所有文本 Sink 形成一个默认组。不同 Sink 独立 Pattern 的公开配置留到后续阶段，避免在本阶段引入新的 DSL。

## 4. JsonEventSink 迁移

先把 `JsonEventSink` 迁移到 `write_record(LogRecordView)`，保持 JSON 键顺序、转义规则和显式事件模式的语义。

- `time` 使用 `event_time`
- `thread` 使用生产者线程名
- `msg` 使用记录视图中定义的消息文本
- 长消息、无 Message Pattern、换行、控制字符和异常要有差分测试
- legacy `JsonSink` 继续走旧 `FormattedMsg` 适配器

如果 raw-record 的 `message` 语义与旧 `JsonEventSink` 的 `body_view()` 不完全相同，必须明确新模式的兼容边界，不能静默改变既有事件模式输出。

## 5. 生产者和消费者路径

### 生产者

继续使用 Step 06C-1 的按需元数据帧布局。`DispatchPlan` 决定是否采集事件时间和生产者线程信息。未使用 raw-record 或事件元数据的路径不得增加帧大小。

### 消费者

建议流程如下。

```text
读取帧
  -> 还原参数和 RecordMetadataView
  -> 构造 LogRecordView
  -> 如有 raw Sink，分发 LogRecordView
  -> 如有文本组，格式化一次并分发 RenderedLine
  -> 消费帧
```

异常必须阻止半条输出，并允许同一记录的其他 Sink 和后续记录继续工作。视图只在当前分发调用期间有效。

## 6. 通过标准

- `JsonEventSink` 真实走 raw-record dispatch
- legacy Json、Console、File、Rotating 的旧路径和输出保持兼容
- 同一记录同时有 raw 和 rendered Sink 时，参数只解码一次
- 相同文本组的多个 Sink 只渲染一次
- 颜色不进入共享文本和文件
- 需求计划只在配置阶段计算
- 热路径无动态分配
- 旧 Sink concept、SPSC、flush、stop、ManualPump、Block、Drop 和回绕语义不变
- Release、Debug、ASan、UBSan、TSan、全量 CTest、单头文件和基准验证通过

如果迁移需要重写所有现有 Sink 或导致短消息明显回退，应暂停在兼容适配层，不要强行替换旧路径。
