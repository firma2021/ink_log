# Step 16A 结果：Linux / Windows / macOS 原生双镜像 SPSC（取消普通缓冲区回退）

状态：本地 Linux x86_64（GCC 16.2.1/libstdc++、Clang 23.1.7/libstdc++）完成实现、全量测试、独立映射探针与故障注入验证并通过；Windows/MSVC 与 macOS/AppleClang 已完成原生实现和本地桩头文件语法检查，但**未在真实平台 runner 实测**；Clang+libc++/ARM 未实测。版本仍为 `0.2.0`，未发布、未推送、未触发远程工作流。原 Windows/Microsoft 旧实现的 31 个 `primary MapViewOfFileEx failed` 失败路径已整体替换为 `VirtualAlloc2`+Placeholder+`MapViewOfFile3` 原生方案，但仍需获得授权后在 Windows runner 重跑确认。

## 1. 修改文件

### 1.1 生产代码
- **`src/memory.hpp`**：
  - 重写 `MirroredMemoryMapping`：输入逻辑请求（归一化 `Q`）→ 运行时平台粒度 `G` → 最小 2 次幂单视图长度 `M=max(Q,G)`；两个相邻可读写视图 `[base,base+M)`、`[base+M,base+2*M)` 别名到同一后备存储；显式 `view_length()`（`capacity()` 保留为真实视图长度兼容别名）、`data()`、`is_mirrored()`（默认/被移走/失败对象为 false，仅在两个视图都建立成功后为 true）。
  - **Linux**：`shm_open` 唯一名 `/ink_log_mirror_<pid>_<atomic_seq>`（`O_CREAT|O_RDWR|O_EXCL`，创建成功立即 `shm_unlink`）；`ftruncate(M)`；`mmap(2*M, PROT_NONE)` 预留后同一 fd/偏移 0 两次 `MAP_SHARED|MAP_FIXED`（保留 `MAP_POPULATE`）映射两半；失败保存 `errno` 后清理 fd/预留/映射并抛出，不创建普通缓冲；析构分别卸载两个视图。
  - **Windows x64/MSVC**：`GetSystemInfo` 校验 `dwAllocationGranularity` 与 `dwPageSize`（均 2 次幂、granularity ≥ page 且整除 page），`M=max(Q,granularity)`；动态解析 `VirtualAlloc2`/`MapViewOfFile3`/`UnmapViewOfFileEx`（优先 `KernelBase.dll`/`kernel32.dll`，再回退 `api-ms-win-core-memory-l1-1-6.dll`；缺失给出 127/GetLastError 与 Windows 10 1803+ 说明，不使用旧 API 重试）；`VirtualAlloc2(MEM_RESERVE|MEM_RESERVE_PLACEHOLDER)` 取 `2*M`，`VirtualFree(base,M,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)` 拆分为两个占位符；`CreateFileMappingW` 建立 `M` 大小页文件 section（高低 DWORD 拆分）；两次 `MapViewOfFile3(..., MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, base / base+M)`；失败保存 `GetLastError()`，未替换占位符用 `VirtualFree(addr,0,MEM_RELEASE)`、已替换视图用 `UnmapViewOfFileEx(addr,0)`、section `CloseHandle` 一次；第二次映射失败分别清理第一段视图与第二段占位符；析构仅 `UnmapViewOfFileEx` 两视图并关闭 section。
  - **macOS / AppleClang**：`sysconf(_SC_PAGESIZE)` 动态读取当前进程页大小（不写死 4KiB/16KiB）；`mach_vm_allocate(mach_task_self(), &base, 2*M, VM_FLAGS_ANYWHERE)`；`mach_vm_remap(task, &target, M, mask=0, VM_FLAGS_FIXED|VM_FLAGS_OVERWRITE, task, base, copy=FALSE, &cur_prot, &max_prot, VM_INHERIT_DEFAULT)` 目标精确为 `base+M`；检查 `kern_return_t`、返回地址、读写权限；失败或析构按已持有的 `2*M` 区间调用一次 `mach_vm_deallocate`，不重复释放；错误携带 `kr` 与 `mach_error_string`。
  - 其他非 Linux/macOS Unix：不再保留普通单映射，异步映射创建显式抛出 `platform=unsupported` 错误；同步日志无需实例化异步映射仍可编译。
  - 测试专用钩子（仅 `INK_LOG_MIRRORED_MAPPING_TEST_HOOKS`）：平台失败点注入、测试粒度覆盖（Linux 复现 16/64 KiB 间距）、资源 acquire/release 计数；生产预处理中钩子符号为 0。
  - RAII 覆盖默认构造、移动构造、移动赋值覆盖非空对象、自移动、析构；错误信息统一为 `MirroredMemoryMapping[platform=... api=... Q=... M=... errno=/winerror=/kr=...]`。
