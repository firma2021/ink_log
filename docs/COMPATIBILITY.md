# ink_log 版本与兼容策略（0.2.0）

## 1. 版本号与包版本

- **唯一版本来源**：根目录 `CMakeLists.txt` 的 `project(ink_log VERSION 0.2.0)`。
- 安装包版本文件 `ink_logConfigVersion.cmake` 由 `PROJECT_VERSION` 生成，兼容策略为 `SameMinorVersion`：`find_package(ink_log 0.2 CONFIG REQUIRED)` 解析为 0.2.0；0.2.x 保持同 minor 兼容；进入 1.x 后按发布说明调整。
- `README.md`、`CHANGELOG.md`、`scripts/verify_release.sh`、发布检查与 `docs/STEP11-0.2-4-RESULT.md` 引用同一版本号；不在头文件中复制独立版本常量。
- 当前为 **0.2.0** 发布版本：公开 API 与旧模板兼容范围按下述策略维护；内部实现/内部宏/二进制布局不承诺跨 minor 稳定。

## 2. 兼容范围

### 2.1 推荐公开 API（0.2.0）

`ink_log::Runtime`、`ink_log::Logger`、`ink_log::SinkConfig`、`ink_log::SyncOptions`、`ink_log::AsyncOptions`、
`ink_log::Overflow`、`ink_log::Polling`、`ink_log::PatternPreset`、`ink_log::sync()`、`ink_log::async()`，
以及 `console()/file()/rotating_file()/json()/json_event()/sink()/runtime_sink()` 工厂与 `RuntimeSink` 扩展接口。

0.2.x 目标：保持这些 API 源码兼容与语义兼容；新增字段/重载/选项为源兼容扩展，不删除/重命名已有参数/方法。
0.2.0 相对 0.1.0 不增加新的公开日志语义或新公开配置选项；A2/D1 只通过默认开启的内部回滚宏控制，底层公开 API 形态保持不变。

### 2.2 旧 API 兼容范围

以下旧路径继续保留并可编译运行（由现有测试与示例覆盖）：

- `SyncLogger<PatternType, SinksType, ThreadSafe, Name>`、`AsyncLogger<PatternType, SinksType, Name, BufferCapacity, FullPolicy, RuntimeConfigurable=false>`；
- 管道 DSL：`sync_logger<>()` / `async_logger<>()` / `LoggerPipe`，节点 `MinLevel`/`Filter`/`FlushOn`/`FlushEvery`/`ManualPump`，Pattern 类型与旧 Sink concept；
- 旧 `Sink` concept：`write(const FormattedMsg&, const ErrorHandler&)` + `flush(const ErrorHandler&)`；可选 `sync(const ErrorHandler&)` 或无则退化为 `flush`；
- `FormattedMsg` 字段/视图、`RecordMetadataView`、`LogRecordView`、`RenderedLine`；
- `ConsoleSink`/`FileSink`/`RotatingFileSink`/legacy `JsonSink` 与原样输出行为；`JsonEventSink` 事件语义；
- 宏 `LOG_TRACE/DEBUG/INFO/WARN/ERROR`、`LOG_LIMIT_*`、`LOG_EVERY_N_*`、无参数全局 `console()`；
- `SharedBackend`/`make_backend`/`shared_logger`（旧共享后端 API）、`ink_log::echo`、`SignalHandler`。

`AsyncLogger` 第 6 个模板参数 `bool RuntimeConfigurable = false` 为源兼容默认参数；旧实例化参数不变。
**旧模板 API 不使用 A2 Universal Public Bridge**：其引擎/编译期 Sink 分发路径与原路径保持（编译探针中 old_sync/old_async 的 public bridge 与 RuntimeState 符号均为 0；旧 API 对象与运行基线保持）。

### 2.3 输出与记录语义兼容

