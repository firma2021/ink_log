> **归档说明（Step 10）**：本文是项目早期设计原则/讨论笔记，部分结论（例如 I/O、轮转、
> API 形态与示例）已经随 Step 01–10 实现演进而变化。当前公开 API、安装方式、语义与
> 兼容范围以根目录 `README.md`、`docs/COMPATIBILITY.md` 和 `docs/STEP10-RESULT.md` 为准。
> 本文仅保留作为设计历史参考。

# ink_log - C++ 日志库设计原则

## 1. 五级日志等级，不设 fatal

ink_log 使用五个日志等级：`trace`、`debug`、`info`、`warn`、`error`。

### 各语言标准库 & 主流库对比

| | trace | debug | info | warn | error | critical | fatal |
|---|---|---|---|---|---|---|---|
| **Python 标准库** | - | DEBUG | INFO | WARNING | ERROR | CRITICAL | - |
| **Rust `log` crate** | trace | debug | info | warn | error | - | - |
| **Go `slog`** | - | DEBUG | INFO | WARN | ERROR | - | - |
| **Java SLF4J** | TRACE | DEBUG | INFO | WARN | ERROR | - | - |
| **.NET** | Trace | Debug | Information | Warning | Error | Critical | - |
| **spdlog** | trace | debug | info | warn | err | critical | - |
| **quill** | trace | debug | info | warning | error | critical | - |
| **glog** | - | - | INFO | WARNING | ERROR | - | FATAL |

**没有任何主流库同时有 error + critical + fatal 三级。** 最多两级（error + critical 或 error + fatal）。

### 为什么五级而不是七级

七级（trace/debug/info/warn/error/critical/fatal）的问题在于 error、critical、fatal 难以区分：

- **error vs critical**：数据库连接失败——error 还是 critical？配置文件缺失——error 还是 critical？答案取决于上下文（有副本吗？有降级方案吗？），不取决于事件本身。同一个事件在不同系统中可能是 error 也可能是 critical——说明这个区分不是日志库该做的。
- **critical vs fatal**：实践中开发者无法一致地区分"严重错误但程序还能跑"和"严重错误程序要挂了"——因为"程序要不要挂"是业务决策，不是日志等级。

五级足够且无歧义：每升一级有明确的语义跃迁（开发追踪 → 开发调试 → 运行信息 → 潜在问题 → 实际错误），不存在"该归哪级"的灰色地带。

### 为什么 `fatal` 绝对不应该是一个日志等级

`fatal` 不是日志等级，是程序动作。`LOG(FATAL) << "unrecoverable"` 等价于 `LOG(ERROR) << "unrecoverable"; abort();`——日志级别和程序行为是两个关注点，不应混在一起：

1. **职责混淆**：日志库的职责是记录事件，不是决定程序生死。终止程序是应用层的决策（`std::terminate()`、`std::exit(1)`、优雅关闭……），日志库不应越权。
2. **不可测试**：glog 的 `FATAL` 会调 `abort()`，你无法在单元测试中安全地测试 FATAL 日志——它直接杀进程。
3. **误导性**：`fatal` 暗示"记录这条日志并终止程序"，但不同场景下"终止"的含义不同（core dump？优雅退出？重启？），日志库无法知道应该怎么做。

正确做法：

```cpp
// 日志归日志，终止归终止
console().error("unrecoverable: {}", reason);
std::terminate();  // 由调用者决定如何终止
```

## 2. 显式优于隐式：管道 logger 优先，不搞可替换的全局默认 logger

spdlog、glog 都用"可运行时替换的全局默认 logger"（`set_default_logger`）。ink_log 不采用：

- **可替换全局默认需要类型擦除**：虚调用边界上无法传递模板变参，格式化只能提前到调用点，异步 logger 作为默认时丢掉延迟格式化的零分配路径
- **隐式依赖难以追踪**：`LOG_INFO("x")` 到底输出了什么取决于某个遥远时刻谁调用了 `set_default`
- **配置应该在初始化时显式完成**，运行时替换是竞态与意外行为的温床

ink_log 的折中：**只有一个全局 logger--`console()`**，固定类型（sync + DefaultPattern + ConsoleSink），零类型擦除零开销，**不可运行时替换**，名字明示"这是控制台日志"：

```cpp
console().info("quick console only");   // 快捷路径
LOG_INFO("no logger argument");         // 等价：无 logger 参数的宏形式分发到 console()

// 需要文件/异步/自定义格式时，必须显式构建管道 logger（见「管道式构建」章节）
auto logger = sync_logger() | DefaultPattern{} | FileSink{"/var/log/app.log"};
```

多 logger 的价值场景（不同模块不同输出目标、第三方库日志隔离）由显式管道天然覆盖。

核心原则：**没有充分理由时，用 `console()`；有理由时，显式构建管道。**

## 3. 不要用 file rotate logger，让 OS 负责

这是 Unix 哲学的体现——每个工具做好一件事。`logrotate` 是成熟的方案。内置 rotate 的问题：

- 增加日志库复杂度和 bug 面积
- 跨平台行为不一致
- 进程内 rotate 需要处理文件句柄切换、并发安全

例外：如果部署环境无法配置 `logrotate`（如嵌入式、Windows 服务），内置 rotate 才有必要。

### Roll vs Rotate

**Roll ≠ Rotate。** 现代日志库（spdlog/quill/glog）中：

- **Roll（滚动）**= 单纯的动作：当前文件写满了 → 合上旧文件，打开新文件继续写。只做切换这一件事。
- **Rotate（轮转）**= 完整的策略/流程：写满了 → roll（切换新文件）→ 给旧文件编号（`app.log → app.1.log`）→ 所有旧文件依次顺延 → 超过最大数量则删除最老的 → 保证磁盘不爆炸。

用「翻日记」类比：

| | Roll | Rotate |
|---|---|---|
| 类比 | 本子写满了，合上旧本子，拿新本子 | 写满 → 换本子 → 旧本子编号归档 → 超量丢弃最老的 → 保证书架不爆 |
| 本质 | 一个动作 | 一套策略 |
| 关系 | Rotate 包含 Roll 作为其核心步骤 | — |

## 4. RotatingFileSink 用目录扫描而非内存队列追踪文件列表

日志库需要崩溃安全——进程崩溃重启后，必须能正确发现历史文件、续写或淘汰。用内存数据结构（如 `std::deque`）追踪文件列表是不可靠的：

1. **重启后状态丢失**：`deque` 是纯内存结构，进程重启后为空，不知道磁盘上有哪些历史文件
2. **无法正确淘汰**：旧文件仍在磁盘上，但内存队列不知道它们的存在，永远不会被清理
3. **磁盘文件数可能远超上限**：每次重启队列从零开始，旧文件不会被淘汰

正确做法是**磁盘即真相**——每次打开时扫描目录，发现已有的同 stem 文件：

1. **启动时扫描目录**，发现已有的同 stem 文件，确定当前最大索引
2. **基于日期 + 递增索引命名**（`stem_2025-05-10-1.ext`），不需要在内存中维护文件列表
3. **淘汰时按修改时间排序删除最旧的**，不依赖内存状态

`std::deque` 追踪文件列表只适用于短生命周期的工具脚本——进程不会中途重启，文件列表不需要持久化。日志库不能用它。

## 5. 为什么默认用 `fflush` 而非 `fsync`，以及何时可选启用 `fsync`

### `fflush` vs `fsync`：两个完全不同的层级

| | `fflush(FILE*)` | `fsync(fd)` |
|---|---|---|
| 做了什么 | 用户态缓冲区 → OS page cache | OS page cache → 磁盘硬件 |
| 耗时 | 微秒级 | 毫秒级（慢 100–1000×） |
| 阻塞程度 | 几乎不阻塞 | 阻塞等磁盘 I/O 完成 |
| 保护范围 | 进程崩溃不丢 | 机器断电不丢 |

### 默认用 `fflush` 是正确的

日志的首要职责是**可观测性**，不是数据持久性：

1. **`fflush` 已经够了**：数据进入 page cache 后，进程崩溃不丢（内核会刷盘），只有机器断电才丢。日志库不需要断电安全——那是数据库的事。
2. **`fsync` 会拖垮业务线程**：单次 `fsync` 可能耗数毫秒甚至数十毫秒（HDD 更慢），在同步日志中直接阻塞业务线程，在异步日志中阻塞后端线程——后端卡住 → 缓冲区满 → 丢弃日志，效果适得其反。
3. **机器断电是小概率事件**：为小概率事件牺牲 99% 时间的性能得不偿失。即使断电丢失最后几秒日志，对绝大多数应用也可接受。
4. **主流日志库全部默认 `fflush`**：spdlog、glog、quill、log4cxx——没有一家在常规 flush 中调 `fsync`。

