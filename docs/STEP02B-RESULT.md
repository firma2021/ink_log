# ink_log Step 02B 实施报告：区分暂时满与永远无法提交

状态：已完成 02B 实现与验证，等待独立审查。

## 1. 修改文件

- `src/async_logger.hpp`
  - 新增帧长度检查辅助：变长数据累加采用溢出检查，对齐后帧长检查 `size_t` 上界与 `uint32_t` 帧长表示范围，并在 `post()` 与 `post_formatted()` 中校验实际队列容量。
  - 所有检查均在 `static_cast<std::uint32_t>`、写入区间获取和 `wait_for_space()` 之前执行。
  - 新增 `reject_frame()`：`QueueFullPolicy::Block` 抛出 `std::length_error`（含明确原因）；`Drop` 递增 `ThreadContext::dropped_count` 记一次可观察丢弃。拒绝后正常小消息仍可入队。
  - `post()` / `post_formatted()` 都使用同一校验与拒绝路径。
- `src/async_core.hpp`
  - 新增 `report_dropped()`，统一把每个 `ThreadContext` 的 `dropped_count` 通过 `read_dropped()`（exchange 归零）上报，避免重复报告。
  - `poll_once()` 在 `read_span()` 为空时也检查并上报丢弃，修复“只有当随后恰好有成功入队或消费时才报告 Drop”的问题。
  - `flush_all()` 同样上报丢弃，覆盖 ManualPump / 析构 / core 强制 flush 路径。
- `src/memory.hpp` / `src/async_core.hpp`
  - 将既有测试钩子声明移到 `memory.hpp` 统一管理，并在 `wait_for_space()` 进入等待前新增 `on_block_wait_enter` 测试钩子；全部仅在 `INK_LOG_ASYNC_TEST_HOOKS` 宏下存在，正式构建完全消失。
- `test/26_overflow_policy_test.cpp`（新增）
  - 覆盖 Block/Drop 超大帧、恰好等于容量、比容量小一个对齐单位、大于容量、帧长表示范围、纯丢弃后 flush、拒绝后正常消息、真实 flush_all 上报、后台与 ManualPump 外置消费者满队列恢复。
- `test/22_manual_pump_test.cpp`
  - 删除 `if (drops > 0) REQUIRE(drops > 0)` 循环论证，改为明确 `REQUIRE(drops > 0)`。
- `test/CMakeLists.txt`
  - 注册 `26_overflow_policy_test`，启用 `INK_LOG_ASYNC_TEST_HOOKS`，配置 CTest `TIMEOUT 20`。
- `log.hpp`
  - 通过 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 重新生成（24 个文件，174001 字节），未手改。
- `docs/STEP02B-RESULT.md`（本报告）

未修改公共 API、通知策略、格式化引擎或全局架构；未实施 02A 之外的性能优化。

## 2. 设计依据与兼容性影响

### 2.1 帧长度检查顺序

`post()` 与 `post_formatted()` 在写入任何内容前依次检查：

1. 变长区长度求和是否发生 `size_t` 溢出（`add_checked_length`）；
2. `fixed_end + variable_size` 是否溢出；
3. 对齐补齐 `align_up(...)` 是否溢出；
4. 对齐后的 `total_size` 是否超过 `uint32_t` 帧长字段表示范围；
5. `total_size` 是否超过当前线程实际队列 `ring_buf.capacity()`。

任一项失败都不会进入 `acquire_write_span()` / `wait_for_space()`，因此不会无限等待，也不会把超大尺寸窄化为 `uint32_t`。

策略与兼容性：

- `Block`：抛出 `std::length_error`，消息为 `AsyncLogger: frame size exceeds buffer capacity` 或 `AsyncLogger: frame size overflow or exceeds uint32_t range`。之前这类帧会永久等待，现在变为明确异常；这是 02B 要求的行为变更。
- `Drop`：拒绝该帧并递增 `dropped_count`，随后通过后端 poll/flush 可观察上报；正常小消息不受影响。
- 正常后台 `Block` 等待空间、有限生产后全部交付的语义保持不变。

### 2.2 Drop 可观察性

- `dropped_count` 由生产线程在拒绝时累加，后端通过 `report_dropped()` 调用 `read_dropped()`（`exchange(0)`）并上报一次，保留既有错误文本 `"{} messages dropped due to buffer overflow"`。
- `poll_once()` 在 span 为空的分支也会上报；`flush_all()` 也上报，覆盖非后台 flush 路径。
- 纯丢弃后显式 flush 已验证上报；没有新增 Drop 时立即 `notify` 来改变通知策略，因此 Drop 的观察时机仍是下一次后端 poll/flush，显式 flush 保证可见。若后续还有成功入队，也不会掩盖或重复纯丢弃计数。
- 原测试中的循环论证 `if (drops > 0) REQUIRE(drops > 0)` 已修正为明确断言。

### 2.3 ManualPump 与 Block 契约

最终契约：

