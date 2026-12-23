// ink_log 日志库 -- 示例：快速上手（管道式构建）
// 编译: g++ -std=c++23 -O2 examples/1_quick_start.cpp -o example_quick_start -lpthread

#include "log.hpp"

int main()
{
    // 管道式构建：选择引擎 -> Pattern -> MinLevel -> Sink
    // （Pattern/Sink 可省略，默认 DefaultPattern + ConsoleSink；此处显式写出以便演示）
    auto logger = sync_logger<ThreadSafe::False, "sync">() | MinLevel {LogLevel::trace} |
                  DefaultPattern {} | ConsoleSink {};

    LOG_TRACE(logger, "trace message");
    LOG_DEBUG(logger, "debug message");
    LOG_INFO(logger, "info message: {}", 42);
    LOG_WARN(logger, "warn: x={}", 3.14);
    LOG_ERROR(logger, "error: {}", "something wrong");

    // 无 logger 参数的宏形式 -> 全局 console()（固定类型，仅控制台输出）
    LOG_INFO("quick console only, no logger argument");

    return 0;
}
