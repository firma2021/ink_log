// ink_log 日志库 —— 示例：生产环境常用配置
// 编译: g++ -std=c++23 -O2 examples/11_production.cpp -o example_production -lpthread

#include "log.hpp"
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

int main()
{
    // === 线程名：多线程排查时比线程 id 直观 ===
    ink_log::set_thread_name("main");

    // === ThreadedPattern：时间 + 级别 + 线程名 + 消息 ===
    auto logger = sync_logger<ThreadSafe::True, "app">() | ThreadedPattern {} |
                  MinLevel {LogLevel::info} | FlushOn {LogLevel::warn} |  // warn 及以上立即落盘
                  ConsoleSink {ConsoleSink::ColorMode::Auto};

    LOG_INFO(logger, "service started");
    LOG_DEBUG(logger, "this is filtered by MinLevel"); // 不会出现
    LOG_WARN(logger, "slow query: {} ms", 1200);       // 触发立即 flush
    LOG_ERROR(logger, "request failed: {}", 500);

    // === 异步 + 文件轮转：高频日志的常见组合 ===
    const auto temp_dir = std::filesystem::temp_directory_path() /
                          ("ink_log_example11_" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    std::filesystem::create_directories(temp_dir, ec);
    {
        auto file_logger = async_logger<"file">() | DefaultPattern {} | MinLevel {LogLevel::info} |
                           FlushOn {LogLevel::error} |
                           RotatingFileSink {(temp_dir / "ink_log_production.log").string().c_str(),
                                             RotatingFileSink::Config {.max_file_size = 10 * 1024 * 1024,
                                                                        .max_backup_files = 5}};

        for (int i = 0; i < 1000; ++i) { LOG_INFO(file_logger, "processed item {}", i); }
        file_logger.flush();
    }

    // === 运行时调级别（运维排查时临时放开 debug）===
    logger.set_level(LogLevel::debug);
    LOG_DEBUG(logger, "now visible after set_level(debug)");

    // === 超长消息会被标记，而不是静默截断 ===
    const std::string huge(4096, 'x');
    LOG_INFO(logger, "{}", huge);

    // === 结构化输出：JSON Lines，交给 filebeat / vector / Loki 采集 ===
    // 每行一条记录，消息内的换行/引号/控制字符会被转义。
    {
        auto json_logger = sync_logger<ThreadSafe::False, "audit">() | MinimalPattern {} |
                           FlushEvery {100} |  // 每 100 条落盘一次，限制丢失窗口
                           JsonSink {(temp_dir / "ink_log_audit.jsonl").string().c_str(),
                                     JsonSink::Mode::Trunc};

        json_logger.info("user {} logged in", "alice");
        json_logger.warn("permission denied for {}", "resource=/admin");
    }
    std::filesystem::remove_all(temp_dir, ec);

    return 0;
}