- **`src/async_core.hpp`**：
  - 删除 `skip_marker_size` 静态断言与非镜像归一化 `normalize_span_position`（原 `end - ring.capacity()` 在 `M > Q` 时错误）；`poll_once()` 与 `flush_all()` 的成功/异常路径全部改为 `ctx->ring_buf.normalize_position(...)`（按 `buffer_end()=base+M` 归一化）。
  - 保留损坏帧/空分发指针的防御性检查，删除跳尾标记/尾部填充正常协议注释与分支；不改变帧格式、内存序、flush 票据、TLS MRU 或每帧分发语义。
- **`log.hpp`**：由 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 重新生成；**402,652 B**，SHA-256 `af7deaea0cdd532725d3a1bb1de808d9ee10a0085e27683f641faa8f35591d6d`。`scripts/check_single_header.py` 两次独立生成与仓库文件逐字节一致。
- 未改动 `src/async_logger.hpp` 的帧布局/策略、公开 API、日志字节、三个性能回滚宏、版本号 `0.2.0`。

### 1.2 测试与探针
- **`test/07_ring_buffer_test.cpp`**：无条件双向别名首/中/尾字节断言；默认/移动后 `is_mirrored=false`；移动赋值覆盖非空与自移动；`buffer_end()==base+M` 与 `normalize_position()`；Q=64/1/2/4/16/64/256 KiB 逻辑容量矩阵、非 2 次幂 3000→4096、填满 Q 拒绝 +1B、释放后恢复、溢出拒绝；并发测试去掉单映射边界截断。
- **`test/25_spsc_wrap_test.cpp`**：删除全部非镜像/跳尾标记分支与 `require_null_marker`；所有用例无条件要求真实镜像；真实 `M` 跨边界完整帧连续读写与下一帧归一化（覆盖 Q=64/1/2/4/16 KiB，`M==Q` 与 `M>Q`）；多批（每批 ≤Q）推进到真实 M 边界；满 Q/释放恢复；非平凡闭包跨真实 M 边界恰好析构一次并验证下一帧归一化；格式化异常跨真实 M 边界后错误可观察、异常闭包析构一次、后续正常消息恢复；ManualPump 销毁排空；FlushEvery；Linux 测试专用 16KiB/64KiB 布局覆盖（`size=4096, M=16384/65536`）与非法 override 报错；独立后备对象不别名负向对照；保留原有 seeded 消息、后台/析构、变量长度对齐覆盖（21 test cases / 1149 assertions）。
- **`test/26_overflow_policy_test.cpp`**：为 64B 容量 case 增加真实镜像与 `view_length() > capacity()` 断言，明确 Block/Drop 超大帧判定由 Q 控制而非 M；保留原有 Block/Drop/ManualPump/flush_all/门控恢复用例。
- **`test/44_mapping_failure_test.cpp`**（新增，替换原 `25_spsc_fallback_test`）：三端适用的失败点注入（Linux `shm_open/sh_unlink/ftruncate/mmap reserve/primary/mirror`；Windows `VirtualAlloc2/split/CreateFileMappingW/MapViewOfFile3 primary/mirror`；macOS `mach_vm_allocate/mach_vm_remap`）；验证错误文本含平台/API/Q/M/原生错误前缀、资源 live=0 且 acquired==released、随后独立创建成功；非法粒度 override 报错；惰性创建异常经实际宏/Logger 调用链传播、不记作 Drop、不注册半初始化上下文、ManualPump 与后台模式 flush 不等待不存在的生产者、恢复后正常工作；4 线程并发首次创建映射成功。
- **`test/CMakeLists.txt`**：新增 `44_mapping_failure_test`（全平台注册，总目标保持 45）；为 25/44 定义 `INK_LOG_MIRRORED_MAPPING_TEST_HOOKS`；删除仅 Linux 的 `25_spsc_fallback_test` 与 `--wrap=shm_open` 目标。
- **`scripts/mapping_probe/CMakeLists.txt` + `scripts/mapping_probe/mapping_probe.cpp` + `scripts/mapping_probe.sh`**（新增）：独立探针仅包含生产 `src/memory.hpp`（不包含 `log.hpp`/Catch2/`std::format`/chrono tzdb 检查），输出平台、CPU、页大小、粒度、Q、M、is_mirrored、双向别名、跨真实 M 尾读写/归一化结果；失败退出码 40（编译）/41（检查失败）/42（缺少/无效 PASS 标记）；CI 对缺失/别名不一致/未执行明确失败。
- **`examples/22_platform_probe.cpp`**：SPSC 段要求 `is_mirrored()` 为真，检查 `view_length()>=capacity()`/2 次幂、首/尾字节双向别名读写，输出 `mapping_mirrored=1 mapping_view_length=M`；不再允许镜像条件跳过。
- **`scripts/ci_check.sh` / `scripts/verify_release.sh` / `scripts/platform_probe.sh`**：配置/能力探针前增加独立映射探针（日志 `mapping_probe.log`）；`ci_check.sh` 目标清单加入 `44_mapping_failure_test` 并拒绝旧 `25_spsc_fallback_test`；`verify_release.sh` 增加 `ink_log_mapping_test_hook` 生产预处理符号 0 检查，关键 50 轮加入 `44_mapping_failure_test`。
- **`.github/workflows/ci.yml`**：6 个 job 均在完整库/chrono 能力步骤前增加原生映射探针步骤（libc++ job 在 capability preflight 前运行 libc++ 映射探针）；artifacts 增加 `build/mapping-probe/logs`，保留各 job 独立名称与 `if: always()`；YAML 语法解析通过。
- **`README.md`、`docs/COMPATIBILITY.md`**：更新三端原生双镜像支持条件、Q/M 语义、资源成本、取消回退的兼容影响、已实测/未实测状态与测试清单。
- **`docs/STEP16A-WINDOWS-SPSC-RESULT.md`**（本文件）。

