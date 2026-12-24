// Independent native SPSC mirrored-mapping probe.
// Includes only production memory.hpp (no log.hpp / Catch2 / chrono tzdb
// capability guard) so mapping validation is independent of std::format/tzdb.
#include "../../src/memory.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>

namespace
{
int g_failures = 0;

void check(bool condition, const char* label)
{
    if (!condition)
    {
        std::printf("MAPPING_PROBE_FAIL: %s\n", label);
        ++g_failures;
    }
}

const char* cpu_arch() noexcept
{
#if defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#else
    return "unknown";
#endif
}

void advance_empty_batches(SpscRingBuffer& rb, std::size_t bytes)
{
    while (bytes > 0)
    {
        const std::size_t chunk = std::min(bytes, rb.capacity());
        auto write = rb.write_span(chunk);
        if (write.size() < chunk)
        {
            check(false, "advance write_span batching failed");
            return;
        }
        std::memset(write.data(), 0x5A, chunk);
        rb.commit(chunk);
        auto read = rb.read_span();
        if (read.size() < chunk)
        {
            check(false, "advance read_span batching failed");
            return;
        }
        rb.consume(chunk);
        rb.commit_read();
        bytes -= chunk;
    }
    check(rb.read_span().empty(), "advance_empty_batches leaves queue empty");
}
} // namespace

int main()
{
    const auto page_size = MirroredMemoryMapping::system_page_size();
    const auto granularity = MirroredMemoryMapping::mapping_granularity();
    std::printf("MAPPING_PROBE ENV platform=%s cpu=%s page_size=%zu granularity=%zu\n",
                ink_log_mapping_detail::platform_name(),
                cpu_arch(),
                page_size,
                granularity);

    for (const std::size_t q : {std::size_t {64},
                                 std::size_t {4096},
                                 std::size_t {65536},
                                 std::size_t {262144}})
    {
        SpscRingBuffer rb(q);
        const auto m = rb.view_length();
        const bool mirrored = rb.is_mirrored();
        auto* base = rb.buffer_end() - m;
        auto* mirror = base + m;

        bool alias_ok = mirrored && rb.capacity() == q && m >= q &&
                        ink_log_mapping_detail::is_power_of_two(m);
        if (alias_ok)
        {
            base[0] = std::byte {0x11};
            base[m / 2] = std::byte {0x22};
            base[m - 1] = std::byte {0x33};
            alias_ok = alias_ok && mirror[0] == std::byte {0x11} &&
                       mirror[m / 2] == std::byte {0x22} &&
                       mirror[m - 1] == std::byte {0x33};
            mirror[0] = std::byte {0x44};
            mirror[m / 2] = std::byte {0x55};
            mirror[m - 1] = std::byte {0x66};
            alias_ok = alias_ok && base[0] == std::byte {0x44} &&
                       base[m / 2] == std::byte {0x55} &&
                       base[m - 1] == std::byte {0x66};
        }
        check(alias_ok, "bidirectional alias check");

        bool cross_tail_ok = false;
        if (alias_ok)
        {
            const std::size_t frame_size = std::min<std::size_t>(q, 64);
            const std::size_t start = m - frame_size / 2;
            advance_empty_batches(rb, start);
            auto write = rb.write_span(frame_size);
            if (write.size() >= frame_size && write.data() == base + start &&
                write.data() < rb.buffer_end() && write.data() + frame_size > rb.buffer_end())
            {
                std::array<std::byte, 64> pattern {};
                for (std::size_t i = 0; i < frame_size; ++i)
                {
                    pattern[i] = static_cast<std::byte>((i * 29 + 7) & 0xFF);
                }
                std::memcpy(write.data(), pattern.data(), frame_size);
                rb.commit(frame_size);
                auto read = rb.read_span();
                if (read.size() >= frame_size && read.data() == write.data() &&
                    std::memcmp(read.data(), pattern.data(), frame_size) == 0)
                {
                    const auto normalized = rb.normalize_position(read.data() + frame_size);
                    rb.consume(frame_size);
                    rb.commit_read();
                    auto next_write = rb.write_span(16);
                    cross_tail_ok = normalized == base + frame_size / 2 &&
                                    next_write.size() >= 16 && next_write.data() == normalized &&
                                    rb.read_span().empty();
                }
            }
        }
        check(cross_tail_ok, "cross-tail contiguous write/read and normalized next frame");

        std::printf("MAPPING_PROBE INFO Q=%zu M=%zu is_mirrored=%d alias_ok=%d cross_tail_ok=%d\n",
                    q,
                    m,
                    mirrored ? 1 : 0,
                    alias_ok ? 1 : 0,
                    cross_tail_ok ? 1 : 0);
    }

    const char* const result = g_failures == 0 ? "PASS" : "FAIL";
    std::printf("MAPPING_PROBE_RESULT %s failures=%d\n", result, g_failures);
    if (g_failures == 0) { std::printf("SPSC_MAPPING_PROBE_OK\n"); }
    return g_failures == 0 ? 0 : 1;
}