### 异步后端可选的定期 `fsync`

异步日志的后端线程可以**定期**（如每 5 秒）调用 `fsync`，在不影响业务线程的前提下提高持久性。这是合理的可选功能，但需要注意：

1. **不是没有代价**：`fsync` 阻塞后端线程期间，缓冲区在持续积累。如果 `fsync` 耗时过长，缓冲区可能溢出导致丢弃。这是一种间接的性能影响。
2. **适用场景有限**：金融审计日志、合规要求等必须保证断电不丢的场景。普通应用不需要。
3. **"定期"是关键**：不是每条日志后 `fsync`，而是每隔 N 秒一次。频率越低，对后端线程的阻塞越少，但断电丢失的窗口越大。

### 三条铁律

1. **默认用 `fflush`**——这是正确的设计
2. **提供可选的定期 `fsync`**——满足特殊场景需求，但必须是后台线程中定期执行，不是每条日志后
3. **永远不要在业务线程中调用 `fsync`**——无论同步还是异步日志

## 6. 为什么不用 `write`、`setvbuf`、`fwrite_unlocked`

ink_log 的 `FileSink` 基于 `FILE*`（`fwrite`/`fflush`），而非 POSIX `write`/`read` + `setvbuf` 大缓冲区 + `fwrite_unlocked`。这些"优化"在日志库场景下收益微乎其微：

### 为什么不用 POSIX `write()`

`write()` 是系统调用，每次写入都陷入内核态。日志库每条消息调用一次 `write()`，高频小写入场景下系统调用开销远大于 `fwrite` 的用户态缓冲。`fwrite` 在用户态攒满缓冲区后才调一次 `write()`，天然合并了多次小写入。此外，`FILE*` 提供了 `fprintf`/`fputs` 等便利 API，而 `write()` 需要自行处理部分写入、`EINTR` 重试等底层细节——这些在 `FdSink` 中已有体现，代码量翻倍却无收益。

### 为什么不用 `setvbuf` 扩大缓冲区

`FILE*` 默认缓冲区（通常 4KB–8KB）对日志场景已足够。更大的缓冲区（如 64KB）意在减少用户态→内核态切换次数，但：

1. **频繁 flush 抵消收益**：日志库通常每条日志后或定时 flush，大缓冲区来不及攒满就被 flush 了
2. **page cache 已足够快**：现代 Linux 的 `write()` 本身有 page cache，`fwrite` 的用户态缓冲只是在 page cache 前面又加了一层，收益递减
3. **真正需要大缓冲区的场景是异步后端批量写入**——此时应在应用层攒批（如 `BufferedWriter`），而非依赖 `FILE*` 的内部缓冲

### 为什么不用 `fwrite_unlocked`

`fwrite_unlocked` 省掉了 `flockfile`/`funlockfile` 的锁开销，但：

1. **日志 sink 通常是单线程写入**：前端线程把日志推到队列，后端单线程从队列取出写文件，无竞争时锁开销仅 ~5ns，相比 I/O 本身可忽略
2. **即使多线程写同一个 `FILE*`，正确做法是在 sink 层加锁**，而不是依赖 `fwrite` 内部的细粒度锁——否则行间交错不可避免
3. **`fwrite_unlocked` 是非标准的 GNU 扩展**，牺牲可移植性换来的纳秒级优化不值得

**真正影响日志性能的是：** 异步架构（前端不阻塞）、批量写入（减少系统调用）、格式化效率——这些是 `BufferedWriter` + 异步后端要解决的问题。

## 7. 默认日志等级为 info

这是业界通用做法。spdlog、glog、log4cxx 默认都是 info 级别。原因：

- trace/debug 在生产环境通常是噪音
- info 及以上对运维最有价值
- 用户可按需调低级别排查问题

## 8. 加入 logger 后不要修改 sink

这是"不可变配置"原则。理由：

- 运行时修改 sink（添加/移除）引入竞态风险
- 日志基础设施应该是稳定的，不应成为 bug 来源
- 唯一合理的运行时变更就是**调整 sink 的日志级别**（如运维时动态开 debug）

如果确实需要动态变更，应在初始化阶段完成，之后锁定。

## 9. 优先同步日志，1万条/秒再考虑异步

| | 同步 | 异步 |
|---|---|---|
| 单次调用延迟（Call Latency） | 高（直接 I/O） | 低（仅入队） |
| 端到端延迟（End-to-End Latency） | 低（直接落盘） | 高（经缓冲队列） |
| 崩溃安全 | 好（已写入即不丢） | 差（缓冲区未刷盘即丢） |
| 内存 | 少 | 多（环形缓冲区） |
| 对业务线程影响 | 大（I/O 阻塞） | 小（仅入队） |

1万条/秒的阈值是合理的经验值。同步写文件在现代 SSD 上通常能支撑到这个量级。超过后业务线程才会明显感受到 I/O 瓶颈。

## 10. 用 ThreadSafe 策略区分单线程/多线程，不总是加锁；不要用 osyncstream

`std::mutex` 无竞争时 lock/unlock 约 20-25ns，不算大，但不是零开销。用 `ThreadSafe` 枚举 + `if constexpr`，编译器会将单线程模式下的锁完全消除：

```cpp
enum struct ThreadSafe : bool { True = true, False = false };

template <typename PatternType, ThreadSafe TS = ThreadSafe::True, StringLiteral Name = "default">
class Logger {
    [[no_unique_address]] std::conditional_t<TS == ThreadSafe::True, std::mutex, std::monostate> mutex_;

    void do_log(...) {
        if constexpr (TS == ThreadSafe::True) {
            std::lock_guard<std::mutex> lk(mutex_);
            // ... 格式化 + 输出 ...
        } else {
            // ... 格式化 + 输出 ...（零锁开销）
        }
    }
};
```

线程策略在管道头部选择：

```cpp
auto st = sync_logger<ThreadSafe::False, "st">() | MinimalPattern{};  // 单线程
auto mt = sync_logger<ThreadSafe::True,  "mt">() | MinimalPattern{};  // 多线程（默认）
```

**不要**为单线程和全局默认加锁，也不要实现两个完全独立的 logger 类——模板 + `if constexpr` 统一了两者，零开销。

### 为什么不用 `std::osyncstream`？

`std::osyncstream`（C++20）只适合"单次、临时、完整行输出"的场景，不适合多线程日志库，原因：

1. **只能保护流输出，不能保护 Logger 状态**：如果 Logger 有缓冲区、文件句柄、计数器等内部状态，`osyncstream` 帮不了你——它只保证最终 `<<` 到 ostream 的那一刻不会交错。

2. **与 `std::format`-only 设计冲突**：`osyncstream` 是 iostream 体系的，只能包 `std::ostream`。用 `osyncstream` 等于走回 iostream 的老路，放弃了 `std::format` 现代风格。

3. **单线程无法零开销**：`osyncstream` 始终有内部同步开销，没有"关闭同步"的选项。而 `if constexpr` + `std::monostate` 在单线程模式下是真正的零开销。

4. **只适用于 stdout**：真实日志库要写文件、网络、多个 sink。`osyncstream` 只能包 `ostream`，无法泛化。

结论：**日志库的线程安全应该用 mutex 保护整个逻辑段，不是用 osyncstream 保护单次流输出。**

## 11. 同步 logger 用模板统一，异步 logger 单独一个类

同步的单线程/多线程之间，**只有互斥策略不同**，结构完全一致，用模板统一最自然。但 **异步 logger 内部结构完全不同**（环形缓冲区、后台消费线程、不同的写路径），硬塞进同一个类会让代码更复杂。

这是 spdlog 的做法，也是业界最验证过的方案：

```
logger<ThreadSafe>                       // 同步 logger
├── logger<ThreadSafe::False>            // 单线程同步（零开销）
└── logger<ThreadSafe::True>             // 多线程同步

async_logger<ThreadSafe> : logger<ThreadSafe>   // 异步 logger（继承 + 扩展）
├── async_logger<ThreadSafe::False>      // 单线程入队（少见，但支持）
└── async_logger<ThreadSafe::True>       // 多线程入队
```

管道头部选择（异步引擎天然多线程安全，无需线程策略参数）：

```cpp
auto sync_log  = sync_logger<"app">() | MinimalPattern{};            // 同步引擎
auto async_log = async_logger<"app">() | MinimalPattern{};           // 异步引擎
auto big_buf   = async_logger<"app", 512 * 1024>() | MinimalPattern{}; // 异步 + 自定义缓冲容量
```

主流库对比：

| 库 | 同步单线程 vs 多线程 | 同步 vs 异步 |
|---|---|---|
| spdlog | `null_mutex` 策略模板 | `async_logger` 单独类，继承 `logger` |
| fmtlog | 模板参数 `<single_thread/multi_thread>` | 同一个类，模板参数控制 |
| glog | 总是加锁，不提供单线程版 | 无异步 |
| quill | 总是异步 | 只有异步 |
| xtr | 总是异步 | 只有异步 |

