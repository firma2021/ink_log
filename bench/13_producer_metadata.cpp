// Step 06C-1：生产者事件元数据基准
//   FRAME：无元数据 / 元数据 48B / Json legacy / Json event 的帧大小
//   FRONT：ManualPump 生产者入队成本（含 flush 交付校验、稳态分配计数）
//   E2E：后台 producer front + 后端排空/完整交付（Plain/MetaNull、Json legacy/event）
// 统计：冷启动、稳态 P50/P99、样本数、flush、teardown、allocs_per_msg、交付数量。

#include "step04_bench_common.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace step04;

std::atomic<long long> g_allocations {0};
std::atomic<bool> g_record_allocations {false};

std::string temp_path(const char* tag, int run)
{
    const char* base = std::getenv("TMPDIR");
    return std::string {base != nullptr ? base : "/tmp"} + "/ink_log_step06c1_bench_" + tag +
           "_" + std::to_string(run) + ".jsonl";
}

std::uint64_t fnv_add(std::uint64_t hash, std::string_view bytes) noexcept
{
    for (const char c : bytes)
    {
        hash ^= static_cast<unsigned char>(c);
        hash *= 1099511628211ull;
    }
    return hash;
}

struct PlainNullSink
{
    std::atomic<std::uint64_t>* count = nullptr;
    std::uint64_t hash = 1469598103934665603ull;

    void write(const FormattedMsg& msg, ErrorHandler const&) noexcept
    {
        if (count != nullptr) { count->fetch_add(1, std::memory_order_release); }
        hash = fnv_add(hash, msg.view());
    }

    void flush(ErrorHandler const&) noexcept {}
};

struct MetaNullSink
{
    std::atomic<std::uint64_t>* count = nullptr;
    std::uint64_t hash = 1469598103934665603ull;

    void write(const RecordMetadataView& meta,
               const FormattedMsg& msg,
               ErrorHandler const&) noexcept
    {
        if (count != nullptr) { count->fetch_add(1, std::memory_order_release); }
        if (meta.has_event_time)
        {
            const auto ticks = meta.event_time.time_since_epoch().count();
            hash = fnv_add(hash, std::string_view {reinterpret_cast<const char*>(&ticks),
                                                   sizeof(ticks)});
        }
        hash = fnv_add(hash, meta.producer_thread_name);
        const auto id = meta.producer_thread_id;
        hash = fnv_add(hash, std::string_view {reinterpret_cast<const char*>(&id), sizeof(id)});
        hash = fnv_add(hash, msg.view());
    }

    // 保留旧 Sink concept 兼容重载；异步元数据分发优先走 metadata 重载。
    void write(const FormattedMsg& msg, ErrorHandler const&) noexcept
    {
        if (count != nullptr) { count->fetch_add(1, std::memory_order_release); }
        hash = fnv_add(hash, msg.view());
    }

    void flush(ErrorHandler const&) noexcept {}
};

std::atomic<bool> g_keep_hash_work {false};

bool wait_count(std::atomic<std::uint64_t>& count, std::uint64_t expected)
{
    const auto deadline = Clock::now() + std::chrono::seconds(90);
    while (count.load(std::memory_order_acquire) < expected)
    {
        if (Clock::now() > deadline) { return false; }
        std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
    return count.load(std::memory_order_acquire) == expected;
}

} // namespace

template <>
struct SinkRequirementsTrait<MetaNullSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = field_bit(LogField::time) | field_bit(LogField::message) |
                  field_bit(LogField::thread_name) | field_bit(LogField::thread_id),
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::event_time,
        .needs_producer_event_time = true,
        .needs_producer_thread = true,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