## 2. 三端实现与错误处理

### 2.1 Q/M 分离与统一 SPSC 算法

- 逻辑容量 `Q = SpscRingBuffer::capacity()`：沿用 `normalize_capacity` 向上取 2 的幂；满队列、Block/Drop、超大帧拒绝、`write_limit = nread + Q`、批量提交阈值 `max(1,Q/20)`、flush 目标与快照均只使用 `Q`；单次可积压 ≤ `Q`。
- 单视图长度 `M = max(Q, G)`（2 的幂）：地址掩码 `position & (M-1)`、`buffer_end()=base+M`、消费者/生产者下一帧归一化用 `M`；两视图间距 `M`。`M==Q` 与 `M>Q` 两种布局在本地 Linux 测试均覆盖（Q=64/1024/2048/4096/16384/65536/262144 及 16/64KiB override）。
- 三端共用同一 `SpscRingBuffer::write_span_spec/write_span/commit/read_span/consume/commit_read/normalize_position`；平台差异仅在 `MirroredMemoryMapping::create_*`、`release_resources`、粒度查询与错误文本。`write_span`/`prepare_write_span` 只检查逻辑 `Q` 与 `available`，无镜像条件分支、无跳尾标记、无尾部填充、无每帧平台判断；热路径不新增系统调用/锁/动态分配/取模。

### 2.2 失败路径与错误格式

- 错误统一格式：`MirroredMemoryMapping[platform=<Linux|macOS|Windows> api=<失败API> Q=<Q> M=<M> <errno=N (msg)|winerror=N (msg)|kr=N (msg)>]`；布局/溢出/非法粒度在分配前抛 `std::invalid_argument` / `std::length_error` / 明确 `std::runtime_error`，并附平台、API、Q（无法计算 M 时为 `M=0`）与原因。
- 资源清理顺序由真实所有权决定：
  - Linux：先保存 `errno`；分别关闭 fd、解除 `2*M` 预留/已映射区域；`shm_unlink` 失败时尽力再次 unlink 并关闭 fd；成功后立即 unlink，fd 成功关闭后释放。
  - Windows：占位符与视图状态分离；拆分成两占位符后若创建 section 失败释放两个占位符；第一视图成功而第二视图失败时 `UnmapViewOfFileEx(base,0)` 卸载第一视图、`VirtualFree(base+M,0,MEM_RELEASE)` 释放第二占位符、`CloseHandle(section)` 一次；从不 `VirtualFree` 已替换的视图；清理前立即保存 `GetLastError()`。
  - macOS：`mach_vm_allocate` 成功后立即取得 `2*M` 所有权；`mach_vm_remap` 失败/返回地址或权限错误时 `mach_vm_deallocate(base,2*M)` 一次；析构同一区间释放一次，无重复释放。
