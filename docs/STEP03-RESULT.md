# ink_log Step 03 实施报告：flush 票据回绕、持续写入边界与并发生命周期

状态：已完成本阶段实现与验证，等待独立审查。

本阶段处理 Step 01 / Step 02 报告中明确遗留的三项：`uint32_t` 票号回绕、持续写入下全局 flush 边界、`stop()` / `flush_async()` / 手动 poll 并发销毁与刷新交错。

## 1. 修改文件

- `src/memory.hpp`
  - 新增 `SpscRingBuffer::write_position_snapshot()` 与 `read_position_snapshot()`，以 acquire 语义提供已发布写位置和已提交读位置快照。
  - 测试钩子增加 `after_flush_ticket`、`on_stop_begin`（仍只在 `INK_LOG_ASYNC_TEST_HOOKS` 宏下存在，正式构建完全消失）。
- `src/async_core.hpp`
  - `ThreadContext` 新增 `flush_target` 绝对写位置水位（原子）。
  - flush 票据计数由 `uint32_t` 扩展为 `uint64_t`，并引入半区间有符号差的 `ticket_before` / `ticket_reached` 回绕安全比较。
  - `flush_async()`：在 `lifecycle_mutex` 下捕获所有活跃上下文的写位置目标并发布票据；先捕获目标再发布票据；与 `stop()` 的 Stopping 状态等待串行；等待使用 `ticket_reached`。
  - `poll_once()`：在轮次开始时观察 `pending_flush` 上限；当 `read_position >= flush_target`（全部活跃上下文）时即刷新 Sink 并结算观察到的票据，不再要求队列完全空闲；同轮 `need_flush` 已刷新时避免重复刷新。
  - `consume_loop()` 的空闲检查与睡眠前检查改用回绕安全票据比较。
  - `flush_all()`：改为 `consumer_mutex` 串行 + 按调用时捕获的目标位置循环排空（覆盖普通映射跳尾标记跨多 span 的情况），最后统一报告丢弃并刷新 Sink。
  - 生命周期状态机 `Created / RunningBackground / RunningManual / Stopping / Stopped`：
    - `start()` 在 lifecycle 锁下创建线程并设置状态，重复启动为无操作。
    - `stop()` 并发幂等；先设置 Stopping、停止并 join 后台线程，再在 `consumer_mutex` 下执行 `flush_all()`，最后才结算全部等待中的 flush 票据并通知；并发第二个 `stop()` 等待首轮完成后返回。
    - `flush_async()` 在 Stopping 期间等待状态转换，不在后台线程未退出时并发调用 `flush_all()`。
    - 手动 `poll()`、`flush_sinks_now()`、`flush_all()` 通过 `consumer_mutex` 串行化。
  - 增加 `capture_flush_targets()`、`all_flush_targets_reached()`、`settle_flush_done_to()`、`capture_context_targets()`。
  - 增加仅测试宏观测的票据种子与比较辅助方法 `test_set_flush_ticket_counters()`、`test_ticket_reached()`。
- `test/27_async_lifecycle_test.cpp`（新增）
  - 覆盖票据回绕比较、种子票据回绕实际刷新、目标边界排除后注册上下文、stop 与 flush 等待者顺序、ManualPump 并发 poll/flush、stop/flush 并发压力。
- `test/CMakeLists.txt`
  - 注册 `27_async_lifecycle_test`，启用 `INK_LOG_ASYNC_TEST_HOOKS`，配置 CTest `TIMEOUT 20`。
- `log.hpp`
  - 通过 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 重新生成（24 个文件，180720 字节），未手改。
- `docs/STEP03-RESULT.md`（本报告）

未修改公共 API、消息格式、Sink 架构、自动 FlushOn/FlushEvery 语义或 `QueueFullPolicy` 策略。

## 2. 设计依据与语义

### 2.1 票据回绕安全

- 内部请求/完成计数改为单调 `uint64_t`。
- 判断先后使用 `static_cast<std::int64_t>(lhs - rhs) < 0`，在相差小于 `2^63` 的范围内对 `UINT64_MAX -> 0` 回绕仍保持正确序关系。
- 测试专用方法可在启动前把计数种子设为 `UINT64_MAX - 1`，随后实际发起多次 flush 跨越回绕；测试同时直接验证比较函数在回绕附近的有序性。
- 理论上若等待者跨越超过 `2^63` 张票据仍存在不可区分性；这在 64 位计数下不可实际达到，已在遗留问题中记录。