- `ManualPump` 明确支持一个独立的外部消费者线程与生产者并发调用 `poll()`；这是本次优先保留并验证的可正常推进路径。
- 生产者 `Block` 满队列时等待外部消费者释放空间；测试用后台消费者和 ManualPump 外部消费者两条路径验证暂停→满→解除→恢复完整顺序交付。
- 单线程 `ManualPump`（同一线程既生产又负责 poll）在队列满时无法从自身未来 poll 获得进展，继续保留 `Block` 阻塞语义：不偷偷调用 `poll()`（避免多消费者）、不静默改为 Drop。该组合在满队列时属于明确不支持的阻塞契约，使用者应使用外部消费者线程或选择 Drop。
- 所有可能阻塞的回归用例均配置 CTest 进程级 `TIMEOUT 20`，并使用显式条件变量等待与 `blocked_seen` 断言，不把超时当作成功。

## 3. 旧版失败证据与临时故障注入

### 3.1 旧 02B 逻辑基线（保留 02A 修复与测试钩子）

- 后台 Block 超大帧（容量 4096，`std::string(4097, 'a')`）：独立进程超时退出码 124。
- Block `post_formatted` 超小容量（容量 64，帧 80）：超时退出码 124。
- Block 帧长表示范围测试：超时退出码 124。
- Drop 纯超大帧丢弃后 flush：`REQUIRE(state.errors.size() == 1)` 实际 `0 == 1`，退出码 42。
- Drop `post_formatted` 纯丢弃后 flush：`0 == 1`，退出码 42。

日志位于 `/tmp/ink_log_step02b/old_*.log`。

### 3.2 临时副本故障注入

所有故障注入均在 `/tmp/ink_log_step02b/faultproj` 的临时 `log.hpp` 副本中完成，项目源码与根目录 `log.hpp` 未保留注入代码；最终 `cmp` 通过。

1. 删除容量检查后：
   - 后台 Block 超大帧测试挂起，外部 `timeout 5s` 返回 124，日志 `/tmp/ink_log_step02b/fault_capacity.log`。
   - `post_formatted` 超小容量测试同样挂起，返回 124，日志 `/tmp/ink_log_step02b/fault_capacity_postformatted.log`。
2. 删除 `poll_once()` 空 span 的丢弃上报后：
   - 纯丢弃后 flush 测试失败：`0 == 1`，退出码 42，日志 `/tmp/ink_log_step02b/fault_drop.log`。
3. 曾尝试仅删除帧长表示检查而保留容量检查：该测试仍通过，因为伪造的超大 `string_view` 尺寸同时超过 4096 容量，容量检查先拒绝；因此该注入不能单独隔离表示范围分支，表示范围检查由旧版超时证据、代码路径检查和正常测试覆盖，报告中明确记录该限制。

## 4. 测试覆盖矩阵

新增 `26_overflow_policy_test` 共 11 个用例：

- Block 超大帧：容量 4096 + 帧大于容量，抛 `std::length_error`，随后正常小消息交付且无丢弃。
- Block `post_formatted`：容量 64，纯文本帧大于容量抛异常，随后正常消息交付。
- Block 帧长表示范围：构造长度 `UINT32_MAX` 的 `string_view`，抛出 `length_error` 且不访问/写入数据；随后正常消息交付。
- Block 边界：通过运行时测量基础帧大小，不硬编码平台大小，验证恰好等于容量、比容量小一个对齐单位、比容量大一个对齐单位三种情况；前两者完整交付，大于容量抛异常，随后小消息交付。
- Drop 纯丢弃：单次与连续两次超大帧在无成功入队时也能在显式 flush 后上报累计次数；随后小消息交付且不重复上报。
- Drop `post_formatted` 纯丢弃：容量 64 超帧被丢弃并可观察，随后正常小消息交付。
- Drop 边界：恰好等于容量和容量减一个对齐单位交付，大于容量丢弃并上报，随后小消息交付。
- ManualPump Drop 纯丢弃：显式 flush 路径上报，随后小消息交付。
- Manual core `flush_all()` Drop 纯丢弃：直接调用 `flush_async()`（manual 分支进入 `flush_all`）后仍可观察丢弃，随后正常消息交付。
- 后台 Block 闸门恢复：容量 4096，消费者在 Sink write 被闸门暂停，生产者进入 `wait_for_space()` 由测试钩子记录 `fired`；断言 `paused_seen`、`blocked_seen`、`producer_completed` 均通过后解除闸门；验证 300 条消息顺序与完整内容。
- ManualPump 外置消费者 Block 恢复：同一线程安全契约，独立消费者线程调用 `poll()` 被闸门暂停，生产者满队列等待并由 `on_block_wait_enter` 确认进入等待；解除闸门后恢复，300 条消息完整有序；消费者退出后主线程 flush 并核对全文。

另外，既有 24 号 flush 回归测试继续通过；22 号 ManualPump 测试改为明确 `REQUIRE(drops > 0)`。

## 5. 验证结果

- Release 全量：24/24 通过。
- Debug 全量：24/24 通过。
- 专项回归测试（24 号、25 号、25 号 fallback、26 号）连续 50 轮：
  - Release：50 轮全部通过；
  - Debug：50 轮全部通过。
