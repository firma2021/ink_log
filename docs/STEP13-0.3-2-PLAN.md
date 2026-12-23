# ink_log Step 13 / 0.3-2 计划：RotatingFileSink 日期/时区缓存设计与实现验证

状态：0.2.0 已冻结（见 `docs/STEP11-0.2-4-RESULT.md`）；0.3-1 基线/API 审计已完成（`docs/STEP12-0.3-1-RESULT.md`）。0.3-2 目标是先分析并测量 RotatingFileSink 每条写入的日期/时区成本，设计并验证候选缓存 A/B/C；**只有输出、轮转、DST、时钟回退、系统时区/tzdb 语义全部保持才允许修改生产代码**，否则只保留设计、基准与结果报告。

## 1. 不可改变语义

- 文件大小轮转（`max_file_size` / `written + len` / 备份顺序 `backup.(i-1)→backup.i`）；
- 本地日期轮转（`local_now != log_day` 时 `rotation_index=1` 并 rotate）；
- `flush_interval=0` 每次 write 后 flush；非零 interval 按时间间隔 flush；
- `flush()`/`sync()` 区分；Sink 回调串行性；异常恢复；文件命名 `{stem}-{index}{ext}`；
- 旧 API/公开 API 不变；SPSC 帧布局、JsonEventSink 语义不变；不增加热路径动态分配/锁。

## 2. 分析与测量计划

1. 分解当前每 write 的时钟/时区调用：`system_clock::now()`、`current_zone()`、`zoned_time{zone,now}`/`get_local_time()`、`floor<days>`；
2. 独立微基准测量 `current_zone()`、`zoned_time{current_zone,now}`、cached `time_zone*` + `zoned_time`、`get_info`、`floor<days>`、`get_tzdb()` 访问成本；
3. 明确日期轮转字段（`log_day`）与 `flush_interval`（`last_flush` + 绝对 `now`）可分离；
4. 调查 `time_zone*` 生命周期与 `reload_tzdb()` 行为；调查系统时区变化（TZ//etc/localtime）、系统时钟回退、DST 转换前后、跨年/闰年/非整小时偏移；
5. 比较候选：
   - A：初始化缓存 `time_zone*`，每写复用；
   - B：缓存本地日期与下一次本地午夜边界，每写比较时间倒退/边界到达；
   - C：缓存时区对象+日期边界并尝试检测 tzdb reload/时区变化。

## 3. 测试与原型计划（不改公开 API）

- 原型代码与测试均放入 `build/step13_0_3_2_work/prototypes/`，不进入生产 `src/`；
- 使用测试专用 `FakeEnv`（可注入 `now`、`local_day`、`next_local_midnight`、`tzdb_generation`）覆盖：连续写、大小轮转、日期轮转、跨午夜/跨年/闰年、DST 前后、时钟前移/回退、非整小时偏移、午夜回退型 DST、时区切换（tzdb reload 有/无）、`flush_interval=0/1ms/大间隔`、显式 flush/sync、打开/轮转失败恢复、多线程串行写；
- 逐字节比较 current model 与 A/B/C 的文件名、备份文件与内容，并比较 FileSink/RotatingFileSink 输出字节；
- 两次运行原型测试；用 ASan+UBSan/TSan 编译原型测试检查原型内存/并发安全；
- 基准两轮比较 FileSink、当前 RotatingFileSink、当前算法模型、A/B/C：128B/1KiB/8KiB、ManualPump drain、后台 e2e、flush、sync、文件大小轮转、日期轮转、稳态 alloc/msg、首次构造成本、输出字节、now/current_zone/local_day/日期重算/边界重算/轮转次数。

## 4. 合入判定

只有同时满足以下条件才修改生产代码并增加 `INK_LOG_ENABLE_ROTATING_TIME_CACHE`（默认 1，0 回退）：

- 输出/文件名/备份顺序/轮转行为逐字节一致；
- DST、时钟回退、跨年/闰年/非整小时/午夜边界测试全部通过；
- 系统时区变化与 tzdb reload 语义可可靠保持，跨平台风险可控；
- 无每写动态分配/锁；普通写入 `current_zone()`/时区转换调用明显减少；
- FileSink/JsonSink/RotatingFileSink 互不影响。

若不满足则保持生产代码不变，仅在结果文档记录设计、原型测试、基准与后续建议。

## 5. 交付物

- `docs/STEP13-0.3-2-PLAN.md`（本文件）
- `docs/STEP13-0.3-2-DEEPSEEK-PROMPT.md`
- `docs/STEP13-0.3-2-RESULT.md`
