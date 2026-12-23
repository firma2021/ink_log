# Step 16A · Linux、Windows、macOS 统一使用原生双镜像 SPSC

请在 `ink_log` 仓库直接完成三端实施、回归与验证。本版取代前两版 Step 16A 提示词。用户要求一步到位，**所有成功初始化的异步队列都必须拥有真实双镜像。映射失败立即报告错误，禁止切换到单映射、堆缓冲、跳尾填充或复制拼接。** Windows 与 macOS 在同一轮实施，Linux 也取消已有的单映射回退。同步日志保持独立。

先读 `src/memory.hpp`、`src/async_core.hpp`、`src/async_logger.hpp`、`src/trampoline.hpp`、`test/07_ring_buffer_test.cpp`、`test/25_spsc_wrap_test.cpp`、`test/26_overflow_policy_test.cpp`、`test/CMakeLists.txt`、`examples/22_platform_probe.cpp`、`scripts/ci_check.sh`、`scripts/verify_release.sh`、`.github/workflows/ci.yml`。原 Step 16 的消费者配置与能力分类独立跟踪。保留 `/Zc:preprocessor`、三个既有性能回滚开关、公开日志 API、日志字节、SPSC 帧格式和版本号。本轮不发布。

## 1. 基线和完成条件

[基线 run 51391066863](https://github.com/firma2021/ink_log/actions/runs/51391066863) 对应 `51facaf`。Ubuntu GCC、Clang + libstdc++、ASan+UBSan、TSan 通过，libc++ 正式构建跳过，macOS 取消且无执行步骤。按用户提供的 [Windows 日志](https://github.com/firma2021/ink_log/actions/runs/51391066863/job/158785519652)，Release 构建 244/244，CTest 13/44 通过，31 个失败均报 `MirroredMemoryMapping: primary MapViewOfFileEx failed`，没有原生错误码。

三端使用同一个 SPSC 读写算法。仅初始化、释放、系统能力与错误报告因平台不同。成功后两个相邻、等长、可读写的虚拟区间别名到同一份后备存储。两个方向的写入都立即可见。禁止将 `is_mirrored()` 写死为 true 来代替证据。默认构造和被移走的空对象没有有效映射。原来只有普通单映射的其他系统应明确记录异步不支持的边界，不得悄悄保留普通队列，也不能让仅使用同步日志的用户因异步 API 缺失而无条件编译失败。

## 2. 先拆开逻辑容量和单个映射视图长度

当前 `SpscRingBuffer` 把队列容量、地址掩码、首段终点和消费者归一化距离绑定为同一个值。仓库中 `test/26_overflow_policy_test.cpp` 有 64 B 队列，`test/07_ring_buffer_test.cpp` 有 1 KiB 队列，`test/25_spsc_wrap_test.cpp` 有 2 KiB 和 4 KiB 队列。不能简单把用户可用容量扩大到平台粒度，也不能让这些队列全部拒绝初始化。

- `Q` 为原有请求按 `normalize_capacity` 取整后的逻辑容量，仍由 `SpscRingBuffer::capacity()` 返回。`write_limit`、读写位置快照、可用空间、满队列、超大帧拒绝、Block/Drop、批量发布阈值和 flush 目标只使用 `Q`。任何时刻可积压字节数不超过 `Q`。
- `M` 为每个真实映射视图长度，也是别名间距。选择满足平台粒度、`M >= Q` 且为 2 的幂的最小适用值。建议对已知为 2 的幂的系统粒度 `G` 取 `max(Q, G)`。Linux/macOS 运行时读取系统页大小，Windows 这一版直接采用 `GetSystemInfo().dwAllocationGranularity` 作为保守的最小间距，并验证它兼容 `dwPageSize`。若粒度不合法、尺寸转换失败或 `2*M` 溢出，分配前明确报错。避免对不可表示的值调用 `bit_ceil`。底层映射对象单独暴露真实视图长度，明确低层 `capacity()`、`buffer_end()` 的语义并迁移全部调用点。
- 地址按 `absolute_position & (M - 1)` 定位。两个视图区间为 `[base, base+M)`、`[base+M, base+2*M)`。首段终点用 `base+M`，跨界后的下一条帧起点减 `M`。`src/async_core.hpp` 的 `normalize_span_position()` 目前有 `end - ring.capacity()`，当 `M > Q` 时必错。统一由 ring 负责归一化，覆盖 `poll_once()` 与 `flush_all()` 成功及异常路径。不要改变单条跨界记录内部的连续指针关系。非平凡闭包在原构造地址析构且只析构一次。
- 例子：逻辑容量 4096，macOS 页为 16384 时，`Q=4096`、`M=16384`。写满 4096 字节立即判满。分批写入和消费累计经过 16384 字节后才发生地址回绕。Windows 用 65536 作为间距时同理。一个跨度内最多访问 `Q <= M` 字节，无须跳尾。小队列的后备存储增至 `M`，虚拟地址占 `2*M`，在文档中量化这一代价，不把虚拟地址数等同于常驻物理内存。
- 本地已用 Linux `memfd_create` 和两个 `MAP_SHARED` 视图做独立布局实验。`(Q,M)` 取 `(64,4096)`、`(2048,4096)`、`(4096,16384)`、`(4096,65536)`、`(65536,65536)`、`(262144,262144)`，每组 30000 次随机读写并覆盖计数器溢出，结果通过。该实验仅证明布局可行，需在真实 `SpscRingBuffer` 上重建回归测试。

## 3. 三个平台的唯一实现

### Windows x64 / MSVC

采用微软 [VirtualAlloc2 示例 1](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-virtualalloc2)、[VirtualFree](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-virtualfree)、[MapViewOfFile3](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-mapviewoffile3)、[UnmapViewOfFileEx](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-unmapviewoffileex)。删除普通 `MEM_RESERVE` 后在保留区调用 `MapViewOfFileEx` 的错误实现。禁止先释放地址再抢占。

1. 确认 SDK 声明和系统导出可用。使用类型正确的动态解析或明确的受支持 SDK/链接契约，保持安装消费者和单头文件可用。所需 API 缺失时异步初始化明确失败。记录 Windows 10 1803 及相应 API 能力要求，具体支持按实际工具链和实测系统声明。不要用旧 API 或普通内存重试。
2. `VirtualAlloc2` 用 `MEM_RESERVE | MEM_RESERVE_PLACEHOLDER`、`PAGE_NOACCESS` 取得 `2*M`。`VirtualFree(base, M, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)` 拆成两个相邻、各长 `M` 的占位符。拆分前拥有一段，成功后拥有两段。
3. `CreateFileMappingW` 建立大小为 `M` 的页文件支持的匿名 section。先转为 64 位再拆高低 DWORD。两次 `MapViewOfFile3` 使用同一 section、当前进程、偏移 0、大小 `M`、`MEM_REPLACE_PLACEHOLDER`、`PAGE_READWRITE`，目标分别为 `base` 和 `base+M`。核对返回地址。只有两段都成功后才发布可用对象。
4. 每次替换成功，占位符的所有权转为映射视图。未替换的占位符分别 `VirtualFree(address, 0, MEM_RELEASE)`，已替换的视图分别 `UnmapViewOfFileEx(address, 0)`，不再对已解除的视图调用普通 `VirtualFree`。section 句柄关闭一次。第二个映射失败时尤其要分别处理第一段视图与第二段占位符。在清理前立即保存原始 `GetLastError()`。

### macOS / AppleClang，覆盖 Intel 与 Apple Silicon 的页大小差异

推荐同进程 Mach VM。依据 [Apple mach_vm_remap](https://developer.apple.com/documentation/kernel/1402218-mach_vm_remap)、[XNU mach_vm.defs](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/mach/mach_vm.defs)、[XNU vm_statistics.h](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/mach/vm_statistics.h) 和 [Apple 平台架构差异说明](https://developer.apple.com/documentation/apple-silicon/addressing-architectural-differences-in-your-macos-code)。`__APPLE__` 的 macOS 分支要放在通用 Unix 分支之前，核对用户态 macOS SDK 头文件和声明，不把 iOS 等其他目标写成已验证。

1. 动态取得当前进程页大小，不按 CPU 名称写死 4 KiB 或 16 KiB。对 `mach_vm_address_t`、`mach_vm_size_t` 和指针转换检查范围。
2. `mach_vm_allocate(mach_task_self(), &base, 2*M, VM_FLAGS_ANYWHERE)` 一次性取得完整区间。再在同一任务内用 `mach_vm_remap` 将源 `[base,base+M)` 共享到目标 `[base+M,base+2*M)`。目标地址精确指定，`mask=0`、`VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE`、`copy=FALSE`，使用合适的继承策略。仅覆盖自己已分配的后半段，不提前释放地址，不使用 `VM_FLAGS_ANYWHERE` 选择第二个地址。
3. 检查 `kern_return_t`、返回目标地址和当前读写权限。成功后释放整个仍由该对象拥有的 `2*M` 区间，失败按真实持有状态用 `mach_vm_deallocate` 清理，避免重复释放。报告原始返回码和可用的 Mach 错误描述。不得借助私有 API、额外权限或外部依赖。
4. 在 macOS runner 上先运行只依赖映射层的原生探针。它应在完整日志库的 chrono tzdb 检查前独立运行，即使 Apple libc++ 暂缺时区功能，也能给出 Mach 映射的真实结论。映射探针通过和完整库通过分别记录。

### Linux

保留 `mmap` 预留 `2*M` 后在自己持有的两半上使用同一个 fd、偏移 0、`MAP_SHARED | MAP_FIXED` 的双映射。删除所有镜像失败后另建普通缓冲区的生产分支。当前 `shm_open` 名称只有 PID，并发初始化时 `O_EXCL` 可冲突。本轮保留 `shm_open`，使用进程标识、进程内唯一序号等生成互不冲突的名字，创建成功及时 unlink，明确处理创建与 unlink 失败。禁止失败后换另一套实现。核对 `off_t` 范围，保留原有 Linux 正常路径的性能特征。原生错误立即保存 `errno`，正确清理 fd 与已拥有的映射区域。

## 4. 删除普通回绕路径，保留正确性保障

- 移除仅为普通单映射服务的短尾填充、跳尾标记、`publish_skip_marker`、`writable_extent` 截断和每帧模式分支。审计 `async_core.hpp` 和 `async_logger.hpp` 的两条写入及两条消费路径。可保留对异常帧长度或空分发指针的防御检查，但不得再用标记作为正常协议。保留队列满时的等待、通知、超大记录和丢弃统计语义。
- `write_span_spec` 与精确 `write_span` 继续按逻辑可用空间判断。超出逻辑容量的请求不能因底层映射更大而被接纳。保留既有内存序、读进度批量发布、flush 票据、生命周期和 TLS MRU。热路径不增加额外的系统调用、锁、动态分配、取模或每条记录的平台判断。
- 所有资源以 RAII 管理，覆盖移动赋值覆盖非空对象、自移动及析构。发生错误时向调用方明确报告平台、失败 API、`Q`、`M` 和原始错误信息。队列在生产线程首次使用时惰性创建，验证异常穿过实际调用链的表现。禁止从 `noexcept` 漏出异常导致终止、注册半初始化上下文、写入失效 TLS 条目、把初始化失败计作普通 Drop 或让 `flush/stop` 等待不存在的生产者。不要在错误处理中递归记录日志。

## 5. 必须通过的验证

1. 三端为每个成功实例断言镜像成立。在访问第二视图前确认构造成功，分别从两边写首、中、尾字节并从另一边读回。让完整帧跨 `M` 边界，验证连续写入、读取、下一帧归一化和非平凡闭包恰好析构一次。禁止条件跳过双向别名断言，禁止把两份独立存储伪装为镜像。
2. 扩展 07、25、26，覆盖 64 B、1/2/4/16/64/256 KiB、非二次幂、等容量、超容量和倍增溢出。必须同时测 `M == Q`、`M > Q`。当 `M > Q` 时，循环提交并消费多批直到靠近真实镜像边界，不能一次申请 `M-1` 字节。另用测试专用布局参数在 Linux 复现 16/64 KiB 间距。验证填满 `Q` 后拒绝多 1 B、释放后恢复、并发生产消费、ManualPump、后台排空、`FlushEvery`、异常恢复和多 Core 同时首次写入。
3. 将 Linux `25_spsc_fallback_test` 替换为三端适用的映射失败及清理测试，更新 `test/CMakeLists.txt`、`scripts/ci_check.sh`、`scripts/verify_release.sh`、平台探针及 CI 清单。测试专用故障注入覆盖创建、预留、拆分、第一/第二视图、Mach 分配和重映射等适用失败点。检查错误可观察、资源恰好释放、后续独立创建成功。保留先前覆盖的跨尾、计数、交付与析构保证，不以删除旧目标来减少覆盖。
4. 为三端设置独立的映射探针，直接使用生产映射代码。输出系统、CPU、页大小、粒度、`Q`、`M`、`is_mirrored`、别名及跨尾结果。先验证原生能力，再运行完整库矩阵。让 CI 对探针缺失、别名不一致或未执行给出明确失败或未验证状态。可在本地临时副本用两个独立后备对象做负向对照，证明别名断言会失败。不能把模拟或仅编译算作平台通过。
5. 重新生成 `log.hpp` 并执行 `python3 scripts/check_single_header.py`。Linux GCC/Clang 跑 Release、Debug 全量 CTest 和 ASan+UBSan、TSan；Windows MSVC、macOS AppleClang 通过已获授权的 runner 跑原生探针、Release/Debug、示例 13–22、安装消费者、模块化头和单头。更新测试清单，保留全部相关目标和回滚测试。证据按实际命令、架构和配置记录，macOS runner 未分配时应写成未运行。未获明确授权不得推送、触发远程任务、打标签或发布。
6. 更新 `README.md`、`docs/COMPATIBILITY.md`，生成 `docs/STEP16A-WINDOWS-SPSC-RESULT.md`，标题涵盖三端。记录取消回退的兼容影响、支持条件、资源成本、真实错误码、映射层与整库结果、Windows 原 31 个失败的处理、各 job 链接和未覆盖项。没有实测的性能收益不得写成结论。完成后停止，等待独立复审。
