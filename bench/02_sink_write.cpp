// Benchmark: format_to 栈缓冲 → memcpy → write
//          vs format_to 直接写 sink 缓冲区（通过 output iterator）
//          vs format_to 直接写 sink 缓冲区（直接操作 char*）

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <format>
#include <iostream>
#include <string_view>

#ifdef __linux__
    #include <fcntl.h>
    #include <unistd.h>
#endif

static constexpr size_t BUF_SIZE = 8192;

// ============================================================
// 方式1: format_to 栈缓冲 → memcpy → sink 缓冲区 → write
// ============================================================
class StackBufSink
{
    int fd_ = -1;
    char sink_buf_[BUF_SIZE];
    size_t pos_ = 0;

    void flush_buffer()
    {
        if (pos_ == 0) return;
        size_t written = 0;
        while (written < pos_)
        {
            auto n = ::write(fd_, sink_buf_ + written, pos_ - written);
            if (n > 0) written += n;
            else if (n == -1 && errno != EINTR) break;
        }
        pos_ = 0;
    }

public:
    explicit StackBufSink(const char* path)
        : fd_(::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644))
    {}

    ~StackBufSink() { flush_buffer(); if (fd_ != -1) ::close(fd_); }

    void write(std::string_view data)
    {
        if (data.size() >= BUF_SIZE)
        {
            flush_buffer();
            size_t written = 0;
            while (written < data.size())
            {
                auto n = ::write(fd_, data.data() + written, data.size() - written);
                if (n > 0) written += n;
                else if (n == -1 && errno != EINTR) break;
            }
            return;
        }
        if (pos_ + data.size() > BUF_SIZE) flush_buffer();
        std::memcpy(sink_buf_ + pos_, data.data(), data.size());
        pos_ += data.size();
    }
};

static long long bench_stack_buf(const char* path, int N)
{
    StackBufSink sink(path);
    char stack_buf[512];

    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < N; ++i)
    {
        auto now = std::chrono::system_clock::now();
        auto end = std::format_to(stack_buf, "[info] [main.cpp:42:10 in main()] value={} time={:%H:%M:%S}\n",
                                  i, now);
        sink.write({stack_buf, static_cast<size_t>(end - stack_buf)});
    }
    auto finish = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(finish - start).count();
}

// ============================================================
// 方式2: format_to 通过自定义 output iterator 直接写 sink 缓冲区
// ============================================================
class DirectIteratorSink
{
    int fd_ = -1;
    char sink_buf_[BUF_SIZE];
    size_t pos_ = 0;

    void flush_buffer()
    {
        if (pos_ == 0) return;
        size_t written = 0;
        while (written < pos_)
        {
            auto n = ::write(fd_, sink_buf_ + written, pos_ - written);
            if (n > 0) written += n;
            else if (n == -1 && errno != EINTR) break;
        }
        pos_ = 0;
    }

public:
    explicit DirectIteratorSink(const char* path)
        : fd_(::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644))
    {}

    ~DirectIteratorSink() { flush_buffer(); if (fd_ != -1) ::close(fd_); }

    struct Iterator
    {
        using difference_type = std::ptrdiff_t;
        using value_type = char;
        using pointer = char*;
        using reference = char&;
        using iterator_category = std::output_iterator_tag;

        DirectIteratorSink* sink;

        Iterator& operator=(char c)
        {
            if (sink->pos_ >= BUF_SIZE) sink->flush_buffer();
            sink->sink_buf_[sink->pos_++] = c;
            return *this;
        }
        Iterator& operator*() { return *this; }
        Iterator& operator++() { return *this; }
        Iterator operator++(int) { return *this; }
    };

    Iterator begin() { return Iterator{this}; }
};

static long long bench_iterator_direct(const char* path, int N)
{
    DirectIteratorSink sink(path);

    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < N; ++i)
    {
        auto now = std::chrono::system_clock::now();
        std::format_to(sink.begin(), "[info] [main.cpp:42:10 in main()] value={} time={:%H:%M:%S}\n",
                       i, now);
    }
    auto finish = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(finish - start).count();
}

// ============================================================
// 方式3: format_to 直接写 sink 缓冲区的 char*（无中间层）
// 每次 format 前获取当前位置指针，format 后更新 pos
// ============================================================
class DirectCharPtrSink
{
    int fd_ = -1;
    char sink_buf_[BUF_SIZE];
    size_t pos_ = 0;

    void flush_buffer()
    {
        if (pos_ == 0) return;
        size_t written = 0;
        while (written < pos_)
        {
            auto n = ::write(fd_, sink_buf_ + written, pos_ - written);
            if (n > 0) written += n;
            else if (n == -1 && errno != EINTR) break;
        }
        pos_ = 0;
    }

public:
    explicit DirectCharPtrSink(const char* path)
        : fd_(::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644))
    {}

    ~DirectCharPtrSink() { flush_buffer(); if (fd_ != -1) ::close(fd_); }

    // 返回当前可写位置的指针，调用者负责不越界
    char* current_pos() { return sink_buf_ + pos_; }

    void advance(size_t n)
    {
        pos_ += n;
        if (pos_ >= BUF_SIZE - 256) flush_buffer(); // 留余量
    }

    size_t available() const { return BUF_SIZE - pos_; }
};

static long long bench_charptr_direct(const char* path, int N)
{
    DirectCharPtrSink sink(path);

    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < N; ++i)
    {
        auto now = std::chrono::system_clock::now();
        // 确保 buffer 有足够空间
        if (sink.available() < 512) sink.advance(0); // 触发 flush
        auto end = std::format_to(sink.current_pos(),
                                  "[info] [main.cpp:42:10 in main()] value={} time={:%H:%M:%S}\n",
                                  i, now);
        sink.advance(static_cast<size_t>(end - sink.current_pos()));
    }
    auto finish = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(finish - start).count();
}

int main()
{
    constexpr int N = 1'000'000;
    const char* dev_null = "/dev/null";
    char tmp[] = "/tmp/ink_log_bench_direct.log";

    printf("=== format_to 直写 vs 栈缓冲对比 (%d 次) ===\n\n", N);

    printf("--- /dev/null ---\n");
    printf("栈缓冲 → memcpy → write : %4lld ms\n", bench_stack_buf(dev_null, N));
    printf("iterator 直写 sink 缓冲 : %4lld ms\n", bench_iterator_direct(dev_null, N));
    printf("char* 直写 sink 缓冲     : %4lld ms\n", bench_charptr_direct(dev_null, N));

    printf("\n--- 实际文件 ---\n");
    printf("栈缓冲 → memcpy → write : %4lld ms\n", bench_stack_buf(tmp, N));
    printf("iterator 直写 sink 缓冲 : %4lld ms\n", bench_iterator_direct(tmp, N));
    printf("char* 直写 sink 缓冲     : %4lld ms\n", bench_charptr_direct(tmp, N));

    std::remove(tmp);
    return 0;
}
