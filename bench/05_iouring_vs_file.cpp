// ============================================================================
// Benchmark: IoUringSink vs FileSink 写入性能对比（Catch2 + BENCHMARK）
// ============================================================================
//
// 测试维度:
//   1. 吞吐：单线程连续写入 N 条日志，测总耗时
//   2. 不同消息大小：小消息(~100B) / 中消息(~250B) / 大消息(~500B)
//   3. 批量大小影响：batch_size 从 1 到 256
//   4. flush 开销：每条都 flush  vs  批量 flush
//   5. syscall 路径开销：关闭合并，逐条 write 对比
//
// 为什么用 /tmp（tmpfs）而不是真实磁盘？
//   - 本 benchmark 对比的是 sink 实现本身的 CPU 开销（提交路径、系统调用、
//     缓冲区管理等），不是磁盘 I/O 带宽。
//   - 真实磁盘上瓶颈会被 I/O 延迟主导，看不出实现差异。
//   - /tmp 是内存文件系统，写入量小且测试完即删，不伤 SSD。
//
// 编译:
//   g++ -std=c++23 -O2 -I.. bench/05_iouring_vs_file.cpp -o bench_iouring \
//       -lCatch2 -lCatch2Main -luring -lpthread
// 运行:
//   ./bench_iouring --benchmark-samples 100
// ============================================================================

#include <catch2/catch_all.hpp>

#include <cstdio>
#include <cstring>
#include <string>
#include <filesystem>
#include <chrono>

#include "../log.hpp"
#include "../io_uring_sink.hpp"

namespace fs = std::filesystem;

// ----------------------------------------------------------------------------
// 辅助：生成 /tmp 下的测试文件路径
// ----------------------------------------------------------------------------
static std::string tmp_path(const char* name)
{
    fs::path p = fs::temp_directory_path();
    p /= std::string("ink_log_bench_iouring_") + name + ".log";
    return p.string();
}

// ----------------------------------------------------------------------------
// 辅助：生成不同大小的 payload
// ----------------------------------------------------------------------------
static std::string make_payload(std::size_t target_len)
{
    std::string s;
    s.reserve(target_len + 1);
    s += "user_id=12345 msg=hello value=";
    while (s.size() < target_len) { s += 'x'; }
    s += '\n';
    return s;
}

// ----------------------------------------------------------------------------
// 辅助：构造 FormattedMsg
// ----------------------------------------------------------------------------
static FormattedMsg make_msg(const char* payload, std::size_t len,
                             LogLevel lvl = LogLevel::info)
{
    FormattedMsg m;
    m.level = lvl;
    constexpr std::string_view prefix = "[INFO] ";
    std::memcpy(m.buf, prefix.data(), prefix.size());
    std::memcpy(m.buf + prefix.size(), payload, len);
    m.total_len  = static_cast<int>(prefix.size() + len);
    m.header_len = static_cast<int>(prefix.size());
    return m;
}

// ----------------------------------------------------------------------------
// 吞吐基准 — FileSink 版本
// ----------------------------------------------------------------------------
static void run_throughput_filesink(Catch::Benchmark::Chronometer meter,
                                    const std::string& path,
                                    const std::string& payload,
                                    std::size_t count)
{
    FileSink sink(path.c_str());
    FormattedMsg msg = make_msg(payload.data(), payload.size());
    ErrorHandler h = default_error_handler;

    meter.measure([&] {
        for (std::size_t i = 0; i < count; ++i)
        {
            sink.write(msg, h);
        }
        sink.flush(h);
    });
}

// ----------------------------------------------------------------------------
// 吞吐基准 — IoUringSink 版本
//   用 4KB × 64 = 256KB 注册内存，避免普通用户 memlock 限制导致 ENOMEM
//   （root / 服务器环境可上 64KB × 256 = 16MB）
// ----------------------------------------------------------------------------
static void run_throughput_iouring(Catch::Benchmark::Chronometer meter,
                                   const std::string& path,
                                   const std::string& payload,
                                   std::size_t count,
                                   std::size_t buffer_cap = 4096,
                                   std::size_t queue_size = 64,
                                   std::size_t batch_size = 16)
{
    IoUringSink sink(path.c_str(), buffer_cap, queue_size, batch_size, false);
    FormattedMsg msg = make_msg(payload.data(), payload.size());
    ErrorHandler h = default_error_handler;

    meter.measure([&] {
        for (std::size_t i = 0; i < count; ++i)
        {
            sink.write(msg, h);
        }
        sink.flush(h);
    });
}

// ============================================================================
// Test cases
// ============================================================================

TEST_CASE("IoUringSink vs FileSink - small messages (~100B)",
          "[bench][throughput][small]")
{
    const auto payload = make_payload(80);
    constexpr std::size_t N = 20'000;

    BENCHMARK_ADVANCED("FileSink")(Catch::Benchmark::Chronometer meter)
    {
        std::string path = tmp_path("filesink_small");
        run_throughput_filesink(meter, path, payload, N);
        fs::remove(path);
    };

    BENCHMARK_ADVANCED("IoUringSink")(Catch::Benchmark::Chronometer meter)
    {
        std::string path = tmp_path("iouring_small");
        run_throughput_iouring(meter, path, payload, N);
        fs::remove(path);
    };
}

TEST_CASE("IoUringSink vs FileSink - medium messages (~250B)",
          "[bench][throughput][medium]")
{
    const auto payload = make_payload(230);
    constexpr std::size_t N = 15'000;

    BENCHMARK_ADVANCED("FileSink")(Catch::Benchmark::Chronometer meter)
    {
        std::string path = tmp_path("filesink_medium");
        run_throughput_filesink(meter, path, payload, N);
        fs::remove(path);
    };

    BENCHMARK_ADVANCED("IoUringSink")(Catch::Benchmark::Chronometer meter)
    {
        std::string path = tmp_path("iouring_medium");
        run_throughput_iouring(meter, path, payload, N);
        fs::remove(path);
    };
}

