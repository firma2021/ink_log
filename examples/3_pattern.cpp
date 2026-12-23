// ink_log 日志库 -- 示例：Pattern 日志格式（编译期确定，零运行期开销）
// 编译: g++ -std=c++23 -O2 examples/3_pattern.cpp -o example_pattern -lpthread

#include "log.hpp"

int main()
{
    // MinimalPattern: "LEVEL: message"
    auto min_logger = sync_logger<ThreadSafe::False, "min">() | MinimalPattern {};
    LOG_INFO(min_logger, "minimal format");

    // DefaultPattern: "[TIME] [LEVEL] message"
    auto def_logger = sync_logger<ThreadSafe::False, "def">() | DefaultPattern {};
    LOG_INFO(def_logger, "default format");

    // FullPattern: "[TIME] [LEVEL] [ThreadId] SourceLocation: message"
    auto full_logger = sync_logger<ThreadSafe::False, "full">() | FullPattern {};
    LOG_INFO(full_logger, "full format with source location");

    // 自定义 Pattern：自由组合字段
    using MyPattern = Pattern<Literal<"[">,
                              Time,
                              Literal<"] ">,
                              LogLevelField,
                              Literal<" [">,
                              ThreadId,
                              Literal<"] ">,
                              SourceLocation,
                              Literal<": ">,
                              Message>;

    auto custom_logger = sync_logger<ThreadSafe::False, "custom">() | MyPattern {};
    LOG_INFO(custom_logger, "custom pattern");

    return 0;
}
