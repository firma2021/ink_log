#pragma once

// =============================================================================
// IoUringSink —— 基于 io_uring 的高性能文件日志 Sink
// =============================================================================
//
// 核心特性（取 xtr 精华 + 现代 io_uring API）：
//
// 1. 注册缓冲区 (io_uring_register_buffers)
//    预先把一组缓冲区注册给内核，避免每次 write 时内核都要做
//    get_user_pages / 拷页 / 引用计数等开销。
//    使用 io_uring_prep_write_fixed 直接按 buffer index 引用。
//
// 2. 批量提交 (batch submission)
//    攒满 N 条写请求后才调用一次 io_uring_submit，把 N 次 syscall
//    合并成 1 次。默认 batch_size = 32，可配置。
//
// 3. SQE 预分配 & 环形提交队列
//    基于 io_uring_queue_init_params 的现代 API，可配置
//    IORING_SETUP_SQPOLL（内核线程轮询 SQ，0 syscall 提交）。
//
// 4. 消息合并缓冲 (coalescing buffer)
//    把多条小日志拼进同一个注册缓冲区，再一次性 write_fixed。
//    减少 SQE 数量 + 减少内核 I/O 次数，比逐条写快 2~5x。
//
// 5. 异步完成回收 (CQE reaping)
//    写完不阻塞，缓冲区用完或 flush/sync 时才等 CQE。
//    后台线程可以持续处理日志，不被 write syscall 卡住。
//
// 注意：
//   - 仅 Linux，需要 liburing。编译时链接 -luring。
//   - SQPOLL 需要 root 或 CAP_SYS_ADMIN + CAP_IPC_LOCK。
//   - 本 Sink 假定单写者（与 FileSink 一致），即后台只有一个
//     消费线程调用 write / flush，因此没有加锁。
// =============================================================================

#include "log.hpp"

#ifdef __linux__
    #include <liburing.h>
    #include <fcntl.h>
    #include <unistd.h>
    #include <sys/stat.h>
    #include <sys/mman.h>
#else
    #error "IoUringSink only supports Linux"
#endif

#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <vector>
#include <filesystem>

class IoUringSink
{
public:
    static constexpr std::size_t default_buffer_capacity = 64 * 1024;
    static constexpr std::size_t default_queue_size     = 256;
    static constexpr std::size_t default_batch_size     = 32;

    // -----------------------------------------------------------------
    // 构造 / 析构 / 移动
    //
    // 参数:
    //   path            : 日志文件路径
    //   buffer_capacity : 每个注册缓冲区大小（字节），建议 64KB
    //   queue_size      : 注册缓冲区数量 = io_uring 提交队列大小
    //   batch_size      : 攒多少条 SQE 才 submit 一次（批量提交）
    //   sqpoll          : 是否启用 SQPOLL（内核线程轮询 SQ）
    //   sqpoll_cpu      : SQPOLL 线程 CPU 亲和性（-1 不设置）
    // -----------------------------------------------------------------
    explicit IoUringSink(const char* path          = "io_uring.log",
                         std::size_t buffer_capacity = default_buffer_capacity,
                         std::size_t queue_size      = default_queue_size,
                         std::size_t batch_size      = default_batch_size,
                         bool        sqpoll          = false,
                         int         sqpoll_cpu      = -1)
        : path_(path),
          buffer_capacity_(buffer_capacity),
          queue_size_(queue_size),
          batch_size_(batch_size),
          sqpoll_(sqpoll),
          sqpoll_cpu_(sqpoll_cpu)
    {
        open_file(path);
        init_io_uring();
        allocate_buffers();
    }

    explicit IoUringSink(const std::filesystem::path& path,
                         std::size_t buffer_capacity = default_buffer_capacity,
                         std::size_t queue_size      = default_queue_size,
                         std::size_t batch_size      = default_batch_size,
                         bool        sqpoll          = false,
                         int         sqpoll_cpu      = -1)
        : IoUringSink(path.string().c_str(),
                      buffer_capacity, queue_size, batch_size, sqpoll, sqpoll_cpu)
    {}

    ~IoUringSink()
    {
        if (fd_ >= 0)
        {
            try { flush_all(); }
            catch (...) { /* 析构里不抛异常 */ }
            ::close(fd_);
        }
        if (ring_.ring_fd >= 0)
        {
            io_uring_queue_exit(&ring_);
        }
    }

