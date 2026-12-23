# ink_log Step 07A 计划：公开 Runtime、Logger 与 Sink API

## 背景

Step 06C-2 已经在内部完成 `DispatchPlan`、`RuntimeSink`、`OutputGroup` 和真实 `LogRecordView` dispatch，同时保留现有模板 `SinkList` 和旧 API。

当前用户仍需接触 `sync_logger<...>()`、`async_logger<...>()`、`LoggerPipe`、`SinkList` 和各种模板参数。内部运行时 Sink 也没有公开的所有权、生命周期和配置修改契约。

## 目标

建立第一版稳定、非模板优先的公开 API，同时保留所有旧 API 作为兼容层。

目标使用方式如下。

```cpp
auto log = ink_log::async("app", {
    ink_log::console(),
    ink_log::file("app.log"),
});

log.info("User {} logged in", user_id);
log.warn("Queue usage {}%", usage);
log.flush();
```

高级用户可以显式持有 Runtime。

```cpp
ink_log::Runtime runtime({
    .queue_capacity = 4_MiB,
    .overflow = ink_log::Overflow::block,
});

auto db = runtime.async_logger("db", {ink_log::file("db.log")});
```

## 1. 公开类型

建议公开以下概念。

- `ink_log::Logger`，轻量、可移动、可复制的日志句柄
- `ink_log::Runtime`，管理 Backend、线程、队列和 Sink 所有权
- `ink_log::SinkConfig` 或 Sink 工厂返回的配置对象
- `ink_log::SyncOptions` 和 `ink_log::AsyncOptions`
- `ink_log::Overflow`、`ink_log::Polling`、`ink_log::JsonMetadataMode`
- `ink_log::console()`、`file()`、`rotating_file()`、`json()` 工厂函数

内部的 `RuntimeSink` 可以成为公开扩展接口，也可以先作为 `ink_log::detail` 的稳定实验接口。若公开，必须明确 `requirements()`、`write_record()`、`write_line()` 和 `flush()` 的线程、异常和视图生命周期。

## 2. 所有权和生命周期

首版不支持运行中任意增删 Sink。Logger 创建后，Sink 集合和不可变 `DispatchPlan` 保持到 Logger/Runtime 停止。

- Runtime 拥有 Backend 和 Sink
- Logger 是 Runtime 的轻量句柄
- Logger 析构不自动停止共享 Runtime
- Runtime 析构先停止生产、排空目标消息、刷新 Sink，再销毁 Sink
- `stop()` 幂等，多个线程并发调用有明确完成顺序
- `flush()` 返回时，调用前提交的目标消息已经消费并刷新用户态 Sink 缓冲
- `sync()` 作为更强的持久化操作单独定义，不能把 `flush()` 宣称为落盘保证

动态配置留到后续阶段。若未来支持，需要版本化不可变 `DispatchPlan`，并定义生产者读取旧计划时 Sink 如何保持存活。

## 3. 兼容策略

现有 API 必须继续编译和运行。

- `sync_logger<...>()` 和 `async_logger<...>()` 保留
- `LoggerPipe` 保留兼容层，不再扩展新的惰性模板能力
- 旧 `Sink` concept 通过 `RuntimeSinkAdapter` 接入新 Runtime
- 旧 `FormattedMsg` Sink 继续获得原有文本和颜色语义
- 新 API 与旧 API 共用同一提交、队列、flush、生命周期和错误处理内核

不得让新 API 形成第二套日志引擎。

## 4. 配置和默认值

需要明确以下默认值并写入测试。

- 默认同步还是异步
- 默认日志级别
- 默认 Sink
- 队列容量
- Block 或 Drop
- 轮询策略
- JsonSink 默认 legacy 还是 event metadata
- Runtime 是否共享 Backend
- 默认线程数和线程命名

公开配置应在 Logger 创建前完成。配置对象应当是值类型或拥有明确的共享所有权，不允许引用临时 Sink 配置。

## 5. API 测试矩阵

- 最小同步示例
- 最小异步示例
- Runtime 创建多个 Logger 并共享 Backend
- 多 Sink 组合
- Logger 复制、移动和类成员保存
- Logger 析构、Runtime 析构、显式 stop 和异常构造
- 并发 `flush()`、`stop()` 和日志提交
- 自定义 RuntimeSink 的 requirements 只在配置阶段调用
- 旧 API 与新 API 输出逐字节一致
- 单头文件和模块化头文件均可用

## 6. 不在本阶段处理

- 不支持运行中动态增删 Sink
- 不改变 SPSC 帧布局
- 不改变事件时间或文本 Pattern 的默认语义
- 不实现 raw-only 跳过 Pattern 的新消息解码模式
- 不切换 fmt
- 不删除 LoggerPipe
- 不增加复杂管道 DSL

## 7. 通过标准

新 API 具备清晰的所有权、线程、flush、stop 和错误语义。旧 API 全量兼容，生产热路径不因为公开包装层增加动态分配或额外虚调用。Release、Debug、sanitizer、单头文件和基准测试全部通过。
