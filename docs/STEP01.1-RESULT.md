# ink_log Step 01.1 实施报告：补齐异步 flush 回归测试

状态：已完成本阶段测试完善与验证，等待独立复审。

## 1. 修改范围

本阶段未修改任何生产代码：

- 未修改 `src/` 下任何文件。
- 未修改根目录 `log.hpp`；最终已用 `amalgamate.py src/log.hpp` 重新生成并 `cmp` 确认一致。
- 仅修改/新增以下测试与报告文件：
  - `test/24_async_flush_test.cpp`
  - `test/CMakeLists.txt`
  - `docs/STEP01.1-RESULT.md`

## 2. 测试修改内容

### 2.1 并发刷新测试区分正常完成与救援完成

原问题：并发测试在超时后调用额外 `notify()` 救援，但循环中用救援等待结果覆盖了原始 `completed`，导致只有依赖救援才能完成的错误实现也能通过。

修改：

- 使用独立变量记录：
  - `completed_normally`：首次截止时间内是否正常完成。
  - `rescue_used`：是否使用了救援通知。
  - `completed_after_rescue`：救援通知后线程是否安全收回。
- 救援仅用于释放等待线程并安全 `join`，不再覆盖正常完成结果。
- 断言要求 `completed_normally == true` 且 `rescue_used == false`；若发生救援，测试明确失败。

### 2.2 ManualPump 测试直接验证 flush 排空能力

原问题：在 `flush()` 前先调用 `poll()` 已排空队列，无法验证显式 flush 自身的排空能力。

修改：

- 提交 5 条日志后不调用 `poll()`，直接调用 `logger.flush()`。
- 断言：
  - 5 条日志各自恰好交付一次；
  - `observed_writes == 5`；
  - `observed_flushes == 1`；
  - `observed_writes_at_flush == {5}`；
  - 随后的 `logger.poll()` 返回 `false`。

### 2.3 新增 CTest TIMEOUT

在 `test/CMakeLists.txt` 中对 `ink_log.24_async_flush_test` 单独设置：

```cmake
set_tests_properties(ink_log.${name} PROPERTIES TIMEOUT 20)
```

已验证生成的 `CTestTestfile.cmake` 中存在 `TIMEOUT "20"`。

### 2.4 新增并发时序回归测试

新增用例：`Paused first sink flush does not confirm the second flush ticket`。

测试使用测试侧 `CountingSink` 的可控条件变量闸门，在第一次 Sink flush 内暂停后端线程，不使用固定 `sleep`：

1. 提交第一条日志并发起第一次 flush；确认第一次票据已发票并通知。
2. 等待第一次 Sink flush 进入暂停点（`writes_at_flush` 此时为 `{1}`）。
3. 在暂停期间提交第二条日志并发起第二次 flush；通过测试钩子确认第二次 flush 请求已完成通知。
4. 确认第二次 flush 在第一次刷新暂停期间尚未完成。
5. 释放第一次 Sink flush，等待两次 flush 正常返回。
6. 断言：
   - 第二次 flush 请求已发出；
   - 第二次 flush 未提前完成；
   - 两次 flush 均正常完成且未使用救援通知；
   - 总写入数为 2、Sink flush 次数为 2；
   - `writes_at_flush == {1, 2}`；
   - 两条消息内容各自恰好出现一次。

该测试可识别“刷新结束后重读 `flush_request` 并把第二张票据一并确认”的错误实现。

## 3. 临时故障注入验证

所有故障注入均只临时修改生成的 `log.hpp`，验证后立即从备份恢复；项目源码中未保留任何故障注入代码。最终 `sha256sum -c` 恢复校验通过，重新生成头文件与 `log.hpp` 的 `cmp` 亦通过。

### 故障 1：并发 flush 必须依赖救援通知才能完成

注入内容：临时使第一次空队列 flush 票据结算被跳过一次，消费者进入睡眠等待，直到额外 `notify()` 救援才继续结算。

结果：运行并发刷新测试，测试失败：

```text
REQUIRE( completed_normally )
with expansion:
  false
test cases: 1 | 1 failed
```

日志：`/tmp/ink_log_step01/fault1.log`。新测试不再像原测试那样被救援覆盖为成功。

### 故障 2：ManualPump 显式 flush 不排空队列

