# ink_log 设计备忘录与路线图

这份文档汇总此前关于 `ink_log` 的设计讨论，并以当前仓库代码和已经完成的 Step 01 到 Step 03 为准。文档中的性能数字如果没有标注为当前实测，只能视为假设或待验证方向。

## 1. 项目目标

`ink_log` 的目标是一个 C++23、高性能、易使用、可作为单头文件发布的日志库。

核心原则如下。

- 常用异步日志前端保持低延迟和零堆分配
- 同步和异步接口使用一致的日志语义
- 生产者只保存异步消费所必需的数据快照
- 消费者尽量直接读取队列，避免无意义的中间复制
- 相同内容只格式化一次，相同 Pattern 只渲染一次
- 批量写出，避免逐条系统调用
- 把复杂度留在库内部，保持公开 API 简洁
- 每一项性能优化都必须有可重复的 A/B 测量和正确性测试

## 2. 当前架构与已完成工作

当前实现保留了这些值得继续使用的基础。

- 每个生产线程拥有独立 SPSC 队列
- 支持镜像映射和普通映射回绕
- 参数延迟格式化
- 变长参数在异步路径中保存必要的内容快照
- 手动消费模式和后台消费模式
- 单头文件生成
- Sink 管道和现有格式化上下文

已经完成的正确性阶段如下。

| 阶段 | 结果 |
| --- | --- |
| Step 01 | 修复异步 flush 重复刷新和睡眠竞态 |
| Step 01.1 | 补强 flush 回归测试和并发时序测试 |
| Step 02A | 修复 SPSC 非镜像回绕、跳尾标记、对齐和闭包地址问题 |
| Step 02B | 明确超大帧、Block、Drop 和丢弃上报行为 |
| Step 03 | 修复 flush 票据回绕、持续写入边界以及 stop、flush、poll 并发关系 |

Step 03 后已验证 Release 和 Debug 全量 25/25 通过，专项测试重复运行通过，单头文件生成结果一致。当前验证主要覆盖 Linux x86-64 和 GCC 16.2.1。

## 3. 已确定的设计取舍

### 3.1 同步日志

同步路径可以提供两种内部策略，但不需要维护两套日志引擎。

- 普通路径使用复用的格式化缓冲区和统一 Sink 接口
- 极简单 Sink 场景可以测试直接格式化到最终输出缓冲区
- `std::println(FILE*, ...)` 只有在格式串、标准库实现和 Sink 语义都满足时才值得采用
- 直接把参数引用传给 `std::println` 不能解决日志需要保存、加头部、过滤、着色和多 Sink 分发的问题
- 是否更快必须用完整同步调用基准判断，不能用单独的格式化微基准替代

同步路径优先保持可读性。模板只用于编译期格式检查、参数编码和确实能消除工作的地方。

#### `std::println(FILE*, ...)` 的具体判断

理论上可以写一个模板同步入口，把格式串和所有参数转发给 `std::println(FILE*, ...)`。它能省去显式 `std::string` 中间结果，适合单一 FILE、单一格式、无需自定义 Pattern 的极简路径。

它不能直接覆盖完整日志库的同步语义，原因包括：

- 日志头、源码位置、线程信息和颜色需要独立组织
- 多 Sink 需要共享或分组渲染结果
- 过滤和关闭等级要在参数求值前生效
- 文件轮转、错误处理和用户自定义 Sink 不能交给 `println` 自动解决
- 不同标准库实现的 `std::println(FILE*, ...)` 性能不能假定相同

因此路线是先保留现有统一格式化路径，再对以下两个同步场景做 A/B 测量。

1. `std::println(FILE*, ...)` 直接输出到单一 FILE
2. 格式化到复用缓冲区后调用 `fwrite`、`ofstream::write` 或批量 `write`

比较时要包含完整日志头、参数类型、错误路径和 flush 语义。单独测 `println` 的微基准不足以决定同步日志架构。

### 3.2 宏和无宏接口

保留两种调用方式，但底层只维护一套提交、队列、后端、格式化和 Sink 实现。

- 无宏接口适合日常调用和 IDE 体验
- 宏接口用于关闭等级时避免参数求值
- 宏或 NTTP 路径可以承载静态调用点元数据
- 宏不能成为第二套日志引擎

### 3.3 Sink 多态

Sink 倾向使用运行时多态。模板保留在参数编码、静态元数据和格式化特化中。

Sink 虚调用发生在后端，并且可以通过批量写出摊薄。没有端到端数据证明时，不为几个纳秒引入模板化 Sink 集合。

### 3.4 LogRecord

引入 `LogRecord` 时，它应当是后端消费阶段的非拥有型视图，而不是直接塞进 SPSC 的完整对象。

队列中的物理帧只包含必要内容。

- 静态调用点信息放入 Metadata
- Logger 名称放入 LoggerContext
- 线程信息放入 ThreadContext
- 动态参数放入 RecordFrame
- 时间戳按需采集
- 后端用 LogRecord 和 RenderContext 组合出 Sink 所需的视图

Pattern 或 Sink 在配置阶段汇总字段需求。没有使用时间字段时，不采集、不序列化，也不格式化时间。

### 3.5 多 Sink 格式化

目标是 **正文只格式化一次，相同 Pattern 只渲染一次，随后写入多个 Sink**。

建议分层处理。

1. 参数解码和正文格式化
2. 时间、线程、源码位置等共享字段的按需格式化
3. 每个不同 Pattern 的渲染
4. Sink 的写出和颜色处理

控制台颜色属于 Sink 输出属性。文件 Sink 直接写无颜色文本。不要为颜色再次格式化整条日志。