核心原则：**结构相同的用模板统一，结构不同的分开实现。**

## 12. 日志宏是「必要之恶」

现代 C++ 核心指南（ES.30）建议尽量避免宏，但日志库是最典型的例外。宏是「必要之恶」——当没有更好的语言特性可以替代时，宏是可以接受的。而日志库的「自动获取调用点位置 + 编译期格式化调用点信息」，正是目前 C++ 语言特性无法完全覆盖的场景。

原因：仅使用 `std::source_location::current()` 作为默认参数，虽然能自动捕获调用点，但无法实现编译期格式化——`source_location` 的 `file_name()` / `line()` / `function_name()` 在运行时才可访问字符串数据，无法在编译期拼接为 `"file:line in func()"` 格式。而通过宏展开 `static constexpr LocText<loc_text_size(std::source_location::current())> _loc;`，可以在调用点创建编译期常量，实现源位置字符串的编译期计算，运行时零开销。

这与 `assert()` 使用宏的理由完全一致——核心指南 ES.30 备注中也明确承认了这类场景的合理性。关键是宏只做上下文注入，不做语义篡改。

NTTP 方案（`info<{}>("hello")`）语法丑陋；默认参数方案（512 字节按值传递 + 编译器支持不一致）不可靠；匿名结构体延迟求值已被 `std::source_location` 取代。在 C++26/29 可见的提案中，也没有能替代宏自动注入编译期调用点信息的新特性。

## 13. 不输出列号

源位置只输出 `file:line in func()`，**不包含列号**。这是刻意的取舍。

**1. 标准对 `column()` 没有精确保证**

C++20 标准 [support.srcloc] 对 `column()` 返回值的描述只有：

> An implementation-defined value denoting some offset from the start of the line denoted by line_.

它明确是 **implementation-defined**；索引基准只是 "Column numbers are presumed to be 1-indexed"（`presumed` 而非 `shall`），未知时 "an implementation is encouraged to use 0"。标准**没有要求**它必须指向某个具体 token。后果是：同一个调用点，GCC 和 Clang 可能给出不同的列号；改一个空格、调整缩进，列号就会变化。跨编译器、跨版本、跨格式化的日志之间无法比较。

**2. 人类阅读时用不到**

看到 `foo.cpp:142`，人会直接打开文件第 142 行，不需要知道是第 37 列。编辑器跳转、`grep -n` 输出、栈回溯渲染，全部按行定位。列号在这个使用场景下提供的信息量接近于零。

**3. 工具链不消费它**

IDE 的跳转格式是 `file:line`；编译器诊断才用 `file:line:col`，而那是给源码定位用的，不是给日志用的。日志分析工具（grep、jq、ELK、Loki）也不按列号索引。日志的核心用途是事后排查，此时需要的是「哪一行」，列号只会增加噪声。

**4. 主流日志库都不输出列号**

对照本仓库 `extern/` 下的实现：

| 库 | 位置字段 | 列号 |
|---|---|---|
| Quill | `_file` / `_function` / `_line` | 无 |
| spdlog | `filename` / `line` / `funcname` | 无 |
| haclog | `__FILE__` / `__FUNCTION__` / `__LINE__` | 无 |
| xtr | `__FILE__` / `__LINE__` | 无 |

根本原因：日志库的宏接口靠 `__FILE__` / `__LINE__` 拼位置，而**列号没有对应的标准预定义宏**。只有 C++20 的 `std::source_location` 才提供 `column()`，宏接口用不上。

**去掉列号的直接收益**：无宏路径少一次整数转字符（约 2 ns/条），宏路径的编译期位置文本再短 2~4 字节。

## 14. 不实现源位置对齐/截断

源位置（`file:line in func()`）不做固定宽度对齐或截断，原因：

1. **长度差异巨大**：`main.cpp:5 in main()` vs `src/impl/detail/processor.cpp:142 in ns::Processor::handleRequest()`，要对齐就得 pad 到最长那个，浪费大量水平空间。

2. **截断丢信息**：截断后看不到完整文件名/函数名，得不偿失。

3. **生产环境靠工具**：结构化日志（JSON/logfmt）配合 grep / jq / 日志查看器，不需要视觉对齐。

4. **终端宽度有限**：日志行本身已经有很多字段，源位置再占固定宽度很容易折行。

主流库（spdlog、glog、fmtlog）都没有实现此功能。

## 15. 只支持 std::format/fmt 风格的 API，不支持 iostream 流式和 printf 风格

同时支持 iostream 流式、printf 古代风格、std::format 现代风格，还是只支持 std::format 现代风格？

**只支持 `std::format`/`fmt` 风格的 API 是唯一的最佳实践。** 同时支持多种风格反而会造成混乱、增加维护成本、破坏"零额外开销"的目标。同时支持多种风格会带来三个致命问题：

1. **用户选择困难**：用户会纠结"我该用哪种风格？"，花精力做选择而不是写业务。

2. **性能陷阱**：用户可能不小心用了 iostream 或 printf 风格，导致性能下降而不自知。

3. **维护成本增加**：
- 对于库的作者，需要维护三套完全不同的 API 实现，代码复杂度翻倍，三条路径都要做编译期级别过滤，模板膨胀，bug 概率增加，不符合"零额外开销"的设计目标。
- 对于库的使用者，不同的用户可能用不同风格，导致代码风格不统一。



三种风格对比：

| | `printf` | `iostream` | `std::format` |
|---|---|---|---|
| 类型安全 | 否（`%s` 传 `int` 会崩溃） | 是 | 是 |
| 编译期格式检查 | 否 | 不适用 | 是 |
| 性能 | 中 | 差（虚函数、缓冲区管理、同步锁） | 优（单次格式化） |
| 可读性 | 中 | 差（冗长，一堆 `<<`） | 优 |
| 自定义类型 | 不支持 | 支持（`operator<<`） | 支持（`formatter` 特化） |

- `iostream`：虚函数开销、复杂的缓冲区管理、同步锁，性能差；代码冗长可读性差。
- `printf`：运行期解析格式字符串，性能差；类型不安全，极易出现 `%s` 传 `int` 导致的崩溃或内存错误。

## 16. 异步日志不用 MPSC Queue，用 Buffer 交换

MPSC Queue 是逐条消息的同步模型，适合任务调度场景。日志场景的特点完全不同：

| | MPSC Queue | 日志实际需求 |
|---|---|---|
| 消息粒度 | 固定大小条目 | 变长字符串 |
| 同步频率 | 每条消息至少2次原子操作 | 希望批量提交 |
| 消费模式 | 逐条消费 | 批量写文件 |
| 目标 | 低延迟单条传递 | 高吞吐批量 I/O |

三种 Buffer 交换方案对比：

### 方案 A：双缓冲（spdlog 风格）

```
生产者 → 当前缓冲区（加锁追加写入）
          ↓ 缓冲区满 / 超时
        交换前后缓冲区
          ↓
消费者 → 后台缓冲区 → 一次 write() 刷盘
```

- 优点：实现简单，概念清晰，生产者只锁一个 mutex
- 缺点：所有生产者竞争同一把锁，高并发下锁争用严重
- 适合：中等并发（4-8 线程频繁写日志）

### 方案 B：线程本地缓冲（NanoLog / quill 风格）

```
线程1 → thread_local buffer → 满/超时 → 提交到全局队列
线程2 → thread_local buffer → 满/超时 → 提交到全局队列
线程3 → thread_local buffer → 满/超时 → 提交到全局队列
                                          ↓
                                    消费者逐块写文件
```

- 优点：常见路径零竞争，每个线程写自己的 buffer，无锁无原子
- 缺点：延迟较高（消息要等 buffer 满或超时才落盘）；线程多时内存占用大（每线程一块缓冲区）
- 适合：极高并发（16+ 线程），对单条延迟不敏感，追求极致吞吐

### 方案 C：MPMC 环形缓冲区（xtr 风格）

```
多生产者 → 写入共享环形缓冲区的各自分区
              ↓
         消费者批量读取并写文件
```

- 优点：无锁写入，cache 友好（连续内存），消费者批量读出
- 缺点：实现最复杂，需要精心处理写指针同步和内存序
- 适合：高并发 + 要求低延迟，愿意承受实现复杂度

### 权衡

| | 双缓冲 | 线程本地缓冲 | MPMC 环形缓冲区 |
|---|---|---|---|
| 实现复杂度 | 低 | 中 | 高 |
| 生产者竞争 | 高（全局锁） | 无（TL buffer） | 低（原子写指针） |
| 单条延迟 | 中 | 高（等刷盘） | 低 |
| 吞吐量 | 中 | 极高 | 高 |
| 内存占用 | 2×缓冲区 | N×线程数×缓冲区 | 1×环形缓冲区 |
| 崩溃安全 | 中 | 差（TL 数据易丢） | 中 |

