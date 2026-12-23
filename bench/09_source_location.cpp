// 源码位置字段：宏预格式化 vs 无宏运行期格式化的成本对照
//
// 用法: ./bench_source_location
//
// 背景：宏路径在调用点用 consteval 拼好 "file:line in func" 完整文本，
// 运行时只有一次 memcpy。无宏路径只拿到 std::source_location，
// 必须在渲染时逐段格式化。本基准量化两者差距，并验证两种缓存优化。
//
// 配置（都接在真实日志路径里，Pattern 除位置字段外完全相同）：
//   宏          : SourceLocation 字段 + 预格式化串
//   运行期      : format_from_source_location（库当前实现）
//   + 基名缓存  : 缓存 file 指针 → basename，省掉 strlen + 路径扫描
//   + 文本缓存  : 缓存整段 "file:line in func"，命中后只剩一次 memcpy
//   无位置字段  : 基准，扣掉日志框架自身的成本
//
// 两种调用形态：
//   single   : 同一个调用点反复执行
//   rotating : 8 个调用点轮换（多路径/多分支的真实形态），
//              同时是缓存的压力测试：槽位少于热点数时命中率会塌到 0
//
// 测量纪律：
//   - 同轮内交错执行所有配置，并交替正序/逆序，取中位数
//   - 运行期变体经 noinline + noclone，阻止折叠成编译期常量
//   - sink 用非原子计数，避免原子操作淹没纳秒级差异
//   - 建议 taskset 绑核运行
//
// 典型结果（Intel 20 核，GCC 16，-O2，单线程，绑核）：
//   宏          : +2 ns/条
//   运行期      : +22 ns（single）/ +33 ns（rotating）
//   + 基名缓存  : +11 ns 左右，192 字节/线程
//   + 文本缓存  : +7 ns（single）/ +10 ns（rotating），1472 字节/线程

#include "../log.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

namespace {

std::atomic<long long> g_consumed {0};

// ─────────────────────────────────────────────
// 位置字段的几种实现
// ─────────────────────────────────────────────
using LocFn = char* (*)(char*, char*, std::source_location);

// 库当前实现（src/source_location.hpp）
__attribute__((noinline, noclone)) char* fmt_runtime(char* pos,
                                                     char* end,
                                                     std::source_location loc) noexcept
{
    return format_from_source_location(pos, end, loc);
}

// 基名缓存：file 指针 → (basename, len)。
// 缓存维度选 file 而不是 (file,line,column)：源文件通常个位数，
// 槽位几乎不失效；调用点可能成百上千，按调用点缓存必然抖动。
struct BaseCache
{
    struct Entry
    {
        const char* file;
        const char* base;
        std::uint32_t len;
    };
    static constexpr int kSlots = 8;

    static Entry* entries() noexcept
    {
        static thread_local Entry e[kSlots] {};
        return e;
    }
    static std::uint32_t& next() noexcept
    {
        static thread_local std::uint32_t n = 0;
        return n;
    }