相同 Pattern 的 Sink 可以分组共享一次渲染结果。不同 Pattern 之间先共享正文和字段缓存，再考虑是否值得做更复杂的公共前缀树。公共前缀树目前只列为实验，不作为默认架构。

### 3.6 文件输出

当前优先级是连续批量输出，而不是纠结 `FILE*`、`ofstream` 或 `fwrite_unlocked` 的单次差异。

- 逐条 `write()` 应避免
- 大块连续缓冲后批量 `write()` 是主要方向
- `ofstream::write`、`fwrite` 和 `fwrite_unlocked` 只在具体平台基准中选择
- 单消费者独占 FILE 时，`fwrite_unlocked` 可以作为局部实现，但不是核心卖点
- `writev` 只在分散缓冲确实优于一次复制时使用
- `flush()` 和需要持久化保证的 `sync()` 应明确区分

## 4. 当前代码中的缓冲区复制原则

不要把每次 `memcpy` 都当作缺陷。判断标准是它是否保存正确的异步快照，是否把分散的小块合并成适合批量 I/O 的连续块。

| 数据移动 | 当前判断 |
| --- | --- |
| 用户字符串到 SPSC | 通常必要，用于保存生命周期快照 |
| SPSC 字符串到消费者 | 应保持 `string_view`，避免内容复制 |
| 参数到文本 | 必要的格式转换 |
| 临时正文到最终输出 | 单 Pattern 路径应测量是否可以消除 |
| 小片段合并到大输出缓冲 | 往往值得保留，能减少系统调用 |
| 输出缓冲到内核页缓存 | 普通文件路径的常规成本 |
| 多个相同 Pattern 的重复渲染 | 优先消除 |

任何删除复制的尝试都必须同时检查生命周期、回绕、Sink 写出时机和错误处理。

## 5. `static thread_local` 的使用原则

当前代码确实使用了若干线程局部缓存，主要用于格式化缓冲区、时间格式化状态和线程上下文。这些缓存的价值在于避免每条日志分配和跨线程共享。

后续审计要区分三种情况。

- 线程私有且容量可复用的缓冲区，通常值得保留
- 位于模板函数内部的 TLS，可能随模板实例产生多份，需要检查总内存和实例数量
- 只是为了掩盖重复复制或错误生命周期的 TLS，应通过数据流基准决定是否重构

TLS 不是免费优化。需要记录每个 TLS 对象的大小、初始化成本、模板实例数量、线程数量和退出时机。不能仅凭 `thread_local` 这个关键字判断好坏。

## 6. 推荐路线

### Step 04 先建立性能基线

只审计和修正 benchmark，不改生产代码。测量同步前端、异步前端、异步后端、单生产者以及 2、4、8 个生产者，覆盖 NullSink、`/dev/null` 和真实文件的可行场景。

必须把前端时间、后台排空、flush 和 stop 分开，并确认 Sink 实际收到全部消息。计划和提示词见 `docs/STEP04-PERF-PLAN.md` 与 `docs/STEP04-DEEPSEEK-PROMPT.md`。

### Step 05 只做有证据的热路径优化

候选顺序如下。

1. 评估逐条 notify 对多生产者前端的影响
2. 评估格式化到连续输出缓冲区，减少临时正文复制
3. 评估静态调用点 Metadata 和紧凑 RecordFrame
4. 评估按需时间戳和字段采集
5. 评估批量消费与公平调度
6. 评估相同 Pattern 分组和共享 RenderContext
7. 评估统一输出缓冲区与批量文件写出

每个候选都要有独立开关或可隔离分支、正确性测试和端到端对照。

### Step 06 收敛公开 API

在性能基线稳定后，再决定是否引入更简洁的非模板 `Logger` 句柄、`Runtime` 配置对象和工厂函数。现有管道 DSL 如果继续保留，应先解决惰性物化、类型变化和成员保存问题。

不应在性能问题尚未测量前同时进行 API 重命名、架构重写和 Sink 重构。

### Step 07 增强输出能力

按需加入共享格式化上下文、结构化日志、自定义 Sink、统计信息和文件轮转改进。JSON、io_uring 和信号处理保持为可选扩展，不进入最小核心热路径。

### Step 08 跨平台和发布

补充 Windows 和其他目标平台的文件输出、线程、时钟和内存映射实现。最后重新生成单头文件，完善示例、API 文档和版本兼容说明。

## 7. 暂不建议做的事情

- 没有基准证据就重写整个格式化引擎
- 为每个字段组合建立大量模板特化
- 为虚函数 Sink 追求孤立的纳秒级微优化
- 直接把所有元数据放进固定 `LogRecord`，让不使用的字段也产生采集成本
- 仅为了减少一次 `memcpy` 而借用可能失效的用户字符串
- 用公共前缀树替代简单的相同 Pattern 分组
- 把异步安全、信号处理或平台扩展混入核心性能改动

## 8. 每个阶段的验收规则

每项改动都要回答以下问题。

1. 改动前后的完整消息数量是否一致
2. 是否覆盖空、小、回绕、满载和长消息边界
3. 是否改变了时间、顺序、flush、stop 或丢弃语义
4. 前端、后端和完整端到端时间分别是多少
5. P50、P99、样本数和运行环境是否记录
6. 是否增加内存占用、模板实例、线程局部状态或维护成本
7. Release、Debug、ASan、UBSan、TSan 和单头文件是否仍然通过

这份路线图中的性能目标是方向，不是承诺。任何目标值都必须在固定硬件和明确负载下重新测量。

## 9. 目标公开 API

公开 API 的目标是让普通用户只需要认识 `Logger`、`Runtime`、Sink 和配置对象。SPSC、RecordFrame、Trampoline、Metadata、ThreadContext 和映射内存都属于实现细节。