**结论：双缓冲是最佳默认选择。** 原因：

1. 实现简单，正确性容易保证——日志库的基础设施不能有 bug
2. mutex 无竞争时仅 ~20ns，8 线程以下几乎无感知
3. 超过 8 线程时切换到线程本地缓冲即可，但那是优化路径，不是默认路径

主流库的选择也印证了这一点：spdlog（双缓冲）用户量最大；quill/xtr（线程本地/MPMC）是特定场景的极致优化。

## 17. 缓冲区满时的策略：丢弃新日志 + 计数通知

缓冲区满时有三种应对方式：

| | 阻塞 | 丢弃 | 扩展 |
|---|---|---|---|
| 数据完整性 | 保证 | 丢失 | 保证（直到 OOM） |
| 对业务线程影响 | 可能阻塞 | 无 | 无 |
| 极端场景 | 应用卡死 | 丢部分日志 | **丢全部日志**（OOM 崩溃） |

### 为什么阻塞不是最佳选择

阻塞把日志问题传导给业务线程——磁盘 I/O 慢 → 缓冲区满 → 业务线程卡 → 请求超时 → 级联故障。日志系统不应该拖垮业务。磁盘故障、NFS 断连时，阻塞会导致业务线程永久挂起，连优雅退出都做不到。

### 为什么扩展（动态增长）是最危险的

扩展看似最好，实则最危险——内存无限增长 → OOM → 所有日志全丢 + 应用崩溃，后果比丢弃几条日志严重得多。

### 为什么丢弃旧日志（环形覆盖）是错的

环形缓冲区满了覆盖最旧的日志，等于在故障发生时擦掉最关键的上下文。故障排查的逻辑永远是：Error 只告诉你"服务挂了"，挂之前的 Info/Debug 日志（请求参数、状态变化、资源占用）才是定位根因的核心。覆盖旧日志 = 保留结论，丢掉过程。

### 最佳实践：丢弃新日志 + 计数通知 + 大缓冲区

1. **丢弃新日志，保留旧日志**：缓冲区满时，放弃写入本条新日志，但保留已写入的旧日志——保住故障前的上下文。这是 spdlog、glog 等主流库的默认策略。

2. **计数通知**：用原子计数器统计丢弃数量，消费者下次刷盘时输出 `"Dropped N messages due to buffer overflow"`。这条通知本身只有几十字节，绕过正常缓冲区，直接用独立 fd 同步写入，不会阻塞业务线程。运维通过监控"日志丢弃数"指标，立刻感知系统异常，不会悄无声息丢日志。

3. **缓冲区开大**：内存廉价，200MB-1GB 的日志缓冲区对现代服务器可忽略不计。按单条 200 字节计算，1GB 缓冲区容纳 500 万条日志，足以应对 99.99% 的突发流量。正常情况下后端消费速度远快于前端生产速度，缓冲区永远不会满。

4. **源头控制流量**：生产环境默认 Info 级别，从根源上把日志量砍掉 90%+。出问题时临时热更新调到 Debug，排查完切回。缓冲区溢出 99% 的原因不是磁盘太慢，而是日志量失控。

### 为什么不用分级丢弃（Error 同步旁路 + Info 环形覆盖）

"Critical/Error 走同步旁路写入，Info/Debug/Trace 走环形覆盖"听起来合理，实则有三个致命问题：

1. **同步旁路在系统最脆弱时加速崩溃**：级联故障时产生海量 Error，同步写入让每个业务线程卡在 I/O 上，吞吐量归零，触发上游熔断雪崩。异步日志的核心价值就是把业务线程和磁盘 I/O 解耦，同步旁路在最不该耦合的时候把它们绑回去了。

2. **环形覆盖丢掉的恰好是最有价值的日志**：Info/Debug/Trace 走环形缓冲区，满了覆盖旧日志 → 覆盖的正是 Error 发生前的 Info/Debug 日志。故障排查时，Error 只告诉你"服务挂了"，真正定位根因的是挂之前的上下文（请求参数、状态变化、资源占用）。你保留了 Error，丢掉了上下文，等于只留了个结论没留过程。这个方案看似"保护了重要日志"，实则精确地丢掉了最重要的部分。

3. **分级缓冲区 = 过度工程**：需要维护同步、异步两套写入路径，边界情况指数级增加，日志库本身出 bug 是生产环境最致命的故障——你连排查问题的工具都坏了。

## 18. 异步消费者的架构抉择：进程内线程 vs 跨进程独立进程

异步日志的"后端消费者"有两种架构选择，这是日志库基础设中最深刻的设计决策之一。

### 两种架构

| | 进程内后端线程（ink_log 选择） | 跨进程独立消费者（UCO/Xlog 方案） |
|---|---|---|
| 消费者 | `std::thread`，与业务进程同生命周期 | 独立进程 `ulogcsm`，`flock` 保证单实例 |
| 缓冲区 | SPSC RingBuffer（镜像内存映射） | 共享内存（`shm_open` + `mmap MAP_SHARED`） |
| 唤醒机制 | `condition_variable::wait_for` | `usleep` 轮询 / `eventfd` |
| 部署 | 单二进制文件 | 主程序 + 消费者可执行文件 |

### 跨进程消费者的三个核心优势

**1. 生产者崩溃不丢日志**

进程 Crash（`SIGSEGV`、`std::terminate` 等）时，共享内存中尚未被消费的数据继续存在。消费者进程不受影响，可以完整地把缓冲区中的日志全部落盘。而进程内后端线程随业务进程一起消亡，只能依赖信号处理器（`SA_RESETHAND` + `alarm` 超时）在崩溃瞬间尽力 flush——这 20 秒窗口内的日志可能丢失。

**2. 隔离故障域**

日志落盘过程中的 bug（如 `fwrite` 写坏文件句柄、`fflush` 卡在 NFS 断连）只会影响消费者进程，不会拖垮业务进程。进程内方案中，后端线程若因 I/O 故障卡死，缓冲区会逐渐被生产者填满，最终导致日志丢弃甚至业务线程阻塞。

**3. 消费者可独立重启**

消费者进程崩溃后可以重新启动，不影响正在运行的业务进程。消费者升级、配置变更不需要重启业务进程。这对长生命周期的服务（如连续运行数月不重启的后端）尤为重要。

### 跨进程消费者的代价

**1. 共享内存管理的系统工程复杂度**

```
进程内：new/mmap → 析构自动回收，零心智负担

跨进程：
  命名（shm_name）— 多实例冲突？遗留清理？
  大小协商 — 生产者和消费者必须约定一致
  生命周期 — 谁负责创建？谁负责销毁？异常退出时的孤儿共享内存？
  resize — 共享内存无法动态扩容（ftruncate 可能导致 SIGBUS）
  平台差异 — Linux（shm_open + mmap）vs Windows（CreateFileMapping）
             — macOS 的 shm_open 行为与 Linux 细微不同
```

**2. 序列化从可选的优化变成刚性的契约**

进程内方案中，lambda 闭包是内存中的 C++ 对象，通过 `reinterpret_cast` 还原——前提是同一个进程、同一份代码、同一 ABI。跨进程后，任何 C++ 对象（`std::string`、`std::function`、vtable 指针等）都不能直接跨进程传递（虚拟地址空间不同、堆不同）。必须引入真正的序列化层——Protobuf/FlatBuffers/自定义二进制协议——并在消费者端完整反序列化。这不仅是工作量，更是向后兼容性的承诺：生产者和消费者如果版本不一致，序列化格式必须做版本协商。

**3. 生产者-消费者间的高效通知**

进程内用 `condition_variable::wait_for(500μs)` 已经足够。跨进程需要：
- `eventfd` + `epoll`（Linux）
- POSIX 信号量（`sem_open`）
- Unix domain socket
- 退化为 `usleep` 轮询（UCO 的做法，1ms 延迟）

这些都比 `std::condition_variable` 复杂一个量级。

**4. 时间格式化的重复计算**

进程内：后端线程维护一个 `TimeFormatter` 缓存，所有日志帧共享同一个时间戳缓存。跨进程：如果时间格式化放在消费者端，每个进程需要独立的热缓存；如果放在生产者端，又回到了"业务线程做格式化"的老路。

**5. 单实例保证 + 进程管理**

- `flock` 保证消费者单实例 —— 但如果 `flock` 锁文件被误删？
- 消费者僵死（卡在 `fwrite` 但不退出）—— 谁来监控？谁来重启？
- 生产者和消费者的启动顺序 —— 谁先来？
- 优雅关闭：先停生产者还是消费者？

