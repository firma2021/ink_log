// ink_log 日志库 —— 示例：FormattedMsg（格式化结果的结构化访问）
// 编译: g++ -std=c++23 -O2 examples/8_formatted_msg.cpp -o example_formatted_msg -lpthread

#include "log.hpp"
#include <cstring>

int main()
{
    FormattedMsg msg;
    const char* text = "[2024-01-01 12:30:45.123] [ERROR] something broke";
    auto len = std::strlen(text);
    std::memcpy(msg.buf, text, len);
    msg.total_len = static_cast<int>(len);
    msg.header_len = 31;
    msg.level = LogLevel::error;

    [[maybe_unused]] auto full = msg.view();
    [[maybe_unused]] auto header = msg.header_view();
    [[maybe_unused]] auto body = msg.body_view();

    return 0;
}