### 9.1 默认同步日志

```cpp
#include <ink_log/ink_log.hpp>

int main()
{
    ink_log::info("Hello, {}", "world");
    ink_log::warn("Cache usage is {}%", 85);
    ink_log::error("Open failed: {}", path);
}
```

默认接口应当有明确的全局生命周期和线程安全语义。若全局 logger 会引入隐藏初始化成本，应提供显式 `Runtime` 版本作为高性能应用的推荐方式。

### 9.2 普通异步日志

```cpp
auto log = ink_log::async("app");

log.info("User {} logged in", user_id);
log.debug("Value is {}", value);
log.flush();
```

`Logger` 适合按值保存或放在类成员中。logger 对象的移动、复制和析构语义要在 API 文档中明确，不能依赖当前管道对象的隐式物化行为。

### 9.3 配置对象

```cpp
ink_log::Runtime runtime({
    .queue_capacity = 4_MiB,
    .overflow = ink_log::Overflow::block,
    .polling = ink_log::Polling::balanced,
});

auto log = runtime.logger("server", {
    ink_log::console(),
    ink_log::file("server.log"),
});
```

配置应该在 logger 启动前完成。运行中的 Sink 替换、级别修改和过滤器修改需要单独的并发契约，不能把配置对象的普通修改操作误认为线程安全。

### 9.4 宏和无宏接口

```cpp
log.info("State: {}", expensive_dump());
INK_DEBUG(log, "State: {}", expensive_dump());
```

无宏接口保留优雅的成员函数调用。宏接口在编译期等级被裁剪或运行时等级关闭时，可以避免昂贵参数求值。两条路径都调用同一个 `submit` 内核。

建议内部形态如下。

```cpp
template <LogLevel Level, typename... Args>
void submit(SourceSite site, FormatString fmt, Args&&... args);
```

宏只负责生成 `SourceSite`、检查等级和转发参数。它不应复制队列写入、错误处理或 Sink 分发代码。

### 9.5 编译期格式接口

首版公开 API 不宜同时提供过多写法。可以保留普通格式串和宏接口，内部为未来的 NTTP 格式串留出位置。

```cpp
log.info("id={} price={}", id, price);
// 未来可选，不作为首版必需接口
log.info<"id={} price={}">(id, price);
```

NTTP 适合静态调用点和编译期格式化。它仍然不能替代宏对参数惰性求值的能力。

## 10. 下一代内部数据模型

### 10.1 四层对象

建议将当前 `FormatContext` 中混合的职责拆开。

| 对象 | 职责 | 生命周期 |
| --- | --- | --- |
| `SourceSite` | 文件、函数、行号、级别和格式描述 | 静态或长期存在 |
| `RecordFrame` | 队列中的紧凑参数快照 | 直到消费完成 |
| `LogRecord` | 后端给 Formatter 和 Sink 的非拥有视图 | 当前消息 |
| `RenderContext` | 共享字段文本和输出缓冲状态 | 当前消费批次 |

`LogRecord` 不应拥有完整正文，也不应强制包含时间、线程名和源码文本。它可以通过指针、引用或可选字段访问这些数据。

### 10.2 建议的帧布局

示意布局如下，实际大小必须由基准和对齐规则决定。

```text
RecordHeader
    frame_size
    flags
    site_pointer
    optional timestamp
    encoded arguments
    variable string area
```

固定长度参数直接按值写入。字符串和其他变长数据使用长度加内容的形式。队列只保存异步消费所需的快照。

不建议默认借用 `std::string_view` 或 `const char*` 的外部生命周期。可以在未来提供显式 `literal` 或 `owned` 扩展，避免把普通局部字符串误当成静态对象。

### 10.3 静态调用点 Metadata

宏路径和 NTTP 路径可以把下列信息放入静态 Metadata。

- 格式串
- 日志级别
- `source_location`
- 参数类型或解码函数
- Pattern 字段需求
- 记录解码函数

队列中只保存 Metadata 指针和动态参数。这样可以减少每条消息重复写入的固定信息，也能让后端直接选择解码函数。

无宏路径不必强行拥有完全相同的静态元数据能力。它可以继续使用统一的运行时提交接口。

## 10.4 Sink 的 requirements 接口

这是多 Sink 和按需元数据设计的关键。Sink 不应只暴露 `write()` 和 `flush()`，还应在配置阶段声明它需要哪些数据、采用哪种渲染路径以及允许哪些日志级别。

### 建议的接口

```cpp
using FieldMask = std::uint32_t;

enum class SinkMode
{
    rendered_text,
    raw_record,
};

struct SinkRequirements
{
    FieldMask fields = 0;
    LogLevel min_level = LogLevel::trace;
    SinkMode mode = SinkMode::rendered_text;
    bool needs_event_timestamp = false;
    bool needs_multiline_metadata = false;
    bool adds_color = false;
};

class Sink
{
public:
    virtual ~Sink() = default;

    [[nodiscard]] virtual SinkRequirements requirements() const noexcept = 0;
    virtual void write(RenderedLine const&, ErrorHandler const&) noexcept = 0;
    virtual void flush(ErrorHandler const&) noexcept = 0;
};
```

`requirements()` 是配置查询，不是日志热路径回调。Logger 或 Runtime 构造时读取每个 Sink 一次，汇总成不可变的运行计划。每条消息不遍历 Sink 来重新计算需求。

### Logger 构造时的汇总

