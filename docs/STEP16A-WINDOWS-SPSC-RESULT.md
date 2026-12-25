# Step 16A 结果：Linux / Windows / macOS 原生双镜像 SPSC（取消普通缓冲区回退）

状态：本地 Linux x86_64（GCC 16.2.1/libstdc++、Clang 23.1.7/libstdc++）完成实现、全量测试、独立映射探针与故障注入验证并通过；并已在经用户授权的 GitHub Actions 上实际运行（run `51493027176`，代码提交 `00cf824`；初轮 run `51489768978` 暴露 macOS Bash 3.2 空数组和 Windows 测试可移植性问题，修复后重跑）。真实 runner 结果：**Ubuntu GCC / Clang / GCC sanitizers 全部通过**；**Windows MSVC 通过**（映射探针、Release/Debug 45/45、示例 13–22、安装/消费者、库-only 与 44 映射失败测试均通过，原 31 个失败已转为通过）；**macOS AppleClang arm64 原生映射探针通过**（page_size=16384；alias/cross-tail 通过），但 AppleClang 21.0.0 缺 C++23 chrono tzdb `current_zone`（capability code=22），整库矩阵未执行/未验证（工具链能力不足，不是映射或项目编译错误）；**Clang+libc++ 原生映射探针通过**，capability 仍 code=22，整库正式构建跳过（NOT VERIFIED）。ARM 其他架构及其他非 Linux/macOS Unix 仍未实测。版本仍为 `0.2.0`，未发布。

> 后续更新：Step16B 已补齐 POSIX 时间后端、libc++ 兼容与相关修复；最终真实 CI run `51709506062`（提交 `3bcbaa1`）六 job 全绿并打通 macOS arm64 与 Linux Clang+libc++ 整库 46/46。本文保留 Step16A 当时的事实基线，最新结果见 `docs/STEP16B-PLATFORM-RC-RESULT.md`。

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
- **`src/rotating_file_sink.hpp`**：仅增加 `INK_LOG_ROTATING_TEST_HOOKS` 保护的测试专用 `fopen` 失败注入钩子（`ink_log_rotating_test_hook`），供 Windows/POSIX 通用的 RotatingFileSink 轮转失败恢复测试使用；生产预处理符号必须为 0。
- **`log.hpp`**：由 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 重新生成；**403,818 B**，SHA-256 `bcdfb7c7bd6951eba303836695c849bb1d9c543eb2d87f38c0d7ce486f55e9c8`。`scripts/check_single_header.py` 两次独立生成与仓库文件逐字节一致。
- 未改动 `src/async_logger.hpp` 的帧布局/策略、公开 API、日志字节、三个性能回滚宏、版本号 `0.2.0`。

