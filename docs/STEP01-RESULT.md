# ink_log 第 1 步实施报告：异步 flush 重复刷新与睡眠竞态

状态：已完成本阶段实现与验证，等待 Codex 独立审查。

## 1. 修改文件

- `src/async_core.hpp`
  - 修复 `poll_once()` 的 flush 票据处理。
  - 修复 `consume_loop()` 睡眠前的唤醒计数快照与最终检查顺序。
  - 增加仅由 `INK_LOG_ASYNC_TEST_HOOKS` 宏保护的测试钩子声明与调用点；正式构建未定义该宏时完全消失，无公共 API、无运行时分支、无对象成员变化。
- `test/24_async_flush_test.cpp`（新增）
  - 实现测试专用 `CountingSink`，用外部共享状态和互斥锁/条件变量记录写入数、flush 次数、每次 flush 时已写入条数及内容。
  - 新增 8 个 Catch2 用例，覆盖已完成票据空轮次、睡眠窗口新票、无数据连续刷新、并发刷新、FlushOn、FlushEvery、ManualPump、SharedBackend。
- `test/CMakeLists.txt`
  - 将 `24_async_flush_test.cpp` 加入 `UNIT_TEST_SOURCES`。
  - 仅对 `24_async_flush_test` 目标定义 `INK_LOG_ASYNC_TEST_HOOKS`。
- `log.hpp`
  - 使用 `amalgamate.py` 从 `src/` 重新生成（24 个文件）；未手改生成头文件。
- `.amalgamate/log.hpp.manifest`
  - 由 `amalgamate.py` 自动更新。
- `docs/STEP01-RESULT.md`（本报告）

未修改公共 API、Sink 架构、消息格式、后台逐条通知策略、`extern/` 或原有测试。

## 2. 根因与修复依据

### A. 重复刷新已完成的 flush 票据

根因：

- `flush_async()` 递增 `flush_request` 发票，并等待 `flush_done >= ticket`。
- `poll_once()` 原条件为 `pending_flush != 0`，只判断请求计数非零，没有与 `flush_done` 比较。
- 第一次显式 flush 后 `flush_request` 始终保持非零，已完成票据在后续每次空轮次都会再次调用 `flush_all_sinks()`。
- 原实现还把本轮观察到的请求号直接写入 `flush_done`，但没有先判断该票据是否未完成。

修复：

- 在 `poll_once()` 中同时读取 `flush_request` 与 `flush_done`，仅在 `pending_flush != completed_flush` 且 `!any_data && !has_pending_data()` 时刷新 Sink。
- 先实际调用 `flush_all_sinks()`，再以 release 语义发布本轮观察到的 `pending_flush` 到 `flush_done`，随后 `notify_all()` 唤醒等待者。
- 不清零 `flush_request`；刷新期间新到的票据不会被刷新结束后重读的请求号直接结算，留待后续空轮次处理。
- 保留原有“无数据且队列已空才结算票据”的排空条件，以及自动刷新逻辑。

### B. 空队列睡眠窗口漏唤醒

根因：

- `consume_loop()` 原顺序为：先检查 `flush_request != flush_done`，再加载 `wake_counter` 作为 `expected`，再检查数据/运行状态并 `wait(expected)`。
- 交错：消费者通过票据检查且队列为空；调用线程此时 `flush_async()` 发票并递增 `wake_counter`、发出通知；消费者随后才读取 `expected`，读到递增后的计数，随后在 `wait(expected)` 中等待一个已经发生过的变化。消费者阻塞，调用线程等待票据完成，两端都可能永久等待。

修复：

