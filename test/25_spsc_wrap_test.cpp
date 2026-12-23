#include "../log.hpp"
#include "test_sinks.hpp"
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <random>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#if defined(INK_LOG_TEST_FORCED_FALLBACK) && defined(__linux__)
    #include <sys/types.h>
extern "C" int __wrap_shm_open(const char*, int, mode_t) noexcept
{
    errno = EEXIST;
    return -1;
}
constexpr bool kExpectMirrored = false;
#else
constexpr bool kExpectMirrored = true;
#endif

struct NontrivialArg
{
    int id;
    std::string payload;
    bool track_dtor = false;

    NontrivialArg(int id_, std::string payload_)
        : id(id_), payload(std::move(payload_)), track_dtor(true)
    {}

    NontrivialArg(const NontrivialArg& other)
        : id(other.id), payload(other.payload), track_dtor(false)
    {}

    NontrivialArg(NontrivialArg&& other) noexcept
        : id(other.id),
          payload(std::move(other.payload)),
          track_dtor(std::exchange(other.track_dtor, false))
    {}

    NontrivialArg& operator=(const NontrivialArg& other)
    {
        if (this != &other)
        {
            id = other.id;
            payload = other.payload;
            track_dtor = false;
        }
        return *this;
    }

    NontrivialArg& operator=(NontrivialArg&& other) noexcept
    {
        if (this != &other)
        {
            id = other.id;
            payload = std::move(other.payload);
            track_dtor = std::exchange(other.track_dtor, false);
        }
        return *this;
    }

    ~NontrivialArg()
    {
        if (track_dtor) { closure_destroyed.fetch_add(1, std::memory_order_relaxed); }
    }

    inline static std::atomic<std::size_t> closure_destroyed {0};
};

template <>
struct std::formatter<NontrivialArg>
{
    constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }

    auto format(const NontrivialArg& value, std::format_context& ctx) const
    {
        return std::format_to(ctx.out(), "N{}_{}", value.id, value.payload);
    }
};

namespace
{

struct WrapFlushState
{
    std::size_t writes = 0;
    std::size_t flushes = 0;
};

class WrapCountingSink
{
public:
    WrapCountingSink() : state_(nullptr) {}
    explicit WrapCountingSink(WrapFlushState* state) : state_(state) {}

    void write(const FormattedMsg&, ErrorHandler)
    {
        if (state_ != nullptr) { ++state_->writes; }
    }

    void flush(ErrorHandler)
    {
        if (state_ != nullptr) { ++state_->flushes; }
    }

private:
    WrapFlushState* state_;
};

void require_mode(SpscRingBuffer const& rb)
{
    REQUIRE(rb.capacity() >= 4096);
    REQUIRE(rb.is_mirrored() == kExpectMirrored);
}

void require_null_marker(std::span<std::byte> marker)
{
    REQUIRE(marker.size() >= sizeof(void (*)()));
    std::array<std::byte, sizeof(void (*)())> bytes {};
    std::memcpy(bytes.data(), marker.data(), bytes.size());
    for (auto byte : bytes) { REQUIRE(byte == std::byte {0}); }
}

void advance_empty(SpscRingBuffer& rb, std::size_t bytes)
{
    auto write = rb.write_span(bytes);
    REQUIRE_FALSE(write.empty());
    REQUIRE(write.size() >= bytes);
    std::memset(write.data(), 0x5A, bytes);
    rb.commit(bytes);

    auto read = rb.read_span();
    REQUIRE_FALSE(read.empty());
    REQUIRE(read.size() >= bytes);
    rb.consume(bytes);
    rb.commit_read();
    REQUIRE(rb.read_span().empty());
}

template <typename Logger>
void emit_seeded_messages(Logger& logger,
                          unsigned seed,
                          int count,
                          std::string& expected,
                          bool poll_batches)
{
    std::mt19937 rng(seed);
    for (int i = 0; i < count; ++i)
    {
        const std::size_t len = 1 + (rng() % 12);
        const char ch = static_cast<char>('a' + (rng() % 26));
        const std::string payload(len, ch);

        switch (i % 4)
        {
        case 0:
            LOG_INFO(logger, "M{}:{}", i, payload);
            expected += std::format("INFO: M{}:{}\n", i, payload);
            break;
        case 1:
            logger.info("N{}:{}", i, payload);
            expected += std::format("INFO: N{}:{}\n", i, payload);
            break;
        case 2:
        {
            const std::string plain = std::format("T{}:{}", i, payload);
            logger.template log_impl<LogLevel::info>(std::source_location::current(),
                                                     std::string_view {plain});
            expected += "INFO: ";
            expected += plain;
            expected += '\n';
            break;
        }
        default:
            LOG_INFO(logger, "PLAIN");
            expected += "INFO: PLAIN\n";
            break;
        }

        if (poll_batches && (i + 1) % 4 == 0) { REQUIRE(logger.poll()); }
    }
}

} // namespace