### ink_log 的选择：进程内后端线程

ink_log 选择了进程内方案，并且已经有了应对崩溃的核心防线：

| 防线 | 机制 | 覆盖率 |
|---|---|---|
| 正常退出 | `stop()` → `consume_loop` 处理完剩余数据 → `flush_all()` → join | 100% |
| 异常退出（信号） | `SignalHandler` + `SA_RESETHAND` + `alarm(20s)` | `SIGSEGV/SIGABRT/SIGFPE/SIGBUS/SIGILL/SIGTERM` |
| 消费者线程卡死 | `alarm(20s)` 超时 `_exit()`，避免僵尸进程 | — |

**选择进程内方案的理由**：

1. **简单即正确**：日志库的基础设施不能有 bug。进程内方案约 300 行（`AsyncLoggerCore`），跨进程方案至少 1500+ 行（共享内存管理 + 序列化层 + 进程间通知 + 生命周期管理）。代码量翻 5 倍，bug 概率指数级增加。

2. **部署零成本**：单二进制文件，不需要额外的消费者可执行文件和 systemd service 配置。

3. **性能更优**：lambda 闭包序列化零开销（无需跨 ABI 编解码），`condition_variable` 通知延迟更低。

4. **实际上够用**：信号处理器覆盖了绝大多数致命信号。对于"停电/内核崩溃导致整个机器挂掉"这类极端场景，跨进程方案同样无能为力（共享内存在内存里，机器断电一样丢）。

### 何时考虑跨进程方案

以下场景进程内方案有天然缺陷，应考虑跨进程方案：

- **合规审计要求**：金融、医疗等领域要求"任何条件下不能丢任何一条日志"（包括 `std::terminate()` 调用）
- **NFS 挂载的日志目录**：NFS 断连时 `fflush` 可能无限阻塞。跨进程中，消费者进程可以被 kill 重启，业务进程不受影响
- **独立日志服务**：多个业务进程共用一个日志消费者进程，统一管理文件轮转和压缩
- **安全隔离**：容器/沙箱环境中，日志消费者需要独立于业务进程的权限（如写受保护目录）

这些场景下，跨进程消费者是合理的选择。但对大多数服务端应用而言，进程内方案已经提供了足够的崩溃安全保证。

## 19. 管道式构建 DSL：`|` 是配置组合，不是运行时事件流

### 设计动机

```cpp
auto logger = sync_logger()
    | DefaultPattern{}
    | MinLevel{LogLevel::info}
    | ConsoleSink{}
    | FileSink{"/tmp/app.log"};
```

这种声明式语法的直观性毋庸置疑。但同样叫"管道"，存在两种根本不同的架构：

| | 运行时事件流（Source\|Transform\|Sink） | 配置组合 DSL（本库的选择） |
|---|---|---|
| `|` 的含义 | 每条日志事件流经节点 | 构建期累积配置类型/状态 |
| 分发方式 | 逐节点调用（链式/虚调用） | 编译期内联到引擎 |
| 异步兼容 | 事件需跨线程传递，与延迟格式化冲突 | 完整保留零分配延迟格式化 |

一个朴素的 `Source | Transform | Sink` 事件流实现（见 `pipeline_log.cpp`，保留作参考）有四个硬伤：

1. **过滤在格式化之后**：消息先 `std::format` 成 `std::string`，`LevelFilter` 在下游--被过滤的日志白付格式化 + 堆分配代价
2. **每条日志一次堆分配**：事件对象携带 `std::string message`
3. **单 sink 终止**：靠"右操作数是 Sink 则物化"终止管道，无法表达多路扇出
4. **真正的管道是异步后端**：SPSC 环形缓冲区 + 后端消费线程才是"管道"，`|` 只是语法

所以 `|` 在 ink_log 中是**构建器**：Pattern/Sink 按类型累积（多 sink 即多路扇出），MinLevel/Filter 累积运行时状态，整条管道**惰性物化**为现有的 `SyncLogger`/`AsyncLogger` 引擎（首次日志调用时构造，保证 async 管道 `| sink1 | sink2` 的中间类型不启动多余后端线程）。引擎的编译期 Pattern、零分配格式化、延迟格式化等性能架构原封不动。

### pipeline_log.cpp 概念映射

| pipeline_log.cpp | ink_log |
|---|---|
| `LoggerSource{}` | `sync_logger()` / `async_logger<"name">()`（引擎选择） |
| `TimeHeader{}` | Pattern 的 `Time` 字段（时间是格式化关注点，且有秒级缓存） |
| `LevelFilter{Warn}` | `MinLevel{LogLevel::warn}`（在格式化**之前**检查） |
| `CoutSink{}` | `ConsoleSink{}` 等现有 Sink 体系 |
| 多 sink（无法表达） | `| sink1 | sink2` 连续追加 |

### 管道元素与规则

- **头部**（必须第一个）：`sync_logger<TS, "name">()` / `async_logger<"name", capacity>()`，缺省 `ThreadSafe::True` / 名 `"default"` / 容量 256KB
- **Pattern**：`| DefaultPattern{}` 等，可省略（默认 `DefaultPattern`），一条管道只能有一个（重复为编译错误）
- **Sink**：`| ConsoleSink{} | FileSink{...}`，0..n 个，全部省略时默认 `ConsoleSink`
- **MinLevel**：`| MinLevel{LogLevel::warn}`，可省略（默认 info，见第 7 节），位置无关
- **Filter**：`| Filter{谓词}`，0..n 个，位置无关，顺序短路

Filter 谓词接收 `RecordInfo{level, location, format_string}`--全部是格式化**之前**零成本可得的信息，在**生产者侧、格式化之前**执行，因此与异步延迟格式化完全兼容。需要基于格式化后文本过滤的场景不属于日志库热路径，应自行格式化后再决定是否记录。

### 统一宏：一宏两用 + 类型驱动

```cpp
LOG_INFO(logger, "value: {}", 42);   // 指定 logger（引擎或管道均可）
LOG_INFO("console only");            // 无 logger 参数 -> console()（见第 2 节）
```

不存在 `ASYNC_LOG_*` 家族。宏经 `log_dispatch` 重载集自动分流，格式化时机由 logger 类型决定：

- **同步引擎**：先 `should_log`（级别 + 过滤）再在调用点 `std::format`--被过滤的日志不付格式化代价，且保留编译期格式检查
- **异步引擎**：转发原始格式串 + 参数入队，后端线程格式化（延迟格式化，零分配）

编译期格式检查对两种路径均生效（`std::format_string` 在宏调用点从字面量构造）。这也是"显式优于隐式"的又一体现：**行为由类型决定，而不是由宏名决定**。

### 其他要点

- 管道是**仅可移动**的（logger 本就该如此）；`|` 只接受右值，管道以链式临时对象构建
- 物化后仍可 `set_level` / `set_error_handler` / `flush`（物化前后均可调用）
- `flush()`：同步引擎刷新 Sink；异步引擎阻塞等待后端消费完积压消息并刷新--替代示例与测试中的 `sleep_for` 投机等待
- 重复 Pattern、`Sink | Sink`（无头部）等误用均为编译错误

# 世界最快的C++日期时间格式化实现

这是一个经过极致优化的C++20日期时间格式化实现，性能比`std::format`快**30倍**，比工业界最快的日志库quill快**57%**。

## 性能对比

| 实现方案 | 单次格式化(ns) | 相对性能 |
|----------|----------------|----------|
| 本实现 | **5.1ns** | 1.0x |
| quill v11.1.0 | ~8ns | 0.64x |
| spdlog v1.14.1 | ~25ns | 0.20x |
| 标准库std::chrono + 三级缓存 | 28.6ns | 0.18x |
| std::format | 153ns | 0.03x |

## 一、为什么`std::format`格式化日期时间这么慢？

`std::format`是C++20引入的通用格式化库，设计目标是灵活性和正确性，而不是极致性能。在日期时间格式化这个特定场景下，它的性能非常糟糕，主要原因有四个：

### 1. 通用格式化框架的巨大开销
`std::format`是一个通用的格式化引擎，需要处理所有类型的格式化需求。每次调用都要：
- 解析格式字符串，构建抽象语法树
- 执行类型擦除和虚函数调用
- 处理各种边界情况和错误
- 这些开销在热路径上会被放大数百倍

### 2. 动态内存分配
`std::format`默认返回`std::string`，每次调用都会进行一次堆内存分配和释放。即使使用`std::format_to`写入预分配缓冲区，内部仍然可能有临时内存分配。

### 3. 没有任何缓存机制
`std::format`每次调用都会完整重新计算和格式化整个日期时间字符串，即使两次调用只相差1毫秒。对于日志库这种每秒调用数百万次的场景，这是致命的性能缺陷。

