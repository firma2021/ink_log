#pragma once

#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>
#ifdef _WIN32
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
    #include <sys/mman.h>
    #include <unistd.h>
    #ifdef __linux__
        #include <fcntl.h>
    #endif
#endif
#ifdef INK_LOG_ASYNC_TEST_HOOKS
namespace ink_log_test_hook
{
inline std::atomic<void (*)()> after_idle_poll {nullptr};
inline std::atomic<void (*)()> before_idle_wake_load {nullptr};
inline std::atomic<void (*)()> after_wake_notify {nullptr};
inline std::atomic<void (*)()> on_block_wait_enter {nullptr};
inline std::atomic<void (*)()> after_flush_ticket {nullptr};
inline std::atomic<void (*)()> on_stop_begin {nullptr};
inline std::atomic<void (*)()> on_shared_time_collect {nullptr};
inline std::atomic<void (*)()> on_producer_event_time_collect {nullptr};
inline std::atomic<void (*)()> on_backend_thread_start {nullptr};

inline void invoke(std::atomic<void (*)()>& hook) noexcept
{
    if (auto fn = hook.load(std::memory_order_acquire)) { fn(); }
}
} // namespace ink_log_test_hook
#endif
// ==========================================
class MirroredMemoryMapping
{
public:
    enum class HugePagesPolicy : unsigned char
    {
        Never, // 不使用大页
        Try,   // 尝试大页，失败回退（默认，来自 Quill）
        Always // 必须使用大页，失败则放弃
    };

    MirroredMemoryMapping() = default;

    explicit MirroredMemoryMapping(std::size_t capacity,
                                   HugePagesPolicy huge_pages = HugePagesPolicy::Try)
    { create(capacity, huge_pages); }

    ~MirroredMemoryMapping()
    {
        if (mapped_base)
        {
#ifdef __linux__
            if (mirrored)
            {
                // 析构第二个映射（镜像区）
                ::munmap(static_cast<std::byte*>(mapped_base) + mapped_capacity, mapped_capacity);
                // mapped_base 自身由第一个映射覆盖，也需 munmap
                ::munmap(mapped_base, mapped_capacity);
            }
            else
            {
                ::munmap(mapped_base, mapped_capacity);
            }
#elif defined(_WIN32)
            ::UnmapViewOfFile(static_cast<std::byte*>(mapped_base) + mapped_capacity);
            ::UnmapViewOfFile(mapped_base);
            if (mapping_handle != nullptr)
            {
                ::CloseHandle(mapping_handle);
                mapping_handle = nullptr;
            }
            ::VirtualFree(mapped_base, 0, MEM_RELEASE);
#elif defined(__unix__) || defined(__APPLE__)
            ::munmap(mapped_base, mapped_capacity);
#endif
        }
    }

    MirroredMemoryMapping(const MirroredMemoryMapping&) = delete;
    MirroredMemoryMapping& operator=(const MirroredMemoryMapping&) = delete;
    MirroredMemoryMapping(MirroredMemoryMapping&& other) noexcept
        : mapped_base(other.mapped_base),
          mapped_capacity(other.mapped_capacity),
          mirrored(other.mirrored)
#ifdef _WIN32
          ,
          mapping_handle(other.mapping_handle)
#endif
    {
        other.mapped_base = nullptr;
        other.mapped_capacity = 0;
        other.mirrored = false;
#ifdef _WIN32
        other.mapping_handle = nullptr;
#endif
    }

    MirroredMemoryMapping& operator=(MirroredMemoryMapping&& other) noexcept
    {
        if (this != &other)
        {
            this->~MirroredMemoryMapping();
            new (this) MirroredMemoryMapping(std::move(other));
        }
        return *this;
    }

    std::byte* data() const noexcept { return static_cast<std::byte*>(mapped_base); }
    std::size_t capacity() const noexcept { return mapped_capacity; }

