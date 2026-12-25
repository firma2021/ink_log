#include <catch2/catch_test_macros.hpp>
#include "../log.hpp"
#include <vector>

// ==========================================
// FormatWithLocation
// ==========================================

TEST_CASE("FormatWithLocation from string literal", "[format_with_location]")
{
    FormatWithLocation fwl("hello {}");
    REQUIRE(fwl.fmt == "hello {}");
    REQUIRE_FALSE(fwl.loc.file_name() == nullptr);
    REQUIRE(fwl.loc.line() > 0);
}

TEST_CASE("FormatWithLocation from string_view", "[format_with_location]")
{
    std::string_view sv = "runtime format";
    FormatWithLocation fwl(sv);
    REQUIRE(fwl.fmt == "runtime format");
}

TEST_CASE("FormatWithLocation captures source_location", "[format_with_location]")
{
    FormatWithLocation fwl("test");
    auto v = fwl.loc.file_name();
    // 应该包含本文件名
    REQUIRE(v != nullptr);
    std::string_view sv(v);
    REQUIRE(sv.find("14_format_with_location") != std::string_view::npos);
}

TEST_CASE("FormatWithLocation empty format", "[format_with_location]")
{
    FormatWithLocation fwl("");
    REQUIRE(fwl.fmt.empty());
}

// ==========================================
// SourceLocData
// ==========================================

TEST_CASE("SourceLocData from string_view (macro path)", "[source_loc_data]")
{
    static constexpr LocText<loc_text_size(std::source_location::current())> _loc {
        std::source_location::current()};
    SourceLocData data(_loc.view());
    REQUIRE(data.is_preformatted());
    REQUIRE_FALSE(data.preformatted.empty());
    REQUIRE(data.preformatted.find(" in ") != std::string_view::npos);
}

TEST_CASE("SourceLocData from source_location (macro-free path)", "[source_loc_data]")
{
    auto loc = std::source_location::current();
    SourceLocData data(loc);
    REQUIRE_FALSE(data.is_preformatted());
    REQUIRE(data.preformatted.empty());
    REQUIRE(data.loc.line() > 0);
}

// ==========================================
// format_from_source_location
// ==========================================

TEST_CASE("format_from_source_location basic", "[format_from_source_location]")
{
    auto loc = std::source_location::current();
    char buf[512] {};
    char* end = buf + sizeof(buf);
    auto* pos = format_from_source_location(buf, end, loc);
    REQUIRE(pos > buf);
    auto result = std::string_view(buf, pos - buf);
    REQUIRE_FALSE(result.empty());
    // 应该包含 " in " 分隔符
    REQUIRE(result.find(" in ") != std::string_view::npos);
}

TEST_CASE("format_from_source_location contains file and line", "[format_from_source_location]")
{
    auto loc = std::source_location::current();
    char buf[512] {};
    char* end = buf + sizeof(buf);
    auto* pos = format_from_source_location(buf, end, loc);
    auto result = std::string_view(buf, pos - buf);
    // 应该包含文件名中的关键部分
    REQUIRE(result.find("14_format_with_location") != std::string_view::npos);
    // 应该包含行号分隔符
    REQUIRE(result.find(':') != std::string_view::npos);
}

// ==========================================
// LogError
// ==========================================

TEST_CASE("LogError is constructible with message", "[log_error]")
{
    LogError err{"test error message"};
    REQUIRE(std::string(err.what()) == "test error message");
}

TEST_CASE("LogError inherits from runtime_error", "[log_error]")
{
    LogError err{"x"};
    REQUIRE(dynamic_cast<const std::runtime_error*>(&err) != nullptr);
}

TEST_CASE("LogError can be caught as runtime_error", "[log_error]")
{
    bool caught = false;
    try
    {
        throw LogError{"catch test"};
    }
    catch (const std::runtime_error& e)
    {
        caught = true;
        REQUIRE(std::string(e.what()) == "catch test");
    }
    REQUIRE(caught);
}

// ==========================================
// process_id / thread_id
// ==========================================

TEST_CASE("process_id returns non-zero", "[process_thread_id]")
{
    auto pid = process_id();
    REQUIRE(pid > 0);
}

TEST_CASE("process_id is consistent", "[process_thread_id]")
{
    auto pid1 = process_id();
    auto pid2 = process_id();
    REQUIRE(pid1 == pid2);
}

TEST_CASE("thread_id returns non-empty", "[process_thread_id]")
{
    auto tid = thread_id();
    REQUIRE_FALSE(tid.empty());
}

TEST_CASE("thread_id is consistent within same thread", "[process_thread_id]")
{
    auto tid1 = thread_id();
    auto tid2 = thread_id();
    REQUIRE(tid1 == tid2);
}