- 默认文本 Pattern（`DefaultPattern`、`MinimalPattern`、`FullPattern`、`ThreadedPattern` 等）文本格式与长消息 `...<truncated>` 截断规则保持；
- legacy `JsonSink`：输出字段顺序/转义/写出时时间与写出线程名语义保持逐字节兼容；`JsonEventSink`：事件时间/生产者线程元数据语义保持逐字节兼容；`LogRecordView.message` 始终是 legacy body 语义（不含追加尾换行，raw-only 截断遵循 Pattern header 预算），**不是** native raw 消息；
- raw-only/rendered-only/raw+rendered/Json legacy/Json event 输出字节、颜色隔离、事件时间、生产者线程名/线程 ID、source、logger_name 在 A2 Universal Bridge enabled/disabled 下逐字节一致（0.2-2 基准与测试验证）；
- `DispatchPlan` 不可变、Sink 单 Runtime 终身绑定、`flush/flush-sync/stop/poll/Block/Drop` 语义保持；A2 在 Universal 混合桥下按 `has_rendered_sinks` 门控 line bridge flush/sync，精确保留旧 24 路径 raw-only（仅 `PublicRawBridge`）的既有 flush/sync 调用语义；
- `RotatingFileSink::Config::flush_interval`：**`> 0` 按时间间隔自动 flush；`== 0` 每次 write 后自动 flush**。0.2.0 按文档已声明语义修复了 0 值此前不自动 flush 的不一致（并覆盖同步/异步/ManualPump/flush/sync/轮转/异常恢复测试）；不实现日期/时区缓存；
- `requirements()` 只在配置阶段每 Sink 调用一次；公共热路径不查询 requirements、不逐条遍历 vector 判断 Sink 组合。

### 2.4 单头文件与模块化源码

- `src/log.hpp`：开发/模块化源码根（include 同目录 `src/*.hpp`），不是安装产物；
- 根目录 `log.hpp`：由 `python3 amalgamate.py src/log.hpp -o log.hpp --force` 生成的**单头文件分发产物**；请勿直接编辑；
- 安装只安装根 `log.hpp` 到 `<prefix>/include/ink_log/log.hpp`；`src/` 模块化头不安装；
- 单头文件可复现（相同源码生成相同字节，发布检查脚本两次生成 `cmp`）；
- 任何对 `src/*.hpp` 的修改必须重新生成根 `log.hpp` 并运行 `scripts/verify_release.sh`。

## 3. 宏与编译配置

| 名称 | 状态 | 语义/取值 |
| --- | --- | --- |
| `INK_LOG_ACTIVE_LEVEL` | 公开编译配置 | 默认 `0`（全部等级）；取值 0..4：trace=0..error=4；被裁剪等级在调用点消失且不求值参数 |
| `INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE` | 0.2 内部回滚开关（非新公开 API） | 默认 `1`：公开 Runtime 使用 Universal Public Bridge，`EngineVariant` 8 个（Default/Minimal × async/sync × meta on/off），Sink 组合由配置期 `DispatchPlan.runtime_flags` 决定；`0`：恢复原 24 变体路径与原 Sink 组合引擎选择；旧模板 API 始终不走该桥 |
| `INK_LOG_ENABLE_TLS_MRU_FASTPATH` | 0.2 内部回滚开关（非新公开 API） | 默认 `1`：`AsyncLoggerCore` 每线程 TLS 增加 16B 静态 MRU 快速槽 `(last_core_id, last_ctx)`，命中先于 vector 扫描；`0`：完整回退原 thread_local vector 线性扫描；无堆分配/锁/shared_ptr，不改变所有权/帧布局 |
| `INK_LOG_ENABLE_LEGACY_RAW_SKIP` | 内部回滚开关（非新公开 API） | 默认 `1`；置 `0` 关闭 legacy raw-only Pattern skip，回到完整 Pattern，验证回滚路径用；Universal Bridge 下由配置期 `allow_legacy_raw_only_skip` 读取 |
| `INK_LOG_ASYNC_FORMAT_MODE` | 内部基准实验宏 | 默认 `2`（生产）；0/1/3/4 仅用于 `bench/11` 对照，不属于公开 API |
| `INK_LOG_ASYNC_TEST_HOOKS` | 仅测试编译 | 仅测试目标启用（包含 `on_pattern_format_collect`、`on_backend_thread_start` 等测试钩子）；正式发布单头/预处理必须不出现任何 hook 符号 |
| `INK_LOG_MIRRORED_MAPPING_TEST_HOOKS` | 仅测试编译 | 仅 `25_spsc_wrap_test`/`44_mapping_failure_test` 启用：测试专用布局粒度覆盖、平台映射失败点注入、资源计数与诊断期一次性 `std::bad_alloc` 注入；正式单头/预处理必须不出现 `ink_log_mapping_test_hook` 符号（`verify_release.sh` 检查为 0） |
| `INK_LOG_ROTATING_TEST_HOOKS` | 仅测试编译 | 仅 `34_producer_metadata_test`/`45_posix_time_backend_test` 启用：Rotating open 失败注入与固定时钟覆盖；正式预处理为 0 |
| `INK_LOG_TIME_TEST_HOOKS` | 仅测试编译 | 仅 `45_posix_time_backend_test` 启用：POSIX `localtime_r` 转换失败一次性注入；正式预处理 `ink_log_time_test_hook=0` |
| `INK_LOG_TIME_FORCE_POSIX` | 仅测试/本地验证开关（非公开 API） | 默认 `0`；测试/本地强制选择 POSIX `localtime_r` 后端以验证实现与调用点；实际平台选择依据标准库 `_LIBCPP_VERSION` 与平台宏，强制 POSIX 测试不计为宿主 libc++ 实测 |