    // 双映射是否生效：非镜像时 [data, data+capacity) 之后不是合法内存，
    // 读取必须限制在 capacity 内（由 SpscRingBuffer 决定是否截断）。
    bool is_mirrored() const noexcept { return mirrored; }

private:
    void create(std::size_t capacity, HugePagesPolicy huge_pages = HugePagesPolicy::Try)
    {
        if (capacity == 0)
        {
            throw std::invalid_argument {"MirroredMemoryMapping capacity must be positive"};
        }
        if (capacity > std::numeric_limits<std::size_t>::max() / 2)
        {
            throw std::length_error {"MirroredMemoryMapping capacity is too large"};
        }

#ifdef __linux__
        // 大页模式必须走镜像映射流程，否则 SpscRingBuffer 跨边界写入会越界
        // 因此不再对大页做提前返回，而是让大页与普通页一起走双映射路径
        (void)huge_pages; // 大页策略暂不使用，保留接口供未来实现大页双映射

        // 双映射步骤（Linux）:
        // 1. shm_open 创建匿名共享内存（可用 MAP_SHARED 双映射）
        // 2. ftruncate 设置大小
        // 3. mmap 预留 2*capacity 虚拟地址空间（PROT_NONE）
        // 4. MAP_FIXED 将同一 fd 映射到 [base, base+capacity) 和 [base+capacity, base+2*capacity)
        // 5. shm_unlink 删除共享内存名（fd 仍有效，进程退出后自动回收）
        char shm_name[64];
        std::snprintf(shm_name, sizeof(shm_name), "/ink_log_log_%d", ::getpid());
        int fd = ::shm_open(shm_name, O_CREAT | O_RDWR | O_EXCL, S_IRUSR | S_IWUSR);
        if (fd < 0)
        {
            // 回退：非镜像模式（性能略差，需处理回绕）
            // 注意：只分配 capacity 大小，不需要 2x
            void* mem = ::mmap(nullptr,
                               capacity,
                               PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE,
                               -1,
                               0);
            if (mem == MAP_FAILED)
            {
                throw std::runtime_error {"MirroredMemoryMapping: fallback mmap failed"};
            }
            mapped_base = mem;
            mapped_capacity = capacity;
            mirrored = false;
            return;
        }
        ::shm_unlink(shm_name); // 立即删除，fd 仍有效

        if (::ftruncate(fd, static_cast<off_t>(capacity)) < 0)
        {
            ::close(fd);
            throw std::runtime_error {"MirroredMemoryMapping: ftruncate failed"};
        }

        const std::size_t reserved_size = capacity * 2;
        // 预留 2*capacity 虚拟地址空间
        void* reserve =
            ::mmap(nullptr, reserved_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (reserve == MAP_FAILED)
        {
            ::close(fd);
            throw std::runtime_error {"MirroredMemoryMapping: reserve mmap failed"};
        }

        // 主映射：[reserve, reserve+capacity)
        void* primary = ::mmap(reserve,
                               capacity,
                               PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_FIXED | MAP_POPULATE,
                               fd,
                               0);
        if (primary != reserve)
        {
            if (primary != MAP_FAILED) { ::munmap(primary, capacity); }
            ::munmap(reserve, reserved_size);
            ::close(fd);
            throw std::runtime_error {"MirroredMemoryMapping: primary mmap failed"};
        }

        // 镜像映射：[reserve+capacity, reserve+2*capacity)
        auto* mirror_target = static_cast<std::byte*>(reserve) + capacity;
        void* mirror = ::mmap(mirror_target,
                              capacity,
                              PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_FIXED | MAP_POPULATE,
                              fd,
                              0);
        if (mirror != mirror_target)
        {
            if (mirror != MAP_FAILED) { ::munmap(mirror, capacity); }
            ::munmap(reserve, reserved_size);
            ::close(fd);
            // 镜像映射失败，但主映射还在——继续使用非镜像模式
            // 分配 capacity 大小的普通内存
            void* mem = ::mmap(nullptr,
                               capacity,
                               PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE,
                               -1,
                               0);
            if (mem == MAP_FAILED)
            {
                throw std::runtime_error {"MirroredMemoryMapping: fallback mmap failed"};
            }
            mapped_base = mem;
            mapped_capacity = capacity;
            mirrored = false;
            return;
        }

        mapped_base = reserve;
        mapped_capacity = capacity;
        mirrored = true;
        ::close(fd);
#elif defined(_WIN32)
        // Windows: CreateFileMapping + MapViewOfFileEx
        const DWORD capacity_high = static_cast<DWORD>(capacity >> 32);
        const DWORD capacity_low = static_cast<DWORD>(capacity & 0xFFFFFFFFu);
        HANDLE file_mapping = ::CreateFileMappingW(INVALID_HANDLE_VALUE,
                                                   nullptr,
                                                   PAGE_READWRITE,
                                                   capacity_high,
                                                   capacity_low,
                                                   nullptr);
        if (!file_mapping)
        {
            throw std::runtime_error {"MirroredMemoryMapping: CreateFileMappingW failed"};
        }

        // 预留 2*capacity 虚拟地址；MapViewOfFileEx 必须映射到该保留区间。
        void* reserve = ::VirtualAlloc(nullptr, capacity * 2, MEM_RESERVE, PAGE_NOACCESS);
        if (!reserve)
        {
            ::CloseHandle(file_mapping);
            throw std::runtime_error {"MirroredMemoryMapping: VirtualAlloc failed"};
        }

        // 映射到 reserve
        void* primary =
            ::MapViewOfFileEx(file_mapping, FILE_MAP_ALL_ACCESS, 0, 0, capacity, reserve);
        if (!primary)
        {
            ::VirtualFree(reserve, 0, MEM_RELEASE);
            ::CloseHandle(file_mapping);
            throw std::runtime_error {"MirroredMemoryMapping: primary MapViewOfFileEx failed"};
        }

        // 映射到 reserve+capacity（镜像）
        void* mirror = ::MapViewOfFileEx(file_mapping,
                                         FILE_MAP_ALL_ACCESS,
                                         0,
                                         0,
                                         capacity,
                                         static_cast<std::byte*>(reserve) + capacity);
        if (!mirror)
        {
            ::UnmapViewOfFile(primary);
            ::VirtualFree(reserve, 0, MEM_RELEASE);
            ::CloseHandle(file_mapping);
            throw std::runtime_error {"MirroredMemoryMapping: mirror MapViewOfFileEx failed"};
        }

        mapped_base = reserve;
        mapped_capacity = capacity;
        mirrored = true;
        mapping_handle = file_mapping;
#elif defined(__unix__) || defined(__APPLE__)
        // 非 Linux POSIX 回退：单映射非镜像缓冲；SPSC 按回绕逻辑工作。
        (void)huge_pages;
        int flags = MAP_PRIVATE;
    #ifdef MAP_ANONYMOUS
        flags |= MAP_ANONYMOUS;
    #else
        flags |= MAP_ANON;
    #endif
        void* mem = ::mmap(nullptr, capacity, PROT_READ | PROT_WRITE, flags, -1, 0);
        if (mem == MAP_FAILED)
        {
            throw std::runtime_error {"MirroredMemoryMapping: fallback mmap failed"};
        }
        mapped_base = mem;
        mapped_capacity = capacity;
        mirrored = false;
#else
        (void)huge_pages;
        throw std::runtime_error {"MirroredMemoryMapping: unsupported platform"};
#endif
    }

    void* mapped_base = nullptr;
    std::size_t mapped_capacity = 0;
    bool mirrored = true;
#ifdef _WIN32
    HANDLE mapping_handle = nullptr;
#endif
};

// ==========================================
// SPSC 镜像环形缓冲区
// 单生产者单消费者，无锁，投机写入
//
// 核心设计:
//   1. 镜像映射: 同一物理内存映射到两段连续虚拟地址
//      写入时用 write_position & position_mask 计算偏移，镜像保证跨边界数据在虚拟地址空间连续
//      无需处理环形缓冲区的回绕问题，一次 memcpy 搞定
//
//   2. 单调递增位置: write_position 和 nread 都是单调递增的 uint64
//      实际缓冲区偏移 = position & (capacity - 1)（capacity 为 2 的幂，等价于取模）
//      避免传统环形缓冲区 nread/nwritten 回绕时的 ABA 问题
//
//   3. write_limit = nread + capacity: 将"可用空间"计算从
//      (capacity - (write_position - nread)) 转化为 (write_limit - write_position)
//      一次无符号减法即得可用字节数，无需判断回绕
//
//   4. 投机写入(speculative write): writer 缓存 write_limit 到本地变量
//      热路径上先估算空间，不足时才加载原子值精确计算
//      避免热路径上的原子 load（跨 cache line 的 bounce 代价约 40-100ns）
//
//   5. 批量读取提交: consumer 累积 consume 字节到 reader_pending_write_limit，
//      仅在达到 read_commit_threshold (容量 5%) 时执行一次原子 store 更新 write_limit
//      大幅减少 write_limit 所在 cache line 的远程失效（来自 Quill）
// ==========================================
class SpscRingBuffer
{
public:
    // capacity 可以是任意正数；内部向上取整到 2 的幂，满足位掩码回绕算法。
    explicit SpscRingBuffer(std::size_t capacity = 256 * 1024,
                            MirroredMemoryMapping::HugePagesPolicy huge_pages =
                                MirroredMemoryMapping::HugePagesPolicy::Try)
        : ring_buffer(normalize_capacity(capacity), huge_pages),
          write_position {0},
          write_base(ring_buffer.data()),
          buffer_capacity(normalize_capacity(capacity)),
          position_mask(normalize_capacity(capacity) - 1),
          writer_cached_write_limit(normalize_capacity(capacity)),
          writer_cached_write_position(0),
          write_limit(normalize_capacity(capacity)),
          read_commit_threshold(std::max<std::size_t>(1, normalize_capacity(capacity) / 20)),
          read_uncommitted(0),
          reader_pending_write_limit(normalize_capacity(capacity))
    {
        if (ring_buffer.data() == nullptr || ring_buffer.capacity() != buffer_capacity)
        {
            throw std::runtime_error {"SpscRingBuffer: ring buffer mapping unavailable"};
        }
    }

