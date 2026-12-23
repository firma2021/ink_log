# Step 16 · 0.3 候选版验证与平台支持范围

请在 `/home/firma/Documents/my_cpp_projects/ink_log` 执行本轮任务。先读 `docs/STEP15-0.3-4-RESULT.md`、`docs/COMPATIBILITY.md`、`.github/workflows/ci.yml`、`scripts/capability_probe.sh`、`scripts/capability_probe/CMakeLists.txt`、`scripts/ci_check.sh` 和 `scripts/verify_release.sh`。

本轮只解决两个已复现的验证问题，并汇总可获得的真实平台结果。保持 `project(VERSION 0.2.0)`、日志输出、公开 API、SPSC、三个回滚宏和平台支持承诺不变。不扩展日志功能，不打标签或发布。

## 1. 可选 libc++ 任务不能把配置错误当作能力不足

本机反例可用以下命令复现。只使用独立的临时探针目录，不碰 Step 15 证据目录。

```bash
CXX=clang++ CC=clang \
  INK_LOG_CAPABILITY_CXX_FLAGS='-fink-log-nonexistent-flag' \
  INK_LOG_CAPABILITY_BUILD_ROOT="$PWD/build/step16-invalid-flags" \
  bash scripts/capability_probe.sh
```

Clang 明确报告 `unknown argument`，现有脚本却返回 21，工作流将 20–24 全部转换成 `supported=false` 并跳过正式构建。这里本地复现了探针返回码，GitHub job 的后果依据工作流判断，尚无远程运行证据。

- 把探针结果分为可运行、已确认的可选标准库能力缺失、必须失败三类。仅在同一编译器、标准库和参数下的基础程序能编译、链接与运行，后续探针明确证明可选特性缺失时，允许跳过可选 libc++ 正式构建。明确写进 job summary，统计为未支持。必测任务不可跳过。
- 编译器不存在、非法选项、脚本/CMake 错误、缺结果文件、链接环境损坏、程序异常退出、运行结果错误和原因不明的失败均应返回失败。CI 已安装所需运行依赖后，时区数据不可用应单独报错。保留每个 `try_run` 的编译和运行诊断，不能仅靠 `fatal error` 或 `No such file` 分类。
- 让本地回归测试和 workflow 复用同一份判定逻辑。覆盖正常编译、错误编译参数、找不到工具链、受控模拟缺特性、运行失败、探针通过后项目编译失败。模拟结果不得计作真实平台验证。验证非法参数在 job 判定层确实为失败。

## 2. 确保独立消费者真正使用对应构建配置

`build/step15_0_3_4_work/ci_{gcc,clang}/consumer-build-test_{Debug,Release}/CMakeCache.txt` 中 `CMAKE_BUILD_TYPE:STRING=` 均为空。`verify_{gcc,clang}/consumer-build` 也为空。主项目的 Release/Debug 配置正确。

- `ci_check.sh` 的 `install_and_consumer` 显式接收配置，分别传入 `-DCMAKE_BUILD_TYPE=Release` 和 `-DCMAKE_BUILD_TYPE=Debug`。无测试依赖的 `library_off` 以及 `verify_release.sh` 的发布消费者用 Release。维持相同编译器和标准库。使用单配置生成器时把期望值与缓存实际值作严格比较。
- 独立消费者仅通过安装前缀找到 `ink_log::ink_log`。校验解析出的 `ink_log_DIR` 落在本轮安装前缀内，保持 Catch2 隔离，检查已安装头字节并运行消费者。保存配置、实际编译命令和运行结果。
- 增加负向验证。故意漏传或传错构建类型时验收必须失败。用临时副本或最小消费者完成，不修改真实发布输入。

## 3. 验收与决策

- 运行上述回归测试、`bash -n` 和可用的 workflow 检查。用本机 GCC、Clang + libstdc++ 验证 Debug/Release 独立消费者及安装头。若复用 Step 15 的安装树，明确标注并保留原始证据。无 C++ 生产代码变化时不必为此重复所有长时间压力测试。保留完整 CI 中现有 CTest、Sanitizer、示例和回滚检查。
- 若有可访问、经授权且对应本轮版本的真实 CI 结果，按任务记录 revision、运行链接、架构、编译器与标准库、CTest 通过/跳过数、消费者结果及首个失败。六个 job 包括 Ubuntu GCC、Ubuntu Clang + libstdc++、Ubuntu Clang + libc++、macOS、Windows、Ubuntu Sanitizer。不要把六个 job 计成六种系统平台。ARM 以实际 runner 架构为准。
- 没有远程运行条件时，先完成两项本地修复和验证，列出尚缺的外部证据。不要创建远程仓库、推送源码、主动触发外部工作流或把 YAML 解析当成平台通过。不要为未实测平台猜测性改写生产代码。
- 交付 `docs/STEP16-0.3-RC-RESULT.md`。列出两个问题修复前后的复现命令与结果，分别判断 Linux x86_64 + libstdc++ 的候选版条件和跨平台声明的证据是否充分。若只缺外部 runner，明确记录等待项即可，不再开启一轮相同的本地审计。