TEST_CASE("thread_id contains only digits on Linux", "[process_thread_id]")
{
    auto tid = thread_id();
    REQUIRE_FALSE(tid.empty());
#ifdef __linux__
    for (char c : tid)
    {
        REQUIRE(c >= '0');
        REQUIRE(c <= '9');
    }
#else
    // 非 Linux 路径使用 std::thread::id 的流输出表示（实现定义，macOS
    // libc++ 为十六进制形式并可能带 "0x" 前缀），只要求非空且与自身一致；
    // 上面两个通用用例已覆盖稳定性。Linux 的 gettid() 纯数字断言保持。
    REQUIRE(tid.find_first_of("\n\r\t ") == std::string_view::npos);
#endif
}

// ==========================================
// FormatField concept
// ==========================================

TEST_CASE("FormatField concept accepts valid field types", "[format_field]")
{
    STATIC_REQUIRE(FormatField<LogLevelField>);
    STATIC_REQUIRE(FormatField<Time>);
    STATIC_REQUIRE(FormatField<SourceLocation>);
    STATIC_REQUIRE(FormatField<Message>);
    STATIC_REQUIRE(FormatField<Literal<"test">>);
    STATIC_REQUIRE(FormatField<LoggerName<"name">>);
    STATIC_REQUIRE(FormatField<ThreadId>);
    STATIC_REQUIRE(FormatField<ProcessId>);
}

TEST_CASE("FormatField concept rejects non-field types", "[format_field]")
{
    STATIC_REQUIRE_FALSE(FormatField<int>);
    STATIC_REQUIRE_FALSE(FormatField<std::string>);
    STATIC_REQUIRE_FALSE(FormatField<void>);
}

// ==========================================
// Sink concept
// ==========================================

TEST_CASE("Sink concept accepts ConsoleSink", "[sink_concept]")
{
    STATIC_REQUIRE(Sink<ConsoleSink>);
}

TEST_CASE("Sink concept accepts FileSink", "[sink_concept]")
{
    STATIC_REQUIRE(Sink<FileSink>);
}

TEST_CASE("Sink concept rejects non-sink types", "[sink_concept]")
{
    STATIC_REQUIRE_FALSE(Sink<int>);
    STATIC_REQUIRE_FALSE(Sink<std::string>);
}

// ==========================================
// format_from_source_location 的边界语义
// ==========================================

TEST_CASE("format_from_source_location never writes past end", "[format_from_source_location][bounds]")
{
    auto loc = std::source_location::current();
    // 从 1 字节到完整长度，任何容量都必须不越界且长度受控
    for (std::size_t cap = 1; cap <= 128; ++cap)
    {
        std::vector<char> buf(cap, '\x7f');
        char* p = format_from_source_location(buf.data(), buf.data() + cap, loc);
        REQUIRE(p >= buf.data());
        REQUIRE(p <= buf.data() + cap);
        // 写入范围之后必须保持哨兵值不变
        for (char* q = p; q < buf.data() + cap; ++q) { REQUIRE(*q == '\x7f'); }
    }
}

TEST_CASE("format_from_source_location truncates from the left", "[format_from_source_location][bounds]")
{
    auto loc = std::source_location::current();
    // 容量刚好不够容纳行号时，必须保留高位数字（与逐段 memcpy 语义一致），
    // 而不是保留低位数字——后者会产生误导性的行号。
    char full[512] {};
    char* fp = format_from_source_location(full, full + sizeof(full), loc);
    const std::string_view expect {full, static_cast<std::size_t>(fp - full)};
    const auto colon = expect.find(':');
    REQUIRE(colon != std::string_view::npos);
    const auto basename_len = colon;

    // 留出 basename + ':' + 1 个字符
    const std::size_t cap = basename_len + 2;
    char buf[512] {};
    char* p = format_from_source_location(buf, buf + cap, loc);
    const std::string_view got {buf, static_cast<std::size_t>(p - buf)};
    REQUIRE(got.size() == cap);
    REQUIRE(got.substr(0, basename_len) == expect.substr(0, basename_len));
    // 被截断的行号必须是原行号的前缀
    const auto line_start = expect.find(':') + 1;
    REQUIRE(got.back() == expect[line_start]);
}

TEST_CASE("format_from_source_location matches LocText", "[format_from_source_location]")
{
    // 宏路径（consteval 拼串）与运行期路径（逐段写入）的生成逻辑不同，
    // 但输出必须逐字节相同。
    // 输出不含列号，所以只要传入同一个 source_location，两者就应完全相等。
    constexpr auto loc = std::source_location::current();

    char buf[512] {};
    char* p = format_from_source_location(buf, buf + sizeof(buf), loc);
    const std::string_view runtime {buf, static_cast<std::size_t>(p - buf)};

    static constexpr LocText<loc_text_size(loc)> macro_loc {loc};
    const std::string_view preformatted = macro_loc.view();

    REQUIRE(runtime == preformatted);
    REQUIRE(runtime.find(" in ") != std::string_view::npos);
}
