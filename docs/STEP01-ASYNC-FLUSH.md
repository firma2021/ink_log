# ink_log 第 1 步 · 修复异步 flush 的重复刷新与睡眠竞态

状态为待实施。本文是交给 DeepSeek 的开发计划。当前基线为 ink_log 0.1.0，C++23，模块化源码在 `src/`，发布单头文件为根目录 `log.hpp`。

## 本轮目标

一次显式 `flush()` 完成后，后端空闲多少次都不应再为这张票刷新 Sink。空队列上新来的刷新请求也必须能单独完成，无需下一条日志帮忙唤醒后端。

先解决这两个问题。后续修改轮询、通知频率和批量输出时，需要用这组回归测试判断刷新行为是否保持正确。本轮验收看实际写入、刷新次数、先后关系和等待能否结束，不设吞吐提升指标。

## 1. 现象与依据

### A. 重复刷新已复现

[AsyncLoggerCore::flush_async](../src/async_core.hpp#L189) 递增 `flush_request` 发票，等待 `flush_done` 覆盖自己的票号。[poll_once](../src/async_core.hpp#L454) 却判断 `pending_flush != 0`。第一次显式刷新后，请求计数持续非零，已经完成的票会在后续空轮次重复触发 `flush_all_sinks()`。

此前在本机用后台线程和计数 Sink 做了三轮独立对照。关闭自动刷新，发一条日志，调用一次 `flush()`，再每隔 10 ms 发一条，共四条。以下统计都在析构前读取。

| 版本 | write 次数 | Sink flush 次数 |
|---|---:|---:|
| 当前源码，三轮一致 | 5 | 5 |
| 仅比较请求与完成票号的临时原型，三轮一致 | 5 | 1 |

10 ms 只是复现条件。调度可能合并批次，回归测试应断言无额外刷新，避免要求旧版每次恰好多刷四次。这里统计的是 Sink 调用次数，不表示发生了五次磁盘持久化。

### B. 空队列可能漏唤醒，来自代码检查

[consume_loop](../src/async_core.hpp#L328) 当前存在以下交错，尚未用独立实验复现。

1. 消费者空轮次结束，检查请求和完成票号相等。
2. 调用线程申请新票，递增 `wake_counter` 并通知。
3. 消费者此时才读取 `expected`，读到了已经递增的计数。
4. 队列依旧为空，消费者按新值进入 `wait(expected)`，调用线程在等待票据完成。若没有新事件，两端都可能继续等待。

A 的条件修改不能单独解决 B。先用可控时序验证 B，保留对旧版和修复版的观察结果。普通压力测试没挂起也要如实记录。

## 2. 实施边界

- 生产逻辑集中在 [src/async_core.hpp](../src/async_core.hpp)。阅读 [AsyncLogger::flush](../src/async_logger.hpp#L142)、[SharedBackend::flush](../src/shared_backend.hpp#L88) 和 [Sink 分发](../src/sink_list.hpp) 了解调用关系。
- 建议新增 `test/24_async_flush_test.cpp`，加入 [test/CMakeLists.txt](../test/CMakeLists.txt) 的 `UNIT_TEST_SOURCES`。测试包含 `../log.hpp`，遵循现有 Catch2 风格。现有 [test/20_features_test.cpp](../test/20_features_test.cpp#L126) 用的 StringSink 对 flush 是空操作，无法检测刷新次数。
- 只修改这项任务需要的文件。每次修改模块源码后重新生成根目录 `log.hpp`。生成工具会维护 `.amalgamate/log.hpp.manifest`。不要手改生成头文件、改公共 API、删除原有测试或修改 `extern/`。
- 保留现有有限生产、队列排空后刷新的语义。持续写入时的刷新边界、并发销毁、票号回绕、SPSC 布局和自适应轮询另行设计。本轮不移除后台的逐条通知，不调整消息格式、Sink 架构或错误处理策略。

## 3. 建议顺序

### 先做回归测试

实现测试专用 CountingSink，外部共享状态的寿命覆盖后端退出。用互斥锁和条件变量或等价同步记录写入内容、调用次数及每次 flush 时已写入的条数。断言放在测试线程。所有计数在明确的观察点读取，区分正常工作和 stop、析构的额外刷新。

| 用例 | 必须验证的行为 |
|---|---|
| 已完成票据与空轮次 | 先写入并显式刷新一次，再发送普通消息，确认已写入并实际经过空轮次。没有新票和自动刷新条件时，累计只刷新一次。再发起一次显式刷新，累计为两次，第二次覆盖全部消息。 |
| 睡眠窗口中的新票 | 空队列下，在旧代码检查完票号、即将读取唤醒计数时发出请求。修复后单靠该请求即可返回，观察到 Sink 刷新。 |
| 无数据的连续显式刷新 | 顺序发起两次独立请求，每次都能完成。不能用“没有新数据就直接返回”规避问题。 |
| 并发请求 | 多个线程对同一已构造的 Core 或 Logger 发起刷新。有限生产结束后所有等待者返回，已提交消息恰好交付一次。允许同一轮合并多个待处理票据。 |
| 自动刷新与手动驱动 | 用计数 Sink 确认 `FlushOn` 和 `FlushEvery` 仍能独立触发，选择可控批次。覆盖 ManualPump 主动排空与 SharedBackend 刷新，避免断言每个票号必须对应一次独立物理刷新。 |

测试实现建议如下。

- 可以用仅在新测试目标启用的窄测试钩子，在空轮次结束和即将睡眠时用闩锁控制进度。钩子应在正式构建中完全消失，不增加公共接口、运行时分支或对象成员。若能以更简单方式稳定覆盖，优先用简单方式。
- 对 B，确认调用线程已经发票且完成通知后，再允许消费者继续。修复后可将同一暂停点保留在读取唤醒计数之前。等待完成设截止时间，超时后先解除闩锁、补发救援通知并收回线程，再报告失败。救援通知不能计为正常成功。CTest 再设进程级超时兜底。
- 对 A，适合在下一次空轮次结束时读取计数，测试期间不要用另一次 `flush()` 当作观察空轮次的手段。仅凭 `sleep_for` 或刚收到一次 write 通知无法证明已完成空轮次。
- 先保留旧逻辑执行新测试并记录失败。若添加测试钩子，旧版和修复版均使用等价钩子。保留一条不开钩子的公开 API 验证路径。

### 再修复异步核心

1. 在 `poll_once()` 中只处理尚未完成的票据。以本轮观察到的请求票号为上限，维持原有排空条件。先实际调用 Sink flush，再发布该票号并通知等待者。刷新期间新到的票留待后续处理，不能用刷新结束后重读的请求号直接结算。不要把请求号清零。
2. 在 `consume_loop()` 中先取得唤醒计数快照，再做睡眠前的最终检查，至少覆盖运行状态、未完成票据和已发布数据。任一项要求继续工作时回到消费循环。只有确认可以睡眠时才等待同一份快照。保留必要的 acquire/release 同步，说明请求落在快照之前、之后时如何被观察到。
3. 避免在每条消息路径增加共享写操作。不要用固定短睡眠、持续忙轮询、周期性强制刷新或反复通知来掩盖竞态。保持手动模式现有行为。
4. 检查无票空闲、已完成票空闲、待处理票、自动刷新和停止唤醒几个分支。不要借机重写 stop 或扩大对象生命周期契约。

## 4. 构建与验收

以下从项目根目录执行，使用独立构建目录。新增测试前已有 20 个 CTest 目标，按上述文件名注册后预期 21 个。先跑基线，再只加入新测试和必要钩子，最后改生产逻辑。每次源码变化后都重新生成单头文件，避免测到旧版本。

```bash
set -u
work=$(mktemp -d)
printf '验证目录 %s\n' "$work"
cmake -S . -B "$work/release" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build "$work/release" --parallel 4
ctest --test-dir "$work/release" --timeout 60 --output-on-failure
```

加入测试后执行以下命令。保留首次失败输出，确认原因再改生产逻辑。修复后重复执行同一组命令。

```bash
python3 amalgamate.py src/log.hpp -o log.hpp --force
cmake --build "$work/release" --target 24_async_flush_test --parallel 4
ctest --test-dir "$work/release" -R '^ink_log\.24_async_flush_test$' \
  --no-tests=error --timeout 20 --output-on-failure
```

修复后在同一终端完成验收。若终端已关闭，重新设置 `work` 为上面打印的目录。

```bash
ctest --test-dir "$work/release" -R '^ink_log\.24_async_flush_test$' \
  --no-tests=error --repeat until-fail:50 --timeout 20 --output-on-failure
cmake --build "$work/release" --parallel 4
ctest --test-dir "$work/release" --timeout 60 --output-on-failure

cmake -S . -B "$work/debug" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build "$work/debug" --parallel 4
ctest --test-dir "$work/debug" --timeout 60 --output-on-failure

python3 amalgamate.py src/log.hpp -o "$work/log.hpp" --force
cmp log.hpp "$work/log.hpp"
```

如环境支持，可补跑 ThreadSanitizer，记录工具链或运行环境限制。原有用例若有失败或超时，先与基线对照，不得通过放宽断言、跳过测试或延长休眠使其通过。

## 5. DeepSeek 交付内容

提交回复时列出变更文件、两处根因和修复依据、旧版与修复版的写入和刷新计数、睡眠窗口复现结果、Debug 和 Release 的通过数、重复测试结果、单头文件一致性以及尚未验证的边界。提供实际执行的命令和失败日志位置。完成本步后停止。

后续候选按独立改动拆分，先检查队列边界、超大记录与 Block 的进度保证，再做手动模式跳过通知、消除重复 strlen、修正多行检测和宏惰性求值。确认正确性基线后，再比较紧凑帧、通知策略和直接格式化的性能。
