// ink_log 日志库 -- 示例：管道式构建 DSL（本库的主要入口）
//
// `|` 是配置组合（构建器）：Pattern/Sink 累积类型，MinLevel/Filter 累积运行时状态，
// 最终惰性物化为 SyncLogger/AsyncLogger 引擎（首次日志调用时构造）。
//
// 编译: g++ -std=c++23 -O2 examples/10_pipeline.cpp -o example_pipeline -lpthread

#include "log.hpp"
#include <chrono>
#include <filesystem>
#include <thread>

int main()
{
    // ============ 1. 最简形式（全部缺省）============
    // 缺省：DefaultPattern + ConsoleSink + 最低级别 info + 线程安全
    auto quick = sync_logger();
    quick.info("zero-config sync logger");

    // ============ 2. 完整形式 ============
    const auto temp_dir = std::filesystem::temp_directory_path() /
                          ("ink_log_example10_" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    std::filesystem::create_directories(temp_dir, ec);
    auto logger = sync_logger<ThreadSafe::False, "app">() |
                  DefaultPattern {}           // 可省略（默认 DefaultPattern）
                  | MinLevel {LogLevel::info} // 可省略（默认 info）；格式化前检查
                  | ConsoleSink {}            // 可省略（默认 ConsoleSink）
                  | FileSink {(temp_dir / "ink_log_pipeline.log").string().c_str(),
                              FileSink::Mode::Trunc};

    logger.info("multi-sink fan-out: console + file");
    logger.error("error also goes to both sinks: code={}", 500);

    // ============ 3. 运行时过滤节点（格式化前、生产者侧执行）============
    int filter_calls = 0;
    auto filtered = sync_logger<ThreadSafe::False, "filtered">() | MinimalPattern {} |
                    MinLevel {LogLevel::trace} |
                    ConsoleSink {ConsoleSink::ColorMode::Never}
                    // Filter 谓词可观测级别/源位置/原始格式串（不含格式化后的文本）
                    | Filter {[&filter_calls](const RecordInfo& r)
                              {
                                  ++filter_calls;
                                  return r.level >= LogLevel::warn;
                              }} // 多个 Filter 顺序短路
                    | Filter {[](const RecordInfo& r)
                              { return r.format_string.find("secret") == std::string_view::npos; }};

    filtered.trace("filtered out by MinLevel? no -- min is trace");
    filtered.info("filtered out by Filter (level < warn)");
    filtered.warn("passes all filters: {}", 1);
    filtered.error("secret keyword blocked by second filter");
    // filter_calls == 4：trace/info 各执行一次谓词后短路，warn/error 各执行两次（两个谓词）

    // ============ 4. 异步管道（延迟格式化，零分配热路径）============
    auto alog = async_logger<"db", 512 * 1024>() // 名字 + 缓冲区容量
                | FullPattern {} | MinLevel {LogLevel::info} |
                FileSink {(temp_dir / "ink_log_pipeline_async.log").string().c_str(),
                          FileSink::Mode::Trunc};

    // 统一宏：类型驱动--异步 logger 自动延迟格式化（fmt+参数入队，后端格式化）
    LOG_INFO(alog, "async deferred formatting: {}", 42);
    LOG_WARN(alog, "async warning");
    alog.info("no-macro async interface: {}", 3.14);
    alog.flush(); // 阻塞等待后端消费完积压消息并刷新文件

    // ============ 5. 一宏两用 + 全局 console() ============
    LOG_INFO(logger, "with explicit logger argument");
    LOG_INFO("no logger argument -> global console() (console only)");

    // ============ 6. 限速宏（同样一宏两用）============
    // 首次调用初始化计时基准；此后距上次输出不足 50ms 的调用被跳过
    for (int i = 0; i < 10; ++i)
    {
        LOG_LIMIT_INFO(50, logger, "rate limited, at most one per 50ms: iter={}", i);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (int i = 1; i <= 100; ++i) { LOG_EVERY_N_INFO(25, logger, "every 25th call: i={}", i); }

    // ============ 7. 运行时调整级别 ============
    logger.set_level(LogLevel::warn);
    logger.info("now filtered by runtime level");
    logger.warn("still visible");
    logger.set_level(LogLevel::info);

    logger.flush();
    alog.flush();
    (void)ec;

    return 0;
}
