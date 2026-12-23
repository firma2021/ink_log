# ink_log Step 02A 实施报告：SPSC 回绕、映射边界与对齐

状态：已完成 02A 实现与验证，未实施 02B，等待独立审查。

## 1. 修改文件

- `src/memory.hpp`
  - `MirroredMemoryMapping::create()` 增加容量合法性检查与两倍容量溢出检查；Linux 失败路径释放 fd / mmap 资源并抛出明确异常；成功镜像路径显式设置 `mirrored = true`。
  - `SpscRingBuffer` 容量归一化检查 `std::bit_ceil` 及 `2 * capacity` 边界；构造后校验映射非空且容量一致，禁止空地址参与后续指针运算。
  - `write_span_spec()` / `write_span()` 对正数 `n` 保证返回空或连续区间长度至少 `n`；非镜像尾部不足时写入跳尾标记并发布回绕进度，再从头部分配；保留无参及 `n == 0` 既有行为。
  - `read_span()` 在非镜像模式下只返回真实连续可读范围，不再先构造跨界 span 再由上层截断。
  - 新增跳尾标记（空函数指针，头大小为 `sizeof(void (*)())`）及 `publish_skip_marker()`；尾部不足一个标记头时填零并在消费端按剩余长度不足头大小识别。
- `src/serialize.hpp`
  - `load_scalar()` 改为 `std::memcpy` 读取，移除对任意地址的 `assume_aligned` / `bit_cast` 对齐假定，覆盖变量长度字符串后未对齐的长度字段。
- `src/async_logger.hpp`
  - 新增 `acquire_write_span()`，统一 `post()` 与 `post_formatted()` 的写入区间获取；写入前验证 `span.size() >= total_size`，Block 等待后循环重试，Drop 仅在实际无法获取时计一次丢弃。
- `src/async_core.hpp`
  - `poll_once()` 与 `flush_all()` 使用一致的解析规则：识别空函数指针跳尾标记和不足标记头的尾部填充，均只推进读写进度，不构造消息、不写 Sink、不增加 `consumed` / FlushEvery 计数。
  - 镜像模式下每次帧结束将记录指针归一化回第一段视图，避免后续帧在镜像别名地址访问非平凡闭包；非平凡闭包始终在同一虚拟地址构造与析构。
- `test/25_spsc_wrap_test.cpp`（新增）
  - 强制普通映射与正常镜像共用的回归、回绕、介质边界、序列化对齐、手动/后台、析构/flush_all、非平凡闭包和 FlushEvery 测试。
- `test/CMakeLists.txt`
  - 注册 `25_spsc_wrap_test` 与强制普通映射目标 `25_spsc_fallback_test`；仅 fallback 目标启用 `INK_LOG_TEST_FORCED_FALLBACK` 与 `-Wl,--wrap=shm_open`。
  - 两个新目标均配置 CTest `TIMEOUT 20`。
- `test/07_ring_buffer_test.cpp`
  - 镜像互相可见性测试改为仅在 `m.is_mirrored()` 为真时访问第二段虚拟地址，验证两个视图双向可见。
- `log.hpp`
  - 仅通过 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 重新生成（24 个文件，171521 字节），未手改。
- `docs/STEP02A-RESULT.md`（本报告）

未修改公共 API，未实施 02B 的不可容纳帧拒绝策略或 Block 语义变更，未调整通知策略和格式化架构。

## 2. 设计依据

### 2.1 非镜像短 span 与跳尾回绕

- `write_span_spec(n)` / `write_span(n)` 先确认总可用空间是否至少为 `n`；不足返回空且不产生副作用。
- 非镜像模式计算尾部剩余 `tail = capacity - offset`：
  - `tail >= n`：直接返回尾部连续区间；
  - `tail < n` 且总空间足够：在尾部发布跳尾标记（`tail >= 头部大小` 写入空函数指针；`tail < 头部大小` 填零），将 `write_position` 推进到下一容量边界（release），再从偏移 0 返回长度至少 `n` 的连续区间；
  - 跳尾后头部空间仍不足：本次返回空，但跳尾进度已发布；消费者处理该跳尾后释放空间，后续请求可继续推进，不会永久停在尾部。
