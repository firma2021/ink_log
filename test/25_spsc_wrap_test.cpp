#include "../log.hpp"
#include "test_sinks.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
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
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef INK_LOG_MIRRORED_MAPPING_TEST_HOOKS
struct MappingHookGuard
{
    ~MappingHookGuard()
    {
        ink_log_mapping_test_hook::clear_failure();
        ink_log_mapping_test_hook::clear_granularity_override();
    }
};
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


struct ThrowArg
{
    std::string payload;
    bool track_dtor = false;

    explicit ThrowArg(std::string payload_)
        : payload(std::move(payload_)), track_dtor(true)
    {}

    ThrowArg(const ThrowArg& other)
        : payload(other.payload), track_dtor(false)
    {}

    ThrowArg(ThrowArg&& other) noexcept
        : payload(std::move(other.payload)),
          track_dtor(std::exchange(other.track_dtor, false))
    {}

    ThrowArg& operator=(const ThrowArg& other)
    {
        if (this != &other)
        {
            payload = other.payload;
            track_dtor = false;
        }
        return *this;
    }

    ThrowArg& operator=(ThrowArg&& other) noexcept
    {
        if (this != &other)
        {
            payload = std::move(other.payload);
            track_dtor = std::exchange(other.track_dtor, false);
        }
        return *this;
    }

    ~ThrowArg()
    {
        if (track_dtor) { destroyed.fetch_add(1, std::memory_order_relaxed); }
    }

    inline static std::atomic<std::size_t> destroyed {0};
};

template <>
struct std::formatter<ThrowArg>
{
    constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }

    auto format(const ThrowArg&, std::format_context&) const -> std::format_context::iterator
    {
        throw std::runtime_error {"mirror boundary formatter boom"};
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
    REQUIRE(rb.is_mirrored());
    REQUIRE(std::has_single_bit(rb.view_length()));
    REQUIRE(rb.view_length() >= rb.capacity());
}

