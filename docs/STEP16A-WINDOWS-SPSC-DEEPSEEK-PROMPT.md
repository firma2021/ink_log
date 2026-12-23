# Step 16A · 修复 Windows 异步 SPSC 初始化并验证回绕

请在 `ink_log` 仓库执行本轮。先读 `src/memory.hpp`、`test/07_ring_buffer_test.cpp`、`test/25_spsc_wrap_test.cpp`、`test/26_overflow_policy_test.cpp`、`examples/22_platform_probe.cpp`、`scripts/ci_check.sh` 和 `docs/STEP16-0.3-RC-DEEPSEEK-PROMPT.md`。优先解决已出现的 Windows 阻塞项。原 Step 16 的消费者构建类型和能力探针分类仍独立跟踪，本轮无需重做全部 CI 设计。

## 证据和工程取舍

[基线 run 51391066863](https://github.com/firma2021/ink_log/actions/runs/51391066863) 对应 `51facaf`。GitHub job 状态显示 Ubuntu GCC、Clang + libstdc++、ASan+UBSan 和 TSan 均通过。libc++ 正式构建跳过，macOS 取消且没有执行步骤。按用户提供的 [Windows job](https://github.com/firma2021/ink_log/actions/runs/51391066863/job/158785519652) 日志，`/Zc:preprocessor` 已生效，Release 构建 244/244，CTest 13/44 通过，其余 31 个均报 `MirroredMemoryMapping: primary MapViewOfFileEx failed`。旧日志没有 Win32 原生错误码。

`src/memory.hpp` 先通过 `VirtualAlloc(..., MEM_RESERVE, PAGE_NOACCESS)` 保留区间，接着把仍被保留的首地址交给 `MapViewOfFileEx`。微软的 [MapViewOfFileEx 文档](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-mapviewoffileex) 要求该区域可用，并明确排除这种普通预留。另有独立约束，第二个视图起点也需要按 `dwAllocationGranularity` 对齐，不能假设 4096 字节队列符合要求。不要猜测具体 `GetLastError()` 值。

本轮选择稳定的 Windows 单块存储，沿用已存在的非镜像回绕协议。这会让已创建的 Windows 映射明确返回 `is_mirrored() == false`，跨尾帧可能需要跳尾并消耗可用空间。不能承诺与双映射相同的吞吐或每次 Drop 决策。将来若有性能需求，单独评估微软 [VirtualAlloc2 环形缓冲区示例](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-virtualalloc2) 中的 placeholder 与 `MapViewOfFile3`。本轮不引入该依赖，也不要先释放地址预留再抢占同一地址。

## 最小实现

1. 在 `MirroredMemoryMapping` 的 `_WIN32` 分支使用 `VirtualAlloc(nullptr, capacity, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)`。成功后保存基址、逻辑容量并设置 `mirrored=false`。保留现有零容量、过大容量检查以及 `SpscRingBuffer` 的向上取整逻辑。系统页粒度不能改变用户可见容量。
2. 失败时立即捕获 `GetLastError()`，异常至少包含 API 名称、容量、十进制错误码。沿用现有异常契约。只在测试或诊断中需要时查询页大小和分配粒度。若有 Windows 环境，可在临时旧版探针中记录原始失败码，不能把新分配 API 的错误码当成旧错误证据。
3. 成功分配的 Windows 存储只调用一次 `VirtualFree(base, 0, MEM_RELEASE)`。同步移除无用的文件映射句柄、视图清理及移动操作中的旧状态。默认构造、移动构造、移动赋值覆盖非空对象、自移动及析构保持正确。Linux 和其他 POSIX 生产路径保持不变。
4. 复用现有非镜像读写、跳尾和消费处理。禁止增大逻辑容量来绕开小队列测试，禁止伪造镜像标志或复制第二份数据。不要改 SPSC 帧、公开 API、日志内容、Block/Drop 契约、flush/stop、回滚宏、版本号或 Linux 热路径。保留 `/Zc:preprocessor`。重新生成 `log.hpp` 并执行只读一致性检查。

## 回归与验收

- `test/25_spsc_wrap_test.cpp` 的 `kExpectMirrored` 当前只对 Linux 强制回退设为 false。将预期与真实平台策略对齐。Linux 正常目标继续断言 true，Linux 强制回退、Windows、Apple 和其余单映射 POSIX 断言 false。保留 `__wrap_shm_open` 的 Linux 条件。禁止根据实际返回值推导预期、跳过整个测试或删除镜像别名校验。
- 扩展现有 07/25 测试，覆盖 2 KiB、4 KiB、64 KiB、默认 256 KiB、非二次幂请求、移动赋值覆盖已有分配、首尾读写和反复创建销毁。非镜像仅在有效范围访问。验证跨尾记录、短尾、恰好装满、读进度、ManualPump 和后台排空、非平凡闭包只析构一次。保留 26 的满队列和超大消息断言。平台探针需报告 Windows `mapping_mirrored=0`。
- 本机用现有 Linux GCC/Clang 构建增量验证，至少覆盖 07、25 正常和强制回退、26、17、39、42、43 及完整 Release CTest。记录实际命令，注明本地 Linux 不能代替 MSVC。
- 使用已获授权的 Windows runner 验收。在现有注册数下，Windows Release 和 Debug 均应 44/44，Linux 应 45/45。新增用例放在现有测试目标中。继续执行示例 13–22、安装头一致性、独立消费者及平台探针。检查原 31 个失败是否消失，若出现不同错误，按首个新失败单独记录。没有 Windows 结果时标记待实测，不宣称问题已关闭。
- 更新 `docs/COMPATIBILITY.md` 的旧 Windows 状态，区分实际 runner 数据、代码推断和待验证项。生成 `docs/STEP16A-WINDOWS-SPSC-RESULT.md`，包含修改文件、两种平台路径、所有权、测试结果、未覆盖项、运行链接和提交号。未获明确授权不得推送、触发远程工作流、打标签或发布。