- 整容量帧从非零偏移接收时：先发布跳尾让读者消费尾部标记并释放完整容量，随后下一个请求在偏移 0 获得整容量连续区间。该过程不覆盖仍在前一窗口中的未读数据。
- 跳尾占用空间计入读写进度；消费者跳过时 `consumed` 不递增、不调用 Sink、不参与 FlushEvery，`poll_once` 与 `flush_all` 规则一致。

### 2.2 镜像模式的连续写入与非平凡闭包

- 镜像模式保持原连续写入优势，不写跳尾标记。
- 镜像虚地址跨过 `buffer_end` 后指向第二段映射；同一帧内字节连续可写，但后续帧若沿镜像别名地址访问非平凡闭包，会出现构造地址与析构地址不同的虚别名问题（开发中已实际观察到 `std::string` 析构错误）。
- 因此消费者在每帧结束后通过 `normalize_span_position()` 将下一帧地址归一化回第一段视图；镜像写路径和批量连续消费优势保持不变，非平凡闭包始终在同一虚地址构造和析构。

### 2.3 对齐与写入入口

- 可变长度区中首串长度为 1、2、3、5 时，下一个长度字段可落在非 4 字节对齐位置。`load_scalar()` 改为 `memcpy`，不依赖地址对齐。
- `post()` 与 `post_formatted()` 在写任何帧头、闭包或变长数据前都检查 `acquire_write_span()` 返回的长度；Block 等待空间后重新循环获取，避免旧代码在等待后仍使用不足 span 的风险。
- `MirroredMemoryMapping` 明确拒绝 0 容量和无法容纳 2x 映射的容量；映射失败路径关闭 fd、释放已建立映射并抛出异常；`SpscRingBuffer` 构造后验证映射地址非空且容量一致。

## 3. 失败复现与临时故障注入

所有故障注入均在 `/tmp/ink_log_step02a/faultproj` 临时副本中完成，项目源码和根目录 `log.hpp` 未保留故障注入代码；最终 `cmp` 通过。

### 3.1 旧实现短 span 复现

旧版 `log.hpp`（Step 01.1 头文件）在强制普通映射下运行：

```text
write_span never returns a non-empty short tail span
FAILED: CHECK((exact.empty() || exact.size() >= 64))
with message:
  exact size=16, spec size=16
FAILED: CHECK((spec.empty() || spec.size() >= 64))
with message:
  exact size=16, spec size=16
```

日志：`/tmp/ink_log_step02a/old_short_span.log`、`/tmp/ink_log_step02a/fault_old_short.log`。

### 3.2 故障 1：只在尾部返回空，不做回绕

临时将非镜像尾部不足分支改为直接 `return {};`。测试失败：

```text
wrap uses an explicit skip marker when tail fits marker header
FAILED: REQUIRE_FALSE( write.empty() )
with expansion: !true
```

日志：`/tmp/ink_log_step02a/fault_empty_wrap.log`。说明仅把短 span 改成空无法解决队列停在尾部的问题。

### 3.3 故障 2：把跳尾标记计入日志消费

临时在 `fptr == nullptr` 分支增加 `++consumed;`。测试失败：

```text
Wrap marker is not counted as a log by FlushEvery
FAILED: REQUIRE( observed_flushes == static_cast<std::size_t>(count / 2) )
with expansion: 41 == 40
```

日志：`/tmp/ink_log_step02a/fault_marker_consumed.log`。

### 3.4 故障 3：镜像模式不归一化后续帧指针

临时让 `normalize_span_position()` 原样返回镜像别名指针。镜像目标运行非平凡闭包测试发生 `free(): invalid size` / SIGABRT，测试失败：

