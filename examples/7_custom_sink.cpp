// ink_log 日志库 -- 示例：自定义 Sink
// Sink concept: 任何具有 write(msg, handler) / flush(handler) 的类型即可
// 支持 template<LogLevel> write(msg) 可享受编译期分发优化
// 编译: g++ -std=c++23 -O2 examples/7_custom_sink.cpp -o example_custom_sink -lpthread

#include "log.hpp"
#include <string>
#include <thread>

class ExampleNullSink
{
public:
    template <LogLevel Lvl>
    void write(const FormattedMsg& /*msg*/, ErrorHandler)
    {}

    void write(const FormattedMsg& /*msg*/, ErrorHandler) {}

    void flush(ErrorHandler) {}
};

class ExampleStringSink
{
public:
    void write(const FormattedMsg& msg, ErrorHandler) { collected_ += msg.view(); }
    void flush(ErrorHandler) {}

    const std::string& collected() const noexcept { return collected_; }

private:
    std::string collected_;
};

int main()
{
    // 自定义 Sink 直接加入管道
    auto null_logger =
        sync_logger<ThreadSafe::False, "null">() | MinimalPattern {} | ExampleNullSink {};
    LOG_INFO(null_logger, "goes nowhere");

    // 需要访问 Sink 状态时：先创建 Sink，保留访问指针，再移入管道
    ExampleStringSink str_sink;
    const std::string* collected_ptr = &str_sink.collected();
    auto str_logger =
        sync_logger<ThreadSafe::False, "str">() | MinimalPattern {} | std::move(str_sink);
    LOG_INFO(str_logger, "captured");
    LOG_WARN(str_logger, "also captured");
    // *collected_ptr 包含两条日志的纯文本

    // 自定义 Sink 也可以用于异步管道
    auto async_custom = async_logger<"custom_async">() | MinimalPattern {} | ExampleNullSink {};
    LOG_INFO(async_custom, "async to custom sink");
    async_custom.flush();

    return 0;
}