C++ 标准要求：**C++23**（`CMAKE_CXX_STANDARD 23`、`CXX_STANDARD_REQUIRED ON`、`CXX_EXTENSIONS OFF`；导出 target 带 `cxx_std_23`）。不使用 GNU 扩展作为公开 API 前提；Linux 线程库通过 `Threads::Threads` 传递。

## 4. 平台与工具链验证状态

| 环境 | 状态 | 说明 |
| --- | --- | --- |
| Linux x86_64 + GCC 16.2.1 / Clang 23.1.7 (libstdc++)（本机，Step16B 最终） | **完整实测** | `verify_release.sh`（GCC 与 Clang）：Release/Debug/ASan+UBSan/TSan 各 **46/46 CTest**（保留原 45 目标 + 新增 `45_posix_time_backend_test`）、示例 13–22、模块化、单头文件 **417,784 B** SHA-256 `d5fca65c95023559bcf5bc9f2c4dcf9006bc102c2cdacf3dc1b9677fd68ae600`、安装/导出/消费者校验、库-only、独立映射探针与负向别名、测试钩子符号 0（含 mapping/rotating/time hook）、关键测试 50 轮与 17 100 轮通过；test34 15 cases/7281 assertions，test44 4/259，test45 强制 POSIX 4/45；本地 libc++ 23.1.7 `ci_check.sh` 也通过 46/46；时间后端 `chrono-tzdb`；见 `docs/STEP16B-PLATFORM-RC-RESULT.md`。 |
| GitHub Actions run `51709506062`（提交 `3bcbaa1`，Step16B 最终） | **真实 runner 全部通过（46 目标）** | 六 job 全部 success：`ubuntu-gcc`（g++ 15.2.0）/`ubuntu-clang`（clang 21.1.8）Release/Debug 各 46/46；`ubuntu-clang-libcxx`（clang 21.1.8 `-stdlib=libc++`）Release/Debug 各 46/46、`time_backend=posix-localtime_r`（不再跳过）；`ubuntu-gcc-sanitizers` ASan+UBSan 46/46、TSan 46/46；`windows-msvc`（MSVC 19.52.37032 x64）Release/Debug 各 46/46、后端 `chrono-tzdb`、映射 page=4096/gran=65536；`macos-appleclang`（Apple clang 21.0.0 arm64）Release/Debug 各 46/46、后端 `posix-localtime_r`、映射 page=16384；全部 job 示例 13–22、安装/消费者（3 配置各 PASS）、库-only、平台探针通过；日志 `build/step16b_work/ci_run_51709506062/`。见 `docs/STEP16B-PLATFORM-RC-RESULT.md`。旧 Step16A run `51493027176`（`00cf824`，45 目标）保留为历史基线。 |
| Linux x86_64 + Clang 21.1.8 + libc++（GitHub runner） | **Step16B 整库真实通过** | run `51709506062`：`ubuntu-clang-libcxx` 映射探针（page=4096/gran=4096）、Release/Debug 各 **46/46 CTest**、示例 13–22、3 份消费者校验（`backend=posix-localtime_r`）、库-only、平台探针全部通过；capability `TIME_BACKEND=posix-localtime_r`，`INFO_CHRONO_TZDB=unavailable` 仅信息；`std::atomic<std::shared_ptr>` 使用互斥量回退；本地 libc++ 23.1.7 亦通过完整 ci_check。 |
| Windows / MSVC x64（GitHub runner） | **Step16B 整库真实通过** | run `51709506062`（MSVC 19.52.37032 x64）：映射探针 `page_size=4096 granularity=65536`、Release/Debug 各 **46/46 CTest**（含 44/34 回归）、示例 13–22、3 份消费者校验（`-std:c++23`、`backend=chrono-tzdb`）、库-only、平台探针通过；`45_posix_time_backend_test` 在非 POSIX 平台只运行跳过用例但仍被 CTest 记通过；Windows 新映射要求 Windows 10 1803+ 动态 API，不保留普通缓冲回退。 |
| macOS / AppleClang 21.0.0 arm64（GitHub runner） | **Step16B 整库真实通过** | run `51709506062`（Apple clang 21.0.0 arm64）：映射探针 `page_size=16384 granularity=16384`、Release/Debug 各 **46/46 CTest**、示例 13–22、3 份消费者校验（`backend=posix-localtime_r`）、库-only、平台探针、capability（POSIX 本地转换 UTC/IST-5:30）全部通过；时间后端按 `_LIBCPP_VERSION` 编译期选择 POSIX `localtime_r`；Darwin stdout/unistd 测试守卫与 test14 非 Linux 线程 ID 断言已修复；`std::atomic<std::shared_ptr>` 使用互斥量回退。 |
| 其他非 Linux/macOS Unix | **显式不支持异步（不编译普通队列）** | 普通单映射回退已删除；此类平台构造异步队列会抛明确 `MirroredMemoryMapping[platform=unsupported ...]` 错误；仅同步日志用户仍可包含头文件/使用同步 API（逻辑设计，本机/CI未实机验证） |
| ARM/其他架构 | **部分实测** | macOS arm64 已通过 Step16B 完整 46/46、示例/消费者与映射探针（page=16384）；Linux ARM64、Intel macOS 4K 页及其他架构无实机/交叉工具链，未实测。 |

