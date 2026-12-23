#include <catch2/catch_test_macros.hpp>
#include <thread>
#include "../log.hpp"

TEST_CASE("MirroredMemoryMapping default constructible", "[mirror]")
{
    MirroredMemoryMapping m;
    REQUIRE(m.data() == nullptr);
    REQUIRE(m.capacity() == 0);
}

TEST_CASE("MirroredMemoryMapping allocate and capacity", "[mirror]")
{
    constexpr std::size_t cap = 64 * 1024; // 64 KiB
    MirroredMemoryMapping m(cap);
    REQUIRE(m.data() != nullptr);
    REQUIRE(m.capacity() == cap);
}

TEST_CASE("MirroredMemoryMapping move constructible", "[mirror]")
{
    constexpr std::size_t cap = 64 * 1024;
    MirroredMemoryMapping m1(cap);
    auto* data = m1.data();
    auto capacity = m1.capacity();

    MirroredMemoryMapping m2(std::move(m1));
    REQUIRE(m2.data() == data);
    REQUIRE(m2.capacity() == capacity);
    REQUIRE(m1.data() == nullptr);
}

TEST_CASE("MirroredMemoryMapping move assignable", "[mirror]")
{
    constexpr std::size_t cap = 64 * 1024;
    MirroredMemoryMapping m1(cap);
    MirroredMemoryMapping m2;

    m2 = std::move(m1);
    REQUIRE(m2.data() != nullptr);
    REQUIRE(m2.capacity() == cap);
    REQUIRE(m1.data() == nullptr);
}

TEST_CASE("MirroredMemoryMapping data is writable", "[mirror]")
{
    constexpr std::size_t cap = 64 * 1024;
    MirroredMemoryMapping m(cap);
    auto* ptr = m.data();
    // Write a pattern
    std::memset(ptr, 0xAB, cap);
    // Verify
    for (std::size_t i = 0; i < cap; ++i)
    {
        REQUIRE(ptr[i] == std::byte{0xAB});
    }
}

TEST_CASE("MirroredMemoryMapping mirror region reflects writes", "[mirror]")
{
    constexpr std::size_t cap = 64 * 1024;
    MirroredMemoryMapping m(cap);
    REQUIRE(m.data() != nullptr);
    REQUIRE(m.capacity() == cap);

    auto* base = m.data();
    base[0] = std::byte{0x42};
    base[cap - 1] = std::byte{0x43};
    REQUIRE(base[0] == std::byte{0x42});
    REQUIRE(base[cap - 1] == std::byte{0x43});

    // 只有镜像映射才允许访问第二段虚拟地址；非镜像映射在 capacity 后不是合法内存。
    if (m.is_mirrored())
    {
        REQUIRE(base[cap] == base[0]);
        REQUIRE(base[2 * cap - 1] == base[cap - 1]);
        base[cap + 7] = std::byte{0x44};
        REQUIRE(base[7] == std::byte{0x44});
    }
}

// ===== SpscRingBuffer Tests =====

TEST_CASE("SpscRingBuffer default construction", "[ring_buffer]")
{
    SpscRingBuffer rb;
    REQUIRE(rb.capacity() > 0);
}

TEST_CASE("SpscRingBuffer custom capacity", "[ring_buffer]")
{
    SpscRingBuffer rb(64 * 1024);
    REQUIRE(rb.capacity() == 64 * 1024);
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

    int read_val;
    std::memcpy(&read_val, rspan.data(), sizeof(read_val));
    REQUIRE(read_val == 42);

    rb.consume(sizeof(read_val));
}

TEST_CASE("SpscRingBuffer write_span returns empty when full", "[ring_buffer]")
{
    SpscRingBuffer rb(1024); // Small buffer
    // Fill the buffer
    auto span = rb.write_span(0);
    REQUIRE_FALSE(span.empty());
    rb.commit(span.size());
    rb.commit_read(); // 强制提交

    // Next write should fail (speculative)
    auto span2 = rb.write_span_spec(1);
    // After commit, speculative may show 0 available until read position updates
    // At least one of spec/exact should return empty
    auto span3 = rb.write_span(1);
    REQUIRE(span3.empty());
}

