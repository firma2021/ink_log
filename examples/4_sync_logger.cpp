// ink_log 日志库 -- 示例：同步日志器（管道式构建）
// sync_logger<ThreadSafe, "name">() 选择引擎，| 追加 Pattern / Sink
// 编译: g++ -std=c++23 -O2 examples/4_sync_logger.cpp -o example_sync_logger -lpthread

#include "log.hpp"
#include <chrono>
#include <filesystem>

int main()
{
    // --- 单个 Sink（Sink 缺省为 ConsoleSink）---
    auto logger = sync_logger<ThreadSafe::False, "sync">() | DefaultPattern {};
    LOG_INFO(logger, "hello from default console sink");

    // 单个 Sink，传入构造参数
    auto logger2 = sync_logger<ThreadSafe::False, "sync2">() | DefaultPattern {} |
                   ConsoleSink {ConsoleSink::ColorMode::Always};
    LOG_INFO(logger2, "always colored");

    // --- 文件输出 ---
    const auto temp_dir = std::filesystem::temp_directory_path() /
                          ("ink_log_example4_" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    std::filesystem::create_directories(temp_dir, ec);
    {
        auto file_logger = sync_logger<ThreadSafe::False, "file">() | DefaultPattern {} |
                           FileSink {(temp_dir / "ink_log_sync.log").string().c_str(),
                                     FileSink::Mode::Trunc};
        LOG_INFO(file_logger, "this goes to file, no ANSI codes");
        LOG_ERROR(file_logger, "file error: code={}", 500);

        // --- 同时输出到控制台和文件（| 连续追加 Sink = 多路扇出）---
        auto dual_logger = sync_logger<ThreadSafe::False, "both">() | DefaultPattern {} |
                           ConsoleSink {} |
                           FileSink {(temp_dir / "ink_log_dual.log").string().c_str(),
                                     FileSink::Mode::Trunc};
        LOG_INFO(dual_logger, "appears in both console and file");
    }
    std::filesystem::remove_all(temp_dir, ec);

    // --- 不同 Pattern ---
    auto min_logger = sync_logger<ThreadSafe::False, "min">() | MinimalPattern {};
    LOG_INFO(min_logger, "minimal format");

    auto full_logger = sync_logger<ThreadSafe::False, "full">() | FullPattern {};
    LOG_INFO(full_logger, "full format with source location");

    // --- 线程安全模式（默认 ThreadSafe::True）---
    auto mt_logger = sync_logger<ThreadSafe::True, "mt">() | DefaultPattern {};
    LOG_INFO(mt_logger, "thread-safe logger");

    // --- 各种参数类型 ---
    auto arg_logger = sync_logger<ThreadSafe::False, "args">() | MinimalPattern {} |
                      ConsoleSink {ConsoleSink::ColorMode::Never};
    LOG_INFO(arg_logger, "int: {}", 42);
    LOG_INFO(arg_logger, "double: {}", 3.14);
    LOG_INFO(arg_logger, "cstr: {}", "hello");
    LOG_INFO(arg_logger, "string: {}", std::string("world"));
    LOG_INFO(arg_logger, "string_view: {}", std::string_view("view"));
    LOG_INFO(arg_logger, "mixed: {} {} {} {}", 1, 2.0, "three", std::string("four"));

    return 0;
}