构建/测试依赖边界（0.3-4/Step16A）：Catch2 v3.8.1 仅在 `INK_LOG_BUILD_TEST=ON` 时通过 `INK_LOG_FETCH_CATCH2=ON`/`INK_LOG_CATCH2_SOURCE_DIR` 或系统 `find_package(Catch2 3 REQUIRED)` 使用；默认库用户、仅安装、独立 `find_package(ink_log 0.2 CONFIG REQUIRED)` 消费者不查找/下载 Catch2，安装导出不引用 Catch2。`log.hpp` 由 `scripts/check_single_header.py` 在配置前只读生成两次并逐字节比较仓库文件（固定 UTF-8/LF；`.gitattributes` 固定换行策略），过期头文件直接失败并打印更新命令。MSVC 消费者：通过 `ink_log::ink_log` 自动获得 `/Zc:preprocessor`；不通过 CMake 直接调用 `cl` 时需手动提供该选项（`src/macros.hpp` 的 `__VA_OPT__` 日志宏依赖标准预处理器）。

**Step16A 映射语义与资源成本（不宣称未实测性能收益）**：
- 逻辑队列容量 `Q = SpscRingBuffer::capacity()`（按 2 的幂归一化）；真实单视图长度 `M = max(Q, G)`，`G` 为平台粒度：Linux/macOS 运行时 `sysconf(_SC_PAGESIZE)`（实测 GitHub/Linux 4096；macOS arm64 runner 实测 16384），Windows `GetSystemInfo().dwAllocationGranularity`（实测 runner page_size=4096、granularity=65536）并校验与 `dwPageSize` 兼容。底层 `MirroredMemoryMapping::view_length()/capacity()` 暴露真实 `M`；`SpscRingBuffer::buffer_end()` 是首段终点 `base+M`；`normalize_position()` 用 `M` 归一化。
- 两个相邻可读写视图 `[base, base+M)` 与 `[base+M, base+2*M)` 别名到同一份后备存储；后备存储/提交大小至少为 `M`（Linux `ftruncate(M)`；Windows section 大小 `M`；macOS `mach_vm_allocate 2*M` 后 remap 第二视图），虚拟地址保留区间为 `2*M`。虚拟地址数不等同于常驻物理内存；Linux 保留 `MAP_POPULATE` 既有路径。实际 runner 实测成本：Linux `G=4096` 时 `Q=64 → M=4096`（后备 4 KiB、虚拟 8 KiB）；Windows `G=65536` 时 `Q=64/4096/65536 → M=65536`（后备 64 KiB、虚拟 128 KiB）、`Q=262144 → M=262144`（后备 256 KiB、虚拟 512 KiB）；macOS arm64 `G=16384` 时 `Q=64/4096 → M=16384`（后备 16 KiB、虚拟 32 KiB）、`Q=65536 → M=65536`、`Q=262144 → M=262144`。具体页/粒度按目标机运行时为准。
- 任何成功异步队列必须真实双镜像；创建/预留/拆分/视图映射失败立即抛出包含平台、失败 API、`Q`、`M` 和原始错误（Linux `errno=` / Windows `winerror=` / macOS `kr=`）的异常，清理已获取资源，不切换到普通缓冲区/堆/跳尾填充；不支持平台异步初始化显式失败，同步日志仍独立可用。原 Linux `25_spsc_fallback_test` 已替换为三端适用的 `44_mapping_failure_test`（Step16A 时点总 45；Step16B 新增 `45_posix_time_backend_test` 后为 46）。
**Step16B 修复与时间后端语义**：
- RotatingFileSink：轮转关闭旧文件后若 `open_file` 失败，保持 `reopen_pending` 且 `file==nullptr`；下一次写仅重试打开原目标，不重复备份迁移/计数、不空流写入；持续失败继续抛 `LogError`，`flush()/sync()` 安全，恢复后继续原日期/大小/`flush_interval` 语义；`open_append()` 不再错误标记 `noexcept`（`path.string()` 分配异常可传播而非终止）；日期/本地时间转换失败显式 `LogError` 且原文件可用。
- 映射构造期 RAII：Linux fd/预留/部分视图、Windows 占位符/拆分/section/视图、macOS 分配/校验/remap 均立即绑定无分配不抛守卫；失败/诊断期 `bad_alloc` 也清理全部资源且保留原生错误码（`errno=/winerror=/kr=`）；失败不切换普通缓冲。
- 时间后端：新增 `src/time_backend.hpp`；`INK_LOG_TIME_BACKEND_CHRONO_TZDB` 为 Linux libstdc++/Windows MSVC 等原路径，`INK_LOG_TIME_BACKEND_POSIX` 为 Linux/macOS 且标准库定义 `_LIBCPP_VERSION` 的 libc++；选择不使用 `__clang__` 单独判断或 libc++ 私有 tzdb 开关；POSIX 分支 `TimeFormatter` 用 `localtime_r`/`tm`/非负毫秒余数生成固定 23 字节 `YYYY-MM-DD HH:MM:SS.mmm`，同秒复用前缀，失败返回定长 23 字节哨兵 **`INVALID-TIME-VALUE-0000`**；Rotating `init()`/`write_impl()` 每次按当次 `now` 的本地日期判断日切，不缓存到午夜、不按生产者事件时间；预处理器项目段不引用 `current_zone`/`zoned_time`/`get_info`；POSIX `TZ`/`tzset()` 语义可能与 libstdc++ `current_zone()` 不同，不宣称任意 `TZ` 等价；安装单头与 CMake 目标同规则选择，示例 22/capability 输出实际 `time_backend=chrono-tzdb|posix-localtime_r`；可选 `bench/01` 的直接 `zoned_time` 方法仅在 chrono-tzdb 后端编译，POSIX 后端跳过并打印说明。
- 验证门禁：capability probe 分阶段保存编译/运行日志，退出码 20 工具链/非法参数、21 缺必需标准库格式/基础支持、22 缺必需时间 API、23 时间运行时失败、24 基础/format 运行时失败；POSIX 后端未使用的 chrono tzdb 仅信息记录；workflow 删除 `20|21|22|23|24` 跳过规则；消费者校验器检查实际 `CMAKE_BUILD_TYPE`（多配置 `--config` 与实际产物）、`ink_log_DIR` 在安装前缀、编译命令安装 include/C++23/要求 flags（MSVC `-std:c++23` 与 GCC/Clang `-std=c++23` 均识别）、运行结果 `PLATFORM_PROBE_OK`/`mapping_mirrored=1`/匹配 `time_backend=`；漏传/错传 build type 与多配置缺产物负向真实失败。
- libc++ 兼容边界：`std::atomic<std::shared_ptr<T>>` 按 `__cpp_lib_atomic_shared_ptr` 存在与否选择原生实现或 `AtomicSharedPtr` 互斥量回退（`error_handler` 配置/批次路径，非每消息热路径）；libc++ `post_formatted` 帧为 64B 时 test26 在 32B 队列验证拒绝/丢弃并在独立 64B 队列验证交付（保留拒绝断言，不把新队列成功当原队列恢复）；test29/31 在 libc++ 下以直接调用相同标准库格式化操作作为分配基线，断言 ink_log 无超出基线的额外分配（int/字面量/string_view 仍断言 0）；MSVC 测试钩子使用 `duration_cast<system_clock::duration>`；Darwin/Windows test14 仅要求 thread_id 非空、稳定且无空白字符，Linux 保持纯数字断言。
- **真实运行结果**：最终 run `51709506062` 六 job 全绿（`ubuntu-gcc`/`ubuntu-clang`/`ubuntu-clang-libcxx`/`ubuntu-gcc-sanitizers`/`windows-msvc`/`macos-appleclang`）均完成 46/46 或 sanitizer 46/46，详见 `docs/STEP16B-PLATFORM-RC-RESULT.md`。