TEST_CASE("SPSC mapping mode matches target configuration", "[spsc][mapping]")
{
    MirroredMemoryMapping mapping(4096);
    REQUIRE(mapping.data() != nullptr);
    REQUIRE(mapping.capacity() == 4096);
    REQUIRE(mapping.is_mirrored() == kExpectMirrored);

    SpscRingBuffer rb(4096);
    REQUIRE(rb.capacity() == 4096);
    REQUIRE(rb.is_mirrored() == kExpectMirrored);
}

TEST_CASE("write_span never returns a non-empty short tail span", "[spsc][wrap][regression]")
{
    SpscRingBuffer rb(4096);
    require_mode(rb);
    advance_empty(rb, 4080);

    const auto exact = rb.write_span(64);
    const auto spec = rb.write_span_spec(64);
    INFO("exact size=" << exact.size() << ", spec size=" << spec.size());
    CHECK((exact.empty() || exact.size() >= 64));
    CHECK((spec.empty() || spec.size() >= 64));
}

TEST_CASE("wrap allows an exact tail fit without skip marker", "[spsc][wrap]")
{
    constexpr std::size_t cap = 4096;
    SpscRingBuffer rb(cap);
    require_mode(rb);
    advance_empty(rb, cap - 64);

    auto write = rb.write_span(64);
    REQUIRE_FALSE(write.empty());
    REQUIRE(write.size() >= 64);

    std::array<std::byte, 64> pattern {};
    for (std::size_t i = 0; i < pattern.size(); ++i)
    {
        pattern[i] = static_cast<std::byte>((i * 7 + 3) & 0xFF);
    }
    std::memcpy(write.data(), pattern.data(), pattern.size());
    rb.commit(pattern.size());

    auto read = rb.read_span();
    REQUIRE_FALSE(read.empty());
    REQUIRE(read.size() >= pattern.size());
    REQUIRE(std::memcmp(read.data(), pattern.data(), pattern.size()) == 0);

    rb.consume(pattern.size());
    rb.commit_read();
    REQUIRE(rb.read_span().empty());
}

