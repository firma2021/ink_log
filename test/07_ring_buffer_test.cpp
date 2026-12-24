#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <thread>
#include "../log.hpp"

TEST_CASE("MirroredMemoryMapping default constructible", "[mirror]")
{
    MirroredMemoryMapping m;
    REQUIRE(m.data() == nullptr);
    REQUIRE(m.capacity() == 0);
    REQUIRE(m.view_length() == 0);
    REQUIRE_FALSE(m.is_mirrored());
}

TEST_CASE("MirroredMemoryMapping allocate and capacity", "[mirror]")
{
    constexpr std::size_t requested = 64 * 1024;
    MirroredMemoryMapping m(requested);
    REQUIRE(m.data() != nullptr);
    REQUIRE(m.is_mirrored());
    REQUIRE(m.view_length() >= requested);
    REQUIRE(m.capacity() == m.view_length());
    REQUIRE(std::has_single_bit(m.view_length()));
}

TEST_CASE("MirroredMemoryMapping move constructible", "[mirror]")
{
    constexpr std::size_t requested = 64 * 1024;
    MirroredMemoryMapping m1(requested);
    auto* data = m1.data();
    const auto view_length = m1.view_length();

    MirroredMemoryMapping m2(std::move(m1));
    REQUIRE(m2.data() == data);
    REQUIRE(m2.view_length() == view_length);
    REQUIRE(m2.is_mirrored());
    REQUIRE(m1.data() == nullptr);
    REQUIRE(m1.view_length() == 0);
    REQUIRE_FALSE(m1.is_mirrored());
}

TEST_CASE("MirroredMemoryMapping move assignable and self-move safe", "[mirror]")
{
    constexpr std::size_t requested = 64 * 1024;
    MirroredMemoryMapping m1(requested);
    auto* p1 = m1.data();
    MirroredMemoryMapping m2(64);
    REQUIRE(m2.data() != nullptr);

    m2 = std::move(m1);
    REQUIRE(m2.data() == p1);
    REQUIRE(m2.view_length() >= requested);
    REQUIRE(m2.is_mirrored());
    REQUIRE(m1.data() == nullptr);
    REQUIRE_FALSE(m1.is_mirrored());

    auto* p2 = m2.data();
    auto& self = m2;
    m2 = std::move(self);
    REQUIRE(m2.data() == p2);
    REQUIRE(m2.is_mirrored());
}

TEST_CASE("MirroredMemoryMapping data is writable", "[mirror]")
{
    MirroredMemoryMapping m(64 * 1024);
    const auto view_length = m.view_length();
    auto* ptr = m.data();
    REQUIRE(ptr != nullptr);
    std::memset(ptr, 0xAB, view_length);
    for (std::size_t i = 0; i < view_length; ++i)
    {
        REQUIRE(ptr[i] == std::byte {0xAB});
    }
}

TEST_CASE("MirroredMemoryMapping bidirectional aliases first/mid/last bytes", "[mirror][alias]")
{
    for (const std::size_t requested : {std::size_t {64}, std::size_t {4096}, std::size_t {64 * 1024}})
    {
        CAPTURE(requested);
        MirroredMemoryMapping m(requested);
        REQUIRE(m.data() != nullptr);
        REQUIRE(m.is_mirrored());
        const auto view_length = m.view_length();
        REQUIRE(view_length >= requested);
        REQUIRE(std::has_single_bit(view_length));
        auto* base = m.data();
        auto* mirror = base + view_length;
        const std::array<std::size_t, 3> offsets {0, view_length / 2, view_length - 1};

        for (std::size_t i = 0; i < offsets.size(); ++i)
        {
            base[offsets[i]] = static_cast<std::byte>(0x10 + i);
        }
        for (std::size_t i = 0; i < offsets.size(); ++i)
        {
            REQUIRE(mirror[offsets[i]] == static_cast<std::byte>(0x10 + i));
        }
        for (std::size_t i = 0; i < offsets.size(); ++i)
        {
            mirror[offsets[i]] = static_cast<std::byte>(0x80 + i);
        }
        for (std::size_t i = 0; i < offsets.size(); ++i)
        {
            REQUIRE(base[offsets[i]] == static_cast<std::byte>(0x80 + i));
        }
    }
}

// ===== SpscRingBuffer Tests =====

