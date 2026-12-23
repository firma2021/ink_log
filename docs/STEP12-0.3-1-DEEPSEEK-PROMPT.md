# Step 12 / 0.3-1 提示词：0.3 API 整理基线与兼容审计

请在 `/home/firma/Documents/my_cpp_projects/ink_log` 执行 0.3-1。先确认当前目录和文件状态，不要只返回“已完成”，也不要假设修改在其他目录。

## 第一步：确认工作区

执行并记录输出：

```bash
pwd
find docs -maxdepth 1 -type f -name 'STEP12*' -print
git status --short
find src test bench scripts -type f -newermt '2026-12-22 20:03' -print
```

当前目录不是 Git 仓库时记录 `git status` 的实际错误，不要伪造 git 输出。若发现 0.2-4 后无任何 0.3-1 结果/源码变更，则从当前 0.2.0 代码重新执行 0.3-1。

## 第二步：审计与基线

0.3 目标是 API 整理版本；0.3-1 为第一阶段，只做基线与兼容审计，不破坏 0.2.0 公开 API：

1. 阅读 `docs/STEP11-0.2-2-RESULT.md`、`docs/STEP11-0.2-4-RESULT.md`、`docs/STEP11-0.2-BASELINE-RESULT.md`、`docs/STEP10-RESULT.md`、`README.md`、`docs/COMPATIBILITY.md`、`CHANGELOG.md`、`CMakeLists.txt`、`scripts/verify_release.sh`、`src/rotating_file_sink.hpp`、`test/34_producer_metadata_test.cpp`、`test/36_public_api_test.cpp`，以及当前全部测试、示例和基准清单；
2. 确认版本 0.2.0、A2/D1 默认宏和回滚宏状态、旧模板 API 不使用 Universal Bridge、`flush_interval=0` 语义、文档中的已实现/未实现/未实测平台边界；
3. 运行完整发布验证（Release/Debug/ASan+UBSan/TSan 全量 45 CTest、示例、模块化、单头文件两次生成 cmp、预处理测试钩子 0、安装/消费者/版本探针、39 enabled/disabled、40/42/43 各 50 轮、17 100 轮、Clang+libstdc++ 探针）；保留完整日志；
4. 重新运行 `bench/17_step09_baseline.cpp` 两轮并保存原始输出，记录 128B/1KiB/8KiB/64KiB 同步/异步/raw/rendered/mixed/Json legacy/Json event/Rotating/多 Logger/构造/复制等基线；
5. 重新运行 5 个编译探针两轮（include_only/old_sync/old_async/public_async/public_sync）并记录编译时间、`.o`、最小可执行、public bridge/RuntimeState 符号数。

## 第三步：交付报告

生成：

- `docs/STEP12-0.3-1-PLAN.md`
- `docs/STEP12-0.3-1-DEEPSEEK-PROMPT.md`
- `docs/STEP12-0.3-1-RESULT.md`

`RESULT` 必须包含：实际运行的命令、修改文件清单（区分文档与生产源码；无生产变更也要明确说明）、测试结果、基线数据、未实测平台、0.3 后续可选工作与冻结/继续建议。不能把可选设计写成已实现功能。