**事实边界**：真实 CI run `51709506062`（提交 `3bcbaa1c9d21b648d13801a4cb496ea4ddd059c4`）六 job 全绿：Ubuntu GCC 15.2/Clang 21.1.8（libstdc++）与 Clang+libc++ Release/Debug 各 46/46、Ubuntu GCC ASan+UBSan/TSan 各 46/46、Windows MSVC 19.52.37032 Release/Debug 各 46/46、macOS AppleClang 21.0.0 arm64 Release/Debug 各 46/46；全部 job 示例 13–22、3 份安装消费者校验、库-only、平台探针与映射探针通过，测试钩子/能力分类/消费者负向门禁本地均有日志（`build/step16b_work/`）。本地 Linux GCC 16.2.1/Clang 23.1.7 `verify_release.sh`、本地 libc++ 23.1.7 `ci_check.sh` 亦通过；单头文件 **417,784 B** SHA-256 `d5fca65c95023559bcf5bc9f2c4dcf9006bc102c2cdacf3dc1b9677fd68ae600`。`45_posix_time_backend_test` 本地使用 `INK_LOG_TIME_FORCE_POSIX=1` 固定输入，不单独作为宿主 libc++ 证据；自动后端选择由真实 runner capability/示例 22/消费者输出确认。除上述实测/探针外不得宣称验证通过；未实测仅 Intel macOS 4K 页、Linux ARM64/其他架构、其他非 Linux/macOS Unix 异步（同步日志仍可编译）及性能/分配跨平台基准。`17_pipeline_test` 使用 `INK_LOG_ASYNC_TEST_HOOKS` 下的 `on_backend_thread_start` 钩子（物化前 0、首次使用后 1），删除 `/proc/self/task` 统计；TSan 全量套件（含 17）全部通过。