注入内容：临时删除 `AsyncLogger::flush()` 手动模式中的 `while (core->poll()) {}`，仅刷新 Sink 而不排空消息。

结果：运行 ManualPump 测试，测试失败：

```text
REQUIRE_FALSE( poll_after_flush )
with expansion:
  !true
test cases: 1 | 1 failed
```

日志：`/tmp/ink_log_step01/fault2.log`。该错误在原先“先 poll 再 flush”的测试中无法暴露。

### 故障 3：第一次刷新提前确认第二张票据

注入内容：临时将 `poll_once()` 中“刷新后发布本轮观察到的 `pending_flush`”改为“刷新后重读 `flush_request` 并发布”，模拟刷新期间新票被提前结算。

结果：运行新增并发时序测试，测试失败：

```text
REQUIRE( observed_flushes == 2 )
with expansion:
  1 == 2
test cases: 1 | 1 failed
```

日志：`/tmp/ink_log_step01/fault3.log`。

## 4. 验证结果

### Release

- 全量测试：21/21 通过。
- 新增回归测试连续 50 轮：50/50 通过。

### Debug

- 全量测试：21/21 通过。
- 新增回归测试连续 50 轮：50/50 通过。

### ThreadSanitizer

- 工具链：GCC 16.2.1，`RelWithDebInfo` + `-fsanitize=thread -fno-omit-frame-pointer`。
- 新增回归测试 `ink_log.24_async_flush_test`：通过，CTest 退出码 0。
- 日志：`/tmp/ink_log_step01/tsan_step011.log`。

### 单头文件一致性

- `amalgamate.py src/log.hpp` 生成 24 个文件，与根目录 `log.hpp` 比较 `cmp` 返回 0。
- 故障注入前的 `log.hpp` SHA-256 与恢复后一致。

## 5. 实际执行命令

```bash
cd /home/firma/Documents/my_cpp_projects/ink_log

# Release 配置、构建与全量测试
cmake -S . -B /tmp/ink_log_step01/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build /tmp/ink_log_step01/release --parallel 4
ctest --test-dir /tmp/ink_log_step01/release --timeout 60 --output-on-failure

# Release 新增测试连续 50 轮
ctest --test-dir /tmp/ink_log_step01/release -R '^ink_log\.24_async_flush_test$' \
  --no-tests=error --repeat until-fail:50 --timeout 20 --output-on-failure

# Debug 配置、构建与全量测试
cmake -S . -B /tmp/ink_log_step01/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build /tmp/ink_log_step01/debug --parallel 4
ctest --test-dir /tmp/ink_log_step01/debug --timeout 60 --output-on-failure

# Debug 新增测试连续 50 轮
ctest --test-dir /tmp/ink_log_step01/debug -R '^ink_log\.24_async_flush_test$' \
  --no-tests=error --repeat until-fail:50 --timeout 20 --output-on-failure

# 单头文件一致性
python3 amalgamate.py src/log.hpp -o /tmp/ink_log_step01/header_after_step011.hpp --force
cmp log.hpp /tmp/ink_log_step01/header_after_step011.hpp

# ThreadSanitizer 新增测试
cmake -S . -B /tmp/ink_log_step01/tsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=thread'
cmake --build /tmp/ink_log_step01/tsan --target 24_async_flush_test --parallel 4
ctest --test-dir /tmp/ink_log_step01/tsan -R '^ink_log\.24_async_flush_test$' \
  --no-tests=error --timeout 60 --output-on-failure > /tmp/ink_log_step01/tsan_step011.log 2>&1
```

故障注入验证在独立构建目录 `/tmp/ink_log_step01/fault` 中完成；三个故障均通过对应测试直接运行并记录失败日志，随后恢复 `log.hpp` 并校验哈希。

## 6. 遗留问题

- 本阶段按要求仅完善测试，不修改生产代码，不进行其他优化。
- Step 01 报告中列出的生产代码未验证边界仍保持不变（票号回绕、持续写入精确 flush 边界、并发销毁/停止交错、非 Linux/非 x86 平台等）。
- TSan 仅覆盖新增回归测试，未运行全量测试目标。
- 故障注入修改仅存在于 `/tmp` 下的临时构建与已恢复文件，不在项目源码中保留。