```cpp
struct PipelineRequirements
{
    FieldMask fields = 0;
    bool needs_event_timestamp = false;
    bool has_raw_record_sink = false;
};

PipelineRequirements collect_requirements(std::span<Sink* const> sinks)
{
    PipelineRequirements result;
    for (Sink* sink : sinks)
    {
        const auto r = sink->requirements();
        result.fields |= r.fields;
        result.needs_event_timestamp |= r.needs_event_timestamp;
        result.has_raw_record_sink |= r.mode == SinkMode::raw_record;
    }
    return result;
}
```

生产者只需要看到 `PipelineRequirements` 或更细的调用点计划。若所有 Sink 都不需要时间，提交函数可以走不带时间戳的路径。若任意一个 Sink 需要时间，所有共享该 Runtime 的记录都必须携带同一事件时间，避免不同 Sink 看到不同时间。

### Pattern 需求和 Sink 需求的关系

文本 Sink 通常由 Sink 持有 Formatter，需求由 Formatter 和 Sink 自身合并。

```cpp
class TextFileSink final : public Sink
{
public:
    SinkRequirements requirements() const noexcept override
    {
        return {
            .fields = formatter_->fields(),
            .min_level = min_level_,
            .mode = SinkMode::rendered_text,
            .needs_event_timestamp = formatter_->uses(Field::time),
            .needs_multiline_metadata = formatter_->replays_multiline(),
            .adds_color = false,
        };
    }
};
```

ConsoleSink 的 `adds_color` 只表示写出阶段需要等级区间或颜色信息。它不应把 ANSI 转义序列加入共享文本，否则文件 Sink 也会收到颜色。

JsonSink 可以选择两种模式。

1. `raw_record` 模式直接读取 `LogRecord`，自行进行 JSON 转义和结构化编码。
2. `rendered_text` 模式只接收已完成的文本，适合简单的 JSON 包装。

当前 `JsonSink` 在 `write_impl()` 中自行调用 `system_clock::now()`。下一代设计应改为使用 `LogRecord` 的事件时间或在 `requirements()` 中明确声明它需要事件时间，避免同一条日志在文本和 JSON Sink 中出现两个不同时间。

### 需求的粒度

最低可行粒度是每个 Sink 一份静态需求。更细的实现可以按日志等级保存需求计划。

```cpp
struct LevelRequirements
{
    std::array<FieldMask, level_count> fields_by_level {};
};
```

例如只有 ERROR 文件需要源码位置时，INFO 消息不必采集位置。不过这会增加配置和提交路径复杂度。第一版应先使用 Logger 级 union，只有基准证明收益明显时再引入按等级计划。

### 动态配置的约束

如果支持运行中添加、删除或替换 Sink，需求 union 不能原地无锁修改。需要以下任一策略。

- 配置修改时暂停生产并重新发布不可变 PipelinePlan
- 使用引用计数的版本化计划，生产者读取当前计划快照
- 把运行时 Sink 修改限制为下一次重启生效

不能让生产者在一条日志中读取旧的字段需求，在下一条日志中读取新的字段需求，却没有明确生命周期和内存序。

### 与当前 Sink 概念的兼容迁移

当前 `src/sink_list.hpp` 的 Sink concept 只要求：

```cpp
sink.write(const FormattedMsg&, handler);
sink.flush(handler);
```

这套接口可以作为兼容适配层保留。迁移顺序建议如下。

1. 增加默认的 `requirements()` 适配，旧 Sink 返回“需要完整 FormattedMsg”的保守需求。
2. 引入 `RenderedLine` 和 `LogRecord`，让新 Sink 选择更细的模式。
3. 将 ConsoleSink 和 FileSink 迁移到共享 Pattern 输出组。
4. 迁移 JsonSink 和 RotatingFileSink 的时间来源。
5. 删除只为旧 `FormattedMsg` 设计的专用分支。

这样可以先验证需求汇总，不需要一次性重写所有 Sink。

### requirements 不应承担的职责

`requirements()` 只描述数据需求和输出能力，不应执行以下操作。

- 打开文件
- 检查终端
- 修改全局状态
- 分配每条日志使用的缓冲区
- 读取当前时间
- 访问线程局部日志上下文

### 各类 Sink 的需求示例

| Sink | 数据模式 | 典型需求 | 额外行为 |
| --- | --- | --- | --- |
| ConsoleSink | `rendered_text` | level、message、可能的 time 和 source location | 终端检测、颜色、stdout/stderr 选择、多行重放 |
| FileSink | `rendered_text` | formatter 声明的字段 | 无颜色，批量写文件 |
| RotatingFileSink | `rendered_text` | formatter 字段、事件时间或本地日期 | 文件大小和日期轮转、周期 flush |
| JsonSink | `raw_record` | time、level、thread、message、可选 source location | JSON 转义和结构化字段编码 |
| 自定义指标 Sink | `raw_record` | level、logger、计数所需字段 | 可能完全不需要文本渲染 |

这张表说明 `requirements()` 不只是“要不要时间”。它还决定一条记录是否需要完整文本、是否需要源码和线程字段、是否可以共享某个 Pattern，以及是否应该走原始记录的专用路径。

### 两种 dispatch 路径

后端可以根据需求计划选择两种分发路径。

```cpp
if (plan.has_raw_record_sink)
{
    dispatch_raw_record(record, raw_sinks);
}

for (auto& group : plan.text_groups)
{
    if (!group.accepts(record.level)) { continue; }
    auto line = group.render(record, render_context);
    group.write(line, handler);
}
```

原始记录 Sink 不应被迫等待普通文本 Pattern 完成。文本输出组也不应为了 JSON Sink 生成 JSON 专用的中间字符串。

### requirements 与缓存的关系

需求汇总可以提前决定哪些缓存需要存在。