## 5. 已知行为/成本与未实现项

### 已实现并测试（0.2.0）
- 公开 Runtime/Logger、Sink 工厂与旧模板/管道 API 互通；Runtime/Logger 生命周期、SinkConfig 所有权/单 Runtime 终身绑定、事务回滚；
- 8 EngineVariant A2 Universal Public Bridge（默认开启），配置期不可变 `DispatchPlan.runtime_flags`，raw-only skip 在 Universal 下 `pattern_calls()==0`，旧 API 不走桥；回滚宏 `=0` 可恢复 24 变体；
- D1 TLS MRU 快速槽（默认开启）：16B 静态 TLS，无锁/无新分配/shared_ptr，`core_id` 单调防旧 Core 悬空命中；回滚宏 `=0` 恢复线性扫描；
- raw/rendered/mixed 组合、raw-only 安全 skip 与回退、事件元数据；Json legacy/event 语义与逐字节兼容；
- `flush()`（用户态缓冲刷新）与 `sync()`（Sink sync/持久化）语义区分、ManualPump、stop/poll/Block/Drop；
- `RotatingFileSink::Config::flush_interval == 0` 每次 write 后自动 flush、`>0` 按间隔自动 flush（同步/异步/ManualPump/flush/sync/轮转/异常恢复可见性测试覆盖）；
- 单头文件安装/导出/消费探测；正式预处理测试钩子符号 0；
- 0.3-4 可复现构建：只读单头文件新鲜度检查（含过期负向测试）、固定 Catch2 v3.8.1 准备脚本/CMake FetchContent 隔离（tests OFF/ON 均验证）、平台临时目录唯一子路径迁移（test/examples 无硬编码 `/tmp/`）、独立能力探针（区分缺工具链/缺 stdlib format/缺 chrono tzdb/运行时缺 tzdata）、Linux GCC/Clang libstdc++ 完整 CI 本地及真实 Ubuntu runner 通过；
- Step16A 原生双镜像 SPSC：Linux `shm_open`+`mmap(MAP_FIXED)`、Windows `VirtualAlloc2`+占位符+`MapViewOfFile3`、macOS `mach_vm_allocate`+`mach_vm_remap`；逻辑容量 `Q` 与单视图长度 `M` 分离（`Q<=M`，`M` 由平台粒度决定），删除普通单映射回退/跳尾标记/尾部填充/非镜像热路径分支；统一 `SpscRingBuffer` 读写算法与 `normalize_position()`；独立映射探针（三端 CI 前置步骤）；测试 07/25/26 扩展容量矩阵、双向别名、跨真实 M 帧、非平凡闭包、并发首次映射；44 映射失败/资源清理/惰性异常/并发测试；Step16A 真实 CI：Ubuntu GCC/Clang/ASan+UBSan/TSan 与 Windows MSVC Release/Debug 各 45/45，原 Windows 31 映射失败全部通过；macOS arm64 与 libc++ 仅映射探针通过，整库当时因 chrono tzdb code=22 未验证；
- Step16B：Rotating 失败重开语义与持久回归、三端构造期 RAII/诊断 `bad_alloc` 回归、编译期 POSIX `localtime_r` 时间后端（Test45 固定 TZ/DST/负时间戳/轮转日期/转换失败）、Darwin 测试守卫、能力探针分类日志与必测矩阵门禁、消费者配置核验/多配置产物与负向失败校验、libc++ `AtomicSharedPtr` 回退与格式化分配基线/帧布局适配、可选 benchmark tzdb 依赖隔离；本地 Linux GCC/Clang 与 libc++ ci_check 46/46；**真实 CI run `51709506062` 六 job 全绿**，macOS arm64 与 Linux Clang+libc++ 整库 46/46、Windows 46/46 均已验证。