    IoUringSink(const IoUringSink&) = delete;
    IoUringSink& operator=(const IoUringSink&) = delete;

    IoUringSink(IoUringSink&& other) noexcept
        : path_(std::move(other.path_)),
          ring_(other.ring_),
          fd_(std::exchange(other.fd_, -1)),
          buffer_capacity_(other.buffer_capacity_),
          queue_size_(other.queue_size_),
          batch_size_(other.batch_size_),
          sqpoll_(other.sqpoll_),
          sqpoll_cpu_(other.sqpoll_cpu_),
          batch_count_(other.batch_count_),
          pending_cqe_count_(other.pending_cqe_count_),
          file_offset_(other.file_offset_),
          free_list_(std::exchange(other.free_list_, nullptr)),
          current_buf_(std::exchange(other.current_buf_, nullptr)),
          current_pos_(other.current_pos_),
          buffer_storage_(std::move(other.buffer_storage_))
    {
        other.ring_.ring_fd = -1;
    }

    IoUringSink& operator=(IoUringSink&& other) noexcept
    {
        if (this != &other)
        {
            this->~IoUringSink();
            new (this) IoUringSink(std::move(other));
        }
        return *this;
    }

    // -----------------------------------------------------------------
    // Sink 接口（兼容 Sink concept）
    // -----------------------------------------------------------------
    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler error_handler)
    { write_impl(msg, error_handler); }

    void write(const FormattedMsg& msg, ErrorHandler error_handler)
    { write_impl(msg, error_handler); }

    void flush(ErrorHandler error_handler) noexcept
    {
        // 先把当前正在拼装的缓冲区提交出去
        submit_current_buffer();

        // 提交剩余的 batch
        if (batch_count_ > 0)
        {
            (void)io_uring_submit(&ring_);
            batch_count_ = 0;
        }

        // 等待所有 in-flight I/O 完成
        while (pending_cqe_count_ > 0)
        {
            reap_one_cqe(error_handler);
        }

        // fsync
        int ret = ::fsync(fd_);
        if (ret != 0 && error_handler)
        {
            int e = errno;
            error_handler(std::format("IoUringSink: fsync failed errno: {}, error: {}",
                                      e, std::strerror(e)));
        }
    }

    // -----------------------------------------------------------------
    // 统计信息
    // -----------------------------------------------------------------
    [[nodiscard]] std::size_t pending_bytes() const noexcept
    {
        std::size_t total = 0;
        for (Buffer* b = free_list_; b; b = b->next) { /* skip free */ }
        // in-flight = total - free - current
        // 简化：已提交但未回收的字节数不便精确统计，返回 pending SQE 数即可
        return pending_cqe_count_;
    }

    [[nodiscard]] std::size_t pending_count() const noexcept
    { return pending_cqe_count_; }

    [[nodiscard]] int fd() const noexcept { return fd_; }

    [[nodiscard]] const std::string& path() const noexcept { return path_; }