```cpp
struct RenderPlan
{
    FieldMask fields;
    bool cache_time_text;
    bool cache_thread_text;
    bool cache_location_text;
    std::vector<OutputGroup> text_groups;
};
```

例如只有一个 `{message}` Pattern 时，`cache_time_text` 和 `cache_location_text` 都应为 false。若 ConsoleSink 和 FileSink 共享 `[{time}] [{level}] {message}`，时间文本只生成一份，然后由两个 Sink 共享渲染结果。

### requirements 的测试要求

需求系统需要独立测试，不能只依靠最终文本结果间接推断。至少覆盖以下断言。

- 没有时间字段的 Sink 不调用时钟
- 只有一个需要时间的 Sink 时，单条日志只采集一次事件时间
- 两个相同 Pattern 的 Sink 只执行一次 Pattern 渲染
- ConsoleSink 的 ANSI 颜色不会进入 FileSink
- JsonSink 与文本 Sink 使用相同事件时间
- 没有接受某日志等级的 Sink 时，不执行该 Sink 的渲染
- 动态配置或计划替换不会让生产者读取悬空的需求对象

终端检测和文件打开应在构造阶段完成。需求查询应当是 `const noexcept`，便于配置阶段组合和测试。

### 10.5 字段需求掩码

Pattern 和 Sink 在配置阶段汇总字段需求。

```cpp
enum class Field : std::uint32_t
{
    none = 0,
    time = 1u << 0,
    thread_id = 1u << 1,
    thread_name = 1u << 2,
    source_location = 1u << 3,
    logger_name = 1u << 4,
};
```

只有字段需求掩码中存在的内容才进入生产和渲染路径。时间戳是最值得优先按需特化的字段，因为读取时钟和时间格式化都可能超过简单参数入队本身的成本。

不要为所有字段组合创建模板排列。优先使用位掩码和少数几条稳定的内部路径，例如带时间和不带时间。

### 10.6 参数编码和格式化引擎

参数编码建议分为两条物理路径。

#### 固定长度参数

整数、浮点数、枚举和布尔值可以直接按值写入帧。帧大小可以在编译期或提交前快速得到，避免为每个参数创建独立对象。

```cpp
log.info("id={} price={}", id, price);
```

#### 变长参数

`std::string`、`std::string_view` 和 `const char*` 默认复制内容到帧中。这样异步消费看到的是事件发生时的快照，不依赖用户对象后续是否修改或销毁。

```cpp
struct StringField
{
    std::uint32_t size;
    char bytes[];
};
```

字面量可以在未来通过显式 `literal` 类型表达静态生命周期。普通指针和普通 `string_view` 不能自动推断为安全借用。

格式化引擎可以有可选实现。

| 实现 | 定位 |
| --- | --- |
| `std::format` / `std::vformat_to` | 默认、无第三方依赖、维护简单 |
| `fmt` | 可选高性能配置，需要统一适配层 |
| 简单类型特化 | 只覆盖实测占比高的整数、浮点和字符串格式 |

不要在没有完整基准的情况下自行重写完整 fmt。重点先验证格式化到连续 `char` 缓冲区是否能消除临时 `std::string` 到 `FormattedMsg` 的复制。

当前 `format.hpp` 存在 1024 字节输出缓冲上限相关设计。下一代应明确长消息策略，至少在以下方案中选择并测试一种。

- 可增长的消费者输出缓冲
- 超长消息的独立拥有路径
- 明确的截断策略和错误报告
- 受配置限制的拒绝策略

不能让超过上限的消息静默截断，也不能让 `Block` 策略在永远无法放入队列的帧上无限等待。

### 10.7 当前代码中的 TLS 清单

当前实现确实使用了多处 `static thread_local`。它们的职责不同，不能统一视为同一种优化。

| 位置 | 用途 | 后续判断 |
| --- | --- | --- |
| `async_logger.hpp` | 后端格式化复用的 `std::string` | 评估是否直接写最终输出缓冲 |
| `json_sink.hpp` | JSON 转义临时字符串 | 可与输出组缓冲或记录级缓冲合并 |
| `async_core.hpp` | 线程上下文查找缓存 | 检查模板实例数量和失效规则 |
| `time.hpp` | 日期、时区、时间文本缓存 | 保留思想，按字段需求启用 |
| `time.hpp` | 线程 ID 和线程名文本缓存 | 检查线程生命周期和名称语义 |
| `macros.hpp` | FlushEvery 等宏路径的计数和时间状态 | 验证宏实例化数量与线程退出行为 |

TLS 的审计项目包括对象大小、首次初始化成本、每线程内存、线程数量、模板实例数量以及线程退出时的析构成本。模板函数内部的 TLS 可能为每种参数组合生成独立缓存，应特别检查这一点。

### 10.8 当前实现的设计缺口

这些项目来自历史讨论或当前源码核对，部分已由 Step 01 到 Step 03 覆盖，部分应在后续架构阶段处理。

| 项目 | 当前状态 | 推荐处理 |
| --- | --- | --- |
| 异步事件时间 | 部分 Sink 仍可能在消费端取时间 | 统一为按需的生产者事件时间 |
| JsonSink 时间 | 当前实现自行调用时钟 | 改为使用 LogRecord 时间 |
| RotatingFileSink 日期判断 | 每条写入都参与时区转换 | 缓存日期边界，单独基准 |
| 运行时关闭等级的参数求值 | 普通成员函数仍会先求值 | 由宏或显式 `enabled` 快速路径解决 |
| `const char*` 长度计算 | 需要检查各路径是否重复 `strlen` | 统一保存长度，避免重复扫描 |
| LoggerPipe 惰性物化 | 当前模板类型复杂且成员保存不自然 | 评估工厂函数和非模板 Logger |
| 信号处理 | 直接刷新并非异步信号安全 | 移出最小核心或改为安全通知 |
| 全局命名空间 | 历史代码仍有全局符号 | 重构时统一放入 `ink_log` 或 detail |
| 线程退出回收 | 需验证短生命周期线程的上下文回收 | 增加专门回归测试 |
| 共享 Backend | 类型与 Sink 集合存在绑定 | 在调度边界做类型擦除 |