### 1.2 测试与探针
- **`test/07_ring_buffer_test.cpp`**：无条件双向别名首/中/尾字节断言；默认/移动后 `is_mirrored=false`；移动赋值覆盖非空与自移动；`buffer_end()==base+M` 与 `normalize_position()`；Q=64/1/2/4/16/64/256 KiB 逻辑容量矩阵、非 2 次幂 3000→4096、填满 Q 拒绝 +1B、释放后恢复、溢出拒绝；并发测试去掉单映射边界截断。
- **`test/25_spsc_wrap_test.cpp`**：删除全部非镜像/跳尾标记分支与 `require_null_marker`；所有用例无条件要求真实镜像；真实 `M` 跨边界完整帧连续读写与下一帧归一化（覆盖 Q=64/1/2/4/16 KiB，`M==Q` 与 `M>Q`）；多批（每批 ≤Q）推进到真实 M 边界；满 Q/释放恢复；非平凡闭包跨真实 M 边界恰好析构一次并验证下一帧归一化；格式化异常跨真实 M 边界后错误可观察、异常闭包析构一次、后续正常消息恢复；ManualPump 销毁排空；FlushEvery；Linux 测试专用 16KiB/64KiB 布局覆盖（`size=4096, M=16384/65536`）与非法 override 报错；独立后备对象不别名负向对照；保留原有 seeded 消息、后台/析构、变量长度对齐覆盖（21 test cases / 1148 assertions）。
- **`test/26_overflow_policy_test.cpp`**：为 64B 容量 case 增加真实镜像与 `view_length() > capacity()` 断言，明确 Block/Drop 超大帧判定由 Q 控制而非 M；保留原有 Block/Drop/ManualPump/flush_all/门控恢复用例。真实 Windows CI 暴露 MSVC 闭包尺寸使最短 `LOG_INFO("ok")` 帧也大于 64B 后，复用测试动态测量 `measure_short_ok_frame()`：原来的 64B 队列继续验证纯文本 `post_formatted` 超大帧被拒绝且无 Drop/半初始化，另建的 256B logger 只验证正常写入（不把新建 logger 的成功写成原 64B 队列恢复）；同一队列超大变长帧拒绝后成功交付已有第 203、358 行附近的 Block/Drop 用例覆盖，保留所有原断言，未重复添加等效测试。
- **真实 Windows 暴露的其它测试可移植性修复**：`test/34_producer_metadata_test.cpp` 使用 `INK_LOG_ROTATING_TEST_HOOKS` 确定性注入轮转 open 失败替代 Windows 不生效的目录权限；`test/36_public_api_test.cpp` 为 Windows 实现 `_pipe/_dup/_dup2/_read` stdout 捕获；`test/43_d1_tls_mru_test.cpp` 将 200 条未轮询 Block 突发容量由 16KiB 提到 32KiB，避免 MSVC 闭包尺寸下生产者自锁超时；`test/25_spsc_wrap_test.cpp` 删除对逻辑尾测试在 `M>Q` 时不适用的物理跨界断言（真实跨 M 断言由专门测试覆盖）。
- **`test/44_mapping_failure_test.cpp`**（新增，替换原 `25_spsc_fallback_test`）：三端适用的失败点注入（Linux `shm_open/sh_unlink/ftruncate/mmap reserve/primary/mirror`；Windows `VirtualAlloc2/split/CreateFileMappingW/MapViewOfFile3 primary/mirror`；macOS `mach_vm_allocate/mach_vm_remap`）；验证错误文本含平台/API/Q/M/原生错误前缀、资源 live=0 且 acquired==released、随后独立创建成功；非法粒度 override 报错；惰性创建异常经实际宏/Logger 调用链传播、不记作 Drop、不注册半初始化上下文、ManualPump 与后台模式 flush 不等待不存在的生产者、恢复后正常工作；4 线程并发首次创建映射成功。
- **`test/CMakeLists.txt`**：新增 `44_mapping_failure_test`（全平台注册，总目标保持 45）；为 25/44 定义 `INK_LOG_MIRRORED_MAPPING_TEST_HOOKS`；删除仅 Linux 的 `25_spsc_fallback_test` 与 `--wrap=shm_open` 目标。
- **`scripts/mapping_probe/CMakeLists.txt` + `scripts/mapping_probe/mapping_probe.cpp` + `scripts/mapping_probe.sh`**（新增）：独立探针仅包含生产 `src/memory.hpp`（不包含 `log.hpp`/Catch2/`std::format`/chrono tzdb 检查），输出平台、CPU、页大小、粒度、Q、M、is_mirrored、双向别名、跨真实 M 尾读写/归一化结果；失败退出码 40（编译）/41（检查失败）/42（缺少/无效 PASS 标记）；CI 对缺失/别名不一致/未执行明确失败。
- **`examples/22_platform_probe.cpp`**：SPSC 段要求 `is_mirrored()` 为真，检查 `view_length()>=capacity()`/2 次幂、首/尾字节双向别名读写，输出 `mapping_mirrored=1 mapping_view_length=M`；不再允许镜像条件跳过。
- **`scripts/ci_check.sh` / `scripts/verify_release.sh` / `scripts/platform_probe.sh`**：配置/能力探针前增加独立映射探针（日志 `mapping_probe.log`）；`ci_check.sh` 目标清单加入 `44_mapping_failure_test` 并拒绝旧 `25_spsc_fallback_test`；`verify_release.sh` 增加 `ink_log_mapping_test_hook`/`ink_log_rotating_test_hook` 生产预处理符号 0 检查，关键 50 轮加入 `44_mapping_failure_test`。`capability_probe.sh`/`mapping_probe.sh`/`ci_check.sh`/`verify_release.sh` 的空数组展开改为 `${arr[@]+"${arr[@]}"}` 写法，兼容 macOS runner 默认 Bash 3.2 + `set -u`（首轮 macOS 映射探针步骤因空数组 unbound variable 在创建日志前即失败；修复后探针在 AppleClang arm64 实际通过）。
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
| 单头文件一致性 | `python3 scripts/check_single_header.py --expected-out build/step16a_work/log_expected.hpp` | 两次独立生成 + 仓库 `log.hpp` 一致；403,818 B；SHA-256 `bcdfb7c7bd6951eba303836695c849bb1d9c543eb2d87f38c0d7ce486f55e9c8` | `build/step16a_work/single_header_check.log`、`verify_{gcc,clang}/logs/single_header_check.log` |
| 独立映射探针（GCC） | `CXX=g++ scripts/mapping_probe.sh` | `platform=Linux cpu=x86_64 page_size=4096 granularity=4096`；Q=64/4096/65536/262144 全部 `M=4096/4096/65536/262144 is_mirrored=1 alias_ok=1 cross_tail_ok=1`；`MAPPING_PROBE_RESULT PASS` | `build/step16a_work/mapping_probe_gcc.log`、`verify_gcc/logs/mapping_probe.log` |
| 独立映射探针（Clang） | `CXX=clang++ scripts/mapping_probe.sh` | 同上；`MAPPING_PROBE_OK` | `build/step16a_work/mapping_probe_clang.log`、`verify_clang/logs/mapping_probe.log` |
| 负向别名对照 | 临时副本 `build/step16a_work/negative_alias/negative_alias.cpp`：两个独立 `MirroredMemoryMapping` 交叉取镜像视图 | `NEGATIVE_ALIAS_CONTROL alias_assertion_passes=0 expected=0 base=17 wrong_mirror=34`；`NEGATIVE_ALIAS_CONTROL_OK`（证明别名断言会失败） | `build/step16a_work/negative_alias/run.log` |
| GCC 发布检查 | `CXX=g++ scripts/verify_release.sh`（固定 Catch2 v3.8.1） | Release/Debug/ASan+UBSan/TSan CTest 各 **45/45**；示例 13–22、模块化头、安装/导出/消费者、单头文件、钩子符号 0（含 `ink_log_mapping_test_hook=0`）、映射探针、关键测试 50 轮（含 44）与 17 100 轮全部通过 | `build/step16a_work/verify_gcc_console.log`、`verify_gcc/logs/ctest_*.log` |
| GCC CI 检查 | `CXX=g++ scripts/ci_check.sh` | Release/Debug 各 45/45、示例 13–22、安装/消费者、库-only 隔离、平台探针、映射探针全部通过；`CI CHECK PASSED` | `build/step16a_work/ci_gcc_console.log` |
| Clang 发布检查 | `CXX=clang++ scripts/verify_release.sh` | Release/Debug/ASan+UBSan/TSan CTest 各 **45/45**；示例/安装/消费者/模块化/单头文件/映射探针/50 轮/17 100 轮全部通过 | `build/step16a_work/verify_clang_console.log`、`verify_clang/logs/ctest_*.log` |
| Clang CI 检查 | `CXX=clang++ scripts/ci_check.sh` | Release/Debug 各 45/45、示例、安装/消费者、库-only、平台/映射探针全部通过；`CI CHECK PASSED` | `build/step16a_work/ci_clang_console.log` |
| 新测试目标 | `07_ring_buffer_test`、`25_spsc_wrap_test`、`26_overflow_policy_test`、`44_mapping_failure_test` | 全部通过（25 为 21 cases/1148 assertions）；总 CTest 目标 45（旧 Linux fallback 移除，44 全平台注册）；TSan 包含 17 且不排除 | `build/step16a_work/test25_final.log`、verify 日志 |
| 失败注入与资源释放 | `44_mapping_failure_test` / `error_strings` | Linux 6 个失败点均报详细错误、清理后 live=0、恢复创建成功；非法粒度报错；惰性异常不产生 Drop/半注册/挂起；并发 4 线程首次映射成功 | `build/step16a_work/error_strings.log`、verify ctest 日志 |