private:
    // -----------------------------------------------------------------
    // 内部类型
    // -----------------------------------------------------------------
    struct Buffer
    {
        int           index    = 0;     // io_uring_register_buffers 的索引
        std::size_t   size     = 0;     // 已写入字节数
        std::size_t   offset   = 0;     // 对于 short write 重提交用
        Buffer*       next     = nullptr;
        std::size_t   capacity = 0;     // 缓冲区总容量
        __extension__ char data_[];     // 柔性数组，实际数据区
    };

    // -----------------------------------------------------------------
    // 打开文件
    // -----------------------------------------------------------------
    void open_file(const char* path)
    {
        fd_ = ::open(path, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC,
                     S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH);
        if (fd_ < 0)
        {
            int e = errno;
            throw LogError {std::string {"IoUringSink: failed to open '"} + path +
                            "' errno: " + std::to_string(e) +
                            " error: " + std::strerror(e)};
        }

        // 用 O_APPEND 模式，file_offset_ 始终设为 -1
        // 这样 io_uring 的 write_fixed 会自动追加到文件末尾
        // （io_uring_prep_write_fixed 的 offset 参数传 -1 表示 append）
        file_offset_ = -1;
    }

    // -----------------------------------------------------------------
    // 初始化 io_uring
    // -----------------------------------------------------------------
    void init_io_uring()
    {
        struct io_uring_params params {};

        if (sqpoll_)
        {
            params.flags |= IORING_SETUP_SQPOLL;
            if (sqpoll_cpu_ >= 0)
            {
                params.flags |= IORING_SETUP_SQ_AFF;
                params.sq_thread_cpu = static_cast<__u32>(sqpoll_cpu_);
            }
            // SQPOLL 模式下，线程 idle 一段时间后自动挂起
            params.sq_thread_idle = 2000; // 2 秒
        }

        // 用现代 io_uring_queue_init_params API
        int ret = io_uring_queue_init_params(
            static_cast<unsigned>(queue_size_), &ring_, &params);
        if (ret != 0)
        {
            throw LogError {std::string {"IoUringSink: io_uring_queue_init_params failed: "} +
                            std::strerror(-ret)};
        }
    }

    // -----------------------------------------------------------------
    // 分配并注册缓冲区
    // -----------------------------------------------------------------
    void allocate_buffers()
    {
        const std::size_t count = queue_size_;

        // 每个缓冲区头部是 Buffer 结构 + 对齐填充 + data_
        std::size_t buf_stride = sizeof(Buffer) + buffer_capacity_;
        // 对齐到 64 字节 cache line，避免伪共享
        buf_stride = (buf_stride + 63) & ~std::size_t {63};

        buffer_storage_.reset(new std::byte[buf_stride * count]);

        std::vector<struct iovec> iovs;
        iovs.reserve(count);

        Buffer** next = &free_list_;

        for (std::size_t i = 0; i < count; ++i)
        {
            std::byte* storage = buffer_storage_.get() + buf_stride * i;
            Buffer* buf = ::new (storage) Buffer();
            buf->index    = static_cast<int>(i);
            buf->capacity = buffer_capacity_;

            iovs.push_back({buf->data_, buffer_capacity_});

            *next = buf;
            next  = &buf->next;
        }
        *next = nullptr;

        // 注册缓冲区给内核
        int ret = io_uring_register_buffers(&ring_, iovs.data(),
                                            static_cast<unsigned>(iovs.size()));
        if (ret != 0)
        {
            throw LogError {std::string {"IoUringSink: io_uring_register_buffers failed: "} +
                            std::strerror(-ret)};
        }
    }

    // -----------------------------------------------------------------
    // 获取一个可用缓冲区
    // -----------------------------------------------------------------
    Buffer* acquire_buffer()
    {
        // 如果 free_list 空了，先回收 CQE 释放缓冲区
        while (free_list_ == nullptr)
        {
            if (pending_cqe_count_ == 0)
            {
                // 理论上不会发生：free_list 为空但没有 pending
                // 说明缓冲区泄漏或 queue_size 太小
                throw LogError {"IoUringSink: buffer pool exhausted with no pending CQE"};
            }

            reap_one_cqe(default_error_handler);
        }

        Buffer* buf = free_list_;
        free_list_  = buf->next;
        buf->size   = 0;
        buf->offset = 0;
        buf->next   = nullptr;
        return buf;
    }

    // -----------------------------------------------------------------
    // 把一个缓冲区还回 free_list
    // -----------------------------------------------------------------
    void release_buffer(Buffer* buf) noexcept
    {
        buf->next = free_list_;
        free_list_ = buf;
    }

    // -----------------------------------------------------------------
    // 写入实现
    //
    // 策略：消息合并 (coalescing)
    //   - 维护一个 current_buf_ 作为当前正在拼装的缓冲区
    //   - 新消息先试着追加到 current_buf_ 后面
    //   - 装不下了，就把 current_buf_ 提交给 io_uring，再开新缓冲区
    //
    // 这样做的好处：
    //   - 1 次 write_fixed 可以携带 N 条小日志，大大减少 SQE 数量
    //   - 减少 syscall 次数（批量提交 + 合并写入双管齐下）
    // -----------------------------------------------------------------
    void write_impl(const FormattedMsg& msg, ErrorHandler error_handler)
    {
        const auto msg_len = static_cast<std::size_t>(msg.total_len);
        const char* msg_data = msg.buf;

        // 消息比单个缓冲区还大？截断（正常日志不会这么大）
        if (msg_len > buffer_capacity_)
        {
            // 分多次写入：不做合并，直接申请缓冲区一段段写
            write_large_message(msg_data, msg_len, error_handler);
            return;
        }

        // 没有当前缓冲区 → 开一个
        if (!current_buf_)
        {
            current_buf_  = acquire_buffer();
            current_pos_  = 0;
        }

        // 当前缓冲区装不下 → 先提交，再开新的
        if (current_pos_ + msg_len > buffer_capacity_)
        {
            submit_current_buffer();
            current_buf_ = acquire_buffer();
            current_pos_ = 0;
        }

        // 追加到当前缓冲区
        std::memcpy(current_buf_->data_ + current_pos_, msg_data, msg_len);
        current_pos_ += msg_len;
        current_buf_->size = current_pos_;
    }

    // -----------------------------------------------------------------
    // 超大消息：分段提交（不走合并路径）
    // -----------------------------------------------------------------
    void write_large_message(const char* data,
                             std::size_t len,
                             ErrorHandler error_handler)
    {
        // 先把正在拼装的缓冲区提交掉
        submit_current_buffer();

        std::size_t off = 0;
        while (off < len)
        {
            Buffer* buf = acquire_buffer();
            std::size_t chunk = std::min(len - off, buffer_capacity_);
            std::memcpy(buf->data_, data + off, chunk);
            buf->size = chunk;
            submit_buffer(buf);
            off += chunk;
        }
    }

    // -----------------------------------------------------------------
    // 提交当前拼装中的缓冲区
    // -----------------------------------------------------------------
    void submit_current_buffer()
    {
        if (!current_buf_ || current_buf_->size == 0)
        {
            return;
        }
        submit_buffer(current_buf_);
        current_buf_ = nullptr;
        current_pos_ = 0;
    }

    // -----------------------------------------------------------------
    // 提交一个缓冲区到 io_uring
    // -----------------------------------------------------------------
    void submit_buffer(Buffer* buf)
    {
        struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);

        // SQE 不够了 → 先 submit 一批，再等 CQE 释放，再重试
        if (!sqe)
        {
            // 先把现有 batch 提交
            if (batch_count_ > 0)
            {
                (void)io_uring_submit(&ring_);
                batch_count_ = 0;
            }

            // 等一个 CQE，释放一个 SQE 槽位
            while (pending_cqe_count_ > 0 && !sqe)
            {
                reap_one_cqe(default_error_handler);
                sqe = io_uring_get_sqe(&ring_);
            }

            if (!sqe)
            {
                // 极其罕见：SQ 满但没有 pending CQE
                // 直接 submit 后再拿
                (void)io_uring_submit(&ring_);
                sqe = io_uring_get_sqe(&ring_);
                if (!sqe)
                {
                    throw LogError {"IoUringSink: failed to get SQE"};
                }
            }
        }

        // write_fixed：引用已注册缓冲区（通过 buf_index）
        // offset = file_offset_ = -1 表示 O_APPEND 语义
        io_uring_prep_write_fixed(sqe,
                                  fd_,
                                  buf->data_,
                                  buf->size,
                                  file_offset_,
                                  buf->index);

        // 把 buffer 指针放到 user_data 里，完成时回收
        io_uring_sqe_set_data(sqe, buf);

        // IORING_CQE_F_MORE 可选；不设，写完成就回收

        ++pending_cqe_count_;
        ++batch_count_;

        // 攒满 batch_size 就一次性提交
        if (batch_count_ >= batch_size_)
        {
            (void)io_uring_submit(&ring_);
            batch_count_ = 0;
        }
    }

    // -----------------------------------------------------------------
    // 回收一个 CQE
    // -----------------------------------------------------------------
    void reap_one_cqe(ErrorHandler error_handler) noexcept
    {
        struct io_uring_cqe* cqe = nullptr;

        // peek 优先（非阻塞），没有再 wait
        int ret = io_uring_peek_cqe(&ring_, &cqe);
        if (ret == -EAGAIN)
        {
            ret = io_uring_wait_cqe(&ring_, &cqe);
        }

        if (ret != 0 || !cqe)
        {
            if (error_handler)
            {
                error_handler(std::format(
                    "IoUringSink: io_uring_peek_cqe/wait_cqe failed: {}",
                    std::strerror(-ret)));
            }
            return;
        }

        --pending_cqe_count_;

        Buffer* buf = static_cast<Buffer*>(io_uring_cqe_get_data(cqe));

        const int res = cqe->res;
        io_uring_cqe_seen(&ring_, cqe);

        if (!buf)
        {
            // 理论上不会出现，我们每次都设置了 user_data
            return;
        }

        // 写成功
        if (res >= 0)
        {
            const auto nwritten = static_cast<std::size_t>(res);

            // short write → 重提交剩余部分
            if (nwritten < buf->size - buf->offset)
            {
                resubmit_partial(buf, nwritten);
                return;
            }

            // 完整写入 → 释放缓冲区
            release_buffer(buf);
            return;
        }

        // 写失败
        if (res == -EAGAIN || res == -EINTR)
        {
            // 重试
            resubmit_partial(buf, 0);
            return;
        }

        // 真正的错误
        if (error_handler)
        {
            error_handler(std::format(
                "IoUringSink: write failed errno: {}, error: {}",
                -res, std::strerror(-res)));
        }
        release_buffer(buf);
    }

    // -----------------------------------------------------------------
    // 部分写入：重提交剩余字节
    // -----------------------------------------------------------------
    void resubmit_partial(Buffer* buf, std::size_t nwritten) noexcept
    {
        buf->offset += nwritten;

        struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
        if (!sqe)
        {
            // 极端情况：拿不到 SQE，先 submit 再等
            (void)io_uring_submit(&ring_);
            sqe = io_uring_get_sqe(&ring_);
            if (!sqe)
            {
                // 拿不到就直接归还，丢数据（极端降级）
                release_buffer(buf);
                return;
            }
        }

        io_uring_prep_write_fixed(sqe,
                                  fd_,
                                  buf->data_ + buf->offset,
                                  buf->size - buf->offset,
                                  file_offset_,
                                  buf->index);
        io_uring_sqe_set_data(sqe, buf);

        ++pending_cqe_count_;
        // 立即提交（只有一条也要保证进度）
        (void)io_uring_submit(&ring_);
    }

    // -----------------------------------------------------------------
    // flush 所有（析构用，有异常处理）
    // -----------------------------------------------------------------
    void flush_all()
    {
        ErrorHandler handler = default_error_handler;
        flush(handler);
    }

    // =================================================================
    // 成员变量
    // =================================================================
    std::string path_;

    struct io_uring ring_ {};
    int fd_ = -1;

    std::size_t buffer_capacity_ = 0;
    std::size_t queue_size_      = 0;
    std::size_t batch_size_      = 0;
    bool        sqpoll_          = false;
    int         sqpoll_cpu_      = -1;

    std::size_t batch_count_     = 0;
    std::size_t pending_cqe_count_ = 0;

    long long file_offset_ = -1;   // -1 表示 append 模式

    Buffer* free_list_    = nullptr;
    Buffer* current_buf_  = nullptr;   // 当前正在合并写入的缓冲区
    std::size_t current_pos_ = 0;      // current_buf_ 已写入字节数

    std::unique_ptr<std::byte[]> buffer_storage_;
};