这些项目不能全部在当前版本同时修改。先保留测试和基准，再按收益和风险排序。

## 11. 后端和队列设计

### 11.1 生产者路径

生产者的职责应当保持在以下范围。

1. 等级和过滤判断
2. 获取线程上下文
3. 获取调用点 Metadata
4. 按需采集事件时间
5. 计算或确定帧大小
6. 将参数快照写入线程私有 SPSC
7. 发布写位置

生产者不承担日期格式化、Pattern 渲染、文件轮转和 Sink 分发。

### 11.2 消费者路径

消费者负责批量读取多个线程队列，解码记录，渲染输出组，调用 Sink，并处理丢弃和错误。

建议使用有预算的公平调度。

```cpp
struct DrainBudget
{
    std::size_t max_records = 256;
    std::size_t max_bytes = 64 * 1024;
};
```

单个繁忙线程不能无限占用后端。预算切换必须和 flush 目标位置结合，不能把公平调度实现成新的 flush 饥饿来源。

### 11.3 唤醒策略

逐条修改共享唤醒计数可能在多生产者场景形成缓存行争用。Step 04 需要先测量它在当前版本中的实际占比，再决定是否使用以下策略。

- 批量或阈值唤醒
- 生产者只在队列从空变为非空时通知
- 短暂自旋后 yield 和休眠
- `low_latency`、`balanced`、`power_saving` 三种可选策略

flush、stop 和明确控制事件必须保留可靠通知。普通消息的唤醒优化不能削弱生命周期和显式 flush 语义。

### 11.4 Flush、sync 和 poll

三个操作应有明确边界。

| 操作 | 语义 |
| --- | --- |
| `poll()` | 手动消费当前可见数据，不保证文件持久化 |
| `flush()` | 等待目标消息被消费并刷新用户态 Sink 缓冲 |
| `sync()` | 在平台支持时请求更强的持久化保证 |

当前 Step 03 已经使用写位置目标和票据解决持续写入下的 flush 边界。未来批量后端仍需保留这一语义，不能重新退回“必须全局队列为空”才能完成。

## 12. 格式化和 Sink 数据流

### 12.1 一条日志的理想路径

```text
业务参数
  -> RecordFrame 快照
  -> 后端解码
  -> LogRecord 视图
  -> RenderContext 共享字段
  -> 每个不同 Pattern 渲染一次
  -> 多个相同 Pattern 的 Sink 共享结果
  -> Sink 批量写出
```

正文参数只格式化一次。时间、线程 ID 和源码位置等字段按需缓存。颜色只在控制台 Sink 写出时处理。

### 12.2 输出组

相同 Pattern 的 Sink 在配置阶段组成一个 `OutputGroup`。

```cpp
struct OutputGroup
{
    Formatter* formatter;
    std::vector<Sink*> sinks;
    OutputBuffer buffer;
};
```

一个输出组完成一次渲染，然后把相同字节视图交给多个 Sink。不同 Pattern 的输出组共享 `LogRecord` 和 `RenderContext`，不重复解码参数。

### 12.3 颜色和多行日志

渲染结果可以附带等级区间、头部长度和多行标志。

```cpp
struct RenderedLine
{
    std::string_view bytes;
    std::uint32_t level_begin;
    std::uint32_t level_end;
    bool multiline;
};
```

FileSink 直接写 `bytes`。ConsoleSink 根据等级区间插入 ANSI 颜色，不重新运行 Pattern。多行检测在共享渲染阶段完成一次，Sink 不要重复扫描同一正文。

### 12.4 直接渲染到最终输出缓冲区

单文件、单 Pattern 的场景可以实验以下路径。

```text
SPSC 参数 -> 连续输出缓冲 -> 批量 write
```

多 Sink 或不同 Pattern 场景则要比较两种方案。

- 先生成共享正文，再分别渲染 Pattern
- 直接渲染完整输出，减少中间复制

不能因为形式上少一次复制，就重复执行昂贵格式化或破坏多个 Sink 的共享能力。

## 13. 时间、线程和源码信息

### 13.1 事件时间

异步日志默认应记录生产者事件时间，而不是消费者取到消息时的时间。若配置和 Pattern 都不需要时间，则完全省略采集。

可选时钟模式可以包括以下几类。

| 模式 | 用途 |
| --- | --- |
| `system` | 默认的人类可读时间 |
| `steady` | 延迟测量或相对时间 |
| `tsc` | 经过平台校准的低成本时间戳 |
| `none` | 完全不记录时间 |

TSC 只能作为经过校准和平台验证后的可选实现，不能把单个平台的测量结果当成通用承诺。

### 13.2 时间文本缓存

日期部分可以按秒或更长周期缓存，亚秒部分按记录更新。不同时间格式、时区和精度要分别管理缓存，不能把不兼容的文本表示混用。

### 13.3 线程信息

线程 ID 的字符串表示可在线程上下文注册时生成并复用。线程名称要明确是注册时快照还是动态读取。线程上下文退出后的回收必须与后端排空和 flush 生命周期一致。

### 13.4 源码位置