    static std::pair<const char*, std::uint32_t> get(const char* file) noexcept
    {
        Entry* es = entries();
        for (int i = 0; i < kSlots; ++i)
        {
            if (es[i].file == file) { return {es[i].base, es[i].len}; }
        }
        const std::size_t total = std::strlen(file);
        std::size_t k = total;
        while (k > 0 && file[k - 1] != '/' && file[k - 1] != '\\') { --k; }
        auto& e = es[next()];
        next() = (next() + 1) % kSlots;
        e = {file, file + k, static_cast<std::uint32_t>(total - k)};
        return {e.base, e.len};
    }
};

__attribute__((noinline, noclone)) char* fmt_base_cache(char* pos,
                                                        char* end,
                                                        std::source_location loc) noexcept
{
    const auto [base, len] = BaseCache::get(loc.file_name());
    SourceLocWriter out {pos, end - pos};
    out.put(base, len);
    out.put(":", 1);
    out.put_num(loc.line());
    out.put(":", 1);
    out.put_num(loc.column());
    out.put(" in ", 4);
    if (const char* f = loc.function_name(); f != nullptr)
    {
        out.put(f, std::char_traits<char>::length(f));
    }
    return out.pos;
}

// 文本缓存：键是完整调用点 (file, line, column)，命中后一次 memcpy。
// 槽位轮换替换：热点数 ≤ 槽位数才有收益。
struct TextSlot
{
    const char* file;
    std::uint32_t line;
    std::uint32_t column;
    std::uint16_t len;
    char text[160]; // 简单函数约 35 字节；模板实例化可能 200+，超出则截断
};

template <int Slots>
struct TextCache
{
    static TextSlot* slots() noexcept
    {
        static thread_local TextSlot s[Slots] {};
        return s;
    }
    static std::uint32_t& next() noexcept
    {
        static thread_local std::uint32_t n = 0;
        return n;
    }
};

template <int Slots>
__attribute__((noinline, noclone)) char*
fmt_text_cache(char* pos, char* end, std::source_location loc) noexcept
{
    auto* ss = TextCache<Slots>::slots();
    const char* file = loc.file_name();
    const auto line = loc.line();
    const auto column = loc.column();

    for (int i = 0; i < Slots; ++i)
    {
        const auto& s = ss[i];
        if (s.file == file && s.line == line && s.column == column)
        {
            const auto n = std::min<std::size_t>(s.len, static_cast<std::size_t>(end - pos));
            std::memcpy(pos, s.text, n);
            return pos + n;
        }
    }

    // 未命中：格式化到槽内，再拷给调用者（比直接格式化多一次拷贝）
    char tmp[160];
    char* e = format_from_source_location(tmp, tmp + sizeof(tmp), loc);
    const auto len = static_cast<std::uint16_t>(e - tmp);

    auto& s = ss[TextCache<Slots>::next()];
    TextCache<Slots>::next() = (TextCache<Slots>::next() + 1) % Slots;
    s.file = file;
    s.line = line;
    s.column = column;
    s.len = len;
    std::memcpy(s.text, tmp, len);

    const auto n = std::min<std::size_t>(len, static_cast<std::size_t>(end - pos));
    std::memcpy(pos, tmp, n);
    return pos + n;
}

// ─────────────────────────────────────────────
// 接进日志库 Pattern
// ─────────────────────────────────────────────
struct NullField
{
    static char* format_to(char* pos, FormatContext&) noexcept { return pos; }
};

template <LocFn F>
struct LocField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        if (ctx.loc.is_preformatted())
        {
            const auto n = std::min(static_cast<std::ptrdiff_t>(ctx.loc.preformatted.size()),
                                    ctx.buf_end - pos);
            if (n > 0) { std::memcpy(pos, ctx.loc.preformatted.data(), n); }
            return pos + n;
        }
        return F(pos, ctx.buf_end, ctx.loc.loc);
    }
};

struct CountingSink
{
    static inline long long calls = 0;
    void write(FormattedMsg const&, ErrorHandler) noexcept { ++calls; }
    void flush(ErrorHandler) noexcept {}
};

// 8 个独立调用点 + 单点入口 + 轮换入口
// 用宏生成，保证每个函数的 source_location 各不相同
#define DEFINE_SITES(prefix, call)                                                                 \
    static void prefix##_0(auto& lg)                                                               \
    {                                                                                              \
        call;                                                                                      \
    }                                                                                              \
    static void prefix##_1(auto& lg)                                                               \
    {                                                                                              \
        call;                                                                                      \
    }                                                                                              \
    static void prefix##_2(auto& lg)                                                               \
    {                                                                                              \
        call;                                                                                      \
    }                                                                                              \
    static void prefix##_3(auto& lg)                                                               \
    {                                                                                              \
        call;                                                                                      \
    }                                                                                              \
    static void prefix##_4(auto& lg)                                                               \
    {                                                                                              \
        call;                                                                                      \
    }                                                                                              \
    static void prefix##_5(auto& lg)                                                               \
    {                                                                                              \
        call;                                                                                      \
    }                                                                                              \
    static void prefix##_6(auto& lg)                                                               \
    {                                                                                              \
        call;                                                                                      \
    }                                                                                              \
    static void prefix##_7(auto& lg)                                                               \
    {                                                                                              \
        call;                                                                                      \
    }                                                                                              \
    static void prefix##_single(auto& lg)                                                          \
    {                                                                                              \
        call;                                                                                      \
    }                                                                                              \
    static void prefix##_rotate(auto& lg, int i)                                                   \
    {                                                                                              \
        switch (i & 7)                                                                             \
        {                                                                                          \
            case 0: prefix##_0(lg); break;                                                         \
            case 1: prefix##_1(lg); break;                                                         \
            case 2: prefix##_2(lg); break;                                                         \
            case 3: prefix##_3(lg); break;                                                         \
            case 4: prefix##_4(lg); break;                                                         \
            case 5: prefix##_5(lg); break;                                                         \
            case 6: prefix##_6(lg); break;                                                         \
            default: prefix##_7(lg); break;                                                        \
        }                                                                                          \
    }