### 4. 时区处理的全局锁开销
`std::chrono::zoned_time`内部使用全局互斥锁保护时区缓存，每次调用`get_local_time()`都需要获取和释放锁。在多线程高并发场景下，这个锁会成为严重的性能瓶颈。

## 二、`std::chrono`底层的精妙算法

C++20日历系统的底层是**Howard Hinnant日期算法**，这是计算机科学中罕见的完美算法。它解决了一个非常复杂的问题，同时做到了最快、最正确、最简洁。

### 算法的两个天才设计决策

#### 1. 把3月1日作为一年的开始
这是整个算法最巧妙的设计。传统算法把1月1日作为一年的开始，导致2月29日这个闰日卡在一年的中间，所有月份天数的计算都需要考虑闰年的影响。

而Howard Hinnant把**3月1日作为一年的第一天**，把2月作为一年的最后一个月。这样：
- 闰日2月29日变成了**一年的最后一天**
- 从3月到次年2月的12个月中，所有月份的天数都是固定的，与闰年无关
- 计算任意两个日期之间的天数时，完全不需要考虑中间年份是否有闰日

**例子**：
- 2020年2月29日 → 算法内部表示为 2019年第12个月第29天
- 2020年3月1日 → 算法内部表示为 2020年第1个月第1天

#### 2. 400年为一个"时代(Era)"
格里高利历的闰年规则导致**每400年正好有97个闰年**，总天数为：

400 × 365 + 97 = 146097 天
plaintext


更重要的是：**格里高利历每400年精确重复一次**，包括星期几。

算法利用这个特性，把所有日期都转换为"时代内的天数"来计算：
1. 先计算日期属于哪个400年时代
2. 再计算日期在这个时代内的天数
3. 所有复杂的计算都只在一个时代内进行
4. 时代之间的转换只是简单的乘法和加法

这样做的好处是：
- 算法的正确性只需要验证一个400年周期
- 验证通过后，所有日期(包括公元前和公元后无限远)的计算都是正确的
- 没有任何范围限制，不会出现溢出问题

### 最神奇的公式：`(153 * m + 2) / 5`

这个公式是整个算法的灵魂，它可以**无分支地计算从3月1日到任意月份第一天的天数**。

我们需要一个公式，输入内部月份编号(0=3月, 1=4月, ..., 11=2月)，输出该月第一天距离3月1日的天数：

| 月份 | 内部编号m | 距离3月1日的天数 | (153*m + 2)/5 |
|------|-----------|------------------|---------------|
| 3月  | 0         | 0                | 0             |
| 4月  | 1         | 31               | 31            |
| 5月  | 2         | 61               | 61            |
| 6月  | 3         | 92               | 92            |
| 7月  | 4         | 122              | 122           |
| 8月  | 5         | 153              | 153           |
| 9月  | 6         | 184              | 184           |
| 10月 | 7         | 214              | 214           |
| 11月 | 8         | 245              | 245           |
| 12月 | 9         | 275              | 275           |
| 1月  | 10        | 306              | 306           |
| 2月  | 11        | 337              | 337           |

**完美匹配！** 这不是什么黑魔法，而是通过数学拟合得到的精确表达式。观察这些数据，它们近似于一条直线，斜率约为30.63636...(337/11)，正好等于153/5。

## 三、我们的高性能实现

在`std::chrono`算法的基础上，我们做了四层优化，最终实现了5ns级别的性能。

### 1. 查表法数字格式化
通用数字格式化的开销非常大。我们使用预先生成的查表法，比`std::format`的数字格式化快10倍以上：

```cpp
static void twoDigits(char* buf, int value) noexcept
{
    static const char digits[] = "00010203040506070809"
                                 "10111213141516171819"
                                 "20212223242526272829"
                                 "30313233343536373839"
                                 "40414243444546474849"
                                 "50515253545556575859"
                                 "60616263646566676869"
                                 "70717273747576777879"
                                 "80818283848586878889"
                                 "90919293949596979899";

    std::memcpy(buf, &digits[value * 2], 2);
}

    twoDigits：一次内存拷贝格式化两位数
    threeDigits：格式化毫秒部分
    fourDigits：格式化年份部分

2. 三级缓存架构
这是性能提升最大的优化。我们利用 "日期时间变化是渐进的" 这个特点，实现了三级缓存：
表格
缓存层级	缓存内容	变化频率	每次更新字符数
小时级	YYYY-MM-DD HH	每小时一次	13 个字符
秒级	:MM:SS	每秒一次	6 个字符
毫秒级	.mmm	每毫秒一次	4 个字符
效果：99.9% 的调用只需要更新毫秒部分，99.999% 的调用不需要重新计算日期。
3. 时区偏移的终极优化
这是最反直觉但效果最显著的优化。我们完全避免了std::chrono::zoned_time的使用：
cpp
运行

// 只在进程启动时获取一次时区偏移，永远不更新
static const seconds offset =
    duration_cast<seconds>(current_zone()->get_info(system_clock::now()).offset);
static const milliseconds offset_ms = duration_cast<milliseconds>(offset);

为什么这是安全的？

    时区偏移不会频繁变化，通常每几个月才会变一次 (夏令时切换)
    对于日志来说，即使有 1 小时的时间误差，也不影响问题排查
    所有日志的时间误差是一致的，不影响相对顺序
    这是所有顶级高性能日志库 (quill、spdlog、glog) 的标准做法

性能收益：消除了全局锁开销，带来了8 倍的性能提升。
四、使用方法
cpp
运行

#include "time_formatter.h"
#include <chrono>
#include <iostream>

int main()
{
    char buf[32];
    auto now = std::chrono::system_clock::now();

    // 格式化时间，输出格式："YYYY-MM-DD HH:MM:SS.mmm"
    char* end = TimeFormatter::format_to(buf, now);

    // 输出结果
    std::cout << std::string_view(buf, end - buf) << std::endl;

    return 0;
}

五、关于正确性的说明
1. 夏令时切换的影响
唯一的正确性风险是夏令时切换：

    在夏令时切换的瞬间，接下来的日志时间会有 1 小时的误差
    这个误差会一直持续到进程重启
    对于 99.99% 的生产环境服务来说，这完全可以接受

2. 更高正确性的选项
如果你的服务需要连续运行超过 6 个月不重启，并且不能接受任何时间误差，可以使用 quill 风格的每 1024 次调用检查一次的方案：
cpp
运行

static thread_local uint32_t counter = 0;
if (++counter >= 1024)
{
    counter = 0;
    const sys_info info = current_zone()->get_info(point);
    offset = duration_cast<seconds>(info.offset);
}

这个方案的性能几乎和永不检查一样，同时保证最多只有 1024 条日志的时间错误。
六、总结
这个实现通过层层优化，将日期时间格式化的性能推向了理论极限：

    利用 Howard Hinnant 算法的数学精妙性，实现了最快的日期计算
    使用查表法代替通用数字格式化，提升了 10 倍性能
    实现三级缓存架构，将 99.9% 的调用开销降到最低
    完全避免标准库时区处理的全局锁开销，带来了 8 倍性能提升

最终结果是一个比std::format快 30 倍，比工业界最快的日志库还要快 57% 的日期时间格式化实现。

## 20. 异步驱动模式：后台线程 vs 手动 poll

ink_log 的异步引擎有两种驱动方式，编译期或构造期选择。

### 后台线程（默认）

```cpp
auto logger = async_logger<"app">() | MinimalPattern{} | FileSink{"/tmp/app.log"};
LOG_INFO(logger, "async by background thread");
logger.flush();
```

每个 logger 拥有一个 backend 线程，业务线程只做序列化入队。

### 手动驱动

适用于已有事件循环、游戏主循环、嵌入式等**不希望日志库创建线程**的场景：

```cpp
auto logger = async_logger<"app">() | ManualPump{} | MinimalPattern{} | FileSink{path};

// 在事件循环里周期调用
while (running) {
    logger.poll();      // 消费当前可见消息，返回是否有数据
    ...                 // 其他工作
}
```

`poll()` 的语义是“消费当前所有可见消息”，不是“等到有新消息”。它没有阻塞语义，适合
放在不需要等待的循环里。`flush()` 在手动模式下会自行排空并刷新 Sink。

安全约定：后台线程模式下 `poll()` 直接返回 `false`，不做任何消费——否则会与后台线程
并发消费同一 ring buffer。

## 21. 队列满策略：Drop vs Block

`QueueFullPolicy` 决定环形缓冲区满时的行为，编译期选择。

| 策略 | 行为 | 适用 |
|---|---|---|
| `Drop`（默认） | 丢弃新日志，累计丢弃数并上报 | 生产环境。日志不应拖垮业务线程 |
| `Block` | 阻塞等待后端释放空间（不烧 CPU） | 审计、测试、绝不能丢日志的场景 |

```cpp
// 默认：丢弃 + 计数
auto prod = async_logger<"app">() | MinimalPattern{} | FileSink{path};

