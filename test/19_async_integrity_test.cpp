#include "../log.hpp"
#include "test_sinks.hpp"
#include <catch2/catch_test_macros.hpp>
#include <barrier>
#include <set>
#include <string>
#include <thread>
#include <vector>

// 迁移自 log-main 的测试需求：异步路径必须证明“每条消息恰好落盘一次”，
// 而不只是证明线程执行完成。这里用 StringSink 做精确内容校验。

namespace {

// 从 "INFO: msg 123" 形式的输出中提取末尾编号。
std::vector<int> extract_numbers(std::string_view text, std::string_view prefix)
{
    std::vector<int> numbers;
    std::size_t pos = 0;
    while (true)
    {
        const auto start = text.find(prefix, pos);
        if (start == std::string_view::npos) { break; }
        const auto digits = start + prefix.size();
        const auto end = text.find_first_not_of("0123456789", digits);
        if (end == std::string_view::npos) { break; }

        int value = 0;
        auto [ptr, ec] = std::from_chars(text.data() + digits, text.data() + end, value);
        if (ec == std::errc {}) { numbers.push_back(value); }
        pos = end;
    }
    return numbers;
}

} // namespace

TEST_CASE("AsyncLogger delivers every message exactly once", "[async][integrity]")
{
    std::string buffer;
    auto logger = async_logger<"integrity">() | MinimalPattern {} | StringSink {buffer};

    constexpr int count = 2000;
    for (int i = 0; i < count; ++i) { LOG_INFO(logger, "msg {}", i); }
    logger.flush();

    const auto numbers = extract_numbers(buffer, "msg ");
    REQUIRE(numbers.size() == count);

    // 单线程顺序写入必须保持顺序，且不重复、不缺失
    for (int i = 0; i < count; ++i) { REQUIRE(numbers[static_cast<std::size_t>(i)] == i); }
}

TEST_CASE("AsyncLogger flush makes all messages visible", "[async][integrity]")
{
    std::string buffer;
    auto logger = async_logger<"flush_visible">() | MinimalPattern {} | StringSink {buffer};

    LOG_INFO(logger, "before flush");
    logger.flush();
    REQUIRE(buffer.find("before flush") != std::string::npos);

    const std::size_t size_at_flush = buffer.size();
    LOG_INFO(logger, "after flush");
    logger.flush();
    REQUIRE(buffer.size() > size_at_flush);
    REQUIRE(buffer.find("after flush") != std::string::npos);
}

TEST_CASE("AsyncLogger destructor drains without explicit flush", "[async][lifetime]")
{
    // log-main 的 AsyncLogger 在未显式 stop 时可能永久阻塞；这里必须能正常析构，
    // 且消息不能丢失。
    std::string buffer;
    {
        auto logger = async_logger<"drain">() | MinimalPattern {} | StringSink {buffer};
        for (int i = 0; i < 200; ++i) { LOG_INFO(logger, "msg {}", i); }
        // 故意不调用 flush()
    }

    const auto numbers = extract_numbers(buffer, "msg ");
    REQUIRE(numbers.size() == 200);
}

TEST_CASE("AsyncLogger multi-thread delivers every message exactly once", "[async][integrity]")
{
    std::string buffer;
    auto logger = async_logger<"mt_integrity">() | MinimalPattern {} | StringSink {buffer};

    constexpr int threads = 4;
    constexpr int per_thread = 500;
    std::barrier sync(threads);

    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t)
    {
        workers.emplace_back(
            [&, t]()
            {
                sync.arrive_and_wait();
                for (int i = 0; i < per_thread; ++i)
                {
                    LOG_INFO(logger, "t{} i{}", t, i);
                }
            });
    }
    for (auto& worker : workers) { worker.join(); }
    logger.flush();

    // 每线程的消息唯一，统计 “tN iM” 形式的 M，验证不丢不重
    std::size_t total = 0;
    for (int t = 0; t < threads; ++t)
    {
        const auto prefix = std::format("t{} i", t);
        const auto numbers = extract_numbers(buffer, prefix);
        INFO("thread " << t << " produced " << numbers.size() << " of " << per_thread);
        REQUIRE(numbers.size() == per_thread);
        total += numbers.size();
    }
    REQUIRE(total == threads * per_thread);
}

TEST_CASE("AsyncLogger reports dropped messages instead of silently losing them",
          "[async][overflow]")
{
    std::string buffer;
    std::vector<std::string> errors;
    auto logger = async_logger<"overflow", 4 * 1024>() | MinimalPattern {} | StringSink {buffer};
    logger.set_error_handler([&](std::string_view message) { errors.emplace_back(message); });

    // 写入远超 4KB 缓冲区的数据，触发丢弃计数上报
    const std::string payload(128, 'x');
    for (int i = 0; i < 200; ++i) { LOG_INFO(logger, "{}", payload); }
    logger.flush();

    // 不要求具体丢弃数量（依赖调度），只要求“有丢弃就有通知”
    const bool reported = std::ranges::any_of(
        errors,
        [](std::string const& message) { return message.find("dropped") != std::string::npos; });
    const bool lost_data = buffer.size() < 200 * (payload.size() + 8);
    if (lost_data) { REQUIRE(reported); }
}

// 回归：移动已物化的管道后，源对象析构不得解引用已移空的 Core。
TEST_CASE("Moved async pipeline can be destroyed safely", "[async][lifetime][regression]")
{
    std::string buffer;
    {
        auto source = async_logger<"moved">() | MinimalPattern {} | StringSink {buffer};
        LOG_INFO(source, "before move");
        auto destination = std::move(source);
        LOG_INFO(destination, "after move");
    }

    REQUIRE(buffer.find("before move") != std::string::npos);
    REQUIRE(buffer.find("after move") != std::string::npos);
}

// 回归：字符串参数产生的非对齐帧长不得污染下一条帧的闭包地址。
TEST_CASE("String argument frame does not misalign the next frame",
          "[async][serialization][regression]")
{
    std::string buffer;
    auto logger = async_logger<"align">() | MinimalPattern {} | StringSink {buffer};

    LOG_INFO(logger, "first {}", "hello");
    LOG_INFO(logger, "second {}", 42);
    logger.flush();

    REQUIRE(buffer.find("first hello") != std::string::npos);
    REQUIRE(buffer.find("second 42") != std::string::npos);
}

// 回归：运行时格式串非法时，异常不得越过 noexcept trampoline 终止进程。
TEST_CASE("Invalid runtime format is reported instead of terminating",
          "[async][format][regression]")
{
    std::string buffer;
    std::vector<std::string> errors;
    auto logger = async_logger<"bad_format">() | MinimalPattern {} | StringSink {buffer};
    logger.set_error_handler([&](std::string_view message) { errors.emplace_back(message); });

    std::string runtime_format = "{";
    logger.info(FormatWithLocation {std::string_view {runtime_format}}, 42);
    logger.flush();

    // 进程仍然存活即说明没有 std::terminate；错误应通过回调上报。
    REQUIRE_FALSE(errors.empty());
    REQUIRE(errors.front().find("format") != std::string::npos);
}