    // ===== 生产者接口（仅单线程调用）=====

    // 可写/可读区域统一用 std::span 表示。
    // 原来是自定义的 Span {begin, end}：与 std::span 布局相同（16 字节），
    // 换成标准类型后可直接使用 subspan/first/last 等标准操作。
    // 实测两者 size()/empty() 完全等价（1.57 vs 1.58 ns）。
    // 访问改用 data()/size()，不再是数据成员 begin/end。
    using Span = std::span<std::byte>;

    // 普通映射回绕时写入的跳尾标记头大小；消费者通过空函数指针识别并跳过整段尾部。
    static constexpr std::size_t skip_marker_size = sizeof(void (*)());

    // 投机写：用本地缓存的 write_limit 估算可写空间，避免原子 load 的 cache line bounce
    // 如果估算不足，调用者应回退到 write_span 精确计算
    Span write_span_spec(std::size_t min_size = 0) noexcept
    {
        // 投机：使用缓存的 write_limit，不触发跨核原子 load
        return prepare_write_span(min_size,
                                  writer_cached_write_limit - writer_cached_write_position);
    }

    // 精确写：从原子变量加载最新的 write_limit，计算准确的可写空间
    // 比投机写多一次原子 load（跨 cache line），仅在投机写返回空时调用
    Span write_span(std::size_t min_size = 0) noexcept
    {
        // 从原子变量加载最新读位置，刷新本地缓存
        writer_cached_write_limit = write_limit.load(std::memory_order_acquire);
        return prepare_write_span(min_size,
                                  writer_cached_write_limit - writer_cached_write_position);
    }