- 先取得 `wake_counter` 的 acquire 快照 `expected`，再做睡眠前最终检查：`running`（acquire）、未完成票据（`flush_request != flush_done`，均 acquire）、`has_pending_data()`。
- 任一条件要求继续工作时回到消费循环；只有全部确认可以睡眠时才用同一份快照执行 `wake_counter.wait(expected, acquire)`。
- 时序依据：
  - 票据/通知发生在快照之前：通知路径的 `wake_counter` release 增量与消费者 acquire 快照同步，之前的 `flush_request` 增量对最终检查可见；即使快照读取到旧值，`wait(expected)` 也会因当前计数已改变而返回。
  - 票据发生在快照之后：要么最终检查看到 `flush_request != flush_done` 直接返回循环，要么随后到达的 `notify` 使计数不同于快照并唤醒等待。
  - 消息发布路径保持 ring buffer `commit` release / `read_span` acquire 同步，`has_pending_data()` 可观察到已发布数据；若通知在最终检查后到达，同样使 `wait(expected)` 立即返回。
  - 停止路径 `running` 置 false 与 `wake_counter` 通知会通过最终检查或计数变化解除等待。
- 保留无票空闲、已完成票空闲、待处理票（原 50us 短睡眠分支）、自动刷新与停止唤醒的既有行为；未引入固定短睡眠、忙轮询或周期性强制刷新来掩盖竞态。

## 3. 测试与验证结果

### 基线

修复前 Release 基线：原有 20 个 CTest 目标全部通过。

### 旧实现执行新测试的失败结果

使用等价测试钩子但未修改生产逻辑时，新增测试 2 项失败，保留失败输出于 `/tmp/ink_log_step01/old_failure.log`：

- `Completed flush ticket stays idle without extra sink flushes`：`REQUIRE( idle_flushes == 1 )` 实际 `2 == 1`。
- `Flush ticket issued in the sleep window still completes`：`REQUIRE( completed_normally )` 实际 `false`，等待 2 秒后使用救援通知并收回线程，未计为成功。
- 总计：8 个测试用例中 6 通过、2 失败；445 条断言中 443 通过、2 失败。

### 旧版与修复版公开 API 对照计数

按计划场景执行独立诊断程序（关闭自动刷新，写 1 条并显式 flush，再间隔 10ms 写 4 条，析构前在写入与空轮次稳定后读取）：

| 版本 | write 次数 | Sink flush 次数 |
|---|---:|---:|
| 旧实现 | 5 | 5 |
| 修复后 | 5 | 1 |

修复后回归测试中：已完成票据经过普通消息和空轮次后 `idle_flushes == 1`；第二次显式 flush 后累计为 2，且两次 flush 时已写入条数序列为 `[1, 2]`，覆盖全部消息。

### 睡眠窗口复现结果

- 旧实现：在“读取唤醒计数之前”暂停消费者，确认调用线程已发票并完成通知后放行；消费者读到新计数并进入等待，调用线程超时，必须补发救援通知才能收回线程。
- 修复后：同一暂停点放行后，消费者先取得唤醒计数快照，最终检查看到未完成票据并回到消费循环，调用线程正常返回，无需救援通知。

### 构建与测试通过数

- Release 全量：21/21 通过（原有 20 + 新增 1）。
- Debug 全量：21/21 通过。
- 新增回归测试连续 50 轮：Release 50/50 通过；Debug 50/50 通过。
- ThreadSanitizer：使用 GCC 16.2.1，`RelWithDebInfo` + `-fsanitize=thread -fno-omit-frame-pointer`，`24_async_flush_test` 通过（仅运行新增回归测试，未跑全量 TSan）。
- 单头文件一致性：`cmp log.hpp <重新生成文件>` 返回 0；最终生成 24 个文件。
- 观察到的原有用例抖动：在 Release/Debug 并行构建与运行期间，`17_pipeline_test` 的线程计数断言曾出现 `2 == 3` 失败两次（释放与重建线程时的 `/proc/self/task` 观察窗口）；随后单独重复该用例 100 次，修复版 0 失败；用保存的旧版 `log.hpp` 编译同一测试重复 100 次也为 0 失败；最终 Release 全量重跑 21/21 通过。本轮未修改该测试或相关线程逻辑。

## 4. 实际执行命令

所有验证使用独立目录 `/tmp/ink_log_step01`：