TEST_CASE("wrap uses an explicit skip marker when tail fits marker header", "[spsc][wrap]")
{
    constexpr std::size_t cap = 4096;
    SpscRingBuffer rb(cap);
    require_mode(rb);
    auto* base = rb.buffer_end() - rb.capacity();
    advance_empty(rb, cap - 8);

    auto write = rb.write_span(64);
    REQUIRE_FALSE(write.empty());
    REQUIRE(write.size() >= 64);

    std::array<std::byte, 64> pattern {};
    for (std::size_t i = 0; i < pattern.size(); ++i)
    {
        pattern[i] = static_cast<std::byte>((i * 5 + 1) & 0xFF);
    }

    if (!rb.is_mirrored())
    {
        REQUIRE(write.data() == base);
        std::memcpy(write.data(), pattern.data(), pattern.size());
        rb.commit(pattern.size());

        auto marker = rb.read_span();
        REQUIRE(marker.size() == 8);
        require_null_marker(marker);
        rb.consume(marker.size());
        rb.commit_read();

        auto data = rb.read_span();
        REQUIRE(data.size() >= pattern.size());
        REQUIRE(data.data() == base);
        REQUIRE(std::memcmp(data.data(), pattern.data(), pattern.size()) == 0);
        rb.consume(pattern.size());
        rb.commit_read();
    }
    else
    {
        REQUIRE(write.data() == rb.buffer_end() - 8);
        std::memcpy(write.data(), pattern.data(), pattern.size());
        rb.commit(pattern.size());

        auto data = rb.read_span();
        REQUIRE(data.size() >= pattern.size());
        REQUIRE(std::memcmp(data.data(), pattern.data(), pattern.size()) == 0);
        rb.consume(pattern.size());
        rb.commit_read();
    }
    REQUIRE(rb.read_span().empty());
}

TEST_CASE("wrap skips tail smaller than a marker header without short span",
          "[spsc][wrap]")
{
    constexpr std::size_t cap = 4096;
    SpscRingBuffer rb(cap);
    require_mode(rb);
    auto* base = rb.buffer_end() - rb.capacity();
    advance_empty(rb, cap - 4);

    auto write = rb.write_span(64);
    REQUIRE_FALSE(write.empty());
    REQUIRE(write.size() >= 64);

    std::array<std::byte, 64> pattern {};
    for (std::size_t i = 0; i < pattern.size(); ++i)
    {
        pattern[i] = static_cast<std::byte>((i * 11 + 9) & 0xFF);
    }

    if (!rb.is_mirrored())
    {
        REQUIRE(write.data() == base);
        std::memcpy(write.data(), pattern.data(), pattern.size());
        rb.commit(pattern.size());

        auto padding = rb.read_span();
        REQUIRE(padding.size() == 4);
        rb.consume(padding.size());
        rb.commit_read();

        auto data = rb.read_span();
        REQUIRE(data.size() >= pattern.size());
        REQUIRE(data.data() == base);
        REQUIRE(std::memcmp(data.data(), pattern.data(), pattern.size()) == 0);
        rb.consume(pattern.size());
        rb.commit_read();
    }
    else
    {
        REQUIRE(write.data() == rb.buffer_end() - 4);
        std::memcpy(write.data(), pattern.data(), pattern.size());
        rb.commit(pattern.size());

        auto data = rb.read_span();
        REQUIRE(data.size() >= pattern.size());
        REQUIRE(std::memcmp(data.data(), pattern.data(), pattern.size()) == 0);
        rb.consume(pattern.size());
        rb.commit_read();
    }
    REQUIRE(rb.read_span().empty());
}

TEST_CASE("wrap after consuming head space handles full-capacity frame",
          "[spsc][wrap][boundary]")
{
    constexpr std::size_t cap = 4096;
    SpscRingBuffer rb(cap);
    require_mode(rb);
    auto* base = rb.buffer_end() - rb.capacity();
    advance_empty(rb, cap - 16);

    std::array<std::byte, cap> pattern {};
    for (std::size_t i = 0; i < pattern.size(); ++i)
    {
        pattern[i] = static_cast<std::byte>((i * 13 + 17) & 0xFF);
    }

    if (!rb.is_mirrored())
    {
        auto first = rb.write_span(cap);
        REQUIRE(first.empty());

        auto marker = rb.read_span();
        REQUIRE(marker.size() == 16);
        require_null_marker(marker);
        rb.consume(marker.size());
        rb.commit_read();

        auto second = rb.write_span(cap);
        REQUIRE_FALSE(second.empty());
        REQUIRE(second.size() >= cap);
        REQUIRE(second.data() == base);
        std::memcpy(second.data(), pattern.data(), pattern.size());
        rb.commit(pattern.size());

        auto data = rb.read_span();
        REQUIRE(data.size() == cap);
        REQUIRE(data.data() == base);
        REQUIRE(std::memcmp(data.data(), pattern.data(), pattern.size()) == 0);
        rb.consume(pattern.size());
        rb.commit_read();
    }
    else
    {
        auto write = rb.write_span(cap);
        REQUIRE_FALSE(write.empty());
        REQUIRE(write.size() >= cap);
        REQUIRE(write.data() == rb.buffer_end() - 16);
        std::memcpy(write.data(), pattern.data(), pattern.size());
        rb.commit(pattern.size());

        auto data = rb.read_span();
        REQUIRE(data.size() >= cap);
        REQUIRE(std::memcmp(data.data(), pattern.data(), pattern.size()) == 0);
        rb.consume(pattern.size());
        rb.commit_read();
    }
    REQUIRE(rb.read_span().empty());
}