// Advance absolute write/read positions by bytes using batches of at most Q.
// Used to reach a real M boundary without ever exceeding logical capacity Q.
void advance_empty(SpscRingBuffer& rb, std::size_t bytes)
{
    while (bytes > 0)
    {
        const std::size_t chunk = std::min(bytes, rb.capacity());
        auto write = rb.write_span(chunk);
        REQUIRE_FALSE(write.empty());
        REQUIRE(write.size() >= chunk);
        std::memset(write.data(), 0x5A, chunk);
        rb.commit(chunk);

        auto read = rb.read_span();
        REQUIRE_FALSE(read.empty());
        REQUIRE(read.size() >= chunk);
        rb.consume(chunk);
        rb.commit_read();
        bytes -= chunk;
    }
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

TEST_CASE("SPSC mapping is always a real dual-view mirror", "[spsc][mapping]")
{
    for (const std::size_t q : {std::size_t {64}, std::size_t {4096}, std::size_t {64 * 1024}})
    {
        CAPTURE(q);
        MirroredMemoryMapping mapping(q);
        REQUIRE(mapping.data() != nullptr);
        REQUIRE(mapping.is_mirrored());
        REQUIRE(mapping.view_length() >= q);
        REQUIRE(mapping.capacity() == mapping.view_length());
        REQUIRE(std::has_single_bit(mapping.view_length()));

        SpscRingBuffer rb(q);
        REQUIRE(rb.capacity() == q);
        REQUIRE(rb.view_length() >= q);
        REQUIRE(rb.is_mirrored());
    }
}

TEST_CASE("the two views are distinct virtual ranges backed by the same bytes",
          "[spsc][mapping][alias]")
{
    SpscRingBuffer rb(4096);
    require_mode(rb);
    auto* base = rb.buffer_end() - rb.view_length();
    const auto m = rb.view_length();
    const std::array<std::size_t, 3> offsets {0, m / 2, m - 1};

    for (std::size_t i = 0; i < offsets.size(); ++i)
    {
        base[offsets[i]] = static_cast<std::byte>(0x20 + i);
    }
    for (std::size_t i = 0; i < offsets.size(); ++i)
    {
        REQUIRE(base[m + offsets[i]] == static_cast<std::byte>(0x20 + i));
    }
    for (std::size_t i = 0; i < offsets.size(); ++i)
    {
        base[m + offsets[i]] = static_cast<std::byte>(0x60 + i);
    }
    for (std::size_t i = 0; i < offsets.size(); ++i)
    {
        REQUIRE(base[offsets[i]] == static_cast<std::byte>(0x60 + i));
    }
}

TEST_CASE("independent mappings are distinct backing stores", "[spsc][mapping][alias]")
{
    MirroredMemoryMapping first(4096);
    MirroredMemoryMapping second(4096);
    REQUIRE(first.is_mirrored());
    REQUIRE(second.is_mirrored());
    REQUIRE(first.data() != second.data());
    first.data()[0] = std::byte {0x11};
    second.data()[0] = std::byte {0x22};
    REQUIRE(first.data()[0] == std::byte {0x11});
    REQUIRE(second.data()[0] == std::byte {0x22});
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
    REQUIRE_FALSE(exact.empty());
    REQUIRE(exact.size() >= 64);
}

TEST_CASE("wrap allows an exact tail fit without any skip marker", "[spsc][wrap]")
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

TEST_CASE("full frames cross the real mirror boundary and normalize the next position",
          "[spsc][wrap][alias][boundary]")
{
    for (const std::size_t q : {std::size_t {64},
                                 std::size_t {1024},
                                 std::size_t {2048},
                                 std::size_t {4096},
                                 std::size_t {16 * 1024}})
    {
        CAPTURE(q);
        SpscRingBuffer rb(q);
        require_mode(rb);
        const auto m = rb.view_length();
        REQUIRE(m >= q);
        const std::size_t frame_size = std::min<std::size_t>(q, 128);
        REQUIRE(m >= frame_size);
        auto* base = rb.buffer_end() - m;
        const std::size_t start_position = m - frame_size / 2;
        advance_empty(rb, start_position);

        auto write = rb.write_span(frame_size);
        REQUIRE_FALSE(write.empty());
        REQUIRE(write.size() >= frame_size);
        REQUIRE(write.data() == base + start_position);
        REQUIRE(write.data() < rb.buffer_end());
        REQUIRE(write.data() + frame_size > rb.buffer_end());

        std::vector<std::byte> pattern(frame_size);
        for (std::size_t i = 0; i < frame_size; ++i)
        {
            pattern[i] = static_cast<std::byte>((i * 13 + 29) & 0xFF);
        }
        std::memcpy(write.data(), pattern.data(), frame_size);
        rb.commit(frame_size);

        auto read = rb.read_span();
        REQUIRE_FALSE(read.empty());
        REQUIRE(read.size() >= frame_size);
        REQUIRE(read.data() == write.data());
        REQUIRE(std::memcmp(read.data(), pattern.data(), frame_size) == 0);
        const auto next_pos_from_consumer = read.data() + frame_size;
        const auto normalized = rb.normalize_position(next_pos_from_consumer);
        REQUIRE(normalized == base + (frame_size / 2));

        rb.consume(frame_size);
        rb.commit_read();
        REQUIRE(rb.read_span().empty());

        auto next_write = rb.write_span(16);
        REQUIRE_FALSE(next_write.empty());
        REQUIRE(next_write.size() >= 16);
        REQUIRE(next_write.data() == normalized);
        REQUIRE(next_write.data() == base + (frame_size / 2));
        REQUIRE(next_write.data() < rb.buffer_end());
        std::array<std::byte, 16> next_pattern {};
        for (std::size_t i = 0; i < next_pattern.size(); ++i)
        {
            next_pattern[i] = static_cast<std::byte>((i * 5 + 1) & 0xFF);
        }
        std::memcpy(next_write.data(), next_pattern.data(), next_pattern.size());
        rb.commit(next_pattern.size());
        auto next_read = rb.read_span();
        REQUIRE_FALSE(next_read.empty());
        REQUIRE(next_read.size() >= next_pattern.size());
        REQUIRE(next_read.data() == normalized);
        REQUIRE(std::memcmp(next_read.data(), next_pattern.data(), next_pattern.size()) == 0);
        rb.consume(next_pattern.size());
        rb.commit_read();
        REQUIRE(rb.read_span().empty());
    }
}

TEST_CASE("logical capacity Q stays bounded near the real mirror boundary",
          "[spsc][wrap][capacity][boundary]")
{
    for (const std::size_t q : {std::size_t {64},
                                 std::size_t {1024},
                                 std::size_t {2048},
                                 std::size_t {4096},
                                 std::size_t {16 * 1024},
                                 std::size_t {64 * 1024}})
    {
        CAPTURE(q);
        SpscRingBuffer rb(q);
        require_mode(rb);
        const auto m = rb.view_length();
        REQUIRE(m >= q);
        // Move absolute positions through many sub-Q batches up to the M boundary,
        // never requesting M-1 in a single span.
        advance_empty(rb, m - q);
        require_mode(rb);

        auto filled = rb.write_span(q);
        REQUIRE_FALSE(filled.empty());
        REQUIRE(filled.size() >= q);
        for (std::size_t i = 0; i < q; ++i)
        {
            filled.data()[i] = static_cast<std::byte>((i * 17 + 5) & 0xFF);
        }
        rb.commit(q);

        REQUIRE(rb.write_span(1).empty());
        REQUIRE(rb.write_span_spec(1).empty());
        REQUIRE(rb.write_span(q + 1).empty());

        auto read = rb.read_span();
        REQUIRE(read.size() == q);
        REQUIRE(std::memcmp(read.data(), filled.data(), q) == 0);
        rb.consume(1);
        rb.commit_read();
        auto released = rb.write_span(1);
        REQUIRE_FALSE(released.empty());
        REQUIRE(released.size() >= 1);
        REQUIRE(rb.read_span().size() == q - 1);

        rb.consume(q - 1);
        rb.commit_read();
        REQUIRE(rb.read_span().empty());
        require_mode(rb);
    }
}

TEST_CASE("wrap after consuming head space handles full-capacity frame",
          "[spsc][wrap][boundary]")
{
    constexpr std::size_t cap = 4096;
    SpscRingBuffer rb(cap);
    require_mode(rb);
    auto* base = rb.buffer_end() - rb.view_length();
    advance_empty(rb, cap - 16);

    std::array<std::byte, cap> pattern {};
    for (std::size_t i = 0; i < pattern.size(); ++i)
    {
        pattern[i] = static_cast<std::byte>((i * 13 + 17) & 0xFF);
    }

    auto write = rb.write_span(cap);
    REQUIRE_FALSE(write.empty());
    REQUIRE(write.size() >= cap);
    REQUIRE(write.data() == base + (cap - 16));
    std::memcpy(write.data(), pattern.data(), pattern.size());
    rb.commit(pattern.size());

    auto data = rb.read_span();
    REQUIRE(data.size() == cap);
    REQUIRE(data.data() == write.data());
    REQUIRE(std::memcmp(data.data(), pattern.data(), pattern.size()) == 0);
    rb.consume(pattern.size());
    rb.commit_read();
    REQUIRE(rb.read_span().empty());
}

TEST_CASE("frame at tail becomes a continuous mirrored span instead of stopping",
          "[spsc][wrap][boundary]")
{
    constexpr std::size_t cap = 4096;
    SpscRingBuffer rb(cap);
    require_mode(rb);
    auto* base = rb.buffer_end() - rb.view_length();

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

    auto write = rb.write_span(64);
    REQUIRE_FALSE(write.empty());
    REQUIRE(write.size() >= 64);
    REQUIRE(write.data() == base + 4080);
    REQUIRE(write.data() + 64 > rb.buffer_end());
    std::memcpy(write.data(), pattern.data(), pattern.size());
    rb.commit(pattern.size());

    auto all = rb.read_span();
    REQUIRE(all.size() == cap);
    REQUIRE(all.data() == base + 48);
    REQUIRE(std::memcmp(all.data() + 4032, pattern.data(), pattern.size()) == 0);
    rb.consume(all.size());
    rb.commit_read();
    REQUIRE(rb.read_span().empty());
}

TEST_CASE("write_span rejects a frame larger than logical capacity without side effects",
          "[spsc][wrap][boundary]")
{
    SpscRingBuffer rb(4096);
    REQUIRE(rb.is_mirrored());
    REQUIRE(rb.capacity() == 4096);
    REQUIRE(rb.view_length() >= 4096);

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
    REQUIRE(rounded.view_length() >= 4096);
    REQUIRE(rounded.is_mirrored());
}

#if defined(INK_LOG_MIRRORED_MAPPING_TEST_HOOKS) && defined(__linux__)
TEST_CASE("Linux test-only layout override reproduces 16KiB/64KiB mirror spacing",
          "[spsc][layout][hook]")
{
    MappingHookGuard guard;
    for (const std::size_t spacing : {std::size_t {16 * 1024}, std::size_t {64 * 1024}})
    {
        CAPTURE(spacing);
        ink_log_mapping_test_hook::set_granularity_override(spacing);
        SpscRingBuffer rb(4096);
        REQUIRE(rb.capacity() == 4096);
        REQUIRE(rb.view_length() == spacing);
        REQUIRE(rb.is_mirrored());
        auto* base = rb.buffer_end() - rb.view_length();
        advance_empty(rb, spacing - 32);
        auto write = rb.write_span(64);
        REQUIRE_FALSE(write.empty());
        REQUIRE(write.data() == base + spacing - 32);
        REQUIRE(write.data() + 64 > rb.buffer_end());
        std::memset(write.data(), 0x7B, 64);
        rb.commit(64);
        auto read = rb.read_span();
        REQUIRE(read.size() >= 64);
        REQUIRE(read.data()[0] == std::byte {0x7B});
        REQUIRE(read.data()[63] == std::byte {0x7B});
        rb.consume(64);
        rb.commit_read();
        rb.consume(0);
        ink_log_mapping_test_hook::clear_granularity_override();
    }

    ink_log_mapping_test_hook::set_granularity_override(3);
    REQUIRE_THROWS_AS(SpscRingBuffer(4096), std::runtime_error);
    ink_log_mapping_test_hook::clear_granularity_override();
    SpscRingBuffer ok(4096);
    REQUIRE(ok.is_mirrored());
}
#endif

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
    }
    REQUIRE(buffer == expected);
}