### 4.2 真实 GitHub Actions runner 结果（run 51493027176，提交 00cf824）

| 平台/job | 工具链与实测 | 实际结果 |
| --- | --- | --- |
| `ubuntu-gcc`（success） | G++ + libstdc++（Ubuntu runner） | 映射探针 `platform=Linux cpu=x86_64 page_size=4096 granularity=4096`，Q=64/4096/65536/262144 全部 `is_mirrored=1 alias_ok=1 cross_tail_ok=1`；Release/Debug 各 45/45；示例 13–22、单头文件、安装/消费者、库-only、平台探针通过 |
| `ubuntu-clang`（success） | Clang 21.1.8 + libstdc++（Ubuntu runner） | 映射探针通过；Release/Debug 各 45/45；示例、单头文件、安装/消费者、库-only、平台探针通过 |
| `ubuntu-gcc-sanitizers`（success） | G++（Ubuntu runner） | ASan+UBSan 45/45，TSan 45/45（含 17_pipeline_test 与新 44_mapping_failure_test） |
| `windows-msvc`（success） | MSVC 19.52.37032 x64；Windows runner `page_size=4096 granularity=65536` | 独立映射探针：`Q=64 M=65536`、`Q=4096 M=65536`、`Q=65536 M=65536`、`Q=262144 M=262144`，全部 `is_mirrored=1 alias_ok=1 cross_tail_ok=1`；capability OK；Release/Debug 各 **45/45 CTest**；示例 13–22（含 22 输出 `mapping_mirrored=1 mapping_view_length=65536` + `PLATFORM_PROBE_OK`）；安装头 SHA/字节一致、`find_package` 消费者运行 `PLATFORM_PROBE_OK`；库-only 构建/运行通过；原 31 个映射失败用例全部通过 |
| `macos-appleclang`（failure，因 capability code=22） | AppleClang 21.0.0.21000101，**macOS arm64**，`page_size=16384 granularity=16384` | **映射层通过**：独立映射探针输出 `Q=64 M=16384`、`Q=4096 M=16384`、`Q=65536 M=65536`、`Q=262144 M=262144`，全部 `is_mirrored=1 alias_ok=1 cross_tail_ok=1`、`SPSC_MAPPING_PROBE_OK`；随后 capability probe 报 `missing-chrono-tzdb-api-current_zone (code=22)`，ci_check 在此退出，Release/Debug/示例/安装/消费者未执行——**macOS 映射层已验证，整库因 AppleClang 缺 C++23 chrono tzdb 未验证（非项目编译/映射失败）** |
| `ubuntu-clang-libcxx`（success，NOT VERIFIED 完整库） | Clang 21.1.8 + libc++（Ubuntu runner） | 独立映射探针实际通过（`page_size=4096 granularity=4096`，Q=64→M=4096 等，`is_mirrored=1 alias_ok=1 cross_tail_ok=1`）；capability 仍 `missing-chrono-tzdb-api-current_zone (code=22)`，正式构建步骤 skipped，不能算 libc++ 整库通过 |
| ARM 其他架构 / 其他非 Linux/macOS Unix | 无其他实机 | **未实测**；Linux/macOS 之外的普通单映射回退已删除，异步显式报错。 |

