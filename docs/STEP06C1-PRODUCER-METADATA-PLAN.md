# ink_log Step 06C-1 计划：事件元数据来源与 JsonSink 差分迁移

## 背景

Step 06B 已完成 `SinkRequirements`、`RecordRequirements` 和 `LogRecordView` 原型，但真实 dispatch 还缺少事件元数据来源。

当前异步路径存在两个语义问题。

- `JsonSink` 的 `time` 在消费者写出时获取，积压时不是日志提交时刻
- `JsonSink` 的 `thread` 在消费者线程获取，异步时不是生产者线程

当前 `Pattern::Time` 也是后端批次时间，`ThreadId` 和 `ThreadName` 在异步格式化时读取消费者线程。改变这些语义需要明确配置和帧成本，不能顺便静默改变全部文本日志。

## 本阶段目标

1. 明确事件时间和生产者线程信息的来源、生命周期和成本
2. 在必要时为异步帧增加可选事件元数据，只有需求计划要求时才写入
3. 为 JsonSink 建立事件元数据的差分迁移路径
4. 保持 RotatingFileSink 的 `sink_local_time` 语义
5. 保持现有文本 Pattern 的默认输出语义，除非提供明确配置或兼容迁移说明

本阶段不实现完整虚拟 Sink 容器和 OutputGroup。它只为真实 LogRecord dispatch 准备可靠的记录来源。

## 1. 时间来源决策

建议区分以下时间。

| 名称 | 含义 | 采集位置 | 默认用途 |
| --- | --- | --- | --- |
| `event_time` | 日志提交或事件发生时刻 | 生产者 | JsonSink 事件字段、未来排序 |
| `pattern_time` | 当前文本 Pattern 使用的时间 | 保持现有后端批次语义 | 兼容现有文本输出 |
| `sink_local_time` | 轮转和周期 flush 的维护时钟 | Sink 写出线程 | RotatingFileSink |

如果 JsonSink 选择 `event_time`，必须说明是每条日志采集一次，还是使用线程上下文的批次时间。每条日志时间戳会增加时钟读取和帧空间，必须有基准和按需开关。

## 2. 生产者线程信息来源

优先评估两种实现。

### 方案 A：帧保存线程上下文指针

生产者已经有 `ThreadContext`。帧只保存指向上下文的指针，消费者在记录分发期间读取预先缓存的线程 ID 和线程名。

必须证明上下文在消息消费完成前不会析构或复用，并为线程退出、flush、stop 和 ManualPump 增加生命周期测试。

### 方案 B：帧保存线程 ID 和线程名快照

生产者把线程 ID 或线程名内容写入帧。该方案的成本更明确，但会增加每条消息的帧大小和复制量。线程名变更时要定义快照时机。

不能直接保存用户字符串引用。若线程名来自线程局部缓存，也要证明其生命周期覆盖异步消费。

## 3. JsonSink 迁移策略

当前默认输出必须先做逐字节基线。建议新增明确的配置模式，而不是静默改变旧程序的 JSON 语义。

```cpp
enum class JsonMetadataMode
{
    legacy_consumer_metadata,
    event_metadata,
};
```

- `legacy_consumer_metadata` 保持当前 `system_clock::now()` 和消费者线程名行为
- `event_metadata` 使用 `LogRecordView.event_time`、生产者线程 ID/名称

如果决定直接改变默认值，必须在报告中说明兼容性影响，并增加旧输出与新输出的差分测试。JSON 消息字段必须继续正确处理 Pattern 不含 `Message`、长消息截断、换行、引号、反斜杠和控制字符。

## 4. RotatingFileSink

本阶段保留 `sink_local_time`。

- 文件大小轮转和日期轮转继续使用 Sink 自己的本地维护时间
- `flush_interval` 继续使用 Sink 写出线程的时间
- 不把事件时间塞进轮转逻辑
- 如果未来需要按事件日期轮转，应作为单独配置和单独阶段

## 5. 帧布局和兼容性

如果增加可选元数据，必须明确：

- 帧头或闭包增加多少字节
- 哪些 Logger/Sink 需求启用元数据
- 旧帧和新帧是否需要版本或 flag
- 失败、Drop、回绕和普通映射路径是否保持
- 生产者和消费者如何同步看到元数据
- 单头文件与模块化构建是否一致

优先使用编译期或构造期需求决定的两条路径，例如 `submit<WithEventTime, WithProducerThread>()`，避免每条日志进行动态字段查找。不要为全部字段组合生成模板爆炸。

## 6. 通过标准

- JsonSink 旧模式逐字节保持兼容
- 事件模式的时间和线程来源有明确测试证据
- 生产者线程退出、flush、stop 和 ManualPump 下没有悬空视图
- 未启用事件元数据的 Minimal/File 路径不增加帧大小和时钟读取
- Block、Drop、回绕、异常和消息顺序测试通过
- 事件模式的端到端成本、帧大小和分配变化有基准
- Release、Debug、ASan、UBSan、TSan、全量 CTest 和单头文件一致性通过

完成后再进入 Step 06C-2，实施真实 `LogRecord` dispatch、虚拟 Sink 边界和 OutputGroup。