    // 发布写入：将 write_position 存入原子变量，消费者通过 acquire 语义可见
    void commit(std::size_t nbytes) noexcept
    {
        writer_cached_write_position += nbytes;
        write_position.store(writer_cached_write_position, std::memory_order_release);
#ifdef INK_LOG_CACHE_LINE_OPT
    // 来自 Quill 的缓存行优化：提交后刷出脏行，减少消费者核心的缓存 bounce
    // 仅在极端高吞吐场景下有价值，默认关闭
    // 开启方式: 编译时定义 INK_LOG_CACHE_LINE_OPT
    #if defined(__SSE2__)
        {
            constexpr std::size_t cache_line = 64;
            auto* cur = write_base + ((writer_cached_write_position - nbytes) & position_mask);
            auto* end = write_base + (writer_cached_write_position & position_mask);
            for (; cur < end; cur += cache_line) { _mm_clflushopt(cur); }
        }
    #endif
#endif
    }

    // ===== 消费者接口（仅单线程调用）=====

    // 读取已写入但未消费的数据 span
    // nread 通过 write_limit - capacity 反算（write_limit 存储的是 nread + capacity）
    Span read_span() noexcept
    {
        const std::size_t nread = write_limit.load(std::memory_order_relaxed) - buffer_capacity;
        const std::size_t offset = nread & position_mask;
        std::byte* b = ring_buffer.data() + offset;
        std::size_t available = write_position.load(std::memory_order_acquire) - nread;
        if (!is_mirrored())
        {
            // 普通映射只能描述真实可读的连续区间，不能先跨界再截断。
            const std::size_t until_end = buffer_capacity - offset;
            if (available > until_end) { available = until_end; }
        }
        return {b, available};
    }