TEST_CASE("wrap defers frame when head space is insufficient instead of stopping",
          "[spsc][wrap][boundary]")
{
    constexpr std::size_t cap = 4096;
    SpscRingBuffer rb(cap);
    require_mode(rb);
    auto* base = rb.buffer_end() - rb.capacity();

    auto initial = rb.write_span(4080);
    REQUIRE_FALSE(initial.empty());
    REQUIRE(initial.size() >= 4080);
    std::memset(initial.data(), 0x3C, 4080);
    rb.commit(4080);
    rb.consume(48);
    rb.commit_read();

    std::array<std::byte, 64> pattern {};
    for (std::size_t i = 0; i < pattern.size(); ++i)
    {
        pattern[i] = static_cast<std::byte>((i * 3 + 5) & 0xFF);
    }

    if (!rb.is_mirrored())
    {
        auto write = rb.write_span(64);
        REQUIRE(write.empty());

        // 未读数据 48..4080 加上尾部的 16 字节跳尾标记，一起推进到边界。
        auto unread_and_marker = rb.read_span();
        REQUIRE(unread_and_marker.size() == 4048);
        rb.consume(unread_and_marker.size());
        rb.commit_read();

        auto retry = rb.write_span(64);
        REQUIRE_FALSE(retry.empty());
        REQUIRE(retry.size() >= 64);
        REQUIRE(retry.data() == base);
        std::memcpy(retry.data(), pattern.data(), pattern.size());
        rb.commit(pattern.size());

        auto data = rb.read_span();
        REQUIRE(data.size() >= pattern.size());
        REQUIRE(data.data() == base);
        REQUIRE(std::memcmp(data.data(), pattern.data(), pattern.size()) == 0);
        rb.consume(pattern.size());
        rb.commit_read();
    }
    else
    {
        auto write = rb.write_span(64);
        REQUIRE_FALSE(write.empty());
        REQUIRE(write.size() >= 64);
        REQUIRE(write.data() == rb.buffer_end() - 16);
        std::memcpy(write.data(), pattern.data(), pattern.size());
        rb.commit(pattern.size());

        auto all = rb.read_span();
        REQUIRE(all.size() >= 4032 + 64);
        REQUIRE(all.data() == base + 48);
        REQUIRE(std::memcmp(all.data() + 4032, pattern.data(), pattern.size()) == 0);
        rb.consume(all.size());
        rb.commit_read();
    }
    REQUIRE(rb.read_span().empty());
}

TEST_CASE("write_span rejects a frame larger than capacity without side effects",
          "[spsc][wrap][boundary]")
{
    SpscRingBuffer rb(4096);
    REQUIRE(rb.is_mirrored() == kExpectMirrored);
    REQUIRE(rb.capacity() == 4096);

    auto too_large = rb.write_span(4097);
    REQUIRE(too_large.empty());
    REQUIRE(rb.read_span().empty());

    auto small = rb.write_span(64);
    REQUIRE_FALSE(small.empty());
    REQUIRE(small.size() >= 64);
}