### 2.2 持续写入下的全局 flush 边界

- 旧语义把票据结算绑定在“本轮无数据且队列全空”上；只要生产者持续写入，flush 可能永久饥饿。
- 新语义在发布票据前捕获每个已注册 `ThreadContext` 的已发布写位置高水位（单调取最大值），写入 `flush_target.read_position_snapshot()` 达到全部目标后即认为该批次之前的消息已被消费并写入 Sink。
- 结算条件不再依赖 `!any_data && !has_pending_data()`：
  - 调用 flush 前已提交的消息（线性化点为目标捕获时刻）保证被排空和刷新；
  - 目标捕获后新到达的消息/新注册线程不阻塞旧票据；
  - 消费者可能顺带处理部分更新消息，不保证将其排除，但不会漏掉目标前消息。
- `pending_flush` 在本轮开始处理前观察，刷新期间新到的票据留待后续轮次，不能用刷新结束后重读的请求号提前结算。
- 若同轮已经由 `need_flush` 执行过 Sink 刷新，且目标已达到，则不重复刷新，仍正确结算观察到的票据。
- `flush_all()` 使用调用时快照目标，循环消费所有目标上下文，能处理普通映射跳尾标记导致的多个连续 span；避免只消费第一段就留下跨边界帧。持续生产者只影响目标之后的数据，不会阻塞该次手动/停止刷新。

### 2.3 并发生命周期

- 旧 `flush_async()` 在观察到 `!running` 后直接 `flush_all()`，在 `stop()` 尚未 join 后台线程时可能与后台消费者并发访问 ring/Sink；旧 `stop()` 在 `flush_all()` 前结算票据，等待者可能在 Sink 刷新完成前返回。
- 新生命周期用 `lifecycle_mutex`/`lifecycle_cv` 管理状态转换：
  - 后台票据只允许在 `RunningBackground` 状态且在锁内捕获目标并取号，`stop()` 进入 Stopping 后不会再有新票漏结算；
  - `stop()` 先 join 后台线程再 `flush_all()`，最后结算 `flush_done` 并唤醒等待者，保证等待者返回时 Sink 刷新已完成；
  - 手动 `poll()`/`flush_sinks_now()`/`flush_all()` 以 `consumer_mutex` 串行，避免多个外部消费者或 flush 同时读写同一 SPSC 队列/Sink；后台消费者路径仍是单一线程，不增加每消息锁。
- `flush_async()` 在 Stopping 期间等待状态完成；完成后按停止/手动路径直接 `flush_all()` 同步刷新。

## 3. 失败复现与临时故障注入

所有故障注入均只修改 `/tmp/ink_log_step03/faultproj` 中的临时 `log.hpp` 副本，未保留在项目源码或根目录 `log.hpp` 中；最终 `cmp` 通过。

### 3.1 故障 1：回绕时使用普通 `<` 比较

临时把 `ticket_before` 替换为 `return lhs < rhs;`：

```text
Flush ticket comparison is safe across uint64 wraparound
REQUIRE_FALSE( TestCore::test_ticket_reached(max_ticket, 0) )
with expansion:
  !true
```

退出码 42，日志 `/tmp/ink_log_step03/fault_ticket_cmp.log`。

### 3.2 故障 2：恢复旧“队列全空”结算条件

临时把 `poll_once()` 的票据结算替换为旧条件 `pending != completed && !any_data && !has_pending_data()`：

```text
Flush boundary excludes contexts registered after target capture
REQUIRE( flusher_completed )
with expansion:
  false
```

退出码 42，日志 `/tmp/ink_log_step03/fault_flush_boundary.log`。测试在超时后按可控流程释放 HOLD 闸门并安全收回线程，超时仅作为失败判定，不作为成功。

### 3.3 故障 3：恢复旧 stop 结算顺序