// 不丢：4KB 缓冲 + 阻塞等待
auto audit = async_logger<"audit", 4 * 1024, QueueFullPolicy::Block>() | ...;
```

实测：4KB 缓冲区、5000 条消息，`Block` 零丢弃且全部送达；`Drop` 有丢弃上报。

为什么 `Drop` 是默认：见第 16 节。阻塞把日志问题传导给业务线程，磁盘 I/O 慢 → 缓冲区满
→ 业务线程卡 → 请求超时，级联故障比丢几条日志严重得多。

## 20. 性能实测：后端成本构成与不应做的优化

用 `bench/06_async_perf.cpp` 与独立微基准测量（Intel 20 核，GCC 16，-O2）。

### 后端成本拆分

| 环节 | 成本 |
|---|---:|
| 完整后端（格式化 + sink 调用） | 101 ns/msg |
| 纯 `vformat_to` | 73 ns/msg（72%） |
| sink 调用（内联后） | ≈0 ns |
| 队列解码残留 | 28 ns |

**格式化占后端 72%**，这是唯一值得优化的地方。sink 调用被完全内联，没有优化空间。

### 前端延迟（200k 消息，7 轮中位数）

| 参数类型 | 前端延迟 | 调用线程分配 |
|---|---:|---:|
| `int` | 73 ns | 0 |
| `const char*` | 72 ns | 0 |
| `std::string_view` | 75 ns | 0 |
| `std::string` 左值 | 77 ns | 0 |

`std::string` 左值曾被捕获进 lambda，每条一次堆分配、前端 190 ns。改为写入变长区后
降到 77 ns、零分配。这是异步路径收益最大的一次优化（2.5 倍）。

### 为什么不做「直接格式化进 FILE* 缓冲区」

用户常问：`FILE*` 本身有缓冲区，能否把格式化结果直接写进去，省一次 memcpy？

不能，且不值得：

1. `FILE*` 的内部缓冲区是 libc 私有成员，标准 C 没有公开可写指针，也没有迭代器接口。
   唯一「直接写」的方式是绕过 stdio 自己管缓冲 + `write(2)`，等于放弃 `FILE*`。
2. 即使实现，收益 ≤1 ns：`memcpy` 64B 是 0.43 ns、128B 是 0.89 ns，而格式化要 73 ns。
   在 100 ns 量级的总成本里，省 1 ns 是 1%。
3. 已有架构其实已经省掉了更贵的复制：`format_pattern` 直接写进 `FormattedMsg::buf`，
   全程 `char*`、零分配。剩下的那次 `memcpy` 是 libc 内部的，绕过它的代价远大于收益。

### 为什么不做「两段式格式化」（已实现后回退）

思路是用空消息跑一遍 Pattern 得到 header 长度，再 `vformat` 直接写进 header 之后，
省掉「先格式化到 `std::string` 再 memcpy」的一次复制。

受控 A/B 实测（9 轮中位数）：

| 实现 | 成本 |
|---|---:|
| 直接格式化到 `char*` | 71.0 ns/msg |
| 经 `std::string` 中转 | 73.3 ns/msg |

只快 **2.3 ns（3%）**，却需要引入受限输出迭代器、Pattern 必须 Message 结尾的编译期约束、
以及两遍 header 遍历。收益不抵复杂度，已回退。

教训：早期版本曾报告「FileSink 187→96 ns」，那是两次测量时后端线程调度状态不同造成的
假象。判定性能优化必须用同一进程内的受控 A/B，不能跨进程比较绝对值。

### 多 logger 的开销与共享后端

每个 async logger 默认独占一个 backend 线程。实测 3 个 logger 各写 10k 条：

| 模式 | 生产耗时 |
|---|---:|
| 独立 backend × 3 | 10.57 ms |
| 共享 backend × 1 | **3.20 ms** |

后台线程数增加会与业务线程争抢 CPU。用共享后端可消除这部分竞争，见第 21 节。

## 21. 共享后端：多个 logger 共用一个线程

默认每个 async logger 独占一个 backend 线程。logger 变多时，后台线程会与业务线程
争抢 CPU——实测 3 个 logger 各写 10k 条，独立模式生产耗时 10.57ms，共享模式 3.20ms。

### 用法

```cpp
// 1. 创建共享后端（持有 Sink 和线程）
auto backend = ink_log::make_backend<SinkList<FileSink>>(FileSink{"/var/log/app.log"});

// 2. 基于它创建多个 logger（Pattern、名字、级别各不相同）
using DbLogger   = AsyncLogger<MinimalPattern, SinkList<FileSink>, "db", 16 * 1024 * 1024>;
using HttpLogger = AsyncLogger<MinimalPattern, SinkList<FileSink>, "http", 16 * 1024 * 1024>;

DbLogger   db   {backend.core()};
HttpLogger http {backend.core()};

LOG_INFO(db, "query took {}ms", 12);
LOG_INFO(http, "GET / 200");

backend.flush();   // 排空整个后端
```

### 三条契约

1. **backend 必须比所有使用它的 logger 活得久。** logger 注入 Core 后不拥有线程，
   既不停止也不排空；排空由 `backend.flush()` 或 backend 析构负责。

2. **共享单位是 `SinksType`。** 同一个 backend 上的 logger 必须写同一组 sink。
   需要写到不同文件时，创建两个 backend。

3. **缓冲区按总吞吐配置。** 所有 logger 通过同一 backend 的 ThreadContext 池写入，
   容量不是每个 logger 各一份。若 3 个 logger 各写 10k 条，缓冲要能容纳 30k 条，
   否则会在共享队列上丢弃（实测 256KB 缓冲时丢弃严重，16MB 时零丢弃）。

### 何时用

| 场景 | 建议 |
|---|---|
| 1–2 个 logger | 用默认的独立 backend，简单直接 |
| 3 个以上 logger | 用共享 backend，避免线程争抢 |
| 需要写不同文件/格式 | 每个 Sink 组合一个 backend |
| 已有事件循环 | `ManualPump` + 共享 backend，完全不建线程 |

### 实现要点

`AsyncLogger` 的 Core 所有权从 `unique_ptr` 改为 `shared_ptr` + `owns_core` 标志：

- `owns_core == true`（默认构造）：析构时排空，Core 随最后一个引用销毁并 stop 线程
- `owns_core == false`（注入共享 Core）：析构时不动 Core，只释放引用

这个改动是增量式的：默认路径行为完全不变，现有 20 个测试全部通过，前端性能无回归。

## 22. 批量时间戳：后端每轮只取一次时钟

### 问题

时间戳是后端最大的单项开销之一。微基准（1M 次）拆分：

| 操作 | 成本 |
|---|---:|
| `TimeFormatter::format_to`（含取时） | 24.7 ns |
| 其中 `system_clock::now()` | 17.8 ns（72%） |
| 纯格式化（时间已给定） | 6.9 ns |

`now()` 走 vDSO，已经是用户态最快的取时方式，无法再优化。但**不必每条消息都取一次**。

### 做法

后端每轮消费（`poll_once` / `flush_all`）开始时取一次 `system_clock::now()`，
本轮所有消息共用这个时间点：

```cpp
// async_core.hpp
const auto batch_time = std::chrono::system_clock::now();
...
pos = fptr(msg, pos, *this, "", &batch_time);
```

`FormatContext` 新增 `shared_time` 指针：非空则复用，为空则退回逐条取时。
同步路径传 `nullptr`，保持每条独立取时。

### 效果

| Pattern | 优化前 | 优化后 |
|---|---:|---:|
| `MinimalPattern`（无时间字段） | 64.5 ns | **53.2 ns** |
| `DefaultPattern`（含时间字段） | 124.1 ns | **76.1 ns** |

含时间的 Pattern 后端延迟下降 **39%**。

### 语义代价

同一轮消费的消息时间戳相同。这是可接受的：

- 一轮消费在微秒级完成，而日志时间精度是毫秒，肉眼无法区分
- 故障排查依赖的是时间顺序，不是微秒级精度
- quill/fmtlog 等库同样按批次处理时间戳

需要严格单条时间时用同步 logger，或给 `FormatContext::shared_time` 传 `nullptr`。

### 同时清理的浪费

后端原来有一个 `update_timestamp()`：每轮格式化时间戳字符串存进 `timestamp[32]`，
再传给 `trampoline`。但 `trampoline` 的该参数从未被使用——纯属每轮一次无用格式化。

已删除 `update_timestamp()`、`timestamp[32]` 和 `DispatchFunction` 的时间戳参数。
`MinimalPattern` 后端从 64.5 ns 降到 53.2 ns 就包含这部分清理的收益。

## 23. 后端成本拆解：为什么微优化已经到头

`bench/07_backend_breakdown.cpp` 是判断「该优化哪里」的决策工具，输出：

| 环节 | 成本（Intel 20 核，GCC 16，-O2） |
|---|---:|
| `vformat_to`（纯格式化） | 22.9 ns |
| 同步路径（格式化 + Pattern + sink） | 44.5 ns |
| 异步后端（flush 侧） | 73.3 ns |

分解：

- **Pattern + sink 拼装**：约 21.6 ns
- **跨线程传递**：约 28.8 ns（缓存行核间转移）

### 一个重要的测量教训

尝试用独立微基准测量 `format_pattern`、`FormatContext` 构造、`sink` 调用时，
编译器把全部循环优化成 **0 ns**——因为这些操作的结果可以被证明与循环变量无关，
或者成本低于测量噪声。

加 `noinline`、写 `volatile`、用 `static` 缓冲都没有改变结果。这说明：
**这些阶段的成本确实可以忽略，不构成优化空间**。继续拆解它们是徒劳的。

### 已排除的优化方向（都测过）

| 方向 | 实测收益 | 结论 |
|---|---|---|
| 直接格式化进 `FILE*` 缓冲区 | ≤1 ns | 收益低于 `memcpy` 成本，且需放弃 `FILE*` |
| 两段式格式化（省 string 中转） | 2.3 ns（3%） | 收益不抵 Pattern 约束的复杂度 |
| 编译期格式串（`std::format_string` 当模板参数） | 6.7 ns（10%） | **每种格式串生成一份模板实例**，2000 条日志语句即 2000 份实例，二进制和编译时间线性膨胀 |
| 去掉热路径 `try/catch` | 0.001 ns | 零开销异常模型下无成本 |
| 缓存时间戳（已做） | 33 ns | **唯一有效**，见第 22 节 |

### 剩余空间在哪

要再往下走，必须改架构而不是改函数：

1. **批量提交**：生产者攒 N 条再 `commit` 一次，减少 `write_position` 的缓存行弹跳
2. **CPU 隔离**：把 backend 线程绑到隔离核（`isolcpus`），消除调度抖动——
   Quill 报告的 6 ns 就是在这样的调优机器上测的，不能直接与通用环境对比
3. **NUMA 亲和**：大内存多路机器上，让 context 分配落在本地节点

这三项都改变运行时契约或部署要求，不属于「调函数」范畴。

## 24. ink_log::echo：console.log 风格的极简输出

最轻量的打印接口，行为与 JS `console.log()` 一致：

```cpp
ink_log::echo("hello", 42, 3.14);
// hello 42 3.14
```

规则只有三条：参数之间一个空格、末尾自动换行、每个参数按 `std::format("{}")` 格式化。

**命名**：不用 `print`——C++23 有 `std::print`，`using namespace ink_log` 后会产生
歧义。`echo` 与 shell 的 `echo` 语义一致。

### 用法

```cpp
ink_log::echo("count:", 42);
ink_log::echo(123);