TEST_CASE("capacity rounding and mapping size overflow fail cleanly", "[spsc][mapping]")
{
    REQUIRE_THROWS_AS(SpscRingBuffer(0), std::invalid_argument);
    REQUIRE_THROWS_AS(MirroredMemoryMapping(0), std::invalid_argument);

    constexpr auto max_size = std::numeric_limits<std::size_t>::max();
    REQUIRE_THROWS_AS(SpscRingBuffer(max_size), std::length_error);
    REQUIRE_THROWS_AS(SpscRingBuffer(max_size / 2), std::length_error);
    REQUIRE_THROWS_AS(MirroredMemoryMapping(max_size), std::length_error);
    REQUIRE_THROWS_AS(MirroredMemoryMapping(max_size / 2 + 1), std::length_error);

    SpscRingBuffer rounded(3000);
    REQUIRE(rounded.capacity() == 4096);
    REQUIRE(rounded.is_mirrored() == kExpectMirrored);
}

TEST_CASE("ManualPump seeded variable messages wrap without dup or loss",
          "[spsc][wrap][manual]")
{
    {
        SpscRingBuffer probe(4096);
        require_mode(probe);
    }

    std::string buffer;
    std::string expected;
    {
        auto logger = async_logger<"spsc_manual_wrap", 4096>() | ManualPump{} | MinimalPattern {} |
                      StringSink {buffer};
        emit_seeded_messages(logger, 0x5A17U, 160, expected, true);
        while (logger.poll()) {}
        logger.flush();
    }
    REQUIRE(buffer == expected);
}

TEST_CASE("Background seeded variable messages wrap and explicit flush completes",
          "[spsc][wrap][background]")
{
    {
        SpscRingBuffer probe(4096);
        require_mode(probe);
    }

    std::string buffer;
    std::string expected;
    {
        auto logger = async_logger<"spsc_bg_wrap_flush", 4096, QueueFullPolicy::Block>() |
                      MinimalPattern {} | StringSink {buffer};
        emit_seeded_messages(logger, 0xBEEFU, 120, expected, false);
        logger.flush();
    }
    REQUIRE(buffer == expected);
}

TEST_CASE("Background seeded variable messages wrap and destructor drains",
          "[spsc][wrap][background][destructor]")
{
    {
        SpscRingBuffer probe(4096);
        require_mode(probe);
    }

    std::string buffer;
    std::string expected;
    {
        auto logger = async_logger<"spsc_bg_wrap_dtor", 4096, QueueFullPolicy::Block>() |
                      MinimalPattern {} | StringSink {buffer};
        emit_seeded_messages(logger, 0x1234U, 100, expected, false);
        // 故意不调用 flush：析构路径必须排空并处理回绕。
    }
    REQUIRE(buffer == expected);
}

TEST_CASE("ManualPump flush_all skips wrap marker on destruction", "[spsc][wrap][flush]")
{
    std::string buffer;
    {
        using Backend = ink_log::SharedBackend<SinkList<StringSink>>;
        using Logger = AsyncLogger<MinimalPattern, SinkList<StringSink>, "manual_dtor_wrap", 4096>;
        typename Backend::Core::BackendConfig config {.manual_pump = true};
        Backend backend {config, StringSink {buffer}};
        {
            Logger logger {backend.core()};
            auto* ctx = backend.core()->get_local_context(4096);
            REQUIRE(ctx->ring_buf.is_mirrored() == kExpectMirrored);

            auto raw = ctx->ring_buf.write_span(4080);
            REQUIRE_FALSE(raw.empty());
            REQUIRE(raw.size() >= 4080);
            std::memset(raw.data(), 0x77, 4080);
            ctx->ring_buf.commit(4080);
            auto raw_read = ctx->ring_buf.read_span();
            REQUIRE_FALSE(raw_read.empty());
            REQUIRE(raw_read.size() >= 4080);
            ctx->ring_buf.consume(4080);
            ctx->ring_buf.commit_read();

            LOG_INFO(logger, "DtorWrap");
            if (!ctx->ring_buf.is_mirrored())
            {
                auto marker = ctx->ring_buf.read_span();
                REQUIRE(marker.size() == 16);
                require_null_marker(marker);
            }
        }
    }
    REQUIRE(buffer == "INFO: DtorWrap\n");
}