### 4.3 Windows 原 31 个失败的处理（已真实验证修复）

- 基线运行 `51391066863` / Windows job `158785519652`（commit `51facaf`）在 `/Zc:preprocessor` 修复后已完成 244/244 目标编译，但 Release CTest 13/44 通过、31 个失败均报 `MirroredMemoryMapping: primary MapViewOfFileEx failed`（无原生错误码）；失败集中在所有使用异步 SPSC 队列的用例（06/07/09/.../43 等）。
- 根因修复：删除 `VirtualAlloc(MEM_RESERVE)` 后试图用 `MapViewOfFileEx` 映射保留区的旧路径；改为占位符流程 `VirtualAlloc2(MEM_RESERVE|MEM_RESERVE_PLACEHOLDER)` → `VirtualFree(MEM_PRESERVE_PLACEHOLDER)` 拆两占位符 → `CreateFileMappingW` → 两次 `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)`，分别保存 `GetLastError()` 并按真实占位符/视图所有权清理，析构用 `UnmapViewOfFileEx` 而非 `VirtualFree`。
- **真实 runner 验证（run 51493027176）**：Windows job `windows-msvc` **success**；独立映射探针通过；`44_mapping_failure_test` 在 Windows 真实失败注入下通过（5 个 Windows 失败点/资源计数/惰性异常/并发）；Release 与 Debug CTest 均 **45/45**，原 31 个映射失败用例全部通过；示例 13–22、安装/消费者、库-only 通过。
- 首轮 Windows（run 51489768978 前一提交）在修复映射后已从 31 失败降为 6 个非映射/测试可移植性失败（25/26/34/36/43 等：MSVC 闭包尺寸 q=64 断言、Windows 只读目录/管道捕获不支持、16KiB 突发容量死锁）；对应测试修复见 §1.2，最终 Windows runner 45/45。

### 4.4 CI job 链接与状态

- **本次 Step16A 实现与测试最终 CI 运行**：https://github.com/firma2021/ink_log/actions/runs/51493027176（代码提交 `00cf824`；首轮 run `51489768978` 暴露 Bash 3.2/Windows 测试问题并修复）
  - `ubuntu-gcc` success：https://github.com/firma2021/ink_log/actions/runs/51493027176/job/159133231610
  - `ubuntu-clang` success：https://github.com/firma2021/ink_log/actions/runs/51493027176/job/159133231436
  - `ubuntu-clang-libcxx` success（mapping probe 通过；capability code22 正式构建 skipped，NOT VERIFIED）：https://github.com/firma2021/ink_log/actions/runs/51493027176/job/159133231054
  - `ubuntu-gcc-sanitizers` success（ASan+UBSan/TSan 45/45）：https://github.com/firma2021/ink_log/actions/runs/51493027176/job/159133231551
  - `windows-msvc` success（映射探针 + Release/Debug 45/45 + 示例/安装/消费者）：https://github.com/firma2021/ink_log/actions/runs/51493027176/job/159133231600
  - `macos-appleclang` failure（mapping probe 通过；capability code22，整库未运行）：https://github.com/firma2021/ink_log/actions/runs/51493027176/job/159133231741
