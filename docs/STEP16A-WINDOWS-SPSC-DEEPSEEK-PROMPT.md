# Step 16A · Windows SPSC 原生双镜像映射与回退验证

请在 `ink_log` 仓库直接实现 Windows 双镜像映射。本文取代上一版“Windows 只使用普通缓冲区”的建议。正常路径使用两个相邻视图映射同一份页文件支持的 section。普通单块缓冲只在不具备双映射条件或初始化失败时使用。本轮必须给出原生镜像成功的独立证据，全部回退也能通过常规日志测试的结果不足以验收。

先阅读 `src/memory.hpp`、`src/async_core.hpp`、`src/async_logger.hpp`、`test/07_ring_buffer_test.cpp`、`test/25_spsc_wrap_test.cpp`、`test/26_overflow_policy_test.cpp`、`examples/22_platform_probe.cpp`、`scripts/ci_check.sh` 和 `.github/workflows/ci.yml`。原 Step 16 的消费者构建配置与能力探针分类仍独立跟踪。

## 1. 基线与 API 约束

[基线 run 51391066863](https://github.com/firma2021/ink_log/actions/runs/51391066863) 对应 `51facaf`。Ubuntu GCC、Clang + libstdc++、ASan+UBSan 和 TSan 通过，libc++ 正式构建跳过，macOS 取消。按用户提供的 [Windows 日志](https://github.com/firma2021/ink_log/actions/runs/51391066863/job/158785519652)，`/Zc:preprocessor` 已生效，Release 构建 244/244，CTest 13/44 通过，31 个测试报 `MirroredMemoryMapping: primary MapViewOfFileEx failed`。原日志没有 Win32 错误码。

- [MapViewOfFileEx](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-mapviewoffileex) 要求指定地址可用。当前 `VirtualAlloc(MEM_RESERVE)` 普通预留仍占用地址。不要释放预留再尝试抢占同一地址。
- 以微软 [VirtualAlloc2 的 Scenario 1](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-virtualalloc2) 为实现参考，结合 [VirtualFree](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-virtualfree)、[MapViewOfFile3](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-mapviewoffile3) 和 [UnmapViewOfFileEx](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-unmapviewoffileex) 的具体契约。
- 官方示例保守检查 `dwAllocationGranularity`。`MapViewOfFile3` 文档明确，`MEM_REPLACE_PLACEHOLDER` 免除 `BaseAddress` 和 `Offset` 通常的 64 KiB 对齐要求，`ViewSize` 仍须页对齐且与占位符大小完全一致。调用 `GetSystemInfo` 记录 `dwPageSize` 和 `dwAllocationGranularity`。不要把所有小于 64 KiB 的队列一律判为不支持，也不要承诺所有系统都能镜像 4 KiB。

## 2. Windows 初始化与所有权

将逻辑限制在 `_WIN32` 和初始化、销毁阶段。设 `C` 为现有规则得到的逻辑容量，沿用现有零容量、倍增溢出和 `bit_ceil` 校验。不改变调用者看到的容量，也不要在两个视图之间留空隙。

1. 探测 SDK 和运行时能力。优先用类型正确的动态解析，确认当前系统实际可用的导出模块，避免静态导入使旧系统在进入回退逻辑之前就加载失败。旧 SDK 缺声明时编译普通路径。保持单头文件可独立使用，不能强制下游修改 `_WIN32_WINNT` 或依赖未声明的额外链接库。当前 Windows CI 使用支持这些 API 的 SDK，必须编译并实际运行原生路径。
2. 当 API 可用且 `C` 为系统页大小的整数倍时，尝试 `VirtualAlloc2` 以 `MEM_RESERVE | MEM_RESERVE_PLACEHOLDER`、`PAGE_NOACCESS` 预留 `2*C`。用 `VirtualFree(base, C, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)` 拆成两个相邻、各长 `C` 的占位符。拆分前只拥有一个占位符，成功后分别管理两段。
3. 用 `CreateFileMappingW(INVALID_HANDLE_VALUE, …, PAGE_READWRITE, …)` 建立大小恰为 `C` 的匿名 section。先扩展为 64 位再拆分高低 DWORD，避免在 32 位 `size_t` 上右移 32 位。
4. 两次 `MapViewOfFile3` 使用同一 section、当前进程、偏移 0、长度 `C`、`MEM_REPLACE_PLACEHOLDER` 和 `PAGE_READWRITE`，分别替换 `base` 和 `base+C`。核对返回地址。每次成功后该段所有权从占位符转为视图。仅在两段均成功时发布 `mapped_base`、`mapped_capacity=C` 和 `mirrored=true`。建立两个视图后可关闭 section 句柄，视图保留引用。
5. 使用尽量简单的局部 RAII。出错时立即保存失败步骤与 `GetLastError()`，再清理资源。未替换的占位符用 `VirtualFree(address, 0, MEM_RELEASE)`，已映射的视图按官方示例各用 `UnmapViewOfFileEx(address, 0)` 或等价且有依据的 API 解除一次。不要对解除后的视图再释放普通预留。尤其检查第二个映射失败时第一段为视图、第二段仍为占位符。句柄只关闭一次。析构不抛异常，移动构造和移动赋值必须转移完整资源状态，兼容空对象、自移动和覆盖非空对象。
6. API 不可用、容量非页对齐或镜像尝试失败且清理完成后，使用 `VirtualAlloc(nullptr, C, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)`，设置 `mirrored=false`，复用原有非镜像跳尾协议。析构仅调用一次 `VirtualFree(base, 0, MEM_RELEASE)`。若回退也失败，异常包含容量、失败步骤及各自真实错误码。对不满足条件的情况记录原因，不编造 Win32 错误码。初始化诊断通过测试或探针提供，正常日志热路径不得增加系统调用、全局锁、动态分配或递归记录日志。

## 3. 双镜像必须可证明，回退必须可测试

- 在当前 `windows-latest` x64 MSVC 任务中，对 64 KiB、默认 256 KiB 明确断言镜像成功。分别从两边写入、从另一边读取，检查首尾和中间位置。再让一个记录跨过尾部，验证连续写入、读取和队首可见字节。`REQUIRE(is_mirrored())` 必须在访问第二段之前执行，不能用 `if (is_mirrored())` 包住唯一的成功断言。仅当运行环境契约明确要求时启用这一严格检查，旧系统的普通用户构建仍允许回退。
- 2 KiB、4 KiB、非二次幂请求和按页大小选择的样例单独验证。容量不满足页对齐时要求走普通路径。若 4 KiB 正好为一页，实际尝试并记录模式与结果，若镜像失败给出具体 API、错误码和回绕证据。不能通过扩大队列来改变 Block/Drop 行为。`examples/22_platform_probe.cpp` 现有 4096 字节探针要保留，增加默认容量探针，分别输出容量、页大小、分配粒度和模式。
- 调整 `test/25_spsc_wrap_test.cpp` 的 `kExpectMirrored`。保留 Linux 正常镜像和强制回退的明确断言，Apple 和其他仅支持普通映射的 POSIX 目标按非镜像验收。Windows 分成强制镜像成功、强制普通路径、按系统能力验证小容量三类。不要让期望值等于被测返回值。保留所有跨尾、短尾、精确填满、读进度、析构排空、ManualPump、Block/Drop 和 FlushEvery 断言。
- 用仅测试启用的局部封装或钩子，分别模拟 API 不可用、预留失败、拆分失败、创建 section 失败、第一和第二视图失败、最终普通分配失败。检查每个阶段释放和关闭次数、错误来源、回退后可继续写入。覆盖镜像与普通路径之间移动赋值、重复构造销毁、非平凡闭包跨尾后仅消费和析构一次。不得依赖人为耗尽系统内存。测试控制代码不得进入正式头的有效预处理结果。
- 用 Windows 测试专用编译定义或独立 CTest 目标确保真实 CI 必须执行原生镜像断言。让 Windows 任务明确检查镜像用例实际执行，记录日志并归档。在测试副本中强制所有映射回退一次，确认原生镜像验收会失败而普通回退测试通过。普通 API 测试全部通过不能代替这条证据。

## 4. 验收和交付

- 不改 Linux 和其他 POSIX 生产路径、公开 API、帧布局、日志语义、回滚宏和版本号。保留 MSVC `/Zc:preprocessor`。不在本轮重写 SPSC 或引入新的调度策略。
- 修改模块化源码后执行 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 和 `python3 scripts/check_single_header.py`。本机增量验证 Linux GCC/Clang 的 07、17、25 正常和强制回退、26、39、42、43 及完整 Release CTest。
- 在有授权的 Windows runner 上运行 Release 和 Debug 全量 CTest、示例 13–22、单头和模块化编译、安装消费者、平台探针。原有 Windows 44 个、Linux 45 个目标均需保留，新增目标更新清单。记录原 31 个失败是否消失，若有新问题列出首个失败和诊断。仅有 Linux 或模拟结果时标记 Windows 待实测。
- 更新 `docs/COMPATIBILITY.md`，生成 `docs/STEP16A-WINDOWS-SPSC-RESULT.md`。列出各容量模式、真实双向别名证据、失败清理结果、工具链、提交号、运行链接和未验证项。无需假设双镜像一定更快，未做同条件 A/B 时不声称加速倍数。未获明确授权不得推送、触发远程工作流、打标签或发布。