TEST_CASE("SpscRingBuffer default construction", "[ring_buffer]")
{
    SpscRingBuffer rb;
    REQUIRE(rb.capacity() == 256 * 1024);
    REQUIRE(rb.view_length() >= rb.capacity());
    REQUIRE(rb.is_mirrored());
}

TEST_CASE("SpscRingBuffer custom capacity", "[ring_buffer]")
{
    SpscRingBuffer rb(64 * 1024);
    REQUIRE(rb.capacity() == 64 * 1024);
    REQUIRE(rb.view_length() >= rb.capacity());
    REQUIRE(rb.is_mirrored());
}

TEST_CASE("SpscRingBuffer write and read single item", "[ring_buffer]")
{
    SpscRingBuffer rb(64 * 1024);
    auto span = rb.write_span(sizeof(int));
    REQUIRE_FALSE(span.empty());
    REQUIRE(span.size() >= sizeof(int));

    int val = 42;
    std::memcpy(span.data(), &val, sizeof(val));
    rb.commit(sizeof(val));

    auto rspan = rb.read_span();
    REQUIRE_FALSE(rspan.empty());

    int read_val = 0;
    std::memcpy(&read_val, rspan.data(), sizeof(read_val));
    REQUIRE(read_val == 42);

    rb.consume(sizeof(read_val));
    rb.commit_read();
}

TEST_CASE("SpscRingBuffer write_span returns empty when full", "[ring_buffer]")
{
    SpscRingBuffer rb(1024);
    auto span = rb.write_span(0);
    REQUIRE_FALSE(span.empty());
    REQUIRE(span.size() == rb.capacity());
    rb.commit(span.size());
    rb.commit_read();

    REQUIRE(rb.write_span_spec(1).empty());
    REQUIRE(rb.write_span(1).empty());
    REQUIRE(rb.write_span(rb.capacity() + 1).empty());
}

TEST_CASE("SpscRingBuffer read_span returns empty when empty", "[ring_buffer]")
{
    SpscRingBuffer rb(64 * 1024);
    auto span = rb.read_span();
    REQUIRE(span.empty());
}

TEST_CASE("SpscRingBuffer buffer_end is first-view end base+M", "[ring_buffer][layout]")
{
    SpscRingBuffer rb(64 * 1024);
    auto* base = rb.buffer_end() - rb.view_length();
    REQUIRE(rb.buffer_end() == base + rb.view_length());
    REQUIRE(rb.view_length() >= rb.capacity());
    REQUIRE(rb.normalize_position(rb.buffer_end()) == base);
    REQUIRE(rb.normalize_position(rb.buffer_end() + 17) == base + 17);
    REQUIRE(rb.normalize_position(base + 3) == base + 3);
}

TEST_CASE("SpscRingBuffer logical capacity matrix, full rejection and recovery",
          "[ring_buffer][capacity][layout]")
{
    bool saw_m_equal_q = false;
    bool saw_m_greater_q = false;
    for (const std::size_t q :
         {std::size_t {64},
          std::size_t {1024},
          std::size_t {2048},
          std::size_t {4096},
          std::size_t {16 * 1024},
          std::size_t {64 * 1024},
          std::size_t {256 * 1024}})
    {
        CAPTURE(q);
        SpscRingBuffer rb(q);
        REQUIRE(rb.is_mirrored());
        REQUIRE(rb.capacity() == q);
        const auto m = rb.view_length();
        REQUIRE(std::has_single_bit(m));
        REQUIRE(m >= q);
        if (m == q) { saw_m_equal_q = true; }
        if (m > q) { saw_m_greater_q = true; }

        auto write = rb.write_span(q);
        REQUIRE_FALSE(write.empty());
        REQUIRE(write.size() >= q);
        for (std::size_t i = 0; i < q; ++i)
        {
            write.data()[i] = static_cast<std::byte>((i * 37 + 11) & 0xFF);
        }
        rb.commit(q);

        REQUIRE(rb.write_span(1).empty());
        REQUIRE(rb.write_span_spec(1).empty());
        REQUIRE(rb.write_span(q + 1).empty());

        auto read = rb.read_span();
        REQUIRE(read.size() == q);
        for (std::size_t i = 0; i < q; ++i)
        {
            REQUIRE(read.data()[i] == static_cast<std::byte>((i * 37 + 11) & 0xFF));
        }
        rb.consume(1);
        rb.commit_read();
        auto released = rb.write_span(1);
        REQUIRE(released.size() >= 1);
        REQUIRE(rb.read_span().size() == q - 1);
        rb.consume(q - 1);
        rb.commit_read();
        REQUIRE(rb.read_span().empty());
    }
    REQUIRE(saw_m_equal_q);
    REQUIRE(saw_m_greater_q);

    SpscRingBuffer rounded(3000);
    REQUIRE(rounded.capacity() == 4096);
    REQUIRE(rounded.is_mirrored());

    REQUIRE_THROWS_AS(SpscRingBuffer(std::size_t {0}), std::invalid_argument);
    REQUIRE_THROWS_AS(SpscRingBuffer(std::numeric_limits<std::size_t>::max()), std::length_error);
    REQUIRE_THROWS_AS(SpscRingBuffer(std::numeric_limits<std::size_t>::max() / 2),
                      std::length_error);
}