- 本地 Linux 注入错误实际输出（`build/step16a_work/error_strings.log`，原生码来自测试注入 `errno=5 EIO`；真实 OS 错误码待运行平台核实）：
  - `... api=shm_open Q=4096 M=4096 errno=5 (Input/output error) name=/ink_log_mirror_<pid>_1`
  - `... api=shm_unlink Q=4096 M=4096 errno=5 (Input/output error) name=/ink_log_mirror_<pid>_2`
  - `... api=ftruncate Q=4096 M=4096 errno=5 (Input/output error)`
  - `... api=mmap(reserve) Q=4096 M=4096 errno=5 (Input/output error)`
  - `... api=mmap(primary MAP_SHARED|MAP_FIXED) Q=4096 M=4096 errno=5 (Input/output error)`
  - `... api=mmap(mirror MAP_SHARED|MAP_FIXED) Q=4096 M=4096 errno=5 (Input/output error)`
  - 非法粒度覆盖：`... api=test granularity override Q=4096 M=0 invalid override=3 page_size=4096 actual_granularity=4096`
- 原 Windows 失败记录只有 `MirroredMemoryMapping: primary MapViewOfFileEx failed`，无原生错误码；新实现所有平台 API 路径均保留原始错误码/文本。Windows/macOS 新实现真实失败码尚未实测。
- `test44` 每次注入失败后断言 `ink_log_mapping_test_hook::live()==0` 且 `acquired==released`，再创建独立 `SpscRingBuffer` 成功写读并析构归零；惰性失败经真实 Logger/宏调用链抛出 `std::runtime_error`，错误处理为空、输出为空、`flush()` 立即完成、清除失败后同线程重试成功且无失效 TLS 条目、后台模式 flush/stop 不挂起。

## 3. 资源开销与兼容性变化

### 3.1 资源开销（不把虚拟地址等同于常驻物理内存；不宣称未实测性能收益）

- 每个成功队列：后备存储至少 `M`（Linux `ftruncate(M)` + `MAP_POPULATE` 既有路径；Windows 页文件 section `M`；macOS Mach 分配/remap `2*M` 区间）、虚拟地址预留 `2*M`；`M` 为满足平台粒度的最小 2 次幂且 `M>=Q`，因此小容量队列的后备/虚拟占用会大于原 `Q`。每个 `MirroredMemoryMapping` 增加 `view_length_`/状态字段；`SpscRingBuffer` 增加 `view_length_` 字段（热路径无新系统调用/锁/动态分配）。
- 本地 Linux（`sysconf(_SC_PAGESIZE)=4096`，`granularity=4096`）实际布局：`Q=64 → M=4096`（后备 4 KiB、虚拟 8 KiB）；`Q=4096/65536/262144 → M=Q`（各自后备 Q、虚拟 2*Q）。
- 设计值（未在 Windows/macOS 实测）：Windows 粒度通常 65,536，`Q<=65,536 → M=65,536`（后备 64 KiB、虚拟 128 KiB），`Q=262,144 → M=262,144`（后备 256 KiB、虚拟 512 KiB）；macOS 按进程页大小（Intel 常见 4 KiB、Apple Silicon 常见 16 KiB），如 Q=4096 在 16 KiB 页平台 `M=16,384`（后备 16 KiB、虚拟 32 KiB）；具体以目标机运行时值为准。
- 未测性能收益：仅移除了非镜像分支与跳尾标记等机制，没有跨平台基准；本轮不写性能提升结论。

### 3.2 兼容性变化