- ASan + UBSan：`25_spsc_wrap_test`、`25_spsc_fallback_test`、`26_overflow_policy_test` 通过，退出码 0，日志 `/tmp/ink_log_step02b/asan_test.log`。
- TSan：`24_async_flush_test`、`25_spsc_wrap_test`、`25_spsc_fallback_test`、`26_overflow_policy_test` 通过，退出码 0，日志 `/tmp/ink_log_step02b/tsan_test.log`。
- 单头文件一致性：`amalgamate.py` 生成 24 个文件（174001 字节），`cmp log.hpp /tmp/.../header_final_check.hpp` 返回 0。
- 新目标 `ink_log.26_overflow_policy_test` 已确认 CTest 属性 `TIMEOUT "20"`。

## 6. 实际执行命令

```bash
cd /home/firma/Documents/my_cpp_projects/ink_log
work=/tmp/ink_log_step02b

# 修改逻辑前，使用新测试对旧 02B 逻辑做失败对照
python3 amalgamate.py src/log.hpp -o log.hpp --force   # 仅测试钩子合入旧逻辑
cmake -S . -B "$work/release" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build "$work/release" --target 26_overflow_policy_test --parallel 4
timeout 5s "$work/release/test/26_overflow_policy_test" \
  "Block rejects an oversized frame and delivers the next message" \
  > "$work/old_Block_rejects_an_oversized_frame_and_delivers_the_next_message.log" 2>&1   # 124

# 实现 02B 后重新生成单头文件
python3 amalgamate.py src/log.hpp -o log.hpp --force

# Release 全量
cmake --build "$work/release" --parallel 4
ctest --test-dir "$work/release" --timeout 60 --output-on-failure

# Debug 全量
cmake -S . -B "$work/debug" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build "$work/debug" --parallel 4
ctest --test-dir "$work/debug" --timeout 60 --output-on-failure

# 专项 50 轮
ctest --test-dir "$work/release" \
  -R '^ink_log\.(24_async_flush_test|25_spsc_wrap_test|25_spsc_fallback_test|26_overflow_policy_test)$' \
  --no-tests=error --repeat until-fail:50 --timeout 20 --output-on-failure
ctest --test-dir "$work/debug" \
  -R '^ink_log\.(24_async_flush_test|25_spsc_wrap_test|25_spsc_fallback_test|26_overflow_policy_test)$' \
  --no-tests=error --repeat until-fail:50 --timeout 20 --output-on-failure

# ASan + UBSan（映射/序列化/策略测试）
cmake -S . -B "$work/asan" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
  -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=address,undefined'
cmake --build "$work/asan" --target 25_spsc_wrap_test 25_spsc_fallback_test 26_overflow_policy_test --parallel 4
ctest --test-dir "$work/asan" \
  -R '^ink_log\.(25_(spsc_wrap|spsc_fallback)_test|26_overflow_policy_test)$' \
  --no-tests=error --timeout 60 --output-on-failure > "$work/asan_test.log" 2>&1

# TSan（并发/闸门/恢复测试）
cmake -S . -B "$work/tsan" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=thread'
cmake --build "$work/tsan" --target 24_async_flush_test 25_spsc_wrap_test 25_spsc_fallback_test 26_overflow_policy_test --parallel 4
ctest --test-dir "$work/tsan" \
  -R '^ink_log\.(24_async_flush_test|25_spsc_wrap_test|25_spsc_fallback_test|26_overflow_policy_test)$' \
  --no-tests=error --timeout 60 --output-on-failure > "$work/tsan_test.log" 2>&1

# 单头文件一致性
python3 amalgamate.py src/log.hpp -o "$work/header_final_check.hpp" --force
cmp log.hpp "$work/header_final_check.hpp"
```

故障注入只修改 `/tmp/ink_log_step02b/faultproj/log.hpp` 临时副本并直接 `g++ -std=c++23 -O2 -pthread -DINK_LOG_ASYNC_TEST_HOOKS` 编译运行，日志见 `/tmp/ink_log_step02b/fault_*.log`。

## 7. 遗留问题

- 单线程 ManualPump + Block 满队列不可推进已明确记录为不支持组合，保留阻塞语义而不静默改 Drop；需要非阻塞或独立消费者时应使用 Drop 或外部消费者线程。
- Drop 的观察时机仍是下一次后端 poll/flush（未新增 Drop 时的额外 notify）；显式 flush 保证上报，纯丢弃无 flush 且无后续消费时会保留在 `dropped_count` 中待下一次后端活动。
- `size_t` 求和溢出与对齐加法溢出分支使用防御性检查，无法用现实大小的真实字符串构造以单独触发；已通过容量上界、`uint32_t` 表示范围测试以及代码审查覆盖，表示范围故障注入无法独立于容量检查隔离（已在第 3.2 节说明）。
- 仅验证 Linux x86-64 / GCC 16.2.1；Windows 未编译运行。
- 票号回绕、并发销毁与全局刷新边界仍按计划单独处理，未在本阶段展开。