临时恢复旧 `poll_once` 条件，并把 `stop()` 改为先 `settle_flush_done_to` 再 `flush_all()`（加一次 `yield` 暴露等待者唤醒顺序）：

```text
Concurrent stop wakes flush waiters only after sink flush completed
REQUIRE( observed_flush[static_cast<std::size_t>(i)] )
with expansion:
  0
```

退出码 42，日志 `/tmp/ink_log_step03/fault_stop_order.log`。

### 3.4 故障 4：移除 ManualPump consumer 串行化

临时删除 `poll()`、`flush_all()`、`flush_sinks_now()` 的 `consumer_mutex` 加锁：

```text
ManualPump concurrent poll and flush serialize consumption
REQUIRE( state.writes == static_cast<std::size_t>(count) )
with expansion:
  2200 (0x898) == 200
```

重复/丢失消费被测试捕获，日志 `/tmp/ink_log_step03/fault_manual.log`。

## 4. 测试覆盖矩阵

`27_async_lifecycle_test` 共 6 个用例：

1. **Flush ticket comparison is safe across uint64 wraparound**：直接验证 `ticket_reached` 在 `UINT64_MAX`、`0`、`1` 回绕附近的有序性。
2. **Seeded flush tickets wrap and still drain exactly once**：计数种子设为 `UINT64_MAX - 1` 后实际执行 3 次显式 flush（票据 `MAX`、`0`、`1`），逐步校验内容完整与 Sink flush 次数。
3. **Flush boundary excludes contexts registered after target capture**：
   - 主线程上下文消息 `A` 在 Sink 中被闸门暂停；
   - flush 线程捕获目标并取票（通过 `after_flush_ticket` 同步）；
   - 新线程注册第二个上下文并提交 `HOLD`；
   - 解除 A 后，新实现必须在 `HOLD` 仍被 Sink 闸门阻塞时完成 flush；`HOLD` 释放后两条消息均恰好一次。
4. **Concurrent stop wakes flush waiters only after sink flush completed**：
   - 后台消费者暂停在首个 Sink write；
   - 4 个线程分别 `flush_async()`，用票据钩子确认全部取号；
   - 并发 `stop()`，用 `on_stop_begin` 确认已进入停止流程后释放消费者闸门；
   - 校验 4 个等待者全部返回、`stop()` 完成、每个等待者返回时已观察到至少一次 Sink flush、输出恰好一次。
5. **ManualPump concurrent poll and flush serialize consumption**：
   - 手动模式下主线程提交 200 条，3 个线程并发 `poll()`，1 个线程并发 16 次 `flush_async()`；
   - 校验输出与 200 条期望文本完全一致、无重复无丢失。
6. **Concurrent stop and flush orchestration preserves exactly-once output**：
   - 10 轮压力；每轮 30 条消息，3 个 flush 线程与 1 个 stop 线程在 barrier 后同时启动；
   - 校验全部线程返回、输出恰好一次、核心可重复安全销毁。

同时既有 24/25/25 fallback/26 号回归全部继续通过。

## 5. 验证结果

- Release 全量：25/25 通过。
- Debug 全量：25/25 通过。
- 专项回归测试（24、25、25 fallback、26、27）连续 50 轮：
  - Release：50 轮全部通过；
  - Debug：50 轮全部通过。
- ASan + UBSan：`25_spsc_wrap_test`、`25_spsc_fallback_test`、`26_overflow_policy_test`、`27_async_lifecycle_test` 通过（退出码 0），日志 `/tmp/ink_log_step03/asan_test.log`。
- TSan：`24_async_flush_test`、`25_spsc_wrap_test`、`25_spsc_fallback_test`、`26_overflow_policy_test`、`27_async_lifecycle_test` 通过（退出码 0），日志 `/tmp/ink_log_step03/tsan_test.log`。
- 单头文件一致性：`amalgamate.py` 生成 24 个文件（180720 字节），`cmp log.hpp /tmp/ink_log_step03/header_final_check.hpp` 返回 0。
- `ink_log.27_async_lifecycle_test` 的 CTest `TIMEOUT` 为 20，已在生成的 `CTestTestfile.cmake` 中核对。

## 6. 实际执行命令