- `SpscRingBuffer::capacity()` 仍为逻辑容量 `Q`；`SpscRingBuffer::view_length()`（新增）与低层 `MirroredMemoryMapping::view_length()` 暴露真实单视图长度 `M`；低层 `MirroredMemoryMapping::capacity()` 保留为 `M` 的兼容别名（语义明确为单视图长度，不再是逻辑容量）。`SpscRingBuffer::buffer_end()` 现在为首段视图终点 `base+M`；新增 `normalize_position()`。
- 删除内部 `SpscRingBuffer::skip_marker_size`、`publish_skip_marker`、`writable_extent`、`read_limit`、非镜像回退/普通队列分支及跳尾标记协议；`is_mirrored()` 不是写死 true，默认/被移走对象为 false，只有成功双映射才为 true，Spsc 构造校验并拒绝非镜像映射。
- **无普通缓冲回退**：映射失败立即抛错（清理资源后）；其他非 Linux/macOS Unix 的异步初始化抛出 `platform=unsupported` 错误；同步日志 API 仍可编译/使用，不受异步初始化影响。
- Windows 支持条件：需要 Windows 10 1803+ 对应 `VirtualAlloc2`/`MapViewOfFile3`/`UnmapViewOfFileEx` 系统导出（动态解析，不依赖新增链接库；SDK 常量缺失时提供数值兼容定义）；API 缺失明确报错，不退回旧 API/普通内存。
- 公开日志 API、日志内容/字节、SPSC 帧布局、`flush`/`sync`/`stop`/Block/Drop 语义、三个性能回滚宏（`INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE`/`INK_LOG_ENABLE_TLS_MRU_FASTPATH`/`INK_LOG_ENABLE_LEGACY_RAW_SKIP`）与版本号 `0.2.0` 未变；`log.hpp` 已重新生成，安装/消费者逐字节验证。

## 4. 实际运行证据

### 4.1 本地 Linux x86_64（实际通过）

| 项目 | 命令/配置 | 实际结果 | 日志 |
| --- | --- | --- | --- |
| 单头文件一致性 | `python3 scripts/check_single_header.py --expected-out build/step16a_work/log_expected.hpp` | 两次独立生成 + 仓库 `log.hpp` 一致；402,652 B；SHA-256 `af7deaea0cdd532725d3a1bb1de808d9ee10a0085e27683f641faa8f35591d6d` | `build/step16a_work/single_header_check.log`、`verify_{gcc,clang}/logs/single_header_check.log` |
| 独立映射探针（GCC） | `CXX=g++ scripts/mapping_probe.sh` | `platform=Linux cpu=x86_64 page_size=4096 granularity=4096`；Q=64/4096/65536/262144 全部 `M=4096/4096/65536/262144 is_mirrored=1 alias_ok=1 cross_tail_ok=1`；`MAPPING_PROBE_RESULT PASS` | `build/step16a_work/mapping_probe_gcc.log`、`verify_gcc/logs/mapping_probe.log` |
| 独立映射探针（Clang） | `CXX=clang++ scripts/mapping_probe.sh` | 同上；`MAPPING_PROBE_OK` | `build/step16a_work/mapping_probe_clang.log`、`verify_clang/logs/mapping_probe.log` |
| 负向别名对照 | 临时副本 `build/step16a_work/negative_alias/negative_alias.cpp`：两个独立 `MirroredMemoryMapping` 交叉取镜像视图 | `NEGATIVE_ALIAS_CONTROL alias_assertion_passes=0 expected=0 base=17 wrong_mirror=34`；`NEGATIVE_ALIAS_CONTROL_OK`（证明别名断言会失败） | `build/step16a_work/negative_alias/run.log` |
| GCC 发布检查 | `CXX=g++ scripts/verify_release.sh`（固定 Catch2 v3.8.1） | Release/Debug/ASan+UBSan/TSan CTest 各 **45/45**；示例 13–22、模块化头、安装/导出/消费者、单头文件、钩子符号 0（含 `ink_log_mapping_test_hook=0`）、映射探针、关键测试 50 轮（含 44）与 17 100 轮全部通过 | `build/step16a_work/verify_gcc_console.log`、`verify_gcc/logs/ctest_*.log` |
| GCC CI 检查 | `CXX=g++ scripts/ci_check.sh` | Release/Debug 各 45/45、示例 13–22、安装/消费者、库-only 隔离、平台探针、映射探针全部通过；`CI CHECK PASSED` | `build/step16a_work/ci_gcc_console.log` |
| Clang 发布检查 | `CXX=clang++ scripts/verify_release.sh` | Release/Debug/ASan+UBSan/TSan CTest 各 **45/45**；示例/安装/消费者/模块化/单头文件/映射探针/50 轮/17 100 轮全部通过 | `build/step16a_work/verify_clang_console.log`、`verify_clang/logs/ctest_*.log` |
| Clang CI 检查 | `CXX=clang++ scripts/ci_check.sh` | Release/Debug 各 45/45、示例、安装/消费者、库-only、平台/映射探针全部通过；`CI CHECK PASSED` | `build/step16a_work/ci_clang_console.log` |
| 新测试目标 | `07_ring_buffer_test`、`25_spsc_wrap_test`、`26_overflow_policy_test`、`44_mapping_failure_test` | 全部通过（25 为 21 cases/1149 assertions）；总 CTest 目标 45（旧 Linux fallback 移除，44 全平台注册）；TSan 包含 17 且不排除 | `build/step16a_work/test25_final.log`、verify 日志 |
| 失败注入与资源释放 | `44_mapping_failure_test` / `error_strings` | Linux 6 个失败点均报详细错误、清理后 live=0、恢复创建成功；非法粒度报错；惰性异常不产生 Drop/半注册/挂起；并发 4 线程首次映射成功 | `build/step16a_work/error_strings.log`、verify ctest 日志 |

