# DeepSeek · Step 02A

请阅读本项目 docs/STEP02-SPSC-PLAN.md，只实施 02A，完成后停下等待独立审查。

Step 01.1 已通过。本轮优先处理 SPSC 在非镜像模式下的短 span、跨尾部完整帧回绕、读写边界和相关对齐问题。先检查当前源码并写回归测试，独立复现 4096 字节队列在偏移 4080 请求 64 字节却只返回 16 字节的现象。别实际向短 span 越界写入。用测试手段分别覆盖镜像和非镜像，说明如何保证队列仍可推进，验证带非平凡闭包的消息恰好消费和析构一次。只把短 span 改成空不足以解决回绕。

沿 post 和 post_formatted、poll_once 和 flush_all 核对所有入口，保留现有 API 和 Step 01 的刷新语义。按计划完成 Debug、Release、重复测试、专项 sanitizer 和单头一致性验证。故障注入只用临时副本。不得手改根目录 log.hpp。

把变更、设计依据、失败复现、验证命令、实际结果及遗留问题写入 docs/STEP02A-RESULT.md。暂不实施 02B 的 Block 行为变更或其他性能优化。
