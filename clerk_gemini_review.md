# clerk 全面 Code Review 与重构设计（Gemini 版）

> 审查范围：`src/*.hpp`、`io_uring_sink.hpp`、`CMakeLists.txt`、`amalgamate.py`、示例、测试与 `readme.md`。

## 总体评价

**项目已经具备了优秀日志库的核心直觉**：五级日志拒绝 `fatal`、延迟格式化、per-thread SPSC 队列、镜像环形缓冲、零分配测试和 benchmark 意识都非常对路。

但当前代码落进了一个典型陷阱：**为了追求单线程微基准数字做了过度的编译期模板体操，反而在并发正确性、核心日志语义、内存安全、以及“日常好不好用”上留下了大量硬伤。**

---

## 一、P0 严重缺陷（正确性、UB、数据丢失、并发击穿）

### 1. 异步日志的「时间 / 线程 ID / 线程名」语义彻底错位
- 位置：[format.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/format.hpp#L62-L74)、[format.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/format.hpp#L125-L147)、[async_core.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_core.hpp#L371-L374)、[json_sink.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/json_sink.hpp#L131-L141)
- **问题**：
  - 异步模式下，`ThreadId`、`ThreadName` 和 `JsonSink` 都是在**后端消费线程**调用 `thread_id()` / `clerk::thread_name()`。结果无论哪个业务线程打日志，输出的全是后端线程的 TID 和 `"-"`，多线程排查价值归零。
  - 时间戳也在后端消费时统一取 `batch_time = system_clock::now()`。队列积压或 `ManualPump` 模式下，日志时间严重漂移到消费时刻；多个生产者线程的日志也无法按真实发生时间归并排序。
- **正确做法**：在生产者调用点捕获极轻量的 `uint64_t timestamp`（TSC 或校准时钟）+ 线程元数据（每个 `ThreadContext` 存一份 `tid` 与线程名快照），后端只负责格式化，不负责“补拍现场”。

### 2. 热路径每条日志触发全局原子争用，直接击穿 per-thread SPSC 设计
- 位置：[async_logger.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L318-L319)、[async_core.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_core.hpp#L180-L184)
- **问题**：`AsyncLogger::post()` 每次 `commit()` 后都无条件调用 `core->notify()`，对所有生产者共享的**同一个** `wake_counter` 做 `fetch_add(1, release)` + `notify_one()`。
- **后果**：为了消除多线程竞争做了每线程独立 SPSC 队列，结果最后一行把所有线程重新打回同一条共享缓存行的 `LOCK XADD` 乒乓争用上，并发核数一多延迟立刻雪崩。
- **正确做法**：后端维护一个 `std::atomic<bool> sleeping`；后端忙轮询/短自旋期间为 `false`，只有真正进入休眠前才置 `true`。生产者提交后只需一次只读 `sleeping.load(relaxed)`（共享态缓存行，零跨核失效），仅在 `true` 时才触发唤醒。

### 3. `MirroredMemoryMapping` 与 `SpscRingBuffer` 存在多处越界、泄漏与死锁
- 位置：[memory.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/memory.hpp#L39-L233)、[memory.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/memory.hpp#L299-L321)、[async_logger.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L287-L318)
- **问题清单**：
  1. **多线程 `shm_open` 命名冲突**：[memory.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/memory.hpp#L107-L108) 用 `"/clerk_log_<pid>"` + `O_EXCL`。同一进程里两个业务线程同时首次打日志创建 `ThreadContext` 时，第二个必然 `EEXIST` 失败，直接掉进非镜像回退模式。Linux 应直接用 `memfd_create`（完全匿名、无命名冲突、不依赖 `/dev/shm`）。
  2. **非镜像回退模式直接内存越界（SIGSEGV）**：非镜像模式下 `writable_extent()` 会把长度截断到 `until_end`，但 `write_span_spec` / `write_span` 只检查了 `available < min_size`，**没有检查截断后的长度是否 `>= min_size`**。一旦写指针接近末尾，`span` 长度小于 `total_size`，`AsyncLogger::post` 仅判 `!span.empty()` 就直接 `memcpy` + `placement new`，直接越界写爆内存。即使补上判断，没有回绕填充帧（wrap-around padding frame）也会导致 `Block` 模式永久死锁。
  3. **单条消息超过 `BufferCapacity` 死锁**：`post()` 没校验 `total_size > buf.capacity()`，`QueueFullPolicy::Block` 下 `wait_for_space()` 永不返回。
  4. **构造失败静默留空指针**：`ftruncate` / `mmap` 失败直接 `return`，`mapped_base == nullptr` 但 `buffer_capacity != 0`，首次写入直接解引用空指针崩溃。
  5. **Windows 移动构造漏移 `mapping_handle`**（[memory.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/memory.hpp#L65-L73)），析构时句柄泄漏且 `CloseHandle(nullptr)`；Linux 镜像映射失败时 `munmap(reserve, capacity)` 漏释放后半段虚拟地址（[memory.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/memory.hpp#L165)）；`HugePagesPolicy` 参数被 `(void)huge_pages` 静默忽略。

### 4. 序列化/反序列化存在真实 UB、悬垂指针与热路径分配倒挂
- 位置：[serialize.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/serialize.hpp#L51-L61)、[async_logger.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L179-L184)、[async_logger.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L222-L320)、[async_logger.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L402-L418)
- **问题清单**：
  1. **未对齐访问 UB**：变长区紧挨着写 `[uint32_t len][bytes...]`，没有做 4 字节对齐。只要前一个字符串长度不是 4 的倍数，后一个字符串在 `restore_arg` 中调用 `load_scalar<uint32_t>` 时就会对非对齐地址执行 `std::assume_aligned<4>` + `bit_cast`——典型 UB（UBSan/严格对齐架构直接崩溃）。
  2. **同一包参数 `std::forward` 三次 + `strlen` 算两遍**：[async_logger.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L226)、[L273](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L273)、[L315](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L315) 对 `args...` 连续 `forward` 三次（对非字符串可移动参数有 use-after-move 隐患），且 `const char*` 在计算大小和写入时各跑了一遍 `std::strlen`（与 [L460](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L460) 的注释完全矛盾）。
  3. **后端额外拷贝参数**：`restore_arg` [L416](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L416) 按值 `return captured;`，自定义对象（如 `std::vector`）在捕获进 lambda 时拷贝一次，后端解包进 `tuple` 时又白拷一次。
  4. **无宏接口的运行时格式串 UAF**：`post()` 按值存 `std::string_view fmt_str`，如果调用方用临时 `std::string` 构造 `FormatWithLocation`，后端格式化时 `fmt_str` 已悬垂。
  5. **纯文本无参调用反而触发热路径堆分配**：`logger.info("hello")` 走 [async_logger.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L183) 的 `post_formatted(..., std::string(msg))`，业务线程白白构造 `std::string`；而带参数的 `logger.info("hello {}", 1)` 反而零分配，极其反直觉。[sync_logger.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/sync_logger.hpp#L143) 也有同样的多余 `std::string(msg)`。

### 5. `ThreadContext` 永久内存泄漏与僵尸队列累积
- 位置：[async_core.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_core.hpp#L31-L57)、[async_core.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_core.hpp#L155-L177)、[async_core.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_core.hpp#L290-L322)
- **问题**：
  - `ThreadContext::active` 永远没人置 `false`。所有短生命周期线程退出后，它占用的 256KB `SpscRingBuffer` 永远不会被回收，后端每轮还一直空扫它们。需要借助 `thread_local` 守卫对象的析构函数标记 `active = false`（并在排空后由后端安全回收）。
  - 反之，若 `AsyncLoggerCore` 先销毁，活线程 TLS 缓存 `get_tl_cache()` 里的旧 `{core_id, dangling_ptr}` 永不清理，不断增长。
  - 此外，[async_core.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_core.hpp#L53) 和 [L290](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_core.hpp#L290) 重复定义了两个 `struct ThreadLocalEntry`。

### 6. `RotatingFileSink` 轮转算法损坏、性能暴跌、与文档脱节
- 位置：[rotating_file_sink.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/rotating_file_sink.hpp#L94-L250)
- **问题**：
  1. **轮转文件名冲突导致逻辑坏掉**：`generate_filename(i)` 和 `backup_path(i)` 生成的是完全相同的文件名 `{stem}-{i}{ext}`。启动写 `app-1.log`，写满后 `++rotation_index` 变 2，`rotate()` 先把 `app-1.log` 重命名成 `app-2.log`，再试图把 `current_path`（`app-1.log`）重命名成 `app-1.log`（此时已不存在），最后 `open_file()` 打开 `app-2.log` 发现已满又跳到 `app-3.log`……编号越滚越大，超限文件永远清不掉。
  2. **每条日志查时区**：[L100-101](file:///home/firma/Documents/my_cpp_projects/clerk/src/rotating_file_sink.hpp#L100-L101) 每写一条日志都调用 `system_clock::now()` + `zoned_time{current_zone(), now}`（单次约 200 ns），直接把前面的所有性能优化抵消干净。
  3. **`flush_interval == 0` 语义反转**：注释写“0 = 每次 write 后 flush”，代码 [L119](file:///home/firma/Documents/my_cpp_projects/clerk/src/rotating_file_sink.hpp#L119) 却是 `flush_interval.count() > 0 && ...`，设 0 变成永不定时 flush。
  4. **文档与实现脱节**：`readme.md` 第 4 节强调“日期命名 + 启动目录扫描 + 按 mtime 淘汰”，代码里全没有。且不支持多行前缀重放（与 `FileSink` 不一致）。

### 7. `SignalHandler` 是教科书级的 Async-Signal-Unsafe UB
- 位置：[signal.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/signal.hpp#L33-L126)、[async_core.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_core.hpp#L252-L262)
- **问题**：
  - `on_signal` 里直接调 `core->flush_all()`，里面干了 `std::mutex` 加锁、`std::vector` / `std::format` 堆分配、`atomic<shared_ptr>`、`fwrite_unlocked`（与后台线程并发竞争同一 `FILE*`）。如果崩溃点在 `malloc` 或持锁期间，直接死锁 20 秒或二次段错误，甚至破坏 core dump。
  - `static AsyncLoggerCore* signal_handler_core = this;` 只在首次调用时初始化，第一个 Core 销毁后即成悬垂指针 UAF。
  - `uninstall()` 无条件把所有信号重置为 `SIG_DFL`，覆盖了当初故意保留的用户自定义处理器。

### 8. `FormattedMsg` 1024 字节硬顶、边界吞换行、静默写空消息
- 位置：[format.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/format.hpp#L172-L203)、[format.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/format.hpp#L258-L275)、[trampoline.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/trampoline.hpp#L62-L85)、[sync_logger.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/sync_logger.hpp#L177-L181)
- **问题**：
  - 整条日志（头+正文）硬编码 1024 字节，日常生产里堆栈/SQL/JSON 动辄 2–16 KB，全被拦腰砍断。
  - **边界吞换行符**：`FormatContext.buf_end` 是 `buf + 1023`。若正文刚好填满 1023 字节，`total_len == 1023`，随后 `if (total_len < BUFFER_SIZE - 1)` 为 `false`，换行符直接丢失，两条日志粘成一行。
  - **异常后仍向 Sink 写入空记录**：`trampoline` 是 `noexcept` 的，内部 catch 异常把 `msg.total_len = 0` 后正常返回；外层 `poll_once()` 的 `try/catch` 永远捕不到，且直接把长度为 0 的 `msg` 喂给所有 Sink（`JsonSink` 会真的落盘一条空 `{"msg":""}`）。

### 9. 其余明确 Bug 汇总
- **`LoggerPipe` 数据竞争**：[pipe.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/pipe.hpp#L291-L329) 中 `set_level`/`flush`/`poll` 无同步直接读 `std::optional<Engine> engine_`，与并发首次 `ensure_materialized()` 构成数据竞争。
- **移动语义遗漏**：[sync_logger.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/sync_logger.hpp#L53-L74) 移动构造/赋值漏掉了 `flush_every` 和 `written_since_flush`；[async_logger.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/async_logger.hpp#L108-L119) 移动赋值覆盖旧 `core` 前没有先 `flush_async()`。
- **`LOG_LIMIT_*` 首次调用不输出**：[macros.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/macros.hpp#L113) 把 `_last_log_time` 初始化为 `steady_clock::now()`，导致第一次进入宏时差值为 0，必定被跳过。正常限速日志应首次立即输出。且 `thread_local` 导致 N 个线程限速放宽 N 倍。
- **`TimeFormatter` 与 `set_thread_name`**：[time.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/time.hpp#L101) 在 `noexcept` 函数内调用可能抛异常的 `current_zone()->get_info()`（最小容器缺 tzdata 会直接 `std::terminate`）；[L116](file:///home/firma/Documents/my_cpp_projects/clerk/src/time.hpp#L116)/[L146](file:///home/firma/Documents/my_cpp_projects/clerk/src/time.hpp#L146) 用 `duration_cast` 而非 `floor`；[L230](file:///home/firma/Documents/my_cpp_projects/clerk/src/time.hpp#L230) 传超过 15 字节的线程名给 `pthread_setname_np` 会直接返回 `ERANGE` 失败，而非注释说的“自动截断”。
- **`noexcept` 函数内调 `std::format` / 用户回调**：[stream_io.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/stream_io.hpp#L32)、[format.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/format.hpp#L84)（`TimeFmt`）、[io_uring_sink.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/io_uring_sink.hpp#L182) 都在 `noexcept` 里调会抛异常的 `std::format` 和 `error_handler`，触发异常即直接 `std::terminate`。
- **`IoUringSink` 块级乱序与阻塞 fsync**：[io_uring_sink.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/io_uring_sink.hpp#L469-L489) 在 `O_APPEND` 下无 `IOSQE_IO_LINK` 地批量提交多个异步写，内核 io-wq 可能乱序落盘，`resubmit_partial` 更会把短写尾部插到后续块后面；[L178](file:///home/firma/Documents/my_cpp_projects/clerk/io_uring_sink.hpp#L178) 每次 `flush` 都调 `fsync` 违背自身设计铁律；[L190-196](file:///home/firma/Documents/my_cpp_projects/clerk/io_uring_sink.hpp#L190-L196) `pending_bytes()` 返回的却是 `pending_cqe_count_`；[L273-310](file:///home/firma/Documents/my_cpp_projects/clerk/io_uring_sink.hpp#L273-L310) 构造抛异常时泄漏 `fd_` 和 `ring_`。
- **`echo.hpp` 死代码分支**：[echo.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/echo.hpp#L78-L90) 中 `is_c_string_v` 对 `decay_t<T>` 判断，导致字符串字面量全部落入第一分支（调 `strlen`），第二分支 `is_char_array_v` 永远不可达。

---

## 二、P1 架构与接口设计问题（为什么现在不好用、难维护）

### 1. 过度模板化制造了“类型地狱”，脱离真实 C++ 工程
当前一个普通 logger 的真实类型是：
```cpp
LoggerPipe<
    AsyncEngineConfig<StringLiteral<3>{"db"}, 262144, QueueFullPolicy::Drop, false>,
    Pattern<Literal<"[">, Time, Literal<"] [">, LogLevelField, Literal<"] ">, Message>,
    ConsoleSink, FileSink
>
```
在真实项目中几乎无法使用：
- **不能作为类的成员字段**：`struct OrderService { clerk::Logger log; };` 写不出来，只能把业务类也模板化。
- **不能跨 `.cpp` / 模块边界传递**：每个函数想收一个 logger 都得写模板并塞进头文件。
- **不能按运行时配置决定 Sink**：生产程序几乎都是读配置文件 / 命令行参数决定“是否开文件日志、是否输出 JSON、开几个 Sink”，编译期 `SinkList<...>` 直接宣判了运行时配置死刑。
- **编译时间与二进制膨胀**：所有后端、Sink、Core、Formatter 全挂在 `SinksType × PatternType × Name` 模板上，哪怕只换个 logger 名字，整个 `AsyncLoggerCore` 和每个调用点的 `trampoline` 都要重新实例化一遍。

### 2. “伪管道” `LoggerPipe` 的复杂度完全不值其收益
- [pipe.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/pipe.hpp) 写了 408 行模板体操，本质只是个**构建器（Builder）**，并不是管道：
  - 节点顺序毫无语义，却伪装成 Unix 管道 `|`；
  - 为了防止中间临时对象启动后台线程，引入了“惰性物化” + `std::shared_ptr<std::once_flag>`，导致**每个 logger 都有额外堆分配**、**每条热路径日志都要多跑一次 `call_once`**、**文件打不开要等到第一条日志才抛异常**（启动阶段发现不了配置错）。
- 真正该由管道/组合表达的 **Per-Sink 独立级别与独立格式**（控制台打 `WARN+` 彩色简版，文件打 `INFO+` 完整版，审计文件打 JSON），这套 DSL 反而完全表达不了。

### 3. 宏接口与无宏接口严重割裂
- 宏接口 `LOG_INFO(logger, "x={}", 1)` 有编译期格式检查、有编译期级别裁剪、有预格式化位置；
- 无宏接口 `logger.info("x={}", 1)` 却因为 [logger_base.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/logger_base.hpp#L28-L45) 用了非模板的 `FormatWithLocation(std::string_view)`，**彻底丢掉了编译期格式字符串检查**——写 `logger.info("x={}", 1, 2)` 或 `logger.info("{:bad}", 1)` 编译全通过，跑起来才报错。
- 实际上 C++20/23 早就支持**带编译期格式检查 + 自动 `source_location` 的无宏接口**：
  ```cpp
  template <typename... Args>
  struct FormatString {
      std::format_string<Args...> fmt;
      std::source_location loc;
      template <typename S>
      consteval FormatString(S const& s, std::source_location l = std::source_location::current())
          : fmt(s), loc(l) {}
  };
  template <typename... Args>
  void info(FormatString<std::type_identity_t<Args>...> fmt, Args&&... args);
  ```
  一条简洁的 `logger.info("user={} cost={}ms", uid, ms)` 就能同时拿到编译期格式校验 + 自动源位置 + 延迟格式化。宏只作为“需要完全零代码生成裁剪（如 `CLERK_TRACE`）或极少数极致场景”的可选语法糖存在即可。

### 4. 编译期 `Pattern<Literal<"[">, ...>` 过于反人类
- 写一个常见格式要堆十几行 `Pattern<Literal<"[">, Time, Literal<"] [">, ...>`，维护和阅读极其痛苦。
- Pattern 格式化在异步模式下完全跑在后端线程，前端热路径根本不碰它；把 Pattern 锁死在 Logger 类型里导致类型爆炸和无法运行时配置。
- 另外当前还留着两个半成品：
  - `LoggerName<StringLiteral N>`（[format.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/format.hpp#L158-L170)）的模板参数 `N` 压根没用，实际读的是 `ctx.logger_name`；
  - `SourceLocation` 和 `SourceLocationFull`（[format.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/format.hpp#L91-L123)）实现逐字完全相同。

### 5. 全局命名空间污染、身份分裂与工程结构混乱
- **命名空间污染**：除了 `echo`、`thread_name`、`SharedBackend` 在 `namespace clerk` 里，其余 30 多个高频名字（`Logger`, `Sink`, `Pattern`, `Time`, `Message`, `Filter`, `LogLevel`, `FileSink`, `console()`, `sync_logger()` 等）全部裸露在全局命名空间，极易与中大型项目冲突。
- **身份分裂**：CMake 工程叫 `ClarityLog`，宏叫 `CLERK_ACTIVE_LEVEL`，命名空间叫 `clerk`，头文件是根目录 `log.hpp`，裸宏叫 `LOG_INFO`。
- **API 断裂**：[shared_backend.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/shared_backend.hpp#L18-L19) 注释里写的 `clerk::shared_logger<"db">(backend)` 在代码库里根本不存在。
- **CMake 与仓库卫生**：`CMakeLists.txt` 全局修改 `CMAKE_CXX_STANDARD` 而非用 `target_compile_features`；没有 `include/clerk/` 公共头目录；根目录混杂着 `extern/`、`log-main/`、`reference/`、`pipeline_log.cpp`、`io_uring_sink.hpp`；且在 [readme.md](file:///home/firma/Documents/my_cpp_projects/clerk/readme.md#L144-L168) 里明文写着“为什么不用 `fwrite_unlocked`”，代码 [stream_io.hpp](file:///home/firma/Documents/my_cpp_projects/clerk/src/stream_io.hpp#L70-L143) 里却全在用 `fwrite_unlocked`。

---

## 三、日常实际需求体检：不臃肿，也不简陋

### 真正刚需（必须做好、做干净）
1. **极简开箱 + 可持有/可注入的 `Logger` 句柄**：默认零配置就能打（`clerk::info("started")`），同时模块间可以创建命名 logger，它是一个**具体、轻量的值语义/句柄类型**，可直接放进类成员、传参、放进 `vector`。
2. **异步与同步统一语义，且多 Logger 默认共享一个 Backend 线程**：正常进程只需要 1 个后台日志线程，而不是每建一个模块 logger 就多起一条线程抢 CPU。同时支持显式独立实例、`ManualPump` 和纯同步模式。
3. **Per-Sink 独立级别与独立 Formatter**：控制台 `WARN+` 彩色简版、主日志文件 `INFO+` 完整版、JSON 审计文件直接消费结构化字段。
4. **无宏优先 + 编译期格式检查 + 零分配热路径**：`log.info("order={} latency={}ms", id, ms)` 默认即享受编译期格式校验 + 自动 `source_location` + 异步延迟格式化零堆分配；仅在需要编译期彻底消除参数求值时提供带前缀的可选宏 `CLERK_TRACE(log, ...)`。
5. **优雅处理大消息**：常规消息（≤ 4 KB）走栈/线程本地缓冲零分配；超长消息（堆栈、长 SQL、JSON）自动扩展而不粗暴 1 KB 截断。
6. **靠谱的 `RotatingFileSink` + 外部 `logrotate` 配合**：真正可用的按大小/按天轮转（命名清晰、重启可恢复、淘汰正确、不每条查时区），并提供 `reopen()` 方便配合 Linux `logrotate` + `SIGHUP`。
7. **基础结构化上下文（轻量 KV）**：支持给日志附加简洁字段（例如 `log.with("req_id", id)` 或 `log.info("done", clerk::kv("ms", 12))`），文本 Sink 渲染成 `done ms=12`，JSON Sink 原生输出 `"ms":12`。
8. **可观测性（Stats）**：提供 `stats()` 查询 `enqueued` / `dropped` / `flushed` / `errors`，方便监控告警。

### 臃肿 / 过度设计 / 应砍掉或移出的东西
- **砍掉 `LoggerPipe` 伪管道与 `once_flag` 惰性物化**：改用普通聚合配置结构体（指定初始化）+ 显式构造，配置错误在构造时立刻暴露。
- **砍掉 `Pattern<Literal<...>>` 类型体操**：换成直观的格式串或自定义 `Formatter` 抽象接口。
- **砍掉 `clerk::echo` / `eecho`**：不属于日志库职责，C++23 已有 `std::println`。
- **砍掉裸露的不安全 `SignalHandler`**：除非重做为严格 async-signal-safe 的独立可选组件，否则半吊子信号处理器比没有更危险。
- **砍掉 `IoUringSink` 的半成品实现（或彻底移到独立可选模块并修掉乱序/fsync）**：普通异步日志后端靠批量聚合写就已经能跑满绝大多数磁盘负载，99% 日常场景不需要绑定 `liburing`。

---

## 四、推荐的重构设计（热冷分离）

### 分层架构

```mermaid
flowchart LR
    subgraph Hot["热路径（前端，极薄模板）"]
        A["log.info / CLERK_TRACE"] --> B["编译期裁剪 + atomic Level 过滤"]
        B --> C["捕获 timestamp + RecordMeta*"]
        C --> D["二进制编码进每线程 SPSC 环<br/>（零堆分配、对齐、支持回绕）"]
        D --> E["仅当 backend sleeping==true 才唤醒"]
    end
    subgraph Cold["冷路径（后端与配置，抽象 OOP 接口）"]
        F["Backend 消费线程"] --> G["解码 + 格式化（动态增长缓冲）"]
        G --> H["Sink 纯虚接口（独立 min_level + Formatter）"]
        H --> I1["ConsoleSink"]
        H --> I2["RotatingFileSink"]
        H --> I3["JsonFileSink"]
    end
    E -.-> F
```

- **热路径（前端，极薄模板，只做最少的活）**：
  1. 编译期裁剪 + 运行时 `atomic<Level>` 快速过滤；
  2. 捕获 `timestamp` + 轻量 `RecordMeta*`（静态/常量元数据，含 `level`、格式串、`source_location`）；
  3. 参数二进制编码写入每线程 SPSC 环形缓冲（无锁、零堆分配、正确对齐、支持变长字符串与回绕帧）；
  4. 仅在后端 `sleeping == true` 时唤醒（零跨核原子争用）。
- **冷路径（后端与配置，干净 OOP 抽象，类型不泄漏到用户代码）**：
  - `Sink` 是纯虚抽象接口（`virtual void write(LogRecord const&) = 0; virtual void flush() = 0;`），每个 Sink 自带自己的 `min_level` 和 `Formatter` 策略；
  - `Formatter` 是纯虚抽象接口（内置 `PatternFormatter` 和 `JsonFormatter`，用户可自由扩展）；
  - `Logger` 是轻量具体句柄（内部持有 `LoggerCore*` 或 `std::shared_ptr<...>` + 名字 + `atomic<Level>`），**没有 Sink/Pattern 模板参数**，可随意当类成员、放容器、做依赖注入；
  - 后端线程、时间/时区缓存、文件轮转、JSON 转义全部封装在 `.cpp` 实现中（或提供可选的 `STATIC`/`HEADER_ONLY` 双形态），极大缩短业务代码的编译时间。

### 理想的新接口预览

```cpp
#include <clerk/clerk.hpp>

// 1. 零配置日常使用（编译期格式检查 + 自动 source_location）
clerk::info("server listening on {}:{}", host, port);

// 2. 生产配置：清晰的数据结构体 + 抽象 Sink，运行时可自由组合，构造即校验
auto runtime = clerk::Runtime::create({
    .mode = clerk::Mode::Async,        // Sync / Async / ManualPump
    .queue_capacity = 256 * 1024,
    .overflow = clerk::OverflowPolicy::Drop,
    .sinks = {
        clerk::makeConsoleSink({
            .min_level = clerk::Level::Warn,
            .color = clerk::ColorMode::Auto,
        }),
        clerk::makeRotatingFileSink({
            .path = "/var/log/app.log",
            .min_level = clerk::Level::Info,
            .max_size = 50 * 1024 * 1024,
            .max_files = 10,
            .pattern = "[%T] [%L] [%t] [%n] %v",
        }),
        clerk::makeJsonFileSink({
            .path = "/var/log/audit.jsonl",
            .min_level = clerk::Level::Info,
        }),
    },
});

// 3. 模块化 Logger 句柄：非模板类型，可直接做类成员、构造函数注入
clerk::Logger db_log = runtime->logger("db");
clerk::Logger http_log = runtime->logger("http");

db_log.info("connected in {}ms", 12);
http_log.warn("slow request", clerk::kv("method", "POST"), clerk::kv("ms", 850));

// 4. 需要彻底消除调试参数求值时，使用带前缀的可选宏
CLERK_TRACE(db_log, "raw packet bytes={}", expensive_dump(pkt));
```

---

## 五、待确认的关键设计决策

1. **分发与构建形态**：标准 CMake 编译库（`include/clerk/` + `src/*.cpp`，编译极快、隐藏实现细节），还是保持纯 Header-Only / 单头文件分发？
2. **C++ 标准版本**：继续定在 **C++23**，还是希望兼容 C++20？
3. **结构化 KV 字段**：是否支持轻量结构化字段（`log.info("msg", kv("k", v))`），还是只聚焦纯格式化文本消息？
4. **仓库整理范围**：重构时是否一并规范 CMake 目标名（统一为 `clerk::clerk`）、目录结构，以及如何处理根目录现存的 `io_uring_sink.hpp`、`pipeline_log.cpp`、`extern/`、`log-main/` 等历史目录？