### 4.2 未实测平台与语法探针

| 平台 | 本轮实际执行 | 结论/限制 |
| --- | --- | --- |
| Windows/MSVC | 本机无 MSVC/Windows；仅用本地 Clang + 桩 `windows.h` 对 `src/memory.hpp` 做 `-fsyntax-only` 通过（`build/step16a_work/stubs/win_check.log`，非平台实测）；工作流配置新增 Windows 映射探针前置步骤 | **未实测**。Windows 10 1803+ 动态 API 签名/导出、`VirtualAlloc2` 占位符拆分、`MapViewOfFile3` 返回地址/权限、两视图别名、31 个旧失败用例、45/45 CTest、安装消费者、原有 Windows 运行时能力均待真实 runner。 |
| macOS/AppleClang | 本机无 macOS SDK；仅用本地 Clang + 桩 Mach 头做 `-fsyntax-only` 通过（`stubs/mac_check.log`，非平台实测）；工作流新增 macOS 映射探针前置步骤（先于 chrono tzdb 检查） | **未实测**。0.3-4 首轮 macOS job 因 hosted runner 容量约 15 分钟未分配 cancelled，零步骤/无产物；Mach `mach_vm_allocate`/`mach_vm_remap` 实际返回、Intel 4K/Apple Silicon 16K 页大小、权限/别名、跨尾、整库矩阵待重跑。 |
| Clang + libc++ | 本轮未运行；0.3-4 真实 Ubuntu runner Clang 21.1.8+libc++ capability code=22（缺 `current_zone` chrono tzdb）；本机 libc++ 缺头/库 code=21 | **未验证**。独立映射探针已不依赖 chrono/std::format 并排在 capability 前，但目前无 runner 结果，不能算 libc++ 通过。 |
| ARM/其他架构 | 无交叉编译器/实机 | **未实测**。 |
| 其他非 Linux/macOS Unix | 无平台工具链 | 代码显式异步不支持并抛错；本机未编译验证同步-only 在该平台分支（Linux 分支正常）。 |

### 4.3 Windows 原 31 个失败的处理

- 基线运行 `51391066863` / Windows job `158785519652`（commit `51facaf`）在 `/Zc:preprocessor` 修复后已完成 244/244 目标编译，但 Release CTest 13/44 通过、31 个失败均报 `MirroredMemoryMapping: primary MapViewOfFileEx failed`（无原生错误码）；失败集中在所有使用异步 SPSC 队列的用例（06/07/09/.../43 等），同步/格式化/文件相关用例通过。
- 根因处理：删除 `VirtualAlloc(MEM_RESERVE)` 后试图用 `MapViewOfFileEx` 映射保留区的旧路径；改为微软占位符流程：`VirtualAlloc2(MEM_RESERVE|MEM_RESERVE_PLACEHOLDER)` → `VirtualFree(MEM_PRESERVE_PLACEHOLDER)` 拆两占位符 → `CreateFileMappingW` → 两次 `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)`，分别保存 `GetLastError()` 并按真实占位符/视图所有权清理，析构用 `UnmapViewOfFileEx` 而非 `VirtualFree`。
- 新代码尚未在 Windows runner 执行；原 31 个用例是否全部通过需重跑确认，不能以本地桩语法检查替代。