DEFINE_SITES(macro, LOG_INFO(lg, "bench {}", 42))
DEFINE_SITES(nomacro, lg.info("bench {}", 42))

constexpr int kMessages = 100000;

template <typename Field, typename Emit>
double measure(Emit&& emit)
{
    auto lg = sync_logger<ThreadSafe::False, "loc">() |
              Pattern<Field, Literal<": ">, Message> {} | CountingSink {};
    CountingSink::calls = 0;
    const auto t0 = std::chrono::steady_clock::now();
    emit(lg);
    const auto t1 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / kMessages;
}

double median(std::vector<double> v)
{
    std::ranges::sort(v);
    return v.empty() ? 0.0 : v[v.size() / 2];
}

// ─────────────────────────────────────────────
// 正确性：各实现必须产出与库实现完全相同的字节
// ─────────────────────────────────────────────
bool verify()
{
    const auto loc = std::source_location::current();
    struct Case
    {
        const char* name;
        LocFn fn;
    };
    const Case cases[] = {
        {"base-cache", fmt_base_cache},
        {"text-cache", fmt_text_cache<8>},
    };

    char ref[512] {};
    char* rp = fmt_runtime(ref, ref + sizeof(ref), loc);
    const std::string_view expect {ref, static_cast<std::size_t>(rp - ref)};

    bool ok = true;
    for (const auto& c : cases)
    {
        for (int round = 0; round < 2; ++round) // 第二次走缓存命中路径
        {
            char buf[512] {};
            char* p = c.fn(buf, buf + sizeof(buf), loc);
            if (std::string_view {buf, static_cast<std::size_t>(p - buf)} != expect)
            {
                std::printf("MISMATCH %s (round %d)\n", c.name, round);
                ok = false;
            }
        }
    }
    return ok;
}

} // namespace