- 历史基线（0.3-4，旧映射代码）：run https://github.com/firma2021/ink_log/actions/runs/51391066863；Windows 故障 job https://github.com/firma2021/ink_log/actions/runs/51391066863/job/158785519652 。

## 5. 未验证项目与阻塞

1. **macOS 整库**：AppleClang 21.0.0 arm64 原生映射层已实际通过（page_size=16384、双向别名/跨尾/归一化、`SPSC_MAPPING_PROBE_OK`）；但 capability probe 返回 `missing-chrono-tzdb-api-current_zone (code=22)`，`time.hpp` 的 C++23 chrono tzdb 支持是硬要求，因此 macOS Release/Debug 全量 CTest、示例 13–22、安装/消费者未执行、仍为**未验证**。这不阻塞 macOS Mach 映射层结论，但阻塞整库/0.3 冻结。若未来 AppleClang/libc++ 提供 tzdb 或另立时区兼容层，需重跑整库矩阵。
2. **Clang+libc++ 整库**：映射探针已在该 runner 实际通过（不依赖 `<format>`/tzdb）；capability code=22 仍使正式库构建跳过，完整库不计通过。
3. **ARM/其他架构/非 Linux/macOS Unix**：本机无其他交叉工具链；仅有 macOS arm64 物理机（映射探针通过）；Windows x64 已通过；Linux arm64 等其他架构和 Intel macOS 4K 页未实测；其他 Unix 异步显式不支持边界仅有静态逻辑说明，本机/CI未实机验证。
4. **原生错误码**：本地 Linux 实际观察注入 `errno=5` 与 override 诊断；Windows runner 真实运行了 `44_mapping_failure_test`（Windows 失败点注入、资源计数归零、后续创建成功和错误文本断言全部通过），但未单独记录其注入错误完整字符串到 RESULT 文档；macOS `kr=` 失败注入未执行（整库在 capability 前停止，只跑通过路径的映射探针）；真实 OS 失败码仍未逐条举例。
5. **CI 工作流后续**：本次运行已证明六 job 的映射探针前置步骤与 artifacts 可用；macOS 仍因能力 code22 red，非映射失败；`ubuntu-clang-libcxx` 为 success 但构建 skipped/NOT VERIFIED；`windows-msvc` 已成功。未来若继续扩展平台矩阵（Intel macOS/Windows 10 1803 实机/ARM）需补跑。

## 6. 结论与唯一下一步

- **Step16A 映射层**：三端实现与验证均取得真实证据——Linux x86_64（本地 GCC/Clang + CI Ubuntu GCC/Clang）、Windows x64（MSVC，映射探针通过 + Release/Debug **45/45** CTest + 示例/安装/消费者通过，原 31 失败全部修复）、macOS arm64（AppleClang 21.0.0，页 16384，独立 Mach 映射探针通过）。普通缓冲区回退已删除；Q/M 分离、统一 SPSC 算法、RAII 清理、错误报告、失败注入测试（三端适用）和独立映射探针完成；Local Linux 最终 GCC/Clang `verify_release.sh` Release/Debug/ASan+UBSan/TSan 各 45/45 与 CI 一致。
- **整库跨平台冻结条件：仍不具备**。Ubuntu GCC/Clang/sanitizers 与 Windows MSVC 整库通过；macOS 映射层通过但 AppleClang 缺 C++23 chrono tzdb（code=22）导致整库未运行/未验证；Clang+libc++ 映射层通过但整库 capability 不足未验证；ARM 其他架构未实测。因此不能宣称三端整库已完成或冻结 0.3.0/1.0。
- **唯一下一步建议**：保持 Step16A 映射层成果不再改语义；等待独立复审后，针对 macOS/AppleClang 的 C++23 chrono tzdb 能力缺口单独决策（提供兼容时区方案或明确要求支持 tzdb 的平台清单）并在有 tzdb 的 macOS/Clang+libc++ 环境重跑完整库；在此之前不冻结 0.3.0 或 1.0。