    // 缓冲区结束位置。镜像模式下它只是“回绕点”，不是可读区域的终点；
    // 非镜像模式下才是硬边界。
    std::byte* buffer_end() const noexcept { return ring_buffer.data() + buffer_capacity; }

    bool is_mirrored() const noexcept { return ring_buffer.is_mirrored(); }

    // 读取可安全延伸到的位置：镜像模式可越过 buffer_end（镜像区连续），
    // 非镜像模式必须停在边界。
    std::byte* read_limit(std::byte* span_end) const noexcept
    {
        if (is_mirrored()) { return span_end; }
        const auto* limit = buffer_end();
        return span_end < limit ? span_end : const_cast<std::byte*>(limit);
    }

    // 发布读取：批量提交（来自 Quill 的优化）
    // 累积到容量 5% 才执行一次原子 store，大幅减少缓存行 bounce
    void consume(std::size_t nbytes) noexcept
    {
        read_uncommitted += nbytes;
        reader_pending_write_limit += nbytes;
        if (read_uncommitted >= read_commit_threshold) [[unlikely]]
        {
            write_limit.store(reader_pending_write_limit, std::memory_order_release);
            write_limit.notify_all();
            read_uncommitted = 0;
        }
    }

    // 强制提交所有未提交的读取（flush/stop 时调用）
    void commit_read() noexcept
    {
        if (read_uncommitted > 0)
        {
            write_limit.store(reader_pending_write_limit, std::memory_order_release);
            write_limit.notify_all();
            read_uncommitted = 0;
        }
    }

    // 队列满时等待空间。
    //
    // 为什么不能纯用 std::atomic::wait 阻塞：
    //   消费端只在「累计消费达到容量 5%」时才 store write_limit 并 notify。
    //   若生产者恰好在两次提交之间进入 wait，消费者会继续消费但迟迟不 notify，
    //   生产者的 expected 一直未变，就会永久阻塞（实测会让多线程测试死锁）。
    //   std::atomic::wait 没有超时版本，所以这里用「先让出、后睡眠」的混合策略：
    //   前 64 轮 yield，保持与自旋相近的延迟；之后转入 sleep，避免长期占用核心。
    void wait_for_space(std::size_t min_size) noexcept
    {
        writer_cached_write_limit = write_limit.load(std::memory_order_acquire);
        if (writer_cached_write_limit - writer_cached_write_position >= min_size) { return; }
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::on_block_wait_enter);
#endif

        for (int spin = 0; spin < 64; ++spin)
        {
            std::this_thread::yield();
            writer_cached_write_limit = write_limit.load(std::memory_order_acquire);
            if (writer_cached_write_limit - writer_cached_write_position >= min_size) { return; }
        }