宏路径的文件名、函数名和行号可以放在静态调用点。普通无宏路径通过 `source_location` 传递。若 Pattern 不使用源码位置，后端不应为它生成文本。

## 14. 从 Quill 等库吸收的经验

这里的目标是吸收成熟日志库验证过的工程取舍，不是复制某个库的全部架构。

### 14.1 保留的方向

- 每线程生产队列，避免所有生产者争用一个大锁
- 后端线程负责格式化和输出
- 生产者侧保存异步安全的数据快照
- 通过批量消费和批量 I/O 摊薄固定成本
- 将编译期参数信息用于快速编码和格式化
- 为高性能路径提供宏或静态调用点能力

### 14.2 需要谨慎吸收的方向

- 复杂的后端调度不能牺牲 `flush()` 和 `stop()` 的可证明语义
- Logger 和 Backend 的共享关系要先明确 Sink 生命周期
- 线程局部队列的回收必须覆盖短生命周期线程
- 任何无锁结构都需要回绕、内存序和失败路径测试
- 高性能格式化库的优势必须在相同消息和相同收尾语义下复测

### 14.3 与 Quill 对比时固定的口径

比较必须统一以下条件。

- 相同日志内容和格式
- 相同时间戳、线程和源码字段
- 相同队列容量和满载策略
- 相同 Sink 和文件目标
- 相同预热、线程数和消息总量
- 相同是否等待后台完全排空的语义
- 相同编译器、优化级别和外部库版本

只比较生产者循环时间会掩盖后端排空、丢弃和析构差异。Quill 对比只能作为参考，不能替代 `ink_log` 自身的端到端指标。

## 15. 可选功能的边界

### 核心功能

- 同步日志
- 异步日志
- 编译期格式检查
- 等级过滤
- 控制台和文件 Sink
- 文件轮转
- 手动 poll
- flush 和 stop
- 单头文件分发

### 第二阶段功能

- 结构化字段
- JSON Lines Sink
- 自定义 Sink
- 运行时统计
- 共享 Runtime
- 共享 Pattern 输出组

### 独立扩展

- io_uring Sink
- 信号处理辅助
- TSC 时钟
- 特定平台原生文件句柄
- 大对象所有权转移

扩展不能强迫最小核心引入额外线程、系统调用、模板实例或平台依赖。

## 15.1 API 和源码组织建议

开发目录可以保持模块化，发布时继续通过 amalgamation 生成单头文件。

```text
ink_log/
├── include/ink_log/
│   ├── ink_log.hpp
│   ├── logger.hpp
│   ├── runtime.hpp
│   ├── config.hpp
│   ├── pattern.hpp
│   ├── macros.hpp
│   ├── echo.hpp
│   ├── sink.hpp
│   └── detail/
│       ├── record.hpp
│       ├── metadata.hpp
│       ├── codec.hpp
│       ├── queue.hpp
│       ├── backend.hpp
│       ├── formatter.hpp
│       ├── render_context.hpp
│       └── thread_context.hpp
├── sinks/
│   ├── console.hpp
│   ├── file.hpp
│   ├── rotating_file.hpp
│   └── json.hpp
├── extensions/
│   ├── io_uring.hpp
│   └── signal.hpp
├── test/
├── bench/
└── tools/amalgamate.py
```

公开类型统一放入 `ink_log` 命名空间。实现细节放入 `ink_log::detail`。发布的单头文件应与模块化源码保持自动生成的一致性。

## 15.2 Plus 功能的优先级

### 核心体验

- 简洁的同步和异步入口
- 管道配置的兼容层或等价工厂函数
- 控制台、文件、轮转文件
- 多 Sink
- 手动 poll
- flush、sync、stop
- 编译期格式检查

### 可选扩展

- `echo()` 的简单拼接快速路径
- 结构化字段和 JSON Lines
- 自定义 Sink
- 按需统计 `enqueued`、`consumed`、`dropped`、峰值队列使用量
- 自适应 polling 策略

统计默认关闭或使用线程局部累加，避免每条日志增加共享原子操作。丢弃计数属于正确性和可观测性的一部分，需要保持可观察。

## 15.3 性能目标和证据等级

以下目标曾在讨论中提出，只能作为实验目标。它们不是当前仓库已经证明的保证。

| 指标 | 目标方向 | 证据要求 |
| --- | --- | --- |
| 编译期裁剪日志 | 0 条运行时指令 | 反汇编和参数不求值测试 |
| 运行时关闭等级 | 极低固定成本 | 单次延迟和多线程测试 |
| 异步整数入队 | 低于当前稳态基线 | 前端 P50、P99 和完整交付 |
| 常用参数分配 | 稳态 0 次 | 分配计数和长生命周期线程测试 |
| 多生产者吞吐 | 随线程数扩展 | 1、2、4、8 producer 对照 |
| 后端文件吞吐 | 由批量 I/O 主导 | `/dev/null`、真实文件和 flush |

历史中出现过 `10 ns`、`15 ns`、`20 ns` 等具体数字。这些数字来自特定机器、特定编译器和特定基准，不能直接写成库的承诺。Step 04 必须重新测量并报告样本数、P50、P99、CPU 和完整收尾时间。

## 15.4 先修复还是先重构

建议采用“测试先行、分层替换”的顺序。

### 冻结当前版本

- 保存当前可构建状态和基准
- 保留 Step 01 到 Step 03 回归测试
- 暂停无关功能扩张

### 先修复的缺口

- 队列回绕、超大帧、Block 和 Drop
- 参数生命周期
- flush 和 stop 语义
- 线程退出和上下文回收
- 文件轮转和错误传播
- 时间、线程和源码信息的语义

### 可以随架构替换的缺口