TEST_CASE("ManualPump destruction drains a frame near the mirror boundary",
          "[spsc][wrap][flush]")
{
    std::string buffer;
    bool crossed_boundary = false;
    {
        using Backend = ink_log::SharedBackend<SinkList<StringSink>>;
        using Logger = AsyncLogger<MinimalPattern, SinkList<StringSink>, "manual_dtor_wrap", 4096>;
        typename Backend::Core::BackendConfig config {.manual_pump = true};
        Backend backend {config, StringSink {buffer}};
        {
            Logger logger {backend.core()};
            auto* ctx = backend.core()->get_local_context(4096);
            REQUIRE(ctx->ring_buf.is_mirrored());
            const auto m = ctx->ring_buf.view_length();
            advance_empty(ctx->ring_buf, m - 32);

            LOG_INFO(logger, "DtorWrap");
            crossed_boundary = ctx->ring_buf.write_position_snapshot() > m;
        }
        REQUIRE(crossed_boundary);
    }
    REQUIRE(buffer == "INFO: DtorWrap\n");
}

TEST_CASE("Near-wrap frames are counted correctly by FlushEvery",
          "[spsc][wrap][flush_every]")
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

TEST_CASE("Nontrivial closure crossing real M boundary is destroyed exactly once and next frame starts normalized",
          "[spsc][wrap][nontrivial][boundary]")
{
    NontrivialArg::closure_destroyed.store(0, std::memory_order_relaxed);
    std::string buffer;
    std::string expected;
    {
        using Backend = ink_log::SharedBackend<SinkList<StringSink>>;
        using Logger =
            AsyncLogger<MinimalPattern, SinkList<StringSink>, "spsc_nontrivial_boundary", 4096>;
        typename Backend::Core::BackendConfig config {.manual_pump = true};
        Backend backend {config, StringSink {buffer}};
        Logger logger {backend.core()};
        auto* ctx = backend.core()->get_local_context(4096);
        REQUIRE(ctx->ring_buf.is_mirrored());
        const auto m = ctx->ring_buf.view_length();
        advance_empty(ctx->ring_buf, m - 32);

        const std::string payload1(128, 'Z');
        LOG_INFO(logger, "B{}", NontrivialArg {7, payload1});
        expected += std::format("INFO: BN7_{}\n", payload1);
        REQUIRE(ctx->ring_buf.write_position_snapshot() > m);
        while (logger.poll()) {}
        logger.flush();
        REQUIRE(NontrivialArg::closure_destroyed.load(std::memory_order_relaxed) == 1);

        const std::string payload2(16, 'Y');
        LOG_INFO(logger, "A{}", NontrivialArg {8, payload2});
        expected += std::format("INFO: AN8_{}\n", payload2);
        while (logger.poll()) {}
        logger.flush();
    }
    REQUIRE(buffer == expected);
    REQUIRE(NontrivialArg::closure_destroyed.load(std::memory_order_relaxed) == 2);
}