TEST_CASE("Wrap marker is not counted as a log by FlushEvery", "[spsc][wrap][flush_every]")
{
    WrapFlushState state;
    std::size_t observed_writes = 0;
    std::size_t observed_flushes = 0;
    constexpr int count = 80;
    {
        auto logger = async_logger<"spsc_wrap_every", 2048>() | ManualPump{} | MinimalPattern {} |
                      FlushEvery {2} | WrapCountingSink {&state};
        std::mt19937 rng(0xFEEDU);
        for (int i = 0; i < count; ++i)
        {
            const std::size_t len = 1 + (rng() % 10);
            const std::string payload(len, static_cast<char>('a' + (i % 26)));
            LOG_INFO(logger, "FE{}:{}", i, payload);
            while (logger.poll()) {}
        }
        observed_writes = state.writes;
        observed_flushes = state.flushes;
    }
    REQUIRE(observed_writes == static_cast<std::size_t>(count));
    REQUIRE(observed_flushes == static_cast<std::size_t>(count / 2));
}

TEST_CASE("Nontrivial closure across wraps is consumed and destroyed exactly once",
          "[spsc][wrap][nontrivial]")
{
    NontrivialArg::closure_destroyed.store(0, std::memory_order_relaxed);
    std::string buffer;
    std::string expected;
    constexpr int count = 80;
    {
        auto logger = async_logger<"spsc_nontrivial_wrap", 4096>() | ManualPump{} |
                      MinimalPattern {} | StringSink {buffer};
        std::mt19937 rng(0x0DDBA11U);
        for (int i = 0; i < count; ++i)
        {
            const std::size_t len = 1 + (rng() % 9);
            const std::string payload(len, static_cast<char>('A' + (i % 26)));
            LOG_INFO(logger, "V{}", NontrivialArg {i, payload});
            expected += std::format("INFO: VN{}_{}\n", i, payload);
            if ((i + 1) % 4 == 0) { REQUIRE(logger.poll()); }
        }
        while (logger.poll()) {}
        logger.flush();
    }
    REQUIRE(buffer == expected);
    REQUIRE(NontrivialArg::closure_destroyed.load(std::memory_order_relaxed) ==
            static_cast<std::size_t>(count));
}

TEST_CASE("Variable-length string length fields decode at unaligned offsets",
          "[spsc][serialize][alignment]")
{
    std::string buffer;
    std::string expected;
    {
        auto logger = async_logger<"spsc_var_align", 4096>() | ManualPump{} | MinimalPattern {} |
                      StringSink {buffer};
        constexpr std::array<std::size_t, 4> first_lengths {1, 2, 3, 5};
        for (std::size_t idx = 0; idx < first_lengths.size(); ++idx)
        {
            const std::string first(first_lengths[idx], static_cast<char>('a' + idx));
            const std::string second(4, static_cast<char>('A' + idx));
            const std::string third(first_lengths[idx] + 1, static_cast<char>('0' + idx));

            LOG_INFO(logger, "M[{}|{}|{}]", first, second, third);
            expected += std::format("INFO: M[{}|{}|{}]\n", first, second, third);
            REQUIRE(logger.poll());

            logger.info("N[{}|{}|{}]", first, second, third);
            expected += std::format("INFO: N[{}|{}|{}]\n", first, second, third);
            REQUIRE(logger.poll());
        }
        logger.flush();
    }
    REQUIRE(buffer == expected);
}