int main()
{
    if (!verify())
    {
        std::printf("verify failed\n");
        return 1;
    }

    constexpr int kRounds = 9;

    struct Row
    {
        const char* name;
        std::vector<double> single;
        std::vector<double> rotating;
    };

    std::vector<Row> rows = {
        {"宏（编译期预格式化）", {}, {}},
        {"运行期：库当前实现", {}, {}},
        {"运行期：+ 基名缓存 8 槽", {}, {}},
        {"运行期：+ 文本缓存 8 槽", {}, {}},
        {"运行期：+ 文本缓存 16 槽", {}, {}},
        {"无位置字段（基准）", {}, {}},
    };

    // 每轮完整跑一遍所有配置；奇数轮逆序，抵消频率爬升带来的顺序偏差
    const auto run_forward = [&]
    {
        rows[0].single.push_back(
            measure<SourceLocation>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { macro_single(lg); }
                }));
        rows[0].rotating.push_back(
            measure<SourceLocation>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { macro_rotate(lg, i); }
                }));
        rows[1].single.push_back(
            measure<LocField<fmt_runtime>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_single(lg); }
                }));
        rows[1].rotating.push_back(
            measure<LocField<fmt_runtime>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_rotate(lg, i); }
                }));
        rows[2].single.push_back(
            measure<LocField<fmt_base_cache>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_single(lg); }
                }));
        rows[2].rotating.push_back(
            measure<LocField<fmt_base_cache>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_rotate(lg, i); }
                }));
        rows[3].single.push_back(
            measure<LocField<fmt_text_cache<8>>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_single(lg); }
                }));
        rows[3].rotating.push_back(
            measure<LocField<fmt_text_cache<8>>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_rotate(lg, i); }
                }));
        rows[4].single.push_back(
            measure<LocField<fmt_text_cache<16>>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_single(lg); }
                }));
        rows[4].rotating.push_back(
            measure<LocField<fmt_text_cache<16>>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_rotate(lg, i); }
                }));
        rows[5].single.push_back(measure<NullField>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_single(lg); }
                }));
        rows[5].rotating.push_back(
            measure<NullField>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_rotate(lg, i); }
                }));
    };

    for (int r = 0; r < kRounds; ++r)
    {
        if ((r % 2) == 0) { run_forward(); }
        else
        {
            rows[5].single.push_back(measure<NullField>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_single(lg); }
                }));
            rows[5].rotating.push_back(
                measure<NullField>(
                    [](auto& lg)
                    {
                        for (int i = 0; i < kMessages; ++i) { nomacro_rotate(lg, i); }
                    }));
            rows[4].single.push_back(
                measure<LocField<fmt_text_cache<16>>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_single(lg); }
                }));
            rows[4].rotating.push_back(
                measure<LocField<fmt_text_cache<16>>>(
                    [](auto& lg)
                    {
                        for (int i = 0; i < kMessages; ++i) { nomacro_rotate(lg, i); }
                    }));
            rows[3].single.push_back(
                measure<LocField<fmt_text_cache<8>>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_single(lg); }
                }));
            rows[3].rotating.push_back(
                measure<LocField<fmt_text_cache<8>>>(
                    [](auto& lg)
                    {
                        for (int i = 0; i < kMessages; ++i) { nomacro_rotate(lg, i); }
                    }));
            rows[2].single.push_back(
                measure<LocField<fmt_base_cache>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_single(lg); }
                }));
            rows[2].rotating.push_back(
                measure<LocField<fmt_base_cache>>(
                    [](auto& lg)
                    {
                        for (int i = 0; i < kMessages; ++i) { nomacro_rotate(lg, i); }
                    }));
            rows[1].single.push_back(
                measure<LocField<fmt_runtime>>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { nomacro_single(lg); }
                }));
            rows[1].rotating.push_back(
                measure<LocField<fmt_runtime>>(
                    [](auto& lg)
                    {
                        for (int i = 0; i < kMessages; ++i) { nomacro_rotate(lg, i); }
                    }));
            rows[0].single.push_back(
            measure<SourceLocation>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { macro_single(lg); }
                }));
            rows[0].rotating.push_back(
                measure<SourceLocation>(
                [](auto& lg)
                {
                    for (int i = 0; i < kMessages; ++i) { macro_rotate(lg, i); }
                }));
        }
    }

    const double base_single = median(rows[5].single);
    const double base_rotating = median(rows[5].rotating);

    std::printf("=== 源码位置字段成本（%d 条/轮，%d 轮中位数，同轮交错）===\n", kMessages,
                kRounds);
    std::printf("%-30s %9s %9s %9s %9s\n", "配置", "single", "vs基准", "rotating", "vs基准");
    for (const auto& row : rows)
    {
        std::printf("%-30s %8.1f  %+8.1f %9.1f  %+8.1f\n", row.name, median(row.single),
                    median(row.single) - base_single, median(row.rotating),
                    median(row.rotating) - base_rotating);
    }

    std::printf("\n内存代价（每线程）:\n");
    std::printf("  基名缓存 8 槽 : %zu 字节\n", sizeof(BaseCache::Entry) * 8);
    std::printf("  文本缓存 8 槽 : %zu 字节\n", sizeof(TextSlot) * 8);
    std::printf("  文本缓存 16 槽: %zu 字节\n", sizeof(TextSlot) * 16);

    std::printf("\n说明：rotating 是 8 个调用点轮换，也是文本缓存的压力测试——\n"
                "      槽位数不少于热点数才不抖动，否则命中率塌到 0、只剩查表开销。\n");

    std::printf("\nconsumed=%lld\n", g_consumed.load());
    return 0;
}