void* operator new(std::size_t size)
{
    if (g_record_allocations.load(std::memory_order_relaxed))
    {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void* operator new[](std::size_t size)
{
    if (g_record_allocations.load(std::memory_order_relaxed))
    {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace
{

template <typename Sinks, typename SinkArg>
std::size_t measure_frame_size(SinkArg&& sink_arg)
{
    using Core = AsyncLoggerCore<Sinks>;
    using Logger = AsyncLogger<MinimalPattern, Sinks, "meta_frame", 256 * 1024,
                               QueueFullPolicy::Block>;
    using Backend = ink_log::SharedBackend<Sinks>;

    typename Core::BackendConfig cfg {.manual_pump = true};
    Backend backend(cfg, std::forward<SinkArg>(sink_arg));
    Logger logger {backend.core()};
    LOG_INFO(logger, "value {}", 1);
    auto* ctx = backend.core()->get_local_context(256 * 1024);
    const auto p1 = ctx->ring_buf.write_position_snapshot();
    LOG_INFO(logger, "value {}", 2);
    const auto p2 = ctx->ring_buf.write_position_snapshot();
    backend.core()->flush_async();
    return p2 - p1;
}

std::size_t count_file_lines(const std::string& path)
{
    std::ifstream in(path);
    std::string line;
    std::size_t n = 0;
    while (std::getline(in, line)) { ++n; }
    return n;
}

void print_summary(const char* kind,
                   const char* name,
                   std::size_t frame_bytes,
                   int messages,
                   int rounds,
                   double cold_total_ns,
                   double cold_front_ns,
                   const Summary& total,
                   const Summary& front,
                   const Summary& flush_us,
                   double teardown_ms,
                   double allocs_per_msg,
                   long long calls,
                   bool delivered_ok,
                   bool lines_ok,
                   int lines_ok_flag)
{
    std::printf("%s name=%s frame_bytes=%zu messages=%d rounds=%d cold_total_ns=%.2f "
                "cold_front_ns=%.2f p50_ns=%.2f p99_ns=%.2f max_ns=%.2f front_p50_ns=%.2f "
                "front_p99_ns=%.2f flush_p50_us=%.2f samples=%zu teardown_ms=%.3f "
                "allocs_per_msg=%.4f calls=%lld delivered_ok=%d",
                kind,
                name,
                frame_bytes,
                messages,
                rounds,
                cold_total_ns,
                cold_front_ns,
                total.p50,
                total.p99,
                total.max,
                front.p50,
                front.p99,
                flush_us.p50,
                total.samples,
                teardown_ms,
                allocs_per_msg,
                calls,
                delivered_ok ? 1 : 0);
    if (lines_ok_flag) { std::printf(" lines_ok=%d", lines_ok ? 1 : 0); }
    std::printf("\n");
}

template <typename MakeLogger>
void run_front(const char* name,
               std::size_t frame_bytes,
               int messages,
               int rounds,
               MakeLogger make_logger)
{
    std::atomic<std::uint64_t> count {0};
    using LoggerT = decltype(make_logger(count));
    std::optional<LoggerT> holder;
    holder.emplace(make_logger(count));

    std::vector<double> fronts;
    std::vector<double> flush_us;
    fronts.reserve(static_cast<std::size_t>(rounds));
    flush_us.reserve(static_cast<std::size_t>(rounds));
    double cold = 0;
    bool ok = true;
    auto once = [&](bool cold_round)
    {
        count.store(0, std::memory_order_relaxed);
        const auto t0 = Clock::now();
        for (int i = 0; i < messages; ++i) { LOG_INFO((*holder), "value {}", i); }
        const auto t1 = Clock::now();
        const auto f0 = Clock::now();
        holder->flush();
        const auto f1 = Clock::now();
        ok = ok && count.load(std::memory_order_acquire) ==
                       static_cast<std::uint64_t>(messages);
        if (cold_round) { cold = elapsed_ns(t0, t1) / messages; }
        else
        {
            fronts.push_back(elapsed_ns(t0, t1) / messages);
            flush_us.push_back(elapsed_ns(f0, f1) / 1e3);
        }
    };
    once(true);
    for (int r = 0; r < rounds; ++r) { once(false); }

    // 稳态分配窗口（预热后）
    count.store(0, std::memory_order_relaxed);
    g_allocations.store(0, std::memory_order_relaxed);
    g_record_allocations.store(true, std::memory_order_release);
    for (int i = 0; i < messages; ++i) { LOG_INFO((*holder), "value {}", i); }
    holder->flush();
    g_record_allocations.store(false, std::memory_order_release);
    const double allocs = static_cast<double>(g_allocations.load()) / messages;
    ok = ok && count.load(std::memory_order_acquire) == static_cast<std::uint64_t>(messages);

    auto td0 = Clock::now();
    holder.reset();
    auto td1 = Clock::now();
    const double teardown_ms = elapsed_ns(td0, td1) / 1e6;

    const auto fronts_s = summarize(fronts);
    const auto flush_s = summarize(flush_us);
    print_summary("FRONT",
                  name,
                  frame_bytes,
                  messages,
                  rounds,
                  cold,
                  cold,
                  fronts_s,
                  fronts_s,
                  flush_s,
                  teardown_ms,
                  allocs,
                  static_cast<long long>(messages) * (rounds + 2),
                  ok,
                  true,
                  0);
}

template <typename MakeLogger>
void run_e2e(const char* name,
             std::size_t frame_bytes,
             int messages,
             int rounds,
             MakeLogger make_logger,
             const std::string& check_file)
{
    std::atomic<std::uint64_t> count {0};
    using LoggerT = decltype(make_logger(count));
    std::optional<LoggerT> holder;
    auto init0 = Clock::now();
    holder.emplace(make_logger(count));
    auto init1 = Clock::now();
    const double init_ms = elapsed_ns(init0, init1) / 1e6;

    std::vector<double> totals;
    std::vector<double> fronts;
    std::vector<double> flush_us;
    totals.reserve(static_cast<std::size_t>(rounds));
    fronts.reserve(static_cast<std::size_t>(rounds));
    flush_us.reserve(static_cast<std::size_t>(rounds));
    double cold_total = 0;
    double cold_front = 0;
    bool ok = true;

    auto once = [&](bool cold_round)
    {
        count.store(0, std::memory_order_relaxed);
        const auto t0 = Clock::now();
        for (int i = 0; i < messages; ++i) { LOG_INFO((*holder), "value {}", i); }
        const auto t1 = Clock::now();
        const bool drained = wait_count(count, static_cast<std::uint64_t>(messages));
        const auto t2 = Clock::now();
        const auto f0 = Clock::now();
        holder->flush();
        const auto f1 = Clock::now();
        ok = ok && drained &&
             count.load(std::memory_order_acquire) == static_cast<std::uint64_t>(messages);
        const double total = elapsed_ns(t0, t2) / messages;
        const double front = elapsed_ns(t0, t1) / messages;
        if (cold_round)
        {
            cold_total = total;
            cold_front = front;
        }
        else
        {
            totals.push_back(total);
            fronts.push_back(front);
            flush_us.push_back(elapsed_ns(f0, f1) / 1e3);
        }
    };
    once(true);
    for (int r = 0; r < rounds; ++r) { once(false); }

    // 稳态分配窗口
    count.store(0, std::memory_order_relaxed);
    g_allocations.store(0, std::memory_order_relaxed);
    g_record_allocations.store(true, std::memory_order_release);
    for (int i = 0; i < messages; ++i) { LOG_INFO((*holder), "value {}", i); }
    const bool alloc_drained = wait_count(count, static_cast<std::uint64_t>(messages));
    holder->flush();
    g_record_allocations.store(false, std::memory_order_release);
    const double allocs = static_cast<double>(g_allocations.load()) / messages;
    ok = ok && alloc_drained;

    const bool lines_ok = check_file.empty() ||
                          count_file_lines(check_file) ==
                              static_cast<std::size_t>(messages) *
                                  static_cast<std::size_t>(rounds + 2);

    auto td0 = Clock::now();
    holder.reset();
    auto td1 = Clock::now();
    const double teardown_ms = elapsed_ns(td0, td1) / 1e6;

    const auto totals_s = summarize(totals);
    const auto fronts_s = summarize(fronts);
    const auto flush_s = summarize(flush_us);
    print_summary("E2E",
                  name,
                  frame_bytes,
                  messages,
                  rounds,
                  cold_total,
                  cold_front,
                  totals_s,
                  fronts_s,
                  flush_s,
                  teardown_ms,
                  allocs,
                  static_cast<long long>(messages) * (rounds + 2),
                  ok,
                  lines_ok,
                  check_file.empty() ? 0 : 1);
    (void)init_ms;
}

} // namespace

int main(int argc, char** argv)
{
    using namespace step04;
    int messages = 20000;
    int rounds = 7;
    int e2e_messages = 20000;
    int run_id = 1;
    std::string json_dir = "/tmp";

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--messages" && i + 1 < argc) { messages = std::atoi(argv[++i]); }
        else if (arg == "--e2e-messages" && i + 1 < argc) { e2e_messages = std::atoi(argv[++i]); }
        else if (arg == "--rounds" && i + 1 < argc) { rounds = std::atoi(argv[++i]); }
        else if (arg == "--run" && i + 1 < argc) { run_id = std::atoi(argv[++i]); }
        else if (arg == "--json-dir" && i + 1 < argc) { json_dir = argv[++i]; }
    }

    std::printf("CONFIG tool=bench_producer_metadata messages=%d e2e_messages=%d rounds=%d "
                "run=%d cxx=%ld compiler=%s\n",
                messages,
                e2e_messages,
                rounds,
                run_id,
                static_cast<long>(__cplusplus),
                __VERSION__);

    const std::string p_json_legacy = json_dir + "/ink_log_step06c1_legacy_" +
                                      std::to_string(run_id) + ".jsonl";
    const std::string p_json_event = json_dir + "/ink_log_step06c1_event_" +
                                     std::to_string(run_id) + ".jsonl";
    const std::string p_json_e2e_legacy = json_dir + "/ink_log_step06c1_e2e_legacy_" +
                                           std::to_string(run_id) + ".jsonl";
    const std::string p_json_e2e_event = json_dir + "/ink_log_step06c1_e2e_event_" +
                                         std::to_string(run_id) + ".jsonl";
    for (const auto* p : {&p_json_legacy, &p_json_event, &p_json_e2e_legacy, &p_json_e2e_event})
    {
        std::remove(p->c_str());
    }

    // 帧大小运行时测量。
    const auto frame_plain =
        measure_frame_size<SinkList<PlainNullSink>>(PlainNullSink {nullptr});
    const auto frame_meta = measure_frame_size<SinkList<MetaNullSink>>(MetaNullSink {nullptr});
    const auto frame_json_legacy = measure_frame_size<SinkList<JsonSink>>(
        JsonSink {p_json_legacy.c_str(), JsonSink::Mode::Trunc});
    const auto frame_json_event = measure_frame_size<SinkList<JsonEventSink>>(
        JsonEventSink {p_json_event.c_str(), JsonEventSink::Mode::Trunc});
    std::printf("FRAME name=plain bytes=%zu\n", frame_plain);
    std::printf("FRAME name=meta bytes=%zu delta=%zu\n", frame_meta, frame_meta - frame_plain);
    std::printf("FRAME name=json_legacy bytes=%zu\n", frame_json_legacy);
    std::printf("FRAME name=json_event bytes=%zu delta=%zu\n",
                frame_json_event,
                frame_json_event - frame_json_legacy);

    // ManualPump 生产者入队成本。
    run_front("plain",
              frame_plain,
              messages,
              rounds,
              [](std::atomic<std::uint64_t>& c)
              {
                  return async_logger<"meta_front_plain", 64 * 1024 * 1024,
                                      QueueFullPolicy::Block>() |
                         ManualPump{} | MinimalPattern {} | PlainNullSink {&c};
              });
    run_front("meta",
              frame_meta,
              messages,
              rounds,
              [](std::atomic<std::uint64_t>& c)
              {
                  return async_logger<"meta_front_meta", 64 * 1024 * 1024,
                                      QueueFullPolicy::Block>() |
                         ManualPump{} | MinimalPattern {} | MetaNullSink {&c};
              });
    run_front("json_legacy",
              frame_json_legacy,
              messages,
              rounds,
              [&](std::atomic<std::uint64_t>& c)
              {
                  return async_logger<"meta_front_jl", 64 * 1024 * 1024,
                                      QueueFullPolicy::Block>() |
                         ManualPump{} | MinimalPattern {} |
                         JsonSink {p_json_legacy.c_str(), JsonSink::Mode::Trunc} |
                         PlainNullSink {&c};
              });
    run_front("json_event",
              frame_json_event,
              messages,
              rounds,
              [&](std::atomic<std::uint64_t>& c)
              {
                  return async_logger<"meta_front_je", 64 * 1024 * 1024,
                                      QueueFullPolicy::Block>() |
                         ManualPump{} | MinimalPattern {} |
                         JsonEventSink {p_json_event.c_str(), JsonEventSink::Mode::Trunc} |
                         PlainNullSink {&c};
              });

    // 后台端到端（producer + backend 并发、等待全部交付）。
    run_e2e("plain",
            frame_plain,
            e2e_messages,
            rounds,
            [](std::atomic<std::uint64_t>& c)
            {
                return async_logger<"meta_e2e_plain", 64 * 1024 * 1024,
                                    QueueFullPolicy::Block>() |
                       MinimalPattern {} | PlainNullSink {&c};
            },
            "");
    run_e2e("meta",
            frame_meta,
            e2e_messages,
            rounds,
            [](std::atomic<std::uint64_t>& c)
            {
                return async_logger<"meta_e2e_meta", 64 * 1024 * 1024,
                                    QueueFullPolicy::Block>() |
                       MinimalPattern {} | MetaNullSink {&c};
            },
            "");
    run_e2e("json_legacy",
            frame_json_legacy,
            e2e_messages,
            rounds,
            [&](std::atomic<std::uint64_t>& c)
            {
                return async_logger<"meta_e2e_jl", 64 * 1024 * 1024,
                                    QueueFullPolicy::Block>() |
                       MinimalPattern {} |
                       JsonSink {p_json_e2e_legacy.c_str(), JsonSink::Mode::Trunc} |
                       PlainNullSink {&c};
            },
            p_json_e2e_legacy);
    run_e2e("json_event",
            frame_json_event,
            e2e_messages,
            rounds,
            [&](std::atomic<std::uint64_t>& c)
            {
                return async_logger<"meta_e2e_je", 64 * 1024 * 1024,
                                    QueueFullPolicy::Block>() |
                       MinimalPattern {} |
                       JsonEventSink {p_json_e2e_event.c_str(), JsonEventSink::Mode::Trunc} |
                       PlainNullSink {&c};
            },
            p_json_e2e_event);

    for (const auto* p : {&p_json_legacy, &p_json_event, &p_json_e2e_legacy, &p_json_e2e_event})
    {
        std::remove(p->c_str());
    }
    return 0;
}
