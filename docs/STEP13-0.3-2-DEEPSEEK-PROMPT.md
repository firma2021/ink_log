# Step 13 / 0.3-2 提示词：RotatingFileSink 日期/时区缓存设计与实现验证

请在 `/home/firma/Documents/my_cpp_projects/ink_log` 执行 0.3-2。先阅读 `docs/STEP12-0.3-1-RESULT.md`、`docs/STEP11-0.2-4-RESULT.md`、`src/rotating_file_sink.hpp`、`src/time.hpp`、`src/stream_io.hpp`、`test/34_producer_metadata_test.cpp`、`test/36_public_api_test.cpp`、`examples/21_rotating_flush_interval.cpp`、`bench/17_step09_baseline.cpp`。

目标：分析并尝试降低 RotatingFileSink 普通短消息路径中的日期/时区开销（当前 128B drain 约 420ns、FileSink 约 90ns、`current_zone()` 是主要成本之一）。不得改变文件大小轮转、日期轮转、`flush_interval=0` 每次写后 flush、非零 interval、flush/sync 区分、Sink 回调串行性、异常恢复、文件命名/备份顺序、旧/公开 API、单头文件结构。

## 分析要求

1. 当前每条 write 调用的时钟/时区函数；
2. `current_zone()`、`zoned_time`、`get_info` 独立成本；
3. 日期轮转判断依赖字段；
4. `flush_interval` 判断能否与日期轮转完全分离；
5. `std::chrono::time_zone*` 生命周期与 `reload_tzdb()` 影响；
6. 系统时钟回退时当前行为；
7. DST 转换前后当前行为；
8. 系统时区变化后的当前行为。

不得把保存 `time_zone*` 直接当作安全；必须明确 tzdb reload、时区变化、平台差异。

## 候选方案

- A：每 Sink 初始化缓存当前时区对象，写时复用；明确指针失效、TZ/系统时区变化可见性、Windows/macOS/Linux 一致性；
- B：缓存当前本地日期与下一次本地午夜边界；每写比较时间倒退/到达检查点，到达后重算；覆盖普通日期变化、DST、时钟回退、跨年、闰年、非整小时偏移；
- C：缓存时区对象+本地日期边界；说明稳定字段、重算触发条件、tzdb reload/系统时区变化检测、检测成本是否抵消收益。

无法可靠保持当前语义则保留当前实现，不合入生产代码。

## 测试要求

不能只依赖真实系统当前时区；增加测试专用时钟/内部测试辅助（不改公开 API），至少覆盖：连续写、文件大小轮转、日期轮转、跨午夜、跨年、闰年、DST 转换、时钟前移/回退、时区切换或 tzdb reload 策略、`flush_interval=0`、非零 interval、手动 flush、sync、打开失败、轮转失败恢复、多线程 Sink 回调串行。逐字节比较当前实现、缓存原型、FileSink、RotatingFileSink 输出、备份文件名/内容。

## 基准要求（两轮）

FileSink、当前 RotatingFileSink、候选缓存：128B/1KiB/8KiB、ManualPump drain、后台端到端、flush、sync、文件大小轮转、日期轮转、稳态 alloc/msg、首次构造。报告时钟调用次数、`current_zone()` 次数、日期重算次数、轮转次数、输出字节、alloc/msg、p50/p99、冷启动与稳态。

## 实现规则与验证

只有输出/轮转逐字节一致、DST/时钟回退/边界测试通过、无每写分配、无热路径锁、普通写入时区调用明显减少、Sink 语义互不影响且具备编译期回滚开关才允许改生产代码；建议宏 `INK_LOG_ENABLE_ROTATING_TIME_CACHE` 默认值仅在完整验证后设 1，0 完整恢复当前实现。

若修改生产代码需运行 Release/Debug/ASan+UBSan/TSan 全量 CTest、39/40/42/43 各 50 轮、flush_interval 专项测试 50 轮、示例、模块化、单头文件双生成 cmp、安装消费者、预处理钩子 0、Clang+libstdc++ 探针；Windows/macOS/Clang+libc++ 未实测必须标注。若无法保持语义，只保留设计、基准和结果报告，不修改生产代码。

## 交付物

生成 `docs/STEP13-0.3-2-PLAN.md`、`docs/STEP13-0.3-2-DEEPSEEK-PROMPT.md`、`docs/STEP13-0.3-2-RESULT.md`。