```bash
cd /home/firma/Documents/my_cpp_projects/ink_log
work=/tmp/ink_log_step03

# 重新生成单头文件
python3 amalgamate.py src/log.hpp -o log.hpp --force

# Release 全量
cmake -S . -B "$work/release" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build "$work/release" --parallel 4
ctest --test-dir "$work/release" --timeout 60 --output-on-failure

# Debug 全量
cmake -S . -B "$work/debug" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build "$work/debug" --parallel 4
ctest --test-dir "$work/debug" --timeout 60 --output-on-failure

# 专项 50 轮
ctest --test-dir "$work/release" \
  -R '^ink_log\.(24_async_flush_test|25_spsc_wrap_test|25_spsc_fallback_test|26_overflow_policy_test|27_async_lifecycle_test)$' \
  --no-tests=error --repeat until-fail:50 --timeout 20 --output-on-failure
ctest --test-dir "$work/debug" \
  -R '^ink_log\.(24_async_flush_test|25_spsc_wrap_test|25_spsc_fallback_test|26_overflow_policy_test|27_async_lifecycle_test)$' \
  --no-tests=error --repeat until-fail:50 --timeout 20 --output-on-failure

# ASan + UBSan
cmake -S . -B "$work/asan" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
  -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=address,undefined'
cmake --build "$work/asan" --target 25_spsc_wrap_test 25_spsc_fallback_test 26_overflow_policy_test 27_async_lifecycle_test --parallel 4
ctest --test-dir "$work/asan" \
  -R '^ink_log\.(25_(spsc_wrap|spsc_fallback)_test|26_overflow_policy_test|27_async_lifecycle_test)$' \
  --no-tests=error --timeout 60 --output-on-failure > "$work/asan_test.log" 2>&1

# TSan
cmake -S . -B "$work/tsan" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=thread'
cmake --build "$work/tsan" --target 24_async_flush_test 25_spsc_wrap_test 25_spsc_fallback_test 26_overflow_policy_test 27_async_lifecycle_test --parallel 4
ctest --test-dir "$work/tsan" \
  -R '^ink_log\.(24_async_flush_test|25_spsc_wrap_test|25_spsc_fallback_test|26_overflow_policy_test|27_async_lifecycle_test)$' \
  --no-tests=error --timeout 60 --output-on-failure > "$work/tsan_test.log" 2>&1

# 单头文件一致性
python3 amalgamate.py src/log.hpp -o "$work/header_final_check.hpp" --force
cmp log.hpp "$work/header_final_check.hpp"
```

故障注入在 `/tmp/ink_log_step03/faultproj` 临时副本中通过 `python3` 修改复制后的 `log.hpp` 并用 `g++ -std=c++23 -O2 -pthread -DINK_LOG_ASYNC_TEST_HOOKS` 编译运行测试，日志为 `/tmp/ink_log_step03/fault_{ticket_cmp,flush_boundary,stop_order,manual}.log`。

## 7. 遗留问题

- 64 位票据的半区间比较在理论上仍受 `2^63` 张未结算票据差限制；实际运行不可达到，未做额外分段设计。
- 全局 flush 的线性化点定义为“捕获目标写位置时”；目标捕获与票据递增在 lifecycle 锁内紧邻，但两者之间的并发写入被包含在目标内，目标之后的并发写入不保证包含在本次 flush 中；消费者可能顺带处理更新的消息，不作排除保证。
- 手动 `AsyncLogger::flush()` 外层仍使用 `while (core->poll())` 语义（为保留手动模式 flush 过程中的 FlushEvery/FlushOn 统计路径）；核心 `poll()`、`flush_all()`、`flush_sinks_now()` 已串行化，但极端持续生产者下手动 pipeline flush 的循环仍可能持续追赶，后续如需与后台一致的固定边界可单独收敛。
- 后台 `consume_loop()` 的热路径仍保持无消费者互斥锁；信号处理函数中直接调用 `flush_all()` 并非 async-signal-safe（既有设计限制），不在本阶段修改范围内。
- 仅验证 Linux x86-64 / GCC 16.2.1；Windows 未编译运行。
- `LoggerPipe` 惰性物化与并发首次访问等既有 review 项未在本轮展开。
