#pragma once
#include "../log.hpp"
#include <string>
#include <string_view>

// StringSink: 内存 Sink，用于测试断言输出内容
// 外部 std::string 缓冲区：Sink 被 move 进 Logger 后仍可通过外部变量访问
// 默认构造（AsyncLoggerCore 需要）时 buf 为 nullptr，write 为 no-op
class StringSink
{
public:
    StringSink() : buf(nullptr) {}
    explicit StringSink(std::string& b) : buf(&b) {}

    void write(const FormattedMsg& msg, ErrorHandler)
    {
        if (buf) buf->append(msg.view());
    }

    void flush(ErrorHandler) {}

    [[nodiscard]] std::string_view view() const noexcept
    {
        return buf ? std::string_view{*buf} : std::string_view{};
    }

private:
    std::string* buf;
};

// NullSink: 完全丢弃输出
class NullSink
{
public:
    template <LogLevel Level>
    void write(const FormattedMsg&, ErrorHandler) {}

    void write(const FormattedMsg&, ErrorHandler) {}

    void flush(ErrorHandler) {}
};
