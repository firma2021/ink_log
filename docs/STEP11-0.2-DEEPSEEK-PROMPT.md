# Step 11 / 0.2 第一阶段提示词：性能路线图与统一基线

请在 `/home/firma/Documents/my_cpp_projects/ink_log` 开始 0.2 版本第一阶段工作。0.1.0 Release Candidate 已冻结（见 `docs/STEP10-RESULT.md`、`docs/STEP09-RESULT.md`、`README.md`、`docs/COMPATIBILITY.md`）。0.2 目标是**性能收敛与工程成本降低**，不是增加新的日志语义。

## 硬性边界

必须保持：旧模板 API 兼容；新 `Runtime`/`Logger` API 兼容；默认日志输出逐字节兼容；`LogRecordView.message` legacy 语义不变；JsonSink/JsonEventSink 语义不变；SPSC 帧布局不变（除非先提交独立设计并证明必要）；flush/sync/stop/poll/Block/Drop/丢弃上报语义不变；Sink 所有权与 Runtime 生命周期不变；稳态日志路径不能新增每条日志 mutex、shared_ptr 拷贝或动态分配；不实现运行中动态增删 Sink；不实现 native `raw_message`；不实现新 Polling 策略；不切换 fmt；不照搬第三方库完整架构。

## 第一阶段任务

先建立 0.2 性能路线图和统一基线，不要一开始同时重写多个部分。生成：

- `docs/STEP11-0.2-PERFORMANCE-PLAN.md`
- `docs/STEP11-0.2-DEEPSEEK-PROMPT.md`
- `docs/STEP11-0.2-BASELINE-RESULT.md`

### 必须测量的候选项

#### A. 公开 Runtime 编译/二进制体积
针对 Step09 测得的 24 EngineVariant 成本（公开 TU 编译约 2×旧 API、对象/最小可执行约 4–6×），至少设计并测量两种候选：拆分同步/异步 RuntimeState；减少 variant 实例化；更薄类型擦除边界；配置期分发与热路径分离。必须测：编译时间、对象大小、最小可执行大小、同步前端延迟、异步前端延迟、后端 drain、稳态分配、构造/flush/sync/stop 语义。若体积下降但每条日志增加明显开销，保留当前实现并记录为接受成本。

#### B. 同步长消息二次格式化
当前 >1024B 同步消息经历有界探测+拥有型回退的二次格式化/分配。设计候选：单遍增长缓冲、受控 TLS 缓冲、明确拥有型长消息路径、编译期已知长度特判。必须验证 128B/1KiB/8KiB/64KiB、旧/新 API、宏/无宏、自定义 formatter 调用次数、formatter 抛异常行为、输出截断/marker/换行/valid 语义、稳态分配和 TLS 内存。不能为减少分配而静默改变自定义 formatter 调用次数或日志内容。

#### C. RotatingFileSink 日期/时区成本
先做设计和基准，不要直接缓存：当前实现（含 `current_zone()` 成本拆解）、按本地日期边界缓存、按下一次轮转时间缓存、日期缓存与 flush interval 分离、时钟回退、DST 切换、跨日和手动轮转场景。必须验证普通写入、跨日、DST 边界、时钟回退、大小轮转、时间轮转、flush interval、轮转异常恢复、多线程 Sink 回调串行性。若不能在 Linux 之外证明正确，先只形成设计，不改生产代码。

#### D. Async Core TLS 缓存残留
测量 1/4/16/64/256 个短生命周期 Runtime、长命生产线程 TLS vector 容量、Core 查找线性扫描成本、线程退出释放行为、清理过期条目的候选策略。只有存在稳定可重复内存或延迟收益才修改；不能为清理 TLS 增加热路径锁或全局表。

### 排序与选择

报告必须按以下指标排序/列出：端到端收益、前端收益、后端收益、内存收益、编译体积收益、实现复杂度、语义风险、跨平台风险、回滚难度。

第一轮最多选择两个候选进入实现。没有稳定收益的候选只保留设计和基准，不修改生产代码。

### 基准要求

所有基准至少两轮，区分冷启动、稳态、前端提交、ManualPump drain、后台端到端、flush、sync、stop、分配次数、输出字节数。统一使用现有 bench14–17 口径，保存完整原始输出，不直接比较不同输出字节数场景。

### 测试要求

如果实施生产代码，必须新增对应回归测试，并验证 Release、Debug、ASan+UBSan、TSan、单头文件、模块化头、示例、关键测试至少连续 50 轮。保留 TSan `17_pipeline_test` 的历史说明，不要通过放宽断言或排除测试掩盖新问题。

### 交付报告必须包含

- 0.2 性能路线图
- 当前统一基线
- 每个候选的实测数据
- 实测与推断的区分
- 选中的实现项目和未选项目
- 兼容性证据
- 分配和 TLS 变化
- 编译体积变化
- 回滚开关
- 预计后续 0.2 阶段
- 明确说明哪些功能仍然不属于 0.2

第一阶段完成后，不要自动实现所有候选。先根据基准选择最值得进入生产代码的项目。