### 已接受成本
- 公开 API 相对旧 API 的每条约 **+8–20ns** 前端/同步包装开销，稳态零分配；`sync()` 控制路径多约 1–2µs；Runtime 构造约 16–17µs/11 次一次性分配；Logger 句柄约 60ns、0 alloc；
- A2 后公开 Runtime TU 仍大于单旧 API：公开 async `.o` 598,632B / 最小可执行 340,296B / 编译约 4.8–5.5s vs 旧 async 303,104B / 197,944B / 约 3.5–3.7s；公开 sync 546,240B / 313,272B / 约 4.8–5.2s vs 旧 sync 249,144B / 167,320B / 约 3.1–3.7s（约 1.4–1.5× 编译、2.0–2.2× 对象、1.7–1.9× 可执行）；相对 24 变体已降约 67% 对象/58% 可执行；回滚宏 0 恢复 public_async 1,804,472B/818,376B、public_sync 1,663,032B/753,208B；旧 API 不使用桥（old_sync 249,144B / old_async 303,104B，无 bridge/RuntimeState 符号）；
- 同步 >1024B 长消息保留既有探测+回退 `std::format`/`std::vformat` 的分配（8KiB/64KiB 旧/新均 1 alloc/msg 既有行为）与二次格式化语义；
- RotatingFileSink 每条日期/时区转换成本（当前保持语义，未实现日期缓存）；POSIX 后端遵循 libc `TZ`/`tzset()`，可能与 libstdc++ `current_zone()` 在运行时切换/TZ 格式上不同（不宣称任意 TZ 等价）；`TimeFormatter` POSIX 转换失败固定输出 `INVALID-TIME-VALUE-0000`；
- D1 新增 16B/线程/模板静态 TLS 快速槽；长命线程跨多 Core/Runtime 的 `entries` vector 残留仍只随线程退出释放（靠单调 `core_id` 防误命中；D2 仅保留设计）；
- Step16A 小容量队列后备/虚拟地址成本：`M = max(Q, G)`（Windows G=64KiB、macOS 常见 16KiB、Linux 4KiB），每个成功队列占用 `2*M` 虚拟地址和至少 `M` 后备存储；`Q=64` 不再使用 64B 后备而是最小 `M`；热路径不增加系统调用/锁/动态分配/取模，但每对象增加 `view_length_` 字段并保留双视图镜像映射；无实测跨平台性能收益结论。
- Windows/macOS/其他平台与 Clang+libc++ 未完整实测的成本/风险边界同第 4 节。

### 尚未实现（明确未承诺）
- `LogRecordView.raw_message` / native raw 语义 / 任意 Pattern 的 Pattern-free raw（含无/多 Message、Message 后字段、自定义 Field 等仍保守回退完整 Pattern）；
- 运行中动态 Sink 增删/替换、版本化 DispatchPlan（需新建 Runtime）；
- RotatingFileSink 日期/时区缓存（0.2 不实现，仅保留设计与基准）；
- 同步长消息单遍/增长缓冲优化（会改变 formatter 调用次数/异常等语义，0.2 不实现）；
- 新复杂批处理 DSL、跨进程日志消费者、Intel macOS 4K 页与 ARM Linux 等其他架构实测；Step16B 的 macOS/AppleClang、Linux Clang+libc++ 与 Windows 已由真实 runner 验证；
- 长消息独立拥有路径/可增长公开输出语义（现保持 1024B 截断策略）；
- `std::println`/`writev`/`ofstream` 生产替代（无稳定全面收益证据，不采用）；
- 实验格式化模式清理/长命 TLS 淘汰（D2）等独立设计/评审（见 0.2-3/Step11 后续文档，未实施）。
