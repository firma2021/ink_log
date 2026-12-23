# Benchmarks

## 活跃（当前 API）

| 编号 | 文件 | 说明 |
|------|------|------|
| 01 | `01_time_format.cpp` | 时间格式化微基准：Hinnant 算法 vs std::format vs strftime |
| 02 | `02_sink_write.cpp` | Sink 写入策略微基准：栈缓冲 vs output_iterator vs char* |
| 03 | `03_hot_path_latency.cpp` | 多库热路径延迟对比：haclog / quill / reckless / xtr |
| 04 | `04_ink_log_vs_quill.cpp` | ink_log vs quill 对比（需 `INK_LOG_BENCH_EXTERNAL=ON`；当前输出 Pattern/Sink 不同，仅作参考，不计入 Step 04 结论） |
| 06 | `06_async_perf.cpp` | Step 04 综合基线：同步/异步前端/后端预装/多生产者吞吐与尾延迟/Sink 与参数矩阵，全部核对交付数 |
| 07 | `07_backend_breakdown.cpp` | Step 04 后端拆解：纯格式化、同步日志、异步预装入队与排空；带交付校验与防优化 checksum |
| 10 | `10_sync_format.cpp` | Step 05A 同步格式化隔离基准：A/B/C/D 对比（当前/复用缓冲/固定缓冲/println）及 `prod` 旧=新生产路径对照，覆盖宏/无宏、Pattern 与负载矩阵，带输出校验、分配计数和长消息/异常行为 |
| 11 | `11_async_format.cpp` | Step 05B 异步后端格式化基准：A/B/C/D/E 对比（当前/预留复用/有界连续迭代器/单次增长缓冲/直接写最终缓冲），覆盖 10 种负载 ×3 Pattern ×Null、`/dev/null`、真实文件与 1/2/4/8 生产者，记录 front/drain/e2e/flush 统计、交付数、分配计数与行为/异常校验 |
| 12 | `12_field_requirements.cpp` | Step 06A 字段需求基准：Minimal（按需跳过共享时间）/Minimal 强制旧行为/Default/Full × NullSink/文件 Sink × 单/4 生产者，覆盖 burst drain、单消息 stream 延迟、flush 与 stop，记录冷/稳态 P50/P99、样本数和交付数 |
| 13 | `13_producer_metadata.cpp` | Step 06C-1 生产者事件元数据基准：帧大小（无元数据/48B）、ManualPump 生产者入队成本、后台 E2E/交付与 JsonSink legacy/event 对比，记录 P50/P99、flush、teardown、分配与交付校验 |
| 14 | `14_public_api.cpp` | Step 07A/07B 公开 Runtime/Logger 对比基准：旧/新同步、异步前端/E2E、多 Sink、多 Logger，含分配与交付校验 |
| 15 | `15_raw_only_design.cpp` | Step 08A raw-only 语义/性能设计验证基准（保留 Step08A 原生 raw 原型对照） |
| 16 | `16_raw_only_implemented.cpp` | Step 08B-1 已实现 legacy-safe raw-only Pattern skip 新/回退双目标基准，含同进程 Reference fallback |
| 17 | `17_step09_baseline.cpp` | Step 09 最终综合性能基线：同步 old/public、异步 old/public raw/rendered/mixed、ManualPump front/drain/flush、Memory/FILE*/Json legacy/Json event/Rotating Sink、多 Sink/多 Logger、128B–64KiB、冷/稳态、分配、线程/Runtime/Logger 创建成本 |

## 遗留（旧版 API，不可编译）

旧版 `bench_lagecy/` 曾包含以下 5 个文件，均使用已废弃的 `clarity_log/impl/*.hpp` API。
相关功能已在当前 `log.hpp` 中完全重写，这些 benchmark 仅作为架构演变参考。

- `legacy_async_logger.cpp` — 旧版 AsyncLogger（buffered_logger.hpp）
- `legacy_console_logger.cpp` — 旧版 ConsoleLogger
- `legacy_file_logger.cpp` — 旧版 FileLogger
- `legacy_format.cpp` — 旧版 FormatFormatter
- `legacy_stream_logger.cpp` — 旧版 StreamLogger

共享辅助：`bench_legacy.hpp`（旧版 `bench.hpp`）