- LoggerPipe 的惰性物化
- 旧的 SinkList 模板分发
- 旧的完整 `FormattedMsg` 数据流
- 旧的逐条 notify 策略
- 旧的消费端时间戳获取

替换顺序应保持自底向上。

```text
memory / SPSC
  -> RecordFrame / Codec
  -> Metadata / requirements
  -> Runtime / Backend
  -> RenderContext / Formatter
  -> OutputGroup / Sink
  -> Logger API
  -> 宏、无宏接口和单头文件
```

## 15.5 历史基准中值得复测的假设

下面的数字来自导入的历史讨论或当时的临时基准。它们用于决定复测重点，不代表当前版本结果。

### 前端 notify

历史报告曾观察到多生产者场景下，逐条更新共享唤醒计数可能导致前端成本随生产者数量增加。报告中给过以下对照。

| 生产者数量 | 当前路径 | 去除逐条 notify 的实验路径 | Quill |
| ---: | ---: | ---: | ---: |
| 1 | 18.2 ns | 11.0 ns | 28.7 ns |
| 2 | 49.8 ns | 10.8 ns | 40.7 ns |
| 4 | 89.3 ns | 11.8 ns | 43.5 ns |
| 8 | 175.5 ns | 9.0 ns | 132.8 ns |

这些数据尚未作为当前 Step 03 代码的独立结论。Step 04 需要重新运行，并同时测量低频日志延迟、CPU 占用、flush 和 stop，避免用去掉通知后的前端数字掩盖后台响应问题。

### 格式化实现

历史微基准曾给出以下单独格式化结果。

| 实现 | 典型结果 |
| --- | ---: |
| `std::vformat_to` 加临时 string | 约 139 ns |
| `std::vformat_to` 直接到 char 缓冲 | 约 99.5 ns |
| `fmt::vformat_to` 到 char 缓冲 | 约 46 ns |
| `FMT_COMPILE` 特定格式 | 约 14.3 ns |

这只能说明格式化方向值得测量。它没有包含 SPSC、Pattern、Sink、错误处理和完整收尾，不能直接换算成日志调用速度。

### 文件写入

历史测试在某一 Linux 文件系统和固定批量下得到过以下参考值，单位是每条日志的纳秒数。

| 方法 | 128 B | 1024 B |
| --- | ---: | ---: |
| `ofstream::write`，默认缓冲 | 29.6 | 208.2 |
| `fwrite`，默认缓冲 | 39.1 | 252.2 |
| `fwrite_unlocked`，默认缓冲 | 34.3 | 258.3 |
| `ofstream::write`，64 KiB 缓冲 | 15.4 | 128.2 |
| `fwrite`，64 KiB 缓冲 | 18.4 | 130.0 |
| `fwrite_unlocked`，64 KiB 缓冲 | 13.4 | 116.1 |
| 每条直接 `write` | 478.4 | 631.5 |
| 批量 `writev` | 36.4 | 170.4 |
| 手动合并后批量 `write` | 10.3 | 106.5 |

历史结论是缓冲和批量写出比去掉无竞争锁更重要。`fwrite_unlocked` 可以作为单消费者的局部实现，但不应成为架构目标。所有数字都必须在当前代码和当前机器重新复测。

### 当前异步稳态基线

历史讨论中的预热后前端平均值曾约为：整数 12.5 ns，整数加浮点 17.1 ns，`const char*` 15.7 ns，`string_view` 19.9 ns，`std::string` 左值 18.5 ns。这些值是批量平均，不是 P99，也没有证明优于 Quill。

## 16. 具体优化候选清单

以下候选按“预期影响”和“实现风险”排序，最终顺序仍以 Step 04 数据为准。

| 候选 | 预期影响 | 风险与前置条件 |
| --- | --- | --- |
| 去除不必要的逐条全局 notify | 多生产者前端可能明显受益 | 必须保留空转、flush、stop 唤醒 |
| 直接格式化到连续输出缓冲 | 减少临时正文复制 | 需要容量、错误和多 Sink 处理 |
| 静态调用点 Metadata | 减少固定字段写入 | 宏和无宏路径要共用提交内核 |
| 按需时间戳 | 省去不需要的时钟读取 | Pattern、Sink 和排序需求必须汇总 |
| 线程 ID 文本缓存 | 降低重复转换 | 需要定义线程名称和回收语义 |
| 相同 Pattern 分组 | 减少重复渲染 | 配置变更和 Sink 过滤要稳定 |
| 批量文件缓冲 | 降低系统调用和锁开销 | 需要短写、轮转和错误传播 |
| 生产者等级裁剪 | 避免无效参数求值 | 主要由宏或编译期等级提供 |
| 长消息特殊路径 | 减少超大复制和阻塞 | 所有权、失败和队列容量复杂 |
| 公共前缀树渲染 | 多 Pattern 时可能减少工作 | 复杂度高，必须有真实多 Pattern 负载 |

## 17. 版本路线

### `0.1` 当前稳态版本

保留现有 API 和底层队列，完成 Step 01 到 Step 04。重点是正确性、生命周期和可信基准。

### `0.2` 性能收敛版本

只合入经过基准证明的热路径优化。优先处理通知、格式化缓冲、按需字段和批量输出。保留兼容层，避免同时改变所有公开接口。

### `0.3` API 整理版本

引入稳定的非模板 `Logger`、`Runtime` 和工厂函数。宏作为可选性能接口。明确 Sink、Pattern、flush、sync 和生命周期文档。

### `1.0` 发布版本

完成跨平台验证、单头文件发布、错误处理文档、线程模型说明、基准复现脚本和稳定 API 承诺。