TEST_CASE("IoUringSink vs FileSink - large messages (~500B)",
          "[bench][throughput][large]")
{
    const auto payload = make_payload(480);
    constexpr std::size_t N = 8'000;

    BENCHMARK_ADVANCED("FileSink")(Catch::Benchmark::Chronometer meter)
    {
        std::string path = tmp_path("filesink_large");
        run_throughput_filesink(meter, path, payload, N);
        fs::remove(path);
    };

    BENCHMARK_ADVANCED("IoUringSink")(Catch::Benchmark::Chronometer meter)
    {
        std::string path = tmp_path("iouring_large");
        run_throughput_iouring(meter, path, payload, N);
        fs::remove(path);
    };
}

// ----------------------------------------------------------------------------
// batch_size 对 IoUringSink 吞吐的影响
// ----------------------------------------------------------------------------
TEST_CASE("IoUringSink batch_size impact", "[bench][batch]")
{
    const auto payload = make_payload(80);
    constexpr std::size_t N = 30'000;

    auto run_batch = [&](Catch::Benchmark::Chronometer meter, std::size_t batch)
    {
        std::string path = tmp_path(("batch_" + std::to_string(batch)).c_str());
        IoUringSink sink(path.c_str(),
                         4096,     // 4KB buffer
                         64,       // queue_size = 64 (256KB 注册内存)
                         batch,    // batch_size
                         false);   // sqpoll
        FormattedMsg msg = make_msg(payload.data(), payload.size());
        ErrorHandler h = default_error_handler;

        meter.measure([&] {
            for (std::size_t i = 0; i < N; ++i)
            {
                sink.write(msg, h);
            }
            sink.flush(h);
        });
        fs::remove(path);
    };

    BENCHMARK_ADVANCED("batch=1")(Catch::Benchmark::Chronometer meter)
    { run_batch(meter, 1); };

    BENCHMARK_ADVANCED("batch=8")(Catch::Benchmark::Chronometer meter)
    { run_batch(meter, 8); };

    BENCHMARK_ADVANCED("batch=32")(Catch::Benchmark::Chronometer meter)
    { run_batch(meter, 32); };

    BENCHMARK_ADVANCED("batch=64")(Catch::Benchmark::Chronometer meter)
    { run_batch(meter, 64); };
}

// ----------------------------------------------------------------------------
// flush 开销：每条写完都 flush（同步写入场景）
// ----------------------------------------------------------------------------
TEST_CASE("flush-every-write latency", "[bench][latency]")
{
    const auto payload = make_payload(80);
    constexpr std::size_t N = 1000;

    BENCHMARK_ADVANCED("FileSink")(Catch::Benchmark::Chronometer meter)
    {
        std::string path = tmp_path("filesink_flush");
        FileSink sink(path.c_str());
        FormattedMsg msg = make_msg(payload.data(), payload.size());
        ErrorHandler h = default_error_handler;

        meter.measure([&] {
            for (std::size_t i = 0; i < N; ++i)
            {
                sink.write(msg, h);
                sink.flush(h);
            }
        });
        fs::remove(path);
    };

    BENCHMARK_ADVANCED("IoUringSink (batch=1)")(Catch::Benchmark::Chronometer meter)
    {
        std::string path = tmp_path("iouring_flush");
        IoUringSink sink(path.c_str(),
                         4096,    // buffer_capacity
                         64,      // queue_size
                         1,       // batch_size=1
                         false);  // sqpoll
        FormattedMsg msg = make_msg(payload.data(), payload.size());
        ErrorHandler h = default_error_handler;

        meter.measure([&] {
            for (std::size_t i = 0; i < N; ++i)
            {
                sink.write(msg, h);
                sink.flush(h);
            }
        });
        fs::remove(path);
    };
}

// ----------------------------------------------------------------------------
// 单 syscall 开销对比：关闭合并，一条消息一次 write
// ----------------------------------------------------------------------------
TEST_CASE("per-syscall overhead (no coalescing)", "[bench][syscall]")
{
    // 4KB 消息：IoUringSink 的缓冲区也是 4KB，每条消息独占一个缓冲区
    const auto payload = make_payload(3980);
    constexpr std::size_t N = 2000;

    BENCHMARK_ADVANCED("FileSink - 4KB per write")(Catch::Benchmark::Chronometer meter)
    {
        std::string path = tmp_path("filesink_syscall");
        FileSink sink(path.c_str());
        FormattedMsg msg = make_msg(payload.data(), payload.size());
        ErrorHandler h = default_error_handler;

        meter.measure([&] {
            for (std::size_t i = 0; i < N; ++i)
            {
                sink.write(msg, h);
            }
            sink.flush(h);
        });
        fs::remove(path);
    };

    BENCHMARK_ADVANCED("IoUringSink - 4KB per write_fixed (batch=1)")
    (Catch::Benchmark::Chronometer meter)
    {
        std::string path = tmp_path("iouring_syscall");
        IoUringSink sink(path.c_str(),
                         4096,    // 4KB buffer
                         64,      // queue_size
                         1,       // 逐条提交
                         false);
        FormattedMsg msg = make_msg(payload.data(), payload.size());
        ErrorHandler h = default_error_handler;

        meter.measure([&] {
            for (std::size_t i = 0; i < N; ++i)
            {
                sink.write(msg, h);
            }
            sink.flush(h);
        });
        fs::remove(path);
    };
}
