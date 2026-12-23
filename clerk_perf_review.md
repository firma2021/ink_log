# clerk 性能优先的 Review 与重设计

> 判断标准只有一条：**模板放在能实测出明显收益的瓶颈上；不在瓶颈上、或收益在噪声里的，一律改成运行时。**
> 下面每个取舍都有实测数据支撑，基准代码见 [micro.cpp](file:///home/firma/.gemini/antigravity/brain/b43b8aff-8798-4d61-9e97-067bfcf786f5/scratch/bench/micro.cpp) 和 [producer.cpp](file:///home/firma/.gemini/antigravity/brain/b43b8aff-8798-4d61-9e97-067bfcf786f5/scratch/bench/producer.cpp)。

**测试环境**：GCC 16.2，`-O2 -DNDEBUG`，20 线程 CPU @ ~5.1 GHz，clocksource = `tsc`；微基准绑定到单核，取 5 次重复的中位数。CPU 动态调频没有关闭，个位数 ns 的差异按噪声处理。

---

## 0. 结论速览

| 组件 | 在不在瓶颈上 | 实测 | 结论 |
|---|---|---|---|
| 生产者唤醒 `wake_counter.fetch_add + notify_one` | **在，是最大瓶颈** | 8 线程：每次调用 **175 ns → 9 ns** | **删掉。**后端改为自适应轮询 |
| 编译期格式化（逐调用点编码 + 解码） | **在，后端吞吐瓶颈** | `std::vformat`→string 139 ns；`fmt::vformat` 46 ns；`FMT_COMPILE` **14 ns** | **保留并强化模板**：宏路径用编译期格式化 |
| 编译期 Pattern | 在（后端，每条消息都要走） | Default 12.5 vs 20.4 ns；Full **14.3 vs 34.1 ns** | **保留编译期 Pattern**，但写成字符串 NTTP，在 Sink 边界做类型擦除 |
| Sink 的 `SinkList<...>` 模板 | 不在（后端，远小于 I/O） | 2 个 sink：tuple 4.3 vs 虚函数 7.0 ns | **改成虚接口** |
| `ThreadSafe` 模板参数 | 不在 | 有锁 159 vs 无锁 167 ns（差异在噪声里） | **删掉** |
| Logger 名、队列容量、溢出策略作为模板参数 | 不在 | 只在后端用，或只是一个可预测分支 | **改成运行时** |
| TLS 线程上下文查找 | 不在 | vector 扫描 1.2 vs 单槽 1.5 ns | **保持现状**（收回上一轮 review 的意见） |
| Logger 类型本身 | — | 模板成员函数挂在非模板类上，零开销 | **Logger 改成非模板类** |

**核心原则：把模板放在"调用"和"内核"上，在"配置"上做擦除。**
- 调用点（级别、格式串、参数类型）→ 模板，编译期决定一切
- 后端格式化内核（消息体、Pattern）→ 模板实例化
- Sink 列表、Logger 名、容量、策略、线程安全 → 运行时，类型不泄漏给用户

---

## 1. 实测数据

### 1.1 生产者热路径（异步模式，NullSink，`"request {} took {} us", int, double`）

S1：T 个线程各连续打 10 万条，取每次调用的平均耗时（3 轮中最好的一轮）

| 线程数 | clerk 当前 | clerk 去掉 notify（后端每 100µs 轮询） | Quill（参考） |
|---|---|---|---|
| 1 | 18.2 ns | **11.0 ns** | 28.7 ns |
| 2 | 49.8 ns | **10.8 ns** | 40.7 ns |
| 4 | 89.3 ns | **11.8 ns** | 43.5 ns |
| 8 | **175.5 ns** | **9.0 ns** | 132.8 ns |

S2：单线程稀疏日志（每条间隔约 20µs，忙等），每次调用的延迟分位数

| 变体 | p50 | p90 | p99 | p99.9 | max |
|---|---|---|---|---|---|
| clerk 当前 | 60 | 341 | **1222** | **4439** | 27073 ns |
| clerk 去掉 notify | 20 | 40 | 140 | 321 | 2986 ns |
| Quill | 30 | 30 | 50 | 110 | 661 ns |

> [!IMPORTANT]
> **per-thread SPSC 的设计被一行 `core->notify()` 抵消掉了。**所有生产者每条日志都对同一个 `wake_counter` 做 `LOCK XADD`，再进 `notify_one`，线程越多延迟越高（1→8 线程放大约 10 倍）。后端空闲时，几乎每条日志都会触发一次 futex 唤醒，所以稀疏场景的 p99 到了微秒级。只改这两行，热路径就从 175 ns 降到 9 ns，而且随线程数**平坦**。
>
> 对比 Quill 时要注意公平性：Quill 的 28.7 ns 里包含生产者侧 `rdtsc` 取时间戳（约 11.6 ns，见 1.5），clerk 目前**不在生产者侧取时间**（这本身是 bug，见 §3）。修好后的预算大约是 11 + 11.6 ≈ 22 ns，仍然比 Quill 快。

### 1.2 消息格式化引擎（后端每条消息都要走；同步模式下在调用线程上走）

`"user {} logged in from {} session {}"`，参数为 `int, string_view, uint64`

| 引擎 | 耗时 |
|---|---|
| `std::vformat_to(back_inserter(std::string))` ← **clerk 后端当前写法** | **139 ns** |
| `std::vformat_to(char*)` | 99.5 ns |
| `fmt::vformat_to(char*)` | 46.0 ns |
| `fmt::format_to(char*, FMT_COMPILE(...))` | **14.3 ns** |
| `"{:.3f} ms rows={}"`：`std::vformat` vs `FMT_COMPILE` | 114 vs 34.5 ns |

> [!IMPORTANT]
> **这是模板真正值钱的地方**：编译期格式化比 clerk 当前路径快约 10 倍。后端每条消息的成本决定了**可持续吞吐**，也决定了突发流量下队列会不会溢出、会不会丢日志。clerk 当前后端每条消息大约 139 + 12 + 拷贝 + 写入 ≈ 160 ns，上限约 6M 条/秒；而 8 个生产者线程每秒可以产生近 1 亿条，队列只能吸收短时的突发。
> 即使只用标准库，把 `back_inserter(std::string)` 换成直接写 `char*`，也能立刻省掉约 40 ns。

### 1.3 编译期 Pattern vs 运行时 token Pattern（两边用的字段实现完全相同）

| Pattern | 编译期 `Pattern<...>` | 运行时 `vector<Token>` + switch |
|---|---|---|
| Default `[%T] [%l] %v` | **12.5 ns** | 20.4 ns |
| Full `[%T] [%l] [%t] %s: %v` | **14.3 ns** | 34.1 ns |

> [!NOTE]
> 这里**修正上一轮 review 的说法**（"运行时 Pattern 只多几 ns"）。实测差距是 8–20 ns，原因是编译期版本把定长字面量折叠成了立即数存储，并且把字段访问全部内联；运行时版本则是变长 `memcpy` 调用加上逐 token 分支。等消息体格式化降到 14 ns 以后，Pattern 会占后端单条消息成本的近一半，所以**值得保留模板**。问题只在写法：`Pattern<Literal<"[">, Time, ...>` 太难读，应该改成 `pattern<"[%T] [%l] %v">`，在编译期解析成同样的字段序列。

### 1.4 Sink 扇出

| 2 个 sink（每个往 64KB 缓冲 memcpy 约 90 B） | 耗时 |
|---|---|
| `std::tuple` + 折叠表达式（clerk 当前） | 4.3 ns |
| `vector<unique_ptr<ISink>>` 虚调用 | 7.0 ns |

每个 sink 每条消息只多约 1.3 ns，而且发生在后端，比一次 `fwrite`/`write` 小一到两个数量级。**`SinkList<...>` 模板用这点收益换来了"无法运行时配置 + Logger 类型爆炸"，不值得。**

### 1.5 生产者侧时间戳

| 时钟源 | 耗时 | 精度 |
|---|---|---|
| `system_clock::now()` | 27.1 ns | 1 ns |
| `__rdtsc()` | **11.6 ns** | 周期级（后端负责校准成墙钟） |
| `CLOCK_REALTIME_COARSE` | 3.3 ns | **1 ms**（本机实测），无法给多线程排序 |

→ 生产者用 `rdtsc`，后端每隔一段时间用 `system_clock` 重新校准（Quill 的做法）。保留 `system_clock` 作为可选时钟源。

### 1.6 同步路径

| 变体 | 耗时 |
|---|---|
| clerk `SyncLogger` 无锁（`std::format`→`std::string`→拷进 `FormattedMsg`） | 167 ns |
| clerk `SyncLogger` 有锁（无竞争） | 159 ns |
| 直接 `std::format_to_n` 写进最终缓冲（不经过中间 string） | 143 ns |
| 直接 `fmt::format_to_n(FMT_COMPILE)` | **53.8 ns** |

- `ThreadSafe::True/False` 的差异在噪声里，**这个模板参数没有意义**。
- 消息超过 SSO 长度时，中间那个 `std::string` 每条都要堆分配一次，再额外拷贝一次。
- 编译期格式化让同步日志快 3 倍。

---

## 2. 热路径逐行成本分析（当前代码）

宏路径一次 `LOG_INFO(alog, "request {} took {} us", i, d)`：

```
log_dispatch → LoggerPipe::impl
  → ensure_materialized()        // 每条都走 call_once，还要经过 shared_ptr<once_flag> 间接访问
  → engine() → AsyncLogger::impl
  → should_log()                 // relaxed load + vector<std::function> 循环（为空时很便宜）
  → post()
      lambda 捕获 SourceLocData(24B) + fmt_str(16B) + args
      calc_variable_length_size(forward(args)...)  // 第 2 次 forward
      get_thread_ctx()           // TLS 扫描，约 1 ns，没问题
      write_span_spec            // 好
      memcpy fptr / frame_size / placement-new 闭包
      write_variable_length(forward(args)...)       // 第 3 次 forward
      commit                     // release store，好
      core->notify()             // ★ 共享原子 RMW + notify_one —— 瓶颈
```

**帧体积**（`int, double` 两个参数）：
`[fptr 8][size 4][pad 4][闭包: SourceLocData 24 + string_view 16 + int 4 + pad 4 + double 8 = 56]` → 72 → 按 16 对齐 = **80 B/条**。

其中 40 B（`SourceLocData` + `fmt_str`）对宏路径来说是**编译期常量**，完全可以换成一个指向 `static constexpr` 元数据的指针：

```
新帧：[Metadata const* 8][tsc 8][int 4][pad 4][double 8] = 32 B/条   （估算，未实测）
```

缩小 2.5 倍意味着：同样容量的队列多装 2.5 倍消息、后端每条少读 1–2 条 cache line、生产者少写一条 cache line。

---

## 3. 性能相关缺陷（按影响排序）

| # | 问题 | 位置 | 影响 | 修复 |
|---|---|---|---|---|
| 1 | 生产者每条日志都 notify | [async_logger.hpp:319,386](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L319) | 多线程扩展性崩溃，稀疏场景 p99 达到 µs 级（实测） | 删掉；后端自适应轮询（spin→yield→sleep，上限可配，例如 100µs）；只有 `flush()` 才显式唤醒 |
| 2 | 后端用 `std::vformat` 写进 `std::string` | [async_logger.hpp:246-250](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L246-L250) | 后端每条 139 ns，吞吐上限低，突发时丢日志 | 宏路径在解码器里用编译期格式化；否则至少格式化到 `char*` |
| 3 | 时间戳、线程 ID、线程名在后端取 | [format.hpp:62-147](file:///home/firma/Documents/my_cpp_projects/clerk/src/format.hpp#L62-L147)、[async_core.hpp:374](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_core.hpp#L374) | 语义错误（全是后端线程的信息），多线程日志无法按时间合并 | 生产者 `rdtsc` 写进帧；tid/线程名存在 `ThreadContext` 里，每个队列一份，不占帧空间 |
| 4 | 帧里存了编译期常量 | [async_logger.hpp:226](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L226) | 80 B/条，是理想值的 2.5 倍 | `static constexpr Metadata` + 指针 |
| 5 | 同步路径先拼中间 `std::string`，而且在锁内格式化 | [macros.hpp:61-62](file:///home/firma/Documents/my_cpp_projects/clerk/src/macros.hpp#L61-L62)、[sync_logger.hpp:165-198](file:///home/firma/Documents/my_cpp_projects/clerk/src/sync_logger.hpp#L165-L198) | 每条多一次分配 + 拷贝；临界区包含约 150 ns 的格式化 | 在锁外格式化到 TLS 缓冲（注释说"必须在锁内"是错的：`fmt_msg` 是栈上的局部变量），锁里只做 sink 写入 |
| 6 | 无参数的无宏调用 `logger.info("hello")` 会构造 `std::string` | [async_logger.hpp:183](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L183)、[sync_logger.hpp:143](file:///home/firma/Documents/my_cpp_projects/clerk/src/sync_logger.hpp#L143) | 热路径堆分配 | 和有参数的调用走同一条编码路径 |
| 7 | `RotatingFileSink` 每条消息都 `zoned_time{current_zone(), now}` | [rotating_file_sink.hpp:100-101](file:///home/firma/Documents/my_cpp_projects/clerk/src/rotating_file_sink.hpp#L100-L101) | 项目自己在 [time.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/time.hpp#L89-L90) 注释里实测过约 200 ns/次 | 用 Record 里的时间，跨天判断用缓存的"下一个午夜时刻" |
| 8 | 后端每条消息、每个 sink 都 `fwrite`；彩色控制台每条要 4 次加锁的 `fwrite` | [console_sink.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/console_sink.hpp#L114-L134) | 后端成本 | sink 自带缓冲，每轮 drain 结束只 `write(2)` 一次 |
| 9 | `LoggerPipe` 每条日志都走 `call_once` + `optional` 间接访问 | [pipe.hpp:270-288](file:///home/firma/Documents/my_cpp_projects/clerk/src/pipe.hpp#L270-L288) | 小，但纯属浪费 | 不做惰性物化，构造时就建好 |
| 10 | 同一组参数 `forward` 三次，`const char*` 做两次 `strlen` | [async_logger.hpp:226,273,315](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L226) | 重复工作，并且对可移动参数有 use-after-move 风险 | 一次计算出 `StringSpan`，大小和写入都复用它 |

**会影响稳定性的正确性问题**（上一轮已经详细列过，这里只列和"极致性能架构"直接相关的）：
- 非镜像回退模式下，`write_span*` 截断后没有检查 `>= min_size` → 越界写；没有回绕帧。
- `shm_open("/clerk_log_<pid>", O_EXCL)` 在多线程同时创建队列时会冲突 → 改用 `memfd_create`。
- 变长区的 `[u32 len]` 没有对齐，`load_scalar` 又用了 `assume_aligned` → UB。
- `ThreadContext::active` 从来没有被置为 `false` → 线程退出后队列永久泄漏，后端还要一直空扫。
- 单条消息大于队列容量时，`Block` 策略会死锁。

---

## 4. 新架构

```mermaid
flowchart LR
    subgraph Producer["业务线程（模板 / 编译期）"]
        A["CLERK_INFO(log, fmt, args)"] --> B{"编译期级别裁剪<br/>+ relaxed load 运行时级别"}
        B --> C["编码：Metadata* + tsc + 参数"]
        C --> D["每线程 SPSC 镜像环<br/>commit = 一次 release store"]
    end
    subgraph Backend["后端线程（每个 Runtime 一个）"]
        E["自适应轮询所有队列"] --> F["metadata->decode()<br/>编译期格式化消息体（只格式化一次）"]
        F --> G["Record 视图<br/>time / level / logger / thread / loc / body"]
        G --> H1["FileSink → Formatter（编译期 pattern）→ 缓冲"]
        G --> H2["ConsoleSink → Formatter → 缓冲"]
        G --> H3["JsonSink → 直接用 Record 字段"]
        H1 --> I["每轮 drain 结束一次 write(2)"]
        H2 --> I
        H3 --> I
    end
    D -.-> E
```

### 4.1 前端：调用点全模板，Logger 非模板

```cpp
namespace clerk {

// 每个调用点一份，static constexpr，进 .rodata
struct Metadata {
    DecodeFn    decode;      // 模板实例：知道参数类型和编译期格式串
    std::string_view fmt;
    std::string_view location;  // 编译期拼好的 "file.cpp:42"
    std::string_view function;
    Level       level;
};

// 非模板，16–24 B，可以拷贝，可以当成员、做依赖注入、放进容器
struct Logger {
    template <typename... Args>
    void info(FormatString<Args...> fmt, Args&&... args) const;   // 无宏：编译期检查 + source_location
    // ... trace/debug/warn/error

    void setLevel(Level lvl) noexcept;
    Level level() const noexcept;
private:
    LoggerState* state;   // { std::atomic<Level> level; std::string name; Runtime* rt; }
};

}

// 最快路径：宏只负责做静态元数据和编译期格式化
#define CLERK_INFO(log, fmt, ...)  /* 编译期裁剪 → if (log.enabled(info)) → encode(&kMeta, ...) */
```

**生产者每条日志只做这些**（目标 ≈ 20 ns，平坦扩展）：
1. 编译期裁剪（`CLERK_ACTIVE_LEVEL`），然后一次 relaxed load 比较运行时级别
2. `rdtsc`（约 11.6 ns，是剩余成本里最大的一项）
3. TLS 拿到 `ThreadContext*`（约 1 ns）
4. 按编译期已知的布局 `memcpy` 参数；字符串写 `[u32 len][bytes]` 并补齐对齐
5. 一次 `release` store 提交。**不 notify，不碰任何共享可写的 cache line**

**参数编码规则**（模板 + `if constexpr`，编译期决定）：

| 参数类型 | 编码方式 |
|---|---|
| 算术类型、enum、指针（按地址打印） | 原样 `memcpy` |
| `const char*` / `string_view` / `std::string` | `[u32 len][bytes]`，4 字节对齐 |
| 用户类型，带 `clerk::deferred` trait（显式声明是值语义、可以延迟格式化） | placement-new 拷贝进帧，解码器负责析构 |
| 其他用户类型（默认） | **在生产者侧立即格式化**到 TLS 缓冲，再按字符串编码（零分配，也避免延迟格式化时引用已经失效） |

### 4.2 两条调用路径的取舍

| | `CLERK_INFO(log, "...", args)` | `log.info("...", args)` |
|---|---|---|
| 编译期格式检查 | ✅ | ✅（`FormatString<Args...>` consteval 构造） |
| 编译期级别裁剪（参数不求值） | ✅ | ❌（只有运行时检查） |
| 帧头部 | `Metadata*` + tsc = 16 B | decoder + tsc + fmt 指针/长度 + `source_location` 指针 ≈ 36 B |
| 后端消息格式化 | **编译期格式化 ~14 ns** | 运行时 `vformat` ~46 ns（fmt）/ ~100 ns（std） |
| 生产者成本 | 基本相同 | 基本相同 |

无宏接口没办法把格式串变成模板参数（`source_location` 和普通函数参数都进不了 NTTP），所以后端只能走运行时格式化。这是语言本身的限制，**两条路径都保留**：宏追求极限性能，函数追求书写方便。

### 4.3 后端

- **线程模型**：一个 `Runtime` 对应一个后端线程，默认整个进程共用一个；多个 `Logger` 是共享同一个 Runtime 的轻量句柄。也支持 `ManualPump`（不建线程，调用方自己 `poll()`）。
- **轮询策略**：有数据就连续 drain；空闲时先自旋 N 次，再 yield，再按配置的 `idle_sleep` 睡眠。`flush()` 才发显式请求并唤醒，这条路径很少走。
- **时间**：`rdtsc` 转墙钟，周期性重新校准；Time 字段沿用现在的秒级缓存（这部分写得很好，保留）。
- **跨线程顺序（可选）**：每轮 drain 按 tsc 做 k 路归并，保证输出按时间有序；不需要有序时关掉，省掉一个小堆。
- **消息体只格式化一次**：写进后端自己的增长缓冲（不再有 1024 字节上限），各个 sink 共享同一份 body。
- **I/O 批量化**：sink 自带缓冲，每轮 drain 结束只 `write(2)` 一次；`flushOn(level)` 和定时 flush 照旧保留。

### 4.4 Sink 与 Formatter：虚接口包住编译期内核

```cpp
struct Record {                 // 后端产出的只读视图
    TimePoint time; Level level;
    std::string_view logger, threadName, location, function, body;
    std::uint32_t tid;
};

struct Formatter {              // 每个 sink 每条消息一次虚调用（约 1.3 ns）
    virtual ~Formatter() = default;
    virtual void format(Record const& r, Buffer& out) = 0;
};

template <FixedString Spec>     // "[%T] [%l] %v" 在编译期解析成字段序列
struct CompiledPattern final : Formatter { void format(Record const&, Buffer&) override; };

std::unique_ptr<Formatter> parsePattern(std::string_view spec);   // 从配置文件读的格式

struct Sink {
    virtual ~Sink() = default;
    virtual void write(Record const& r) = 0;   // 内部：level 过滤 → formatter → 缓冲
    virtual void flushBatch() = 0;             // 每轮 drain 结束调用
    virtual void flush() = 0;
};
```

- 格式在编译期已知 → `pattern<"[%T] [%l] %v">()`，拿到实测的 12.5 ns 内核
- 格式来自配置 → `parsePattern(cfg)`，约 20 ns，换来灵活性
- 两者实现同一个接口，Sink 和 Runtime 都不用知道具体是哪种

### 4.5 同步模式

调用线程上做三步：编译期格式化到 TLS 缓冲（实测 54 ns）→ 组装 Record → 依次调用 sink。**锁只包住 sink 写入这一段**，每个 sink 一把锁，格式化在锁外完成。

### 4.6 日常 API 预览

```cpp
#include <clerk/clerk.hpp>

auto rt = clerk::Runtime{{
    .mode = clerk::Mode::Async,           // Async / Sync / ManualPump
    .queueBytes = 1 << 20,                // 每线程
    .overflow = clerk::Overflow::Drop,    // Drop / Block
    .idleSleep = std::chrono::microseconds{100},
}};
rt.add(clerk::FileSink{{.path = "/var/log/app.log", .level = clerk::Level::Info}},
       clerk::pattern<"[%Y-%m-%d %H:%M:%S.%e] [%l] [%t] %v">());
rt.add(clerk::ConsoleSink{{.level = clerk::Level::Warn, .color = clerk::Color::Auto}});

struct OrderService {
    clerk::Logger log;                    // 非模板，可以直接当成员
};
auto svc = OrderService{rt.logger("order")};

CLERK_INFO(svc.log, "order {} filled in {} us", id, us);   // 最快：编译期格式化
svc.log.warn("retry {} for {}", n, id);                    // 方便：仍然有编译期格式检查
```

---

## 5. 删除 / 保留清单

**删除**：`LoggerPipe` 和 `|` DSL、惰性物化；`SinkList` / `ThreadSafe` / `Name` / `BufferCapacity` / `QueueFullPolicy` 这些模板参数；生产者侧的 `Filter`（`std::function`）；`FormattedMsg` 的 1024 上限；`echo`；当前的 `SignalHandler`（不是 async-signal-safe）；根目录的 `io_uring_sink.hpp`（批量 `write(2)` 已经够用，而且它存在乱序问题）。

**保留**：镜像 SPSC 环（修好回退路径，改用 `memfd`）、5% 批量提交读位置、编译期 `LocText`、`TimeFormatter` 的秒级缓存、编译期级别裁剪、零分配测试、per-thread 队列。

---

## 6. 需要你拍板的问题

1. **是否引入 {fmt}？**这是收益最大的单项决定：后端消息格式化 139 → 14 ns（宏路径）、→ 46 ns（无宏路径）。如果坚持只用标准库，替代方案是在 consteval 阶段把格式串预解析成片段表，运行时对简单占位符走 `to_chars` / `memcpy`，复杂的格式说明再回退到 `std::vformat`。这个方案能做，但工作量大，收益**未实测**。
2. **宏是不是一等公民？**极限性能只能靠宏拿到（静态元数据 + 编译期格式化 + 参数不求值），函数接口作为便利层。
3. **时间戳默认用 `rdtsc`？**每条省约 15 ns，代价是需要后端做校准；在没有稳定 TSC 的平台上回退到 `system_clock`。
4. **跨线程输出是否默认按时间有序？**
5. **分发形态**：模板部分必须放在头文件里；后端、Sink、Formatter 的运行时部分放进 `.cpp` 编成库（编译更快），还是继续做单头文件？