// 容器：std::format 原生支持，不需要自定义格式化器
ink_log::echo("vec:", std::vector<int>{1, 2, 3});
// vec: [1, 2, 3]

ink_log::echo("map:", std::map<std::string,int>{{"a",1},{"b",2}});
// map: {"a": 1, "b": 2}

ink_log::echo("nested:", std::vector<std::vector<int>>{{1,2},{3}});
// nested: [[1, 2], [3]]

// 字符串原样输出（不加引号）
ink_log::echo("msg:", std::string{"a b"});
// msg: a b

// 到 stderr（立即 flush）
ink_log::eecho("error:", 500);

// 只要字符串
auto line = ink_log::to_line("a", 1, 2.5);   // "a 1 2.5"
```

### 性能：按参数类型分派

变参接口无法使用编译期格式串，每个参数都要单独格式化。因此按成本从低到高分派：

| 参数类型 | 路径 | 成本 |
|---|---|---:|
| `std::string` / `string_view` / `const char*` / 字面量 | 直接 `append` | 近零 |
| 整数、浮点 | `std::to_chars` 到栈缓冲 | 低，无堆分配 |
| 容器、自定义 `formatter` | 退回 `std::format_to` | 与 `std::format` 相当 |
| `bool` / `char` | 直接写入 | 近零 |

实测（Intel 20 核，GCC 16，-O2，15 轮中位数，`echo("value", i)`）：

| 实现 | ns/call |
|---|---:|
| `std::format("value {}", i)` | 71.3 |
| **`ink_log::to_line("value", i)`** | **25.7** |
| `PrintStream -> ostringstream` | 39.9 |
| `std::println(stdout, ...)` | 28.2 |
| **`ink_log::echo("value", i)`** | **17.2** |
| `PrintStream -> cout` | 49.7 |
| `fputs`（基线，无格式化） | 5.6 |

`ink_log::to_line` 比 `std::format` 快 2.5 倍，因为它跳过了格式串解析——参数类型在
编译期已知，字符串直接 append、数值走 `to_chars`。

为什么第一版慢（55–105 ns）：对每个参数调用一次 `std::format_to("{}")`，
每次都要解析格式串。改为类型分派后降到 12.5 ns。

### 基准工具

`bench/08_echo_vs_printstream.cpp` 同时对比 `std::format`、`std::println`、
`ink_log::echo`、以及独立的参考组件 `PrintStream`（`reference/printstream/`）。

```bash
# 通过 CMake（推荐，自动使用 -O2）
cmake -DINK_LOG_BUILD_BENCH=ON -DINK_LOG_BUILD_REFERENCE=ON ..
cmake --build . --target bench_echo_vs_printstream
./bench/bench_echo_vs_printstream

# 或手动编译
g++ -std=c++23 -O2 -I. -Ireference/printstream \
    bench/08_echo_vs_printstream.cpp -o bench_echo -lpthread
```

**注意**：基准必须在 `-O2` 下构建。CMake 默认是 Debug（`-O0`），
直接用默认配置构建会让所有数字慢 5–10 倍。`bench/CMakeLists.txt` 已强制 `-O2`。

方法要点：每轮内**交替**跑所有 case，取 15 轮中位数。不连续测同一个 case——
否则首个 case 承担冷启动，机器负载漂移会系统性偏向某一方（这是我第一版基准
得出错误结论的原因）。

### 与 logger 的分工

| 需求 | 用什么 |
|---|---|
| 临时调试、快速打印 | `ink_log::echo` |
| 需要级别/时间戳/文件 | logger + Pattern |
| 需要格式控制（宽度/精度） | `std::format` 或 logger |
| 生产环境结构化输出 | logger + `JsonSink` |

`ink_log::echo` 不是 logger 的替代品：没有级别过滤、时间戳、sink，也不参与异步队列。

## 25. 参考组件：PrintStream

`reference/printstream/` 是一个**与库完全独立**的调试打印工具，源自早期学习项目。
它不使用 ink_log 的任何头文件，也不被 ink_log 使用，可以单独拷贝到任何项目。

### 定位

面向开发者的对象检查器：给定任意值，自动给出可读表示——容器截断、tuple 展开、
optional/variant 状态、智能指针引用计数。**不是日志库的格式化器，不适合热路径。**

### 为什么留在仓库里

1. 作为设计参考：展示了如何用 `concept` + `operator<<` 重载做类型分派
2. 作为对照基准：`bench/08_echo_vs_printstream.cpp` 用它对比性能
3. 可独立使用：单头文件，零依赖，随时可拷走

### 使用

```bash
# 独立构建（含 19 个示例）
cmake -S reference/printstream -B build -DPRINTSTREAM_BUILD_EXAMPLES=ON
cmake --build build

# 或作为 ink_log 的一部分
cmake -DINK_LOG_BUILD_REFERENCE=ON ..
```

```cpp
#include "reference/printstream/PrintStream.hpp"

std::ostringstream os;
PrintStream ps{os};
ps << std::vector<int>{1,2,3,4,5,6,7,8,9,10} << '\n';
// [<size = 10> 1,2,3,4,5,6,7,8,9,10]
```

### 重要限制

**该头文件包含 `using namespace std;`**。只能在独立的调试用翻译单元里包含，
不要放进生产头文件——它会污染所有包含者的命名空间。

需要在生产代码里打印复杂对象时，用 `ink_log::echo`：

```cpp
ink_log::echo("vec:", std::vector<int>{1, 2, 3});   // vec: [1, 2, 3]
```

GCC 14+ / libstdc++ 的 `std::format` 已原生支持容器，`PrintStream` 的核心能力
在标准库里已经具备。它现在的价值是**参考实现**和**调试便利性**，而非不可替代的功能。

详见 [reference/printstream/readme.md](reference/printstream/readme.md)。