TEST_CASE("SpscRingBuffer produce-consume cycle", "[ring_buffer]")
{
    SpscRingBuffer rb(64 * 1024);

    for (int round = 0; round < 100; ++round)
    {
        auto ws = rb.write_span(sizeof(int));
        REQUIRE_FALSE(ws.empty());
        int val = round;
        std::memcpy(ws.data(), &val, sizeof(val));
        rb.commit(sizeof(val));

        auto rs = rb.read_span();
        REQUIRE_FALSE(rs.empty());
        int read_val = 0;
        std::memcpy(&read_val, rs.data(), sizeof(read_val));
        REQUIRE(read_val == round);
        rb.consume(sizeof(read_val));
        rb.commit_read();
    }
}

TEST_CASE("SpscRingBuffer multi-produce single consume", "[ring_buffer]")
{
    SpscRingBuffer rb(64 * 1024);

    for (int i = 0; i < 10; ++i)
    {
        auto ws = rb.write_span(sizeof(int));
        REQUIRE_FALSE(ws.empty());
        std::memcpy(ws.data(), &i, sizeof(i));
        rb.commit(sizeof(i));
    }

    auto rs = rb.read_span();
    int count = 0;
    auto* pos = rs.data();
    while (pos + sizeof(int) <= rs.data() + rs.size() && count < 10)
    {
        int val = 0;
        std::memcpy(&val, pos, sizeof(val));
        REQUIRE(val == count);
        pos += sizeof(val);
        ++count;
    }
    REQUIRE(count == 10);
    rb.consume(static_cast<std::size_t>(pos - rs.data()));
    rb.commit_read();
}

TEST_CASE("SpscRingBuffer SPSC concurrent test", "[ring_buffer]")
{
    SpscRingBuffer rb(256 * 1024);
    constexpr int N = 10000;
    std::atomic<int> produced {0};
    std::atomic<int> consumed {0};
    std::atomic<bool> done {false};

    std::thread producer(
        [&]()
        {
            for (int i = 0; i < N; ++i)
            {
                auto ws = rb.write_span_spec(sizeof(int));
                if (ws.empty()) { ws = rb.write_span(sizeof(int)); }
                if (ws.empty())
                {
                    --i;
                    continue;
                }
                std::memcpy(ws.data(), &i, sizeof(i));
                rb.commit(sizeof(i));
                produced.fetch_add(1, std::memory_order_relaxed);
            }
        });

    std::thread consumer(
        [&]()
        {
            while (true)
            {
                auto rs = rb.read_span();
                if (rs.empty())
                {
                    rb.commit_read();
                    if (done.load() && produced.load() == consumed.load()) { break; }
                    continue;
                }
                auto* pos = rs.data();
                auto* end = rs.data() + rs.size();
                int count = 0;
                while (pos + sizeof(int) <= end)
                {
                    int val = 0;
                    std::memcpy(&val, pos, sizeof(val));
                    if (val != consumed.load() + count)
                    {
                        std::abort();
                    }
                    pos += sizeof(int);
                    ++count;
                }
                if (count > 0)
                {
                    rb.consume(static_cast<std::size_t>(pos - rs.data()));
                    consumed.fetch_add(count, std::memory_order_relaxed);
                }
                rb.commit_read();
            }
        });

    producer.join();
    done.store(true);
    consumer.join();
    REQUIRE(produced.load() == N);
    REQUIRE(consumed.load() == N);
}