TEST_CASE("SpscRingBuffer read_span returns empty when empty", "[ring_buffer]")
{
    SpscRingBuffer rb(64 * 1024);
    auto span = rb.read_span();
    REQUIRE(span.empty());
}

TEST_CASE("SpscRingBuffer buffer_end is valid", "[ring_buffer]")
{
    SpscRingBuffer rb(64 * 1024);
    REQUIRE(rb.buffer_end() == rb.read_span().data() + rb.capacity());
    // Or more precisely:
    REQUIRE(rb.buffer_end() > rb.read_span().data());
}

TEST_CASE("SpscRingBuffer produce-consume cycle", "[ring_buffer]")
{
    SpscRingBuffer rb(64 * 1024);

    for (int round = 0; round < 100; ++round)
    {
        // Write
        auto ws = rb.write_span(sizeof(int));
        REQUIRE_FALSE(ws.empty());
        int val = round;
        std::memcpy(ws.data(), &val, sizeof(val));
        rb.commit(sizeof(val));

        // Read
        auto rs = rb.read_span();
        REQUIRE_FALSE(rs.empty());
        int read_val;
        std::memcpy(&read_val, rs.data(), sizeof(read_val));
        REQUIRE(read_val == round);
        rb.consume(sizeof(read_val));
        rb.commit_read(); // 强制提交读取，确保下次 read_span 不含已消费数据
    }
}

TEST_CASE("SpscRingBuffer multi-produce single consume", "[ring_buffer]")
{
    SpscRingBuffer rb(64 * 1024);

    // Write multiple items
    for (int i = 0; i < 10; ++i)
    {
        auto ws = rb.write_span(sizeof(int));
        REQUIRE_FALSE(ws.empty());
        std::memcpy(ws.data(), &i, sizeof(i));
        rb.commit(sizeof(i));
    }

    // Read all
    auto rs = rb.read_span();
    int count = 0;
    auto* pos = rs.data();
    while (pos + sizeof(int) <= rs.data() + rs.size() && count < 10)
    {
        int val;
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
    std::atomic<int> produced{0};
    std::atomic<int> consumed{0};
    std::atomic<bool> done{false};

    // Producer thread
    std::thread producer([&]() {
        for (int i = 0; i < N; ++i)
        {
            auto ws = rb.write_span_spec(sizeof(int));
            if (ws.empty())
                ws = rb.write_span(sizeof(int));
            if (ws.empty())
            {
                // Busy wait
                --i;
                continue;
            }
            std::memcpy(ws.data(), &i, sizeof(i));
            rb.commit(sizeof(i));
            produced.fetch_add(1, std::memory_order_relaxed);
        }
    });

    // Consumer thread
    std::thread consumer([&]() {
        while (true)
        {
            auto rs = rb.read_span();
            if (rs.empty())
            {
                rb.commit_read(); // 强制提交，让 producer 有空间写入
                if (done.load() && produced.load() == consumed.load())
                    break;
                continue;
            }
            auto* pos = rs.data();
            auto* end = rs.data() + rs.size();
            if (end > rb.buffer_end()) end = rb.buffer_end();
            int count = 0;
            while (pos + sizeof(int) <= end)
            {
                pos += sizeof(int);
                ++count;
            }
            if (count > 0)
            {
                rb.consume(static_cast<std::size_t>(pos - rs.data()));
                consumed.fetch_add(count, std::memory_order_relaxed);
            }
            rb.commit_read(); // 定期强制提交
        }
    });

    producer.join();
    done.store(true);
    consumer.join();
    REQUIRE(produced.load() == N);
    REQUIRE(consumed.load() == N);
}