```text
Nontrivial closure across wraps is consumed and destroyed exactly once
fatal error condition: SIGABRT
```

日志：`/tmp/ink_log_step02a/fault_mirror_alias.log`。

## 4. 测试覆盖矩阵

### 4.1 映射模式覆盖

- 普通镜像目标 `ink_log.25_spsc_wrap_test`：断言 `is_mirrored() == true`；实际 Linux 环境中镜像映射生效。
- 强制普通映射目标 `ink_log.25_spsc_fallback_test`：编译/链接选项强制 `shm_open` 返回 `-1/EEXIST`，断言 `is_mirrored() == false`。
- 开关仅对独立 fallback 目标启用，不依赖环境偶然映射失败。

### 4.2 02A 测试点

- 队列层短 span 复现（偏移 4080、请求 64）：`write_span` / `write_span_spec` 必须为空或 >= 64；不对错误 span 写入。
- 尾部恰好容纳 64 字节：无标记直接写。
- 尾部恰好容纳 8 字节标记头：显式空指针标记，随后头部帧可读。
- 尾部 4 字节小于标记头：填零隐式跳过，不越界。
- 非零偏移空队列接受整容量帧：先跳尾并消费标记，再在偏移 0 写入/读取 4096 字节完整帧。
- 首部空间不足：先发布跳尾并返回空，推进读取后重试成功。
- 超过容量的正数请求返回空且无副作用，随后正常小请求仍可写入。
- 容量 0、容量过大、2x 映射溢出、容量向上取整（3000 -> 4096）。
- 固定种子变长消息多轮回绕：
  - ManualPump + 显式 `poll` 批量 + 显式 `flush` (160 条)；
  - 后台 Block + 显式 `flush` (120 条)；
  - 后台 Block + 析构排空 (100 条)；
  - 内容覆盖宏带参/无参、无宏带参、无宏纯文本 `post_formatted`；逐条核对编号、长度、完整文本、顺序、无重无漏。
- ManualPump 析构 `flush_all` 路径：预先推进到偏移 4080，发布真实帧触发跳尾，不 poll，析构时验证跳尾被跳过且消息仅交付一次。
- 非平凡闭包（含跟踪析构的非平凡捕获）：80 条消息跨多次回绕，输出完整匹配，析构计数恰好等于消息数。
- FlushEvery：80 条消息跨回绕，Sink 写入 80 次、flush 40 次，证明跳尾不写 Sink、不计入 FlushEvery。
- 变量长度字符串对齐：首串长度 1、2、3、5 的多字符串宏/无宏解码，完整文本核对。
- 07 号测试仅在镜像模式验证第二段视图互相可见，且 ASan 不替代显式长度和模式断言。

## 5. 验证结果

- Release 全量：23/23 通过（原有 21 + 新 2）。
- Debug 全量：23/23 通过。
- 专项回归测试（24 号、25 号、25 号 fallback）连续 50 轮：
  - Release：50 轮全部通过；
  - Debug：50 轮全部通过。
- ASan + UBSan：`25_spsc_wrap_test` 与 `25_spsc_fallback_test` 均通过（退出码 0），日志 `/tmp/ink_log_step02a/asan_test.log`。
- TSan：`24_async_flush_test`、`25_spsc_wrap_test`、`25_spsc_fallback_test` 均通过（退出码 0），日志 `/tmp/ink_log_step02a/tsan_test.log`。
- 单头文件一致性：`amalgamate.py` 生成 24 个文件，`cmp log.hpp /tmp/.../header_final_check.hpp` 返回 0。
- 新 CTest 目标 TIMEOUT 属性均为 20，已在生成的 `CTestTestfile.cmake` 中核对。

## 6. 实际执行命令