### 4.4 CI job 链接与状态

- 基线运行（0.3-4，旧映射代码）：https://github.com/firma2021/ink_log/actions/runs/51391066863
  - Windows job（故障日志）：https://github.com/firma2021/ink_log/actions/runs/51391066863/job/158785519652
  - 0.3-4 各 job：`ubuntu-gcc`/`ubuntu-clang`/`ubuntu-gcc-sanitizers` 通过；`ubuntu-clang-libcxx` capability code=22（正式构建 skipped，NOT VERIFIED）；`macos-appleclang` cancelled（runner 容量，无步骤）；`windows-msvc` 编译修复后 CTest 31/44 失败。
- Step16A 本轮：按提示词要求未获明确推送授权，**未 push/触发新 runner**，因此没有 Step16A 的新 job 链接/结果。已更新 `.github/workflows/ci.yml`（新增三端映射探针前置步骤与 artifact 路径，YAML 解析通过），等待授权后重跑。

## 5. 未验证项目与阻塞

1. **Windows/MSVC 真实 runner**：新 `VirtualAlloc2`+Placeholder+`MapViewOfFile3`+`UnmapViewOfFileEx` 路径未编译/运行；需验证 Windows 10 1803+ API 导出、映射容量/粒度兼容、`MapViewOfFile3` 返回地址与别名、原 31 失败用例、全部 45 CTest（含新 44）、Debug、示例 13–22、安装消费者、Windows 原生错误码/清理与既有控制台/文件/线程行为。
2. **macOS/AppleClang 真实 runner**：hosted runner 仍未获得；需验证 Mach VM API、`sysconf(_SC_PAGESIZE)` 在 Intel/Apple Silicon 的页大小、双向别名/跨尾、45 CTest、示例/安装/消费者、独立映射探针与 chrono/format 能力。
3. **Clang+libc++**：真实 runner 的 chrono tzdb 能力仍缺（code=22）；新独立映射探针需在该 job 实际运行并记录映射层结果；完整库仍不能算通过。
4. **ARM/其他架构**：无实机/交叉工具链；运行时页大小逻辑未在 ARM64 实机验证。
5. **Windows/macOS 原生错误码与资源清理**：本地仅注入 Linux `errno=5` 与 override 错误；Windows `winerror=`/macOS `kr=` 实际错误码和清理路径未在真实 OS 观察；原 Windows 失败日志无原生错误码，仍待新 runner 记录。
6. **CI 工作流**：已更新并完成 YAML 解析，六 job artifacts 包含 `build/mapping-probe/logs`，但未执行，需授权推送后验证探针缺失/别名失败是否明确使 job 失败、artifact 是否齐全（macOS 容量问题可能再次出现）。

## 6. 结论与唯一下一步

Step16A 三端原生双镜像实现、Linux 取消回退、Q/M 分离、统一读写算法、RAII/错误报告、独立映射探针、失败注入与资源清理测试均已完成；本地 Linux GCC/Clang 全量矩阵（Release/Debug/ASan+UBSan/TSan 各 45/45）、示例、安装/消费者、单头文件、独立探针和负向别名对照实际通过。Windows/MSVC 与 macOS/AppleClang 仍无真实执行证据，Clang+libc++ 仍能力不足，ARM 未实测；原 Windows 31 个失败已针对根因替换旧映射实现，但必须在真实 Windows runner 验证。**当前不具备冻结/发布条件**。

**唯一下一步建议**：在获得明确授权后，将当前 Step16A 变更推送到 `origin/main` 触发现有六 job CI，优先验证 `windows-msvc` 与 `macos-appleclang`（及 `ubuntu-clang-libcxx` 的独立映射探针/能力状态），下载并记录各 job 的新映射探针日志、编译器/系统页与粒度、45 CTest 结果与首个失败；在 Windows/macOS 真机证据齐全前不冻结 0.3.0 或 1.0。