        while (writer_cached_write_limit - writer_cached_write_position < min_size)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
            writer_cached_write_limit = write_limit.load(std::memory_order_acquire);
        }
    }

    std::size_t capacity() const noexcept { return buffer_capacity; }

    // 已发布的写入绝对位置（release/acquire 同步，供控制面捕获 flush 边界）。
    [[nodiscard]] std::size_t write_position_snapshot() const noexcept
    { return write_position.load(std::memory_order_acquire); }

    // 消费者已提交的读取绝对位置（基于 write_limit = nread + capacity）。
    [[nodiscard]] std::size_t read_position_snapshot() const noexcept
    { return write_limit.load(std::memory_order_acquire) - buffer_capacity; }

private:
    static std::size_t normalize_capacity(std::size_t capacity)
    {
        if (capacity == 0)
        {
            throw std::invalid_argument {"SpscRingBuffer capacity must be positive"};
        }
        constexpr std::size_t max_two_capacity = std::numeric_limits<std::size_t>::max() / 2;
        if (capacity > max_two_capacity)
        {
            throw std::length_error {"SpscRingBuffer capacity is too large"};
        }
        const auto normalized = std::bit_ceil(capacity);
        if (normalized == 0 || normalized > max_two_capacity)
        {
            throw std::length_error {"SpscRingBuffer capacity is too large"};
        }
        return normalized;
    }

    // 计算可用写区间。min_size == 0 保留原有行为；正数 min_size 保证返回空或
    // 连续区间长度至少 min_size。非镜像模式尾部不足时发布跳尾标记并回绕。
    Span prepare_write_span(std::size_t min_size, std::size_t available) noexcept
    {
        const std::size_t offset = writer_cached_write_position & position_mask;
        std::byte* b = write_base + offset;
        if (min_size == 0) { return {b, writable_extent(b, available)}; }

        if (available < min_size) [[unlikely]] { return {}; }

        if (is_mirrored()) { return {b, available}; }

        const std::size_t tail = buffer_capacity - offset;
        if (tail >= min_size) { return {b, tail < available ? tail : available}; }

        // 尾部放不下完整请求但总空间足够：在尾部写入跳尾标记（尾部不足标记头时
        // 填零，由消费者按剩余长度不足头大小识别），发布进度后从偏移 0 开始。
        publish_skip_marker(offset, tail);
        const std::size_t after_wrap = writer_cached_write_limit - writer_cached_write_position;
        if (after_wrap < min_size) [[unlikely]] { return {}; }
        return {write_base, after_wrap};
    }

    void publish_skip_marker(std::size_t offset, std::size_t tail) noexcept
    {
        std::byte* base = ring_buffer.data();
        if (tail >= skip_marker_size)
        {
            void (*null_fn)() = nullptr;
            std::memcpy(base + offset, &null_fn, skip_marker_size);
        }
        else
        {
            std::memset(base + offset, 0, tail);
        }
        writer_cached_write_position += tail;
        write_position.store(writer_cached_write_position, std::memory_order_release);
    }

    // 可写范围修正：镜像模式下 [write_base, write_base + 2*capacity) 都是合法内存，
    // 可直接使用 available。非镜像回退模式只有 capacity 大小的映射，
    // 若写入位置靠近末尾，可写长度必须截断到映射边界，否则会越界。
    std::size_t writable_extent(std::byte* begin, std::size_t available) const noexcept
    {
        if (is_mirrored()) { return available; }

        const auto offset = static_cast<std::size_t>(begin - ring_buffer.data());
        const std::size_t until_end = buffer_capacity - offset;
        return available < until_end ? available : until_end;
    }

    // 缓冲区本体（必须在 write_base 之前声明，因为 write_base 依赖 ring_buffer.data()）
    MirroredMemoryMapping ring_buffer;

    // --- 写者共享（cache line 隔离）---
    alignas(64) std::atomic<std::size_t> write_position {0};

    // --- 写者私有 ---
    std::byte* write_base;
    std::size_t buffer_capacity;
    std::size_t position_mask;
    std::size_t writer_cached_write_limit;
    std::size_t writer_cached_write_position = 0;

    // --- 读者共享（cache line 隔离）---
    alignas(64) std::atomic<std::size_t> write_limit;

    // --- 读者私有 ---
    std::size_t read_commit_threshold;
    std::size_t read_uncommitted;
    std::size_t reader_pending_write_limit;
};
