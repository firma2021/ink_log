// 打印接口性能对比：std::format / std::println / ink_log::echo / PrintStream / FilePrintStream
//
// 用法:
//   g++ -std=c++23 -O2 -I. -Ireference/printstream \
//       bench/08_echo_vs_printstream.cpp -o bench_echo -lpthread
//   ./bench_echo
//
// 测量方法（关键）：
//   **每轮把所有 case 各跑一次**，共 N 轮，每个 case 取自己的中位数。
//   不能「每个 case 连续跑 N 轮」——那会让不同 case 落在不同的机器状态下，
//   机器负载漂移会系统性地偏向某一方。这是本基准早期得出错误结论的原因。
//
//   - 结果累加进 volatile，防止整个循环被优化掉
//   - 含 I/O 的 case 把 stdout 重定向到 /dev/null
//   - 绝对值受机器负载影响，只比较同一张表内的相对关系

#include "../log.hpp"
#include "FastPrintStream.hpp"
#include "FilePrintStream.hpp"
#include "PrintStream.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <format>
#include <print>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr int kRounds = 20;
constexpr int kIters = 5000;

using Case = long long (*)(int);

struct Sample
{
    const char* name;
    std::vector<double> ns;
};

double median(std::vector<double> v)
{
    std::ranges::sort(v);
    return v[v.size() / 2];
}

double p10(std::vector<double> v)
{
    std::ranges::sort(v);
    return v[v.size() / 10];
}

// ── 纯格式化（无 I/O）──

long long case_std_format(int n)
{
    long long acc = 0;
    for (int i = 0; i < n; ++i)
    {
        auto s = std::format("value {}", i);
        acc += static_cast<long long>(s.size());
    }
    return acc;
}

long long case_echo_to_line(int n)
{
    long long acc = 0;
    for (int i = 0; i < n; ++i)
    {
        auto s = ink_log::to_line("value", i);
        acc += static_cast<long long>(s.size());
    }
    return acc;
}

long long case_printstream_oss(int n)
{
    std::ostringstream oss;
    long long acc = 0;
    for (int i = 0; i < n; ++i)
    {
        oss.str("");
        oss.clear();
        PrintStream ps {oss};
        ps << "value " << i;
        acc += static_cast<long long>(oss.str().size());
    }
    return acc;
}

long long case_fastps(int n)
{
    char buffer[512];
    long long acc = 0;
    for (int i = 0; i < n; ++i)
    {
        acc += static_cast<long long>(fastps::fprint_to(buffer, sizeof(buffer), "value", i));
    }
    return acc;
}

long long case_fps_string(int n)
{
    static FILE* devnull = nullptr;
    if (devnull == nullptr) { devnull = std::fopen("/dev/null", "w"); }
    FilePrintStream ps {devnull};
    long long acc = 0;
    for (int i = 0; i < n; ++i) { acc += static_cast<long long>(ps.print("value", i)); }
    return acc;
}

// ── 含输出（stdout 已重定向到 /dev/null）──

long long case_std_println(int n)
{
    for (int i = 0; i < n; ++i) { std::println(stdout, "value {}", i); }
    return n;
}

long long case_echo(int n)
{
    for (int i = 0; i < n; ++i) { ink_log::echo("value", i); }
    return n;
}

long long case_fps_stdout(int n)
{
    FilePrintStream ps {stdout};
    for (int i = 0; i < n; ++i) { ps.print("value", i); }
    return n;
}

long long case_printstream_cout(int n)
{
    for (int i = 0; i < n; ++i)
    {
        PrintStream ps {std::cout};
        ps << "value " << i << '\n';
    }
    std::cout.flush();
    return n;
}

long long case_fputs(int n)
{
    for (int i = 0; i < n; ++i) { std::fputs("value 42\n", stdout); }
    return n;
}

} // namespace

int main()
{
    std::vector<Case> cases {
        case_fputs,
        case_std_format,
        case_echo_to_line,
        case_printstream_oss,
        case_fastps,
        case_fps_string,
        case_std_println,
        case_echo,
        case_fps_stdout,
        case_printstream_cout,
    };

    std::vector<const char*> names {
        "fputs (no formatting)",
        "std::format (no I/O)",
        "ink_log::to_line (no I/O)",
        "PrintStream -> ostringstream",
        "FastPrintStream -> char[]",
        "FilePrintStream -> /dev/null",
        "std::println(stdout)",
        "ink_log::echo",
        "FilePrintStream -> stdout",
        "PrintStream -> cout",
    };

    if (std::freopen("/dev/null", "w", stdout) == nullptr)
    {
        std::fprintf(stderr, "warning: cannot redirect stdout\n");
    }

    // 预热
    for (auto fn : cases)
    {
        volatile long long w = fn(200);
        (void)w;
    }

    std::vector<Sample> samples;
    samples.reserve(cases.size());
    for (auto* name : names) { samples.push_back({name, {}}); }

    // 交替测量：每轮把所有 case 各跑一次
    for (int r = 0; r < kRounds; ++r)
    {
        for (std::size_t i = 0; i < cases.size(); ++i)
        {
            const auto t0 = std::chrono::steady_clock::now();
            volatile long long sink = cases[i](kIters);
            const auto t1 = std::chrono::steady_clock::now();
            (void)sink;
            samples[i].ns.push_back(
                std::chrono::duration<double, std::nano>(t1 - t0).count() / kIters);
        }
    }

    std::fprintf(stderr, "\n=== %d iters x %d rounds, interleaved ===\n", kIters, kRounds);
    std::fprintf(stderr, "%-32s %10s %10s\n", "case", "p10", "median");
    std::fprintf(stderr, "%s\n", std::string(54, '-').c_str());
    for (auto const& s : samples)
    {
        std::fprintf(stderr, "%-32s %10.1f %10.1f\n", s.name, p10(s.ns), median(s.ns));
    }
    std::fprintf(stderr, "%s\n", std::string(54, '-').c_str());
    std::fprintf(stderr, "注：所有 case 在同一轮内依次执行，减少机器负载漂移的影响。\n");
    std::fprintf(stderr, "    参数均为 \"value\" + int；含 I/O 的写向 /dev/null。\n");
    return 0;
}