TEST_CASE("Formatter exception across real M boundary recovers and destroys closure once",
          "[spsc][wrap][exception][boundary]")
{
    ThrowArg::destroyed.store(0, std::memory_order_relaxed);
    std::string buffer;
    std::string errors;
    {
        using Backend = ink_log::SharedBackend<SinkList<StringSink>>;
        using Logger =
            AsyncLogger<MinimalPattern, SinkList<StringSink>, "spsc_exception_boundary", 4096>;
        typename Backend::Core::BackendConfig config {.manual_pump = true};
        Backend backend {config, StringSink {buffer}};
        Logger logger {backend.core()};
        logger.set_error_handler([&](std::string_view message) { errors.append(message); });
        auto* ctx = backend.core()->get_local_context(4096);
        REQUIRE(ctx->ring_buf.is_mirrored());
        const auto m = ctx->ring_buf.view_length();
        advance_empty(ctx->ring_buf, m - 32);

        LOG_INFO(logger, "bad {}", ThrowArg {std::string(128, 'E')});
        REQUIRE(ctx->ring_buf.write_position_snapshot() > m);
        while (logger.poll()) {}
        logger.flush();
        REQUIRE(errors.find("mirror boundary formatter boom") != std::string::npos);
        REQUIRE(ThrowArg::destroyed.load(std::memory_order_relaxed) == 1);
        REQUIRE(buffer.empty());

        LOG_INFO(logger, "recovered");
        while (logger.poll()) {}
        logger.flush();
    }
    REQUIRE(ThrowArg::destroyed.load(std::memory_order_relaxed) == 1);
    REQUIRE(buffer == "INFO: recovered\n");
    REQUIRE(errors.find("mirror boundary formatter boom") != std::string::npos);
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