```bash
# 基线 Release 构建与测试
cmake -S /home/firma/Documents/my_cpp_projects/ink_log -B /tmp/ink_log_step01/release \
  -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build /tmp/ink_log_step01/release --parallel 4
ctest --test-dir /tmp/ink_log_step01/release --timeout 60 --output-on-failure

# 添加测试与测试钩子、保持旧生产逻辑，生成头文件并验证旧版失败
cd /home/firma/Documents/my_cpp_projects/ink_log
python3 amalgamate.py src/log.hpp -o log.hpp --force
cmake -S . -B /tmp/ink_log_step01/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build /tmp/ink_log_step01/release --target 24_async_flush_test --parallel 4
ctest --test-dir /tmp/ink_log_step01/release -R '^ink_log\.24_async_flush_test$' \
  --no-tests=error --timeout 20 --output-on-failure > /tmp/ink_log_step01/old_failure.log 2>&1

# 修复 src/async_core.hpp 后重新生成并运行新增测试
python3 amalgamate.py src/log.hpp -o log.hpp --force
cmake --build /tmp/ink_log_step01/release --target 24_async_flush_test --parallel 4
ctest --test-dir /tmp/ink_log_step01/release -R '^ink_log\.24_async_flush_test$' \
  --no-tests=error --timeout 20 --output-on-failure

# Release 新增测试 50 轮
ctest --test-dir /tmp/ink_log_step01/release -R '^ink_log\.24_async_flush_test$' \
  --no-tests=error --repeat until-fail:50 --timeout 20 --output-on-failure

# Release 全量
cmake --build /tmp/ink_log_step01/release --parallel 4
ctest --test-dir /tmp/ink_log_step01/release --timeout 60 --output-on-failure

# Debug 全量 + 新增测试 50 轮
cmake -S . -B /tmp/ink_log_step01/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build /tmp/ink_log_step01/debug --parallel 4
ctest --test-dir /tmp/ink_log_step01/debug --timeout 60 --output-on-failure
ctest --test-dir /tmp/ink_log_step01/debug -R '^ink_log\.24_async_flush_test$' \
  --no-tests=error --repeat until-fail:50 --timeout 20 --output-on-failure

# 单头文件一致性
python3 amalgamate.py src/log.hpp -o /tmp/ink_log_step01/log_final_check.hpp --force
cmp log.hpp /tmp/ink_log_step01/log_final_check.hpp

# 旧版/修复版公开 API 计数诊断（源程序 /tmp/ink_log_step01/diag.cpp）
g++ -std=c++23 -O2 -pthread -DUSE_OLD /tmp/ink_log_step01/diag.cpp -o /tmp/ink_log_step01/diag_old
/tmp/ink_log_step01/diag_old   # writes=5 flushes=5
g++ -std=c++23 -O2 -pthread /tmp/ink_log_step01/diag.cpp -o /tmp/ink_log_step01/diag_new
/tmp/ink_log_step01/diag_new   # writes=5 flushes=1

# ThreadSanitizer 新增测试
cmake -S . -B /tmp/ink_log_step01/tsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=thread'
cmake --build /tmp/ink_log_step01/tsan --target 24_async_flush_test --parallel 4
ctest --test-dir /tmp/ink_log_step01/tsan -R '^ink_log\.24_async_flush_test$' \
  --no-tests=error --timeout 60 --output-on-failure > /tmp/ink_log_step01/tsan_test.log 2>&1
```

失败日志位置：

- 旧实现新增测试失败输出：`/tmp/ink_log_step01/old_failure.log`
- ThreadSanitizer 运行日志：`/tmp/ink_log_step01/tsan_test.log`

## 5. 遗留问题与未验证边界

本轮仅解决异步 flush 重复刷新与睡眠窗口漏唤醒；以下边界按计划留待后续或其他专项处理，未在本轮验证或修改：

- `uint32_t` 票号回绕语义。
- 持续并发写入时的精确 flush 边界、并发销毁与 `stop()`/`flush_async()` 全交错（`stop()` 清偿票据现状保留）。
- SPSC 布局、镜像缓冲区回绕、`Block` 策略进度保证、自适应轮询与通知频率。
- 未在非 Linux 平台或 ARM 等其他内存模型架构上运行；TSan 仅覆盖新增回归测试，未覆盖全量测试目标。
- 除 `17_pipeline_test` 的进程线程计数观察抖动外，未发现其余原有测试失败；该抖动在修复版与旧版各自单独重复 100 次均未复现。