```bash
work=/tmp/ink_log_step02a

# 旧实现基线测试（修改源码前，使用当时根目录 log.hpp）
cmake -S /home/firma/Documents/my_cpp_projects/ink_log -B "$work/release" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DINK_LOG_BUILD_TEST=ON \
  -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build "$work/release" --target 25_spsc_wrap_test 25_spsc_fallback_test --parallel 4
"$work/release/test/25_spsc_fallback_test" "write_span never returns a non-empty short tail span" \
  > "$work/old_short_span.log" 2>&1   # 退出码 42，exact/spec size=16

# 修改 src/ 后重新生成单头文件
cd /home/firma/Documents/my_cpp_projects/ink_log
python3 amalgamate.py src/log.hpp -o log.hpp --force

# Release 全量
cmake --build "$work/release" --parallel 4
ctest --test-dir "$work/release" --timeout 60 --output-on-failure

# Debug 全量
cmake -S . -B "$work/debug" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF
cmake --build "$work/debug" --parallel 4
ctest --test-dir "$work/debug" --timeout 60 --output-on-failure

# 专项测试重复 50 轮
ctest --test-dir "$work/release" \
  -R '^ink_log\.(24_async_flush_test|25_spsc_wrap_test|25_spsc_fallback_test)$' \
  --no-tests=error --repeat until-fail:50 --timeout 20 --output-on-failure
ctest --test-dir "$work/debug" \
  -R '^ink_log\.(24_async_flush_test|25_spsc_wrap_test|25_spsc_fallback_test)$' \
  --no-tests=error --repeat until-fail:50 --timeout 20 --output-on-failure

# ASan + UBSan（新增映射与序列化测试）
cmake -S . -B "$work/asan" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
  -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=address,undefined'
cmake --build "$work/asan" --target 25_spsc_wrap_test 25_spsc_fallback_test --parallel 4
ctest --test-dir "$work/asan" -R '^ink_log\.25_(spsc_wrap|spsc_fallback)_test$' \
  --no-tests=error --timeout 60 --output-on-failure > "$work/asan_test.log" 2>&1

# TSan（并发测试）
cmake -S . -B "$work/tsan" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DINK_LOG_BUILD_TEST=ON -DINK_LOG_BUILD_EXAMPLES=OFF -DINK_LOG_BUILD_BENCH=OFF \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=thread'
cmake --build "$work/tsan" --target 24_async_flush_test 25_spsc_wrap_test 25_spsc_fallback_test --parallel 4
ctest --test-dir "$work/tsan" \
  -R '^ink_log\.(24_async_flush_test|25_spsc_wrap_test|25_spsc_fallback_test)$' \
  --no-tests=error --timeout 60 --output-on-failure > "$work/tsan_test.log" 2>&1

# 单头文件一致性
python3 amalgamate.py src/log.hpp -o "$work/header_final_check.hpp" --force
cmp log.hpp "$work/header_final_check.hpp"
```

故障注入均在临时副本 `/tmp/ink_log_step02a/faultproj` 中通过 `python3` 修改复制后的 `log.hpp` 并直接 `g++ -std=c++23 -O2 -pthread ...` 编译测试完成；日志为 `/tmp/ink_log_step02a/fault_{old_short,empty_wrap,marker_consumed,mirror_alias}.log`。

## 7. 遗留问题

- 02B 未实施：大于容量且永远无法提交的 Block 帧仍可能等待；Drop 拒绝后的可观察丢弃报告、Block/Drop 不可容纳帧策略与 ManualPump 满队列契约待 02B 处理。
- 非镜像映射要求容量与页大小对齐才能建立第二段镜像；小于页面大小的容量会走普通映射回退（既有 mmap `MAP_FIXED` 对齐限制），本轮未改动该平台约束，测试仅在 4096 字节队列上断言镜像模式。
- 仅验证 Linux x86-64 / GCC 16.2.1；Windows 映射失败路径只做了代码级资源清理与异常补充，未在该平台编译运行。
- 票号回绕、并发销毁与全局刷新边界以及其他性能优化仍未在本阶段处理。