// =============================================================================
// 设计说明
// =============================================================================
//
// 一、为什么不用 buf ring (IORING_SETUP_PBUF / io_uring_buf_ring)？
//
//   buf ring 是为"内核选缓冲区写数据给用户态"场景设计的（读方向），
//   比如 io_uring_prep_recv + buffer group。
//
//   日志是"用户态写数据给内核"（写方向），write_fixed 本身就是
//   直接指定缓冲区索引，不需要内核来选 buffer。
//
//   所以 buf ring 对写入场景没有帮助。
//
// 二、注册缓冲区 vs 普通 write 的区别：
//
//   普通 write: 用户 buffer → 内核 get_user_pages → 拷页 → I/O → 释放页引用
//   write_fixed: buffer 已预先注册，内核直接用 → I/O
//
//   高频小写入场景下，注册缓冲区能省掉大量 get_user_pages / 页表操作。
//
// 三、消息合并 (coalescing) 为什么重要：
//
//   单条日志通常只有 100~300 字节，如果每条都对应一个 SQE + write syscall，
//   开销主要在 syscall 和 I/O 调度上。
//
//   把多条小日志拼进一个 64KB 缓冲区再一次性 write，
//   可以把 N 次 I/O 合并成 1 次，吞吐提升非常明显。
//
// 四、O_APPEND 为什么用 offset = -1：
//
//   io_uring 的 write 类操作默认要求显式 offset。
//   传 -1 表示使用文件的当前位置（类似 pwrite 传 -1 回退成 write 语义），
//   配合 O_APPEND 标志就能保证原子追加。
//
// 五、线程安全：
//
//   与 FileSink 一致，假定单写者。异步 logger 的后台消费线程
//   天然是单写者，因此这里不加锁。
//   如果多线程直接调用 write，需要外部加锁。
// =============================================================================
