#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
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
#elif defined(__APPLE__)
    #include <mach/error.h>
    #include <mach/mach.h>
    #include <mach/mach_vm.h>
    #include <mach/vm_inherit.h>
    #include <mach/vm_prot.h>
    #include <mach/vm_statistics.h>
    #include <sys/types.h>
    #include <unistd.h>
#elif defined(__linux__)
    #include <fcntl.h>
    #include <sys/mman.h>
    #include <sys/types.h>
    #include <unistd.h>
#elif defined(__unix__)
    #include <sys/types.h>
    #include <unistd.h>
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
#ifdef INK_LOG_MIRRORED_MAPPING_TEST_HOOKS
namespace ink_log_mapping_test_hook
{
enum class FailurePoint : int
{
    none = 0,
    linux_shm_open,
    linux_shm_unlink,
    linux_ftruncate,
    linux_reserve,
    linux_map_primary,
    linux_map_mirror,
    win_reserve,
    win_split,
    win_create_section,
    win_map_first,
    win_map_second,
    mac_allocate,
    mac_remap,
};

inline std::atomic<int> failure_point {static_cast<int>(FailurePoint::none)};
inline std::atomic<std::size_t> granularity_override {0};
inline std::atomic<long long> live_resources {0};
inline std::atomic<long long> acquired_resources {0};
inline std::atomic<long long> released_resources {0};

inline bool should_fail(FailurePoint point) noexcept
{
    return failure_point.load(std::memory_order_relaxed) == static_cast<int>(point);
}
inline void set_failure(FailurePoint point) noexcept
{
    failure_point.store(static_cast<int>(point), std::memory_order_relaxed);
}
inline void clear_failure() noexcept
{
    failure_point.store(static_cast<int>(FailurePoint::none), std::memory_order_relaxed);
}
inline void set_granularity_override(std::size_t value) noexcept
{
    granularity_override.store(value, std::memory_order_relaxed);
}
inline void clear_granularity_override() noexcept
{
    granularity_override.store(0, std::memory_order_relaxed);
}
inline long long live() noexcept { return live_resources.load(std::memory_order_relaxed); }
inline long long acquired() noexcept
{
    return acquired_resources.load(std::memory_order_relaxed);
}
inline long long released() noexcept
{
    return released_resources.load(std::memory_order_relaxed);
}
inline void reset_stats() noexcept
{
    acquired_resources.store(0, std::memory_order_relaxed);
    released_resources.store(0, std::memory_order_relaxed);
}
inline void acquire_resource() noexcept
{
    live_resources.fetch_add(1, std::memory_order_relaxed);
    acquired_resources.fetch_add(1, std::memory_order_relaxed);
}
inline void release_resource() noexcept
{
    live_resources.fetch_sub(1, std::memory_order_relaxed);
    released_resources.fetch_add(1, std::memory_order_relaxed);
}

inline std::atomic<int> diagnostic_alloc_failure {0};

inline void fail_next_diagnostic_alloc_once() noexcept
{
    diagnostic_alloc_failure.store(1, std::memory_order_relaxed);
}

inline void clear_diagnostic_alloc_failure() noexcept
{
    diagnostic_alloc_failure.store(0, std::memory_order_relaxed);
}

inline bool consume_diagnostic_alloc_failure() noexcept
{
    int expected = 1;
    return diagnostic_alloc_failure.compare_exchange_strong(expected,
                                                            0,
                                                            std::memory_order_relaxed,
                                                            std::memory_order_relaxed);
}
} // namespace ink_log_mapping_test_hook
    #define INK_LOG_MAPPING_TEST_FAIL(point) \
        ::ink_log_mapping_test_hook::should_fail(::ink_log_mapping_test_hook::FailurePoint::point)
    #define INK_LOG_MAPPING_TEST_OVERRIDE() \
        ::ink_log_mapping_test_hook::granularity_override.load(std::memory_order_relaxed)
    #define INK_LOG_MAPPING_TEST_ACQUIRE() ::ink_log_mapping_test_hook::acquire_resource()
    #define INK_LOG_MAPPING_TEST_RELEASE() ::ink_log_mapping_test_hook::release_resource()
    #define INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC() \
        do { if (::ink_log_mapping_test_hook::consume_diagnostic_alloc_failure()) throw std::bad_alloc {}; } while (false)
#else
    #define INK_LOG_MAPPING_TEST_FAIL(point) false
    #define INK_LOG_MAPPING_TEST_OVERRIDE() std::size_t {0}
    #define INK_LOG_MAPPING_TEST_ACQUIRE() ((void)0)
    #define INK_LOG_MAPPING_TEST_RELEASE() ((void)0)
    #define INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC() ((void)0)
#endif

namespace ink_log_mapping_detail
{
inline constexpr bool is_power_of_two(std::size_t value) noexcept
{
    return value != 0 && (value & (value - 1)) == 0;
}

template <typename Fn>
class ScopeExit
{
public:
    explicit ScopeExit(Fn&& fn) noexcept : fn_(std::move(fn)) {}
    ~ScopeExit() noexcept
    {
        if (active_) { fn_(); }
    }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
    void release() noexcept { active_ = false; }

private:
    Fn fn_;
    bool active_ = true;
};

inline const char* platform_name() noexcept
{
#if defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "macOS";
#elif defined(__linux__)
    return "Linux";
#else
    return "unsupported";
#endif
}

inline std::string format_error(const char* platform,
                                const char* api,
                                std::size_t q,
                                std::size_t m,
                                std::string_view detail)
{
    INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
    std::string text = "MirroredMemoryMapping[platform=";
    text += platform;
    text += " api=";
    text += api;
    text += " Q=";
    text += std::to_string(q);
    text += " M=";
    text += std::to_string(m);
    text += " ";
    text += detail;
    text += "]";
    return text;
}

inline std::string native_error(const char* label, int code)
{
    INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
    std::string text = std::string(label) + "=" + std::to_string(code);
    const auto message = std::error_code(code, std::generic_category()).message();
    if (!message.empty())
    {
        text += " (";
        text += message;
        text += ")";
    }
    return text;
}

#if defined(_WIN32)
inline std::string native_error_win(DWORD code)
{
    INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
    std::string text = "winerror=" + std::to_string(static_cast<unsigned long>(code));
    const auto message = std::error_code(static_cast<int>(code), std::system_category()).message();
    if (!message.empty())
    {
        text += " (";
        text += message;
        text += ")";
    }
    return text;
}
    #ifndef MEM_RESERVE_PLACEHOLDER
        // Windows 10 1803 SDK identifier (memoryapi.h); kept here so a slightly older
        // SDK still compiles while runtime API availability is checked dynamically.
        constexpr ULONG mem_reserve_placeholder = 0x40000000u;
    #else
        constexpr ULONG mem_reserve_placeholder = MEM_RESERVE_PLACEHOLDER;
    #endif
    #ifndef MEM_REPLACE_PLACEHOLDER
        constexpr ULONG mem_replace_placeholder = 0x00004000u;
    #else
        constexpr ULONG mem_replace_placeholder = MEM_REPLACE_PLACEHOLDER;
    #endif
    #ifndef MEM_PRESERVE_PLACEHOLDER
        constexpr ULONG mem_preserve_placeholder = 0x00000002u;
    #else
        constexpr ULONG mem_preserve_placeholder = MEM_PRESERVE_PLACEHOLDER;
    #endif
    #ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
        constexpr DWORD load_library_search_system32 = 0x00000800u;
    #else
        constexpr DWORD load_library_search_system32 = LOAD_LIBRARY_SEARCH_SYSTEM32;
    #endif
#endif

#if defined(__APPLE__)
inline std::string mach_error_detail(kern_return_t kr)
{
    INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
    const char* description = ::mach_error_string(static_cast<mach_error_t>(kr));
    std::string text = "kr=" + std::to_string(static_cast<long long>(kr));
    text += " (";
    text += description != nullptr ? description : "unknown Mach error";
    text += ")";
    return text;
}
#endif
} // namespace ink_log_mapping_detail

// ==========================================
class MirroredMemoryMapping
{
public:
    enum class HugePagesPolicy : unsigned char
    {
        Never, // 不使用大页
        Try,   // 尝试大页，失败回退（默认，来自 Quill；双镜像仍是唯一路径）
        Always // 必须使用大页，失败则放弃（当前接口保留，底层仍必须双镜像）
    };

    MirroredMemoryMapping() = default;

    // requested_capacity 是逻辑队列容量 Q（向上取整为 2 的幂）；内部按平台
    // 最小粒度 G 计算单视图长度 M = max(Q, G)。低层容量/视图语义：
    //   - view_length()/capacity() 返回真实单视图长度 M，而不是逻辑容量 Q；
    //   - data() 指向 [base, base+M)，第二个等长视图位于 [base+M, base+2*M)。
    explicit MirroredMemoryMapping(std::size_t requested_capacity,
                                   HugePagesPolicy huge_pages = HugePagesPolicy::Try)
    {
        create(requested_capacity, huge_pages);
    }

    ~MirroredMemoryMapping() noexcept { release_resources(); }

    MirroredMemoryMapping(const MirroredMemoryMapping&) = delete;
    MirroredMemoryMapping& operator=(const MirroredMemoryMapping&) = delete;

    MirroredMemoryMapping(MirroredMemoryMapping&& other) noexcept
        : mapped_base_(other.mapped_base_),
          view_length_(other.view_length_),
          mirrored_(other.mirrored_)
#ifdef _WIN32
          ,
          mapping_handle_(other.mapping_handle_),
          unmap_view_ex_(other.unmap_view_ex_)
#endif
    {
        other.mapped_base_ = nullptr;
        other.view_length_ = 0;
        other.mirrored_ = false;
#ifdef _WIN32
        other.mapping_handle_ = nullptr;
        other.unmap_view_ex_ = nullptr;
#endif
    }

    MirroredMemoryMapping& operator=(MirroredMemoryMapping&& other) noexcept
    {
        if (this != &other)
        {
            release_resources();
            mapped_base_ = other.mapped_base_;
            view_length_ = other.view_length_;
            mirrored_ = other.mirrored_;
#ifdef _WIN32
            mapping_handle_ = other.mapping_handle_;
            unmap_view_ex_ = other.unmap_view_ex_;
#endif
            other.mapped_base_ = nullptr;
            other.view_length_ = 0;
            other.mirrored_ = false;
#ifdef _WIN32
            other.mapping_handle_ = nullptr;
            other.unmap_view_ex_ = nullptr;
#endif
        }
        return *this;
    }

    std::byte* data() const noexcept { return static_cast<std::byte*>(mapped_base_); }

    // 低层语义：真实单视图长度 M（旧名 capacity() 保留为兼容别名；逻辑队列
    // 容量 Q 由 SpscRingBuffer::capacity() 单独暴露）。
    std::size_t view_length() const noexcept { return view_length_; }
    std::size_t capacity() const noexcept { return view_length_; }

    // 仅当两个视图都成功建立后才为 true；默认构造、被移走及失败对象均为 false。
    bool is_mirrored() const noexcept { return mirrored_; }

    static std::size_t system_page_size()
    {
        return query_layout(1).page_size;
    }

    static std::size_t mapping_granularity()
    {
        return query_layout(1).minimum_view;
    }

private:
    struct LayoutInfo
    {
        const char* platform;
        std::size_t page_size;
        std::size_t minimum_view;
    };

    struct WindowsApi
    {
#ifdef _WIN32
        using VirtualAlloc2Fn = void* (WINAPI*)(HANDLE, void*, SIZE_T, ULONG, ULONG, void*, ULONG);
        using MapViewOfFile3Fn = void* (WINAPI*)(HANDLE,
                                                  HANDLE,
                                                  void*,
                                                  ULONG64,
                                                  SIZE_T,
                                                  ULONG,
                                                  ULONG,
                                                  void*,
                                                  ULONG);
        using UnmapViewOfFileExFn = BOOL (WINAPI*)(void*, ULONG);
        VirtualAlloc2Fn virtual_alloc2 = nullptr;
        MapViewOfFile3Fn map_view3 = nullptr;
        UnmapViewOfFileExFn unmap_view_ex = nullptr;
#else
        using VirtualAlloc2Fn = void*;
        using MapViewOfFile3Fn = void*;
        using UnmapViewOfFileExFn = void*;
#endif
    };

    [[noreturn]] static void fail_runtime(const LayoutInfo& layout,
                                          const char* api,
                                          std::size_t q,
                                          std::size_t m,
                                          std::string_view detail)
    {
        INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
        throw std::runtime_error {
            ink_log_mapping_detail::format_error(layout.platform, api, q, m, detail)};
    }

    [[noreturn]] static void fail_runtime(const char* platform,
                                          const char* api,
                                          std::size_t q,
                                          std::size_t m,
                                          std::string_view detail)
    {
        INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
        throw std::runtime_error {
            ink_log_mapping_detail::format_error(platform, api, q, m, detail)};
    }

    [[noreturn]] static void fail_length(const LayoutInfo& layout,
                                         const char* api,
                                         std::size_t q,
                                         std::size_t m,
                                         std::string_view detail)
    {
        INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
        throw std::length_error {
            ink_log_mapping_detail::format_error(layout.platform, api, q, m, detail)};
    }

    [[noreturn]] static void fail_length(const char* platform,
                                         const char* api,
                                         std::size_t q,
                                         std::size_t m,
                                         std::string_view detail)
    {
        INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
        throw std::length_error {
            ink_log_mapping_detail::format_error(platform, api, q, m, detail)};
    }

    static std::size_t normalize_capacity(std::size_t capacity)
    {
        const auto* platform = ink_log_mapping_detail::platform_name();
        if (capacity == 0)
        {
            throw std::invalid_argument {ink_log_mapping_detail::format_error(
                platform, "capacity validation", 0, 0, "capacity must be positive")};
        }
        constexpr std::size_t max_two_capacity = std::numeric_limits<std::size_t>::max() / 2;
        if (capacity > max_two_capacity)
        {
            fail_length(platform,
                        "capacity validation",
                        capacity,
                        0,
                        "capacity exceeds half of size_t; 2*M overflow");
        }
        const auto normalized = std::bit_ceil(capacity);
        if (normalized == 0 || normalized > max_two_capacity)
        {
            fail_length(platform,
                        "capacity validation",
                        capacity,
                        normalized,
                        "rounded capacity exceeds half of size_t; 2*M overflow");
        }
        return normalized;
    }

    static LayoutInfo query_layout(std::size_t q)
    {
        LayoutInfo info {ink_log_mapping_detail::platform_name(), 0, 0};
        constexpr std::size_t max_size = std::numeric_limits<std::size_t>::max();
#if defined(_WIN32)
        SYSTEM_INFO system_info {};
        ::GetSystemInfo(&system_info);
        info.page_size = static_cast<std::size_t>(system_info.dwPageSize);
        info.minimum_view = static_cast<std::size_t>(system_info.dwAllocationGranularity);
        if (!ink_log_mapping_detail::is_power_of_two(info.page_size) ||
            !ink_log_mapping_detail::is_power_of_two(info.minimum_view) ||
            info.page_size == 0 || info.minimum_view < info.page_size ||
            (info.minimum_view % info.page_size) != 0)
        {
            fail_runtime(info,
                         "GetSystemInfo",
                         q,
                         0,
                         "invalid page_size=" + std::to_string(info.page_size) +
                             " granularity=" + std::to_string(info.minimum_view) +
                             "; granularity must be a power of two compatible with page size");
        }
#elif defined(__APPLE__)
        errno = 0;
        const long raw_page = ::sysconf(_SC_PAGESIZE);
        if (raw_page <= 0 ||
            static_cast<std::size_t>(raw_page) > max_size / 2 ||
            !ink_log_mapping_detail::is_power_of_two(static_cast<std::size_t>(raw_page)))
        {
            fail_runtime(info,
                         "sysconf(_SC_PAGESIZE)",
                         q,
                         0,
                         "invalid process page size=" + std::to_string(raw_page) + "; " +
                             ink_log_mapping_detail::native_error("errno", errno));
        }
        info.page_size = static_cast<std::size_t>(raw_page);
        info.minimum_view = info.page_size;
#elif defined(__linux__)
        errno = 0;
        const long raw_page = ::sysconf(_SC_PAGESIZE);
        if (raw_page <= 0 ||
            static_cast<std::size_t>(raw_page) > max_size / 2 ||
            !ink_log_mapping_detail::is_power_of_two(static_cast<std::size_t>(raw_page)))
        {
            fail_runtime(info,
                         "sysconf(_SC_PAGESIZE)",
                         q,
                         0,
                         "invalid process page size=" + std::to_string(raw_page) + "; " +
                             ink_log_mapping_detail::native_error("errno", errno));
        }
        info.page_size = static_cast<std::size_t>(raw_page);
        info.minimum_view = info.page_size;
#else
        fail_runtime(info,
                     "SPSC mirrored mapping",
                     q,
                     0,
                     "no native dual-view mapping on this platform; ordinary buffer fallback removed (sync logging remains available)");
#endif

#ifdef INK_LOG_MIRRORED_MAPPING_TEST_HOOKS
        const auto override_granularity = INK_LOG_MAPPING_TEST_OVERRIDE();
        if (override_granularity != 0)
        {
            if (!ink_log_mapping_detail::is_power_of_two(override_granularity) ||
                override_granularity < info.page_size ||
                override_granularity < info.minimum_view ||
                override_granularity > max_size / 2)
            {
                fail_runtime(info,
                             "test granularity override",
                             q,
                             0,
                             "invalid override=" + std::to_string(override_granularity) +
                                 " page_size=" + std::to_string(info.page_size) +
                                 " actual_granularity=" + std::to_string(info.minimum_view));
            }
            info.minimum_view = override_granularity;
        }
#endif
        if (!ink_log_mapping_detail::is_power_of_two(info.page_size) ||
            !ink_log_mapping_detail::is_power_of_two(info.minimum_view) ||
            info.page_size == 0 || info.minimum_view < info.page_size ||
            (info.minimum_view % info.page_size) != 0 || info.minimum_view > max_size / 2)
        {
            fail_runtime(info,
                         "layout validation",
                         q,
                         0,
                         "invalid page_size=" + std::to_string(info.page_size) +
                             " granularity=" + std::to_string(info.minimum_view));
        }
        return info;
    }

    void create(std::size_t requested_capacity, HugePagesPolicy huge_pages)
    {
        (void)huge_pages; // 接口保留；任何成功对象都必须走真实双镜像
        const auto q = normalize_capacity(requested_capacity);
        const auto layout = query_layout(q);
        const std::size_t m = q > layout.minimum_view ? q : layout.minimum_view;
        if (!ink_log_mapping_detail::is_power_of_two(m) ||
            m > std::numeric_limits<std::size_t>::max() / 2)
        {
            fail_length(layout,
                        "layout validation",
                        q,
                        m,
                        "M is not a valid power-of-two view or 2*M overflows size_t");
        }
#if defined(_WIN32)
        create_windows(layout, q, m);
#elif defined(__APPLE__)
        create_macos(layout, q, m);
#elif defined(__linux__)
        create_linux(layout, q, m);
#else
        (void)layout;
#endif
    }

#if defined(__linux__)
    void create_linux(const LayoutInfo& layout, std::size_t q, std::size_t m)
    {
        const std::size_t total = 2 * m;
        static std::atomic<unsigned long long> shm_sequence {0};
        const auto sequence = shm_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
        char shm_name[128] {};
        const int written = std::snprintf(shm_name,
                                          sizeof(shm_name),
                                          "/ink_log_mirror_%lld_%llu",
                                          static_cast<long long>(::getpid()),
                                          static_cast<unsigned long long>(sequence));
        if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(shm_name))
        {
            fail_runtime(layout,
                         "shm_open",
                         q,
                         m,
                         "generated shared-memory name exceeds buffer");
        }

        int fd = -1;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_shm_open))
        {
            errno = EIO;
        }
        else
        {
            fd = ::shm_open(shm_name, O_CREAT | O_RDWR | O_EXCL, S_IRUSR | S_IWUSR);
        }
        if (fd < 0)
        {
            const int error = errno;
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "shm_open", q, m, detail + " name=" + shm_name);
        }
        INK_LOG_MAPPING_TEST_ACQUIRE();

        // Bind fd ownership immediately; every failure / diagnostic allocation
        // below unwinds through this guard instead of relying on manual cleanup.
        ink_log_mapping_detail::ScopeExit fd_guard(
            [&]() noexcept
            {
                if (fd >= 0)
                {
                    if (::close(fd) == 0) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    fd = -1;
                }
            });

        bool unlink_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_shm_unlink))
        {
            errno = EIO;
            unlink_ok = false;
        }
        else if (::shm_unlink(shm_name) != 0)
        {
            unlink_ok = false;
        }
        if (!unlink_ok)
        {
            const int error = errno;
            // Best-effort removal before diagnostic construction; the original
            // error is preserved and fd cleanup runs through fd_guard on unwind.
            (void)::shm_unlink(shm_name);
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "shm_unlink", q, m, detail + " name=" + shm_name);
        }

        if (m > static_cast<std::size_t>(std::numeric_limits<off_t>::max()))
        {
            INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
            fail_length(layout,
                        "ftruncate",
                        q,
                        m,
                        "M exceeds off_t max=" +
                            std::to_string(static_cast<long long>(std::numeric_limits<off_t>::max())));
        }

        bool truncate_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_ftruncate))
        {
            errno = EIO;
            truncate_ok = false;
        }
        else if (::ftruncate(fd, static_cast<off_t>(m)) != 0)
        {
            truncate_ok = false;
        }
        if (!truncate_ok)
        {
            const int error = errno;
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "ftruncate", q, m, detail);
        }

        void* reserve = nullptr;
        bool reserve_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_reserve))
        {
            errno = EIO;
            reserve_ok = false;
        }
        else
        {
            errno = 0;
            reserve = ::mmap(nullptr, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (reserve == MAP_FAILED)
            {
                reserve_ok = false;
                reserve = nullptr;
            }
        }
        if (!reserve_ok)
        {
            const int error = errno;
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "mmap(reserve)", q, m, detail);
        }
        INK_LOG_MAPPING_TEST_ACQUIRE();

        ink_log_mapping_detail::ScopeExit reserve_guard(
            [&]() noexcept
            {
                if (reserve != nullptr)
                {
                    if (::munmap(reserve, total) == 0) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    reserve = nullptr;
                }
            });

        void* primary = nullptr;
        bool primary_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_map_primary))
        {
            errno = EIO;
            primary_ok = false;
        }
        else
        {
            errno = 0;
            primary = ::mmap(reserve,
                             m,
                             PROT_READ | PROT_WRITE,
                             MAP_SHARED | MAP_FIXED | MAP_POPULATE,
                             fd,
                             0);
            if (primary != reserve)
            {
                primary_ok = false;
            }
        }
        if (!primary_ok)
        {
            const int error = errno != 0 ? errno : EINVAL;
            if (primary != nullptr && primary != MAP_FAILED && primary != reserve)
            {
                ::munmap(primary, m);
            }
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "mmap(primary MAP_SHARED|MAP_FIXED)", q, m, detail);
        }

        void* const mirror_target = static_cast<std::byte*>(reserve) + m;
        void* mirror = nullptr;
        bool mirror_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_map_mirror))
        {
            errno = EIO;
            mirror_ok = false;
        }
        else
        {
            errno = 0;
            mirror = ::mmap(mirror_target,
                            m,
                            PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_FIXED | MAP_POPULATE,
                            fd,
                            0);
            if (mirror != mirror_target)
            {
                mirror_ok = false;
            }
        }
        if (!mirror_ok)
        {
            const int error = errno != 0 ? errno : EINVAL;
            if (mirror != nullptr && mirror != MAP_FAILED && mirror != mirror_target)
            {
                ::munmap(mirror, m);
            }
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "mmap(mirror MAP_SHARED|MAP_FIXED)", q, m, detail);
        }

        bool close_ok = true;
        if (::close(fd) != 0) { close_ok = false; }
        if (!close_ok)
        {
            const int error = errno;
            fd = -1;
            INK_LOG_MAPPING_TEST_RELEASE();
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "close", q, m, detail);
        }
        INK_LOG_MAPPING_TEST_RELEASE();
        fd = -1;
        fd_guard.release();
        reserve_guard.release();

        mapped_base_ = reserve;
        view_length_ = m;
        mirrored_ = true;
    }
#endif

#if defined(_WIN32)
    static FARPROC resolve_windows_proc(const char* name) noexcept
    {
        const wchar_t* const modules[] = {L"KernelBase.dll", L"kernel32.dll"};
        for (const wchar_t* module_name : modules)
        {
            HMODULE module = ::GetModuleHandleW(module_name);
            if (module != nullptr)
            {
                if (FARPROC proc = ::GetProcAddress(module, name)) { return proc; }
            }
        }
        static HMODULE apiset = []() noexcept -> HMODULE
        {
            HMODULE existing = ::GetModuleHandleW(L"api-ms-win-core-memory-l1-1-6.dll");
            if (existing != nullptr) { return existing; }
            return ::LoadLibraryExW(L"api-ms-win-core-memory-l1-1-6.dll",
                                    nullptr,
                                    ink_log_mapping_detail::load_library_search_system32);
        }();
        if (apiset != nullptr) { return ::GetProcAddress(apiset, name); }
        return nullptr;
    }

    static WindowsApi load_windows_api(const LayoutInfo& layout, std::size_t q, std::size_t m)
    {
        WindowsApi api {};
        api.virtual_alloc2 = reinterpret_cast<WindowsApi::VirtualAlloc2Fn>(
            resolve_windows_proc("VirtualAlloc2"));
        if (api.virtual_alloc2 == nullptr)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : 127;
            fail_runtime(layout,
                         "GetProcAddress(VirtualAlloc2)",
                         q,
                         m,
                         ink_log_mapping_detail::native_error_win(error) +
                             " requires Windows 10 1803+ memory API");
        }
        api.map_view3 = reinterpret_cast<WindowsApi::MapViewOfFile3Fn>(
            resolve_windows_proc("MapViewOfFile3"));
        if (api.map_view3 == nullptr)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : 127;
            fail_runtime(layout,
                         "GetProcAddress(MapViewOfFile3)",
                         q,
                         m,
                         ink_log_mapping_detail::native_error_win(error) +
                             " requires Windows 10 1803+ memory API");
        }
        api.unmap_view_ex = reinterpret_cast<WindowsApi::UnmapViewOfFileExFn>(
            resolve_windows_proc("UnmapViewOfFileEx"));
        if (api.unmap_view_ex == nullptr)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : 127;
            fail_runtime(layout,
                         "GetProcAddress(UnmapViewOfFileEx)",
                         q,
                         m,
                         ink_log_mapping_detail::native_error_win(error) +
                             " requires Windows 10 1803+ memory API");
        }
        return api;
    }

    void create_windows(const LayoutInfo& layout, std::size_t q, std::size_t m)
    {
        const auto api = load_windows_api(layout, q, m);
        const std::size_t total = 2 * m;
        const DWORD section_high = static_cast<DWORD>(static_cast<unsigned long long>(m) >> 32);
        const DWORD section_low = static_cast<DWORD>(static_cast<unsigned long long>(m) & 0xFFFFFFFFu);

        void* base = nullptr;
        bool reserve_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(win_reserve))
        {
            ::SetLastError(ERROR_GEN_FAILURE);
            reserve_ok = false;
        }
        else
        {
            base = api.virtual_alloc2(::GetCurrentProcess(),
                                      nullptr,
                                      static_cast<SIZE_T>(total),
                                      MEM_RESERVE | ink_log_mapping_detail::mem_reserve_placeholder,
                                      PAGE_NOACCESS,
                                      nullptr,
                                      0);
            reserve_ok = base != nullptr;
        }
        if (!reserve_ok)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : ERROR_GEN_FAILURE;
            const auto detail = ink_log_mapping_detail::native_error_win(error);
            fail_runtime(layout,
                         "VirtualAlloc2(MEM_RESERVE|MEM_RESERVE_PLACEHOLDER)",
                         q,
                         m,
                         detail);
        }
        INK_LOG_MAPPING_TEST_ACQUIRE(); // one 2*M reservation placeholder

        ink_log_mapping_detail::ScopeExit reserve_guard(
            [&]() noexcept
            {
                if (base != nullptr)
                {
                    if (::VirtualFree(base, 0, MEM_RELEASE)) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    base = nullptr;
                }
            });

        bool split_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(win_split))
        {
            ::SetLastError(ERROR_GEN_FAILURE);
            split_ok = false;
        }
        else if (!::VirtualFree(base,
                                static_cast<SIZE_T>(m),
                                MEM_RELEASE | ink_log_mapping_detail::mem_preserve_placeholder))
        {
            split_ok = false;
        }
        if (!split_ok)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : ERROR_GEN_FAILURE;
            const auto detail = ink_log_mapping_detail::native_error_win(error);
            fail_runtime(layout, "VirtualFree(MEM_PRESERVE_PLACEHOLDER)", q, m, detail);
        }
        // Split: one reservation became two independent placeholders.
        reserve_guard.release();
        INK_LOG_MAPPING_TEST_RELEASE();
        INK_LOG_MAPPING_TEST_ACQUIRE();
        INK_LOG_MAPPING_TEST_ACQUIRE();

        void* second_placeholder = static_cast<std::byte*>(base) + m;
        ink_log_mapping_detail::ScopeExit first_placeholder_guard(
            [&]() noexcept
            {
                if (base != nullptr)
                {
                    if (::VirtualFree(base, 0, MEM_RELEASE)) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    base = nullptr;
                }
            });
        ink_log_mapping_detail::ScopeExit second_placeholder_guard(
            [&]() noexcept
            {
                if (second_placeholder != nullptr)
                {
                    if (::VirtualFree(second_placeholder, 0, MEM_RELEASE))
                    {
                        INK_LOG_MAPPING_TEST_RELEASE();
                    }
                    second_placeholder = nullptr;
                }
            });

        HANDLE section = nullptr;
        bool section_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(win_create_section))
        {
            ::SetLastError(ERROR_GEN_FAILURE);
            section_ok = false;
        }
        else
        {
            section = ::CreateFileMappingW(INVALID_HANDLE_VALUE,
                                           nullptr,
                                           PAGE_READWRITE,
                                           section_high,
                                           section_low,
                                           nullptr);
            section_ok = section != nullptr;
        }
        if (!section_ok)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : ERROR_GEN_FAILURE;
            const auto detail = ink_log_mapping_detail::native_error_win(error);
            fail_runtime(layout, "CreateFileMappingW", q, m, detail);
        }
        INK_LOG_MAPPING_TEST_ACQUIRE(); // section handle

        ink_log_mapping_detail::ScopeExit section_guard(
            [&]() noexcept
            {
                if (section != nullptr)
                {
                    if (::CloseHandle(section)) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    section = nullptr;
                }
            });

        void* primary = nullptr;
        bool primary_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(win_map_first))
        {
            ::SetLastError(ERROR_GEN_FAILURE);
            primary_ok = false;
        }
        else
        {
            primary = api.map_view3(section,
                                    ::GetCurrentProcess(),
                                    base,
                                    0,
                                    static_cast<SIZE_T>(m),
                                    ink_log_mapping_detail::mem_replace_placeholder,
                                    PAGE_READWRITE,
                                    nullptr,
                                    0);
            primary_ok = primary == base;
        }
        if (!primary_ok)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : ERROR_INVALID_ADDRESS;
            if (primary != nullptr && primary != base)
            {
                api.unmap_view_ex(primary, 0);
            }
            const auto detail = ink_log_mapping_detail::native_error_win(error);
            fail_runtime(layout, "MapViewOfFile3(primary)", q, m, detail);
        }
        // Placeholder 1 became the primary mapped view.
        first_placeholder_guard.release();
        INK_LOG_MAPPING_TEST_RELEASE();
        INK_LOG_MAPPING_TEST_ACQUIRE();
        ink_log_mapping_detail::ScopeExit primary_view_guard(
            [&]() noexcept
            {
                if (base != nullptr)
                {
                    if (api.unmap_view_ex(base, 0)) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    base = nullptr;
                }
            });

        void* mirror = nullptr;
        bool mirror_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(win_map_second))
        {
            ::SetLastError(ERROR_GEN_FAILURE);
            mirror_ok = false;
        }
        else
        {
            mirror = api.map_view3(section,
                                   ::GetCurrentProcess(),
                                   second_placeholder,
                                   0,
                                   static_cast<SIZE_T>(m),
                                   ink_log_mapping_detail::mem_replace_placeholder,
                                   PAGE_READWRITE,
                                   nullptr,
                                   0);
            mirror_ok = mirror == second_placeholder;
        }
        if (!mirror_ok)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : ERROR_INVALID_ADDRESS;
            if (mirror != nullptr && mirror != second_placeholder)
            {
                api.unmap_view_ex(mirror, 0);
            }
            const auto detail = ink_log_mapping_detail::native_error_win(error);
            fail_runtime(layout, "MapViewOfFile3(mirror)", q, m, detail);
        }
        // Placeholder 2 became the mirror mapped view.
        second_placeholder_guard.release();
        INK_LOG_MAPPING_TEST_RELEASE();
        INK_LOG_MAPPING_TEST_ACQUIRE();

        primary_view_guard.release();
        section_guard.release();
        mapped_base_ = base;
        view_length_ = m;
        mapping_handle_ = section;
        unmap_view_ex_ = api.unmap_view_ex;
        mirrored_ = true;
    }
#endif

#if defined(__APPLE__)
    void create_macos(const LayoutInfo& layout, std::size_t q, std::size_t m)
    {
        constexpr std::size_t max_size = std::numeric_limits<std::size_t>::max();
        const std::size_t total = 2 * m;
        if (m > static_cast<std::size_t>(std::numeric_limits<mach_vm_size_t>::max()) ||
            total > static_cast<std::size_t>(std::numeric_limits<mach_vm_size_t>::max()) ||
            m > static_cast<std::size_t>(std::numeric_limits<mach_vm_address_t>::max()) ||
            total > static_cast<std::size_t>(std::numeric_limits<std::uintptr_t>::max()))
        {
            INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
            fail_length(layout,
                        "mach_vm_allocate",
                        q,
                        m,
                        "M or 2*M does not fit mach_vm_size_t/mach_vm_address_t/uintptr_t");
        }

        mach_vm_address_t base = 0;
        kern_return_t kr = KERN_SUCCESS;
        if (INK_LOG_MAPPING_TEST_FAIL(mac_allocate))
        {
            kr = KERN_FAILURE;
        }
        else
        {
            kr = ::mach_vm_allocate(::mach_task_self(),
                                    &base,
                                    static_cast<mach_vm_size_t>(total),
                                    VM_FLAGS_ANYWHERE);
        }
        if (kr != KERN_SUCCESS)
        {
            const auto detail = ink_log_mapping_detail::mach_error_detail(kr);
            fail_runtime(layout, "mach_vm_allocate", q, m, detail);
        }
        if (base == 0)
        {
            INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
            fail_runtime(layout,
                         "mach_vm_allocate(address validation)",
                         q,
                         m,
                         "invalid allocated base=0");
        }
        INK_LOG_MAPPING_TEST_ACQUIRE(); // one 2*M Mach VM allocation (owned immediately)
        ink_log_mapping_detail::ScopeExit allocation_guard(
            [&]() noexcept
            {
                if (base != 0)
                {
                    if (::mach_vm_deallocate(::mach_task_self(),
                                             base,
                                             static_cast<mach_vm_size_t>(total)) == KERN_SUCCESS)
                    {
                        INK_LOG_MAPPING_TEST_RELEASE();
                    }
                    base = 0;
                }
            });
        if ((base % static_cast<mach_vm_address_t>(layout.page_size)) != 0 ||
            base > static_cast<mach_vm_address_t>(std::numeric_limits<std::uintptr_t>::max()) ||
            base > static_cast<mach_vm_address_t>(max_size - m))
        {
            INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
            const auto detail = "invalid allocated base=" + std::to_string(base);
            fail_runtime(layout,
                         "mach_vm_allocate(address validation)",
                         q,
                         m,
                         detail);
        }

        const mach_vm_address_t target =
            base + static_cast<mach_vm_address_t>(m);
        mach_vm_address_t remap_target = target;
        vm_prot_t current_protection = VM_PROT_READ | VM_PROT_WRITE;
        vm_prot_t maximum_protection = VM_PROT_READ | VM_PROT_WRITE;
        kr = KERN_SUCCESS;
        if (INK_LOG_MAPPING_TEST_FAIL(mac_remap))
        {
            kr = KERN_FAILURE;
        }
        else
        {
            kr = ::mach_vm_remap(::mach_task_self(),
                                 &remap_target,
                                 static_cast<mach_vm_size_t>(m),
                                 0,
                                 VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                 ::mach_task_self(),
                                 base,
                                 FALSE,
                                 &current_protection,
                                 &maximum_protection,
                                 VM_INHERIT_DEFAULT);
        }
        const bool permissions_ok =
            (current_protection & (VM_PROT_READ | VM_PROT_WRITE)) ==
            (VM_PROT_READ | VM_PROT_WRITE);
        if (kr != KERN_SUCCESS || remap_target != target || !permissions_ok)
        {
            std::string detail;
            if (kr != KERN_SUCCESS)
            {
                detail = ink_log_mapping_detail::mach_error_detail(kr);
            }
            else
            {
                INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
                detail = "kr=0 returned_target=" + std::to_string(remap_target) +
                         " expected_target=" + std::to_string(target) +
                         " current_protection=" + std::to_string(current_protection) +
                         " maximum_protection=" + std::to_string(maximum_protection);
            }
            fail_runtime(layout, "mach_vm_remap", q, m, detail);
        }
        allocation_guard.release();

        mapped_base_ = reinterpret_cast<void*>(static_cast<std::uintptr_t>(base));
        view_length_ = m;
        mirrored_ = true;
    }
#endif

    void release_resources() noexcept
    {
        if (mapped_base_ == nullptr) { return; }
#if defined(__linux__)
        const bool first_ok = ::munmap(mapped_base_, view_length_) == 0;
        const bool second_ok =
            ::munmap(static_cast<std::byte*>(mapped_base_) + view_length_, view_length_) == 0;
        if (first_ok && second_ok) { INK_LOG_MAPPING_TEST_RELEASE(); }
#elif defined(_WIN32)
        if (unmap_view_ex_ != nullptr)
        {
            if (unmap_view_ex_(mapped_base_, 0)) { INK_LOG_MAPPING_TEST_RELEASE(); }
            if (unmap_view_ex_(static_cast<std::byte*>(mapped_base_) + view_length_, 0))
            {
                INK_LOG_MAPPING_TEST_RELEASE();
            }
        }
        if (mapping_handle_ != nullptr)
        {
            if (::CloseHandle(mapping_handle_)) { INK_LOG_MAPPING_TEST_RELEASE(); }
            mapping_handle_ = nullptr;
        }
        unmap_view_ex_ = nullptr;
#elif defined(__APPLE__)
        const auto base = static_cast<mach_vm_address_t>(
            reinterpret_cast<std::uintptr_t>(mapped_base_));
        if (::mach_vm_deallocate(::mach_task_self(),
                                 base,
                                 static_cast<mach_vm_size_t>(2 * view_length_)) == KERN_SUCCESS)
        {
            INK_LOG_MAPPING_TEST_RELEASE();
        }
#else
        // No native mirrored mapping is ever constructed on unsupported platforms.
#endif
        mapped_base_ = nullptr;
        view_length_ = 0;
        mirrored_ = false;
    }

    void* mapped_base_ = nullptr;
    std::size_t view_length_ = 0;
    bool mirrored_ = false;
#ifdef _WIN32
    HANDLE mapping_handle_ = nullptr;
    WindowsApi::UnmapViewOfFileExFn unmap_view_ex_ = nullptr;
#endif
};

// ==========================================
// SPSC 镜像环形缓冲区
// 单生产者单消费者，无锁、投机写入；所有成功实例都拥有真实双镜像映射。
//
// 核心设计:
//   1. 逻辑容量 Q（capacity()）与真实单视图长度 M（view_length()）分离：
//      Q 决定队列满/Block/Drop/flush/批量阈值；M 是地址掩码和镜像间距。
//      两个视图是 [base, base+M) 与 [base+M, base+2*M)，M >= Q 且为 2 的幂。
//      因此可积压字节数不超过 Q，但地址按 absolute_position & (M-1) 定位，
//      无需跳尾标记、尾部填充或单映射回退分支。
//   2. 单调递增位置: write_position 与 write_limit 使用绝对字节位置；
//      write_limit = nread + Q。
//   3. 投机写入: writer 缓存 write_limit，减少跨核原子 load。
//   4. 批量读取提交: consumer 累积到 Q 的 5% 后提交 write_limit。
// ==========================================
class SpscRingBuffer
{
public:
    // capacity 可以是任意正数；逻辑容量 Q 向上取整到 2 的幂。
    // 真实单视图长度 M 由 MirroredMemoryMapping 按平台粒度选择并满足 M >= Q。
    explicit SpscRingBuffer(std::size_t capacity = 256 * 1024,
                            MirroredMemoryMapping::HugePagesPolicy huge_pages =
                                MirroredMemoryMapping::HugePagesPolicy::Try)
        : buffer_capacity(normalize_capacity(capacity)),
          ring_buffer(buffer_capacity, huge_pages),
          write_position {0},
          write_base(ring_buffer.data()),
          view_length_(ring_buffer.view_length()),
          position_mask(view_length_ - 1),
          writer_cached_write_limit(buffer_capacity),
          writer_cached_write_position(0),
          write_limit(buffer_capacity),
          read_commit_threshold(std::max<std::size_t>(1, buffer_capacity / 20)),
          read_uncommitted(0),
          reader_pending_write_limit(buffer_capacity)
    {
        if (ring_buffer.data() == nullptr || !ring_buffer.is_mirrored() ||
            view_length_ < buffer_capacity ||
            !ink_log_mapping_detail::is_power_of_two(view_length_))
        {
            throw std::runtime_error {
                "SpscRingBuffer: mirrored ring buffer mapping is unavailable or invalid"};
        }
    }

    using Span = std::span<std::byte>;

    Span write_span_spec(std::size_t min_size = 0) noexcept
    {
        return prepare_write_span(min_size,
                                  writer_cached_write_limit - writer_cached_write_position);
    }

    Span write_span(std::size_t min_size = 0) noexcept
    {
        writer_cached_write_limit = write_limit.load(std::memory_order_acquire);
        return prepare_write_span(min_size,
                                  writer_cached_write_limit - writer_cached_write_position);
    }

    void commit(std::size_t nbytes) noexcept
    {
        writer_cached_write_position += nbytes;
        write_position.store(writer_cached_write_position, std::memory_order_release);
#ifdef INK_LOG_CACHE_LINE_OPT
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

    Span read_span() noexcept
    {
        const std::size_t nread = write_limit.load(std::memory_order_relaxed) - buffer_capacity;
        const std::size_t offset = nread & position_mask;
        std::byte* begin = ring_buffer.data() + offset;
        const std::size_t available = write_position.load(std::memory_order_acquire) - nread;
        return {begin, available};
    }

    // 首段视图终点 base+M；跨过该地址的下一条帧由 normalize_position 归一到 base+offset。
    std::byte* buffer_end() const noexcept { return ring_buffer.data() + view_length_; }

    std::byte* normalize_position(std::byte* pos) const noexcept
    {
        if (pos >= buffer_end()) [[unlikely]] { pos -= view_length_; }
        return pos;
    }

    bool is_mirrored() const noexcept { return ring_buffer.is_mirrored(); }

    // 逻辑容量 Q；任何时刻可积压字节数不超过 Q。
    std::size_t capacity() const noexcept { return buffer_capacity; }

    // 真实单视图长度 M（地址掩码/别名间距）；仅测试/诊断使用。
    std::size_t view_length() const noexcept { return view_length_; }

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

    void commit_read() noexcept
    {
        if (read_uncommitted > 0)
        {
            write_limit.store(reader_pending_write_limit, std::memory_order_release);
            write_limit.notify_all();
            read_uncommitted = 0;
        }
    }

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

    [[nodiscard]] std::size_t write_position_snapshot() const noexcept
    {
        return write_position.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::size_t read_position_snapshot() const noexcept
    {
        return write_limit.load(std::memory_order_acquire) - buffer_capacity;
    }

private:
    static std::size_t normalize_capacity(std::size_t capacity)
    {
        if (capacity == 0)
        {
            throw std::invalid_argument {"SpscRingBuffer: capacity must be positive"};
        }
        constexpr std::size_t max_two_capacity = std::numeric_limits<std::size_t>::max() / 2;
        if (capacity > max_two_capacity)
        {
            throw std::length_error {"SpscRingBuffer: capacity is too large"};
        }
        const auto normalized = std::bit_ceil(capacity);
        if (normalized == 0 || normalized > max_two_capacity)
        {
            throw std::length_error {"SpscRingBuffer: capacity is too large"};
        }
        return normalized;
    }

    Span prepare_write_span(std::size_t min_size, std::size_t available) noexcept
    {
        if (min_size > buffer_capacity || available < min_size) [[unlikely]] { return {}; }
        const std::size_t offset = writer_cached_write_position & position_mask;
        return {write_base + offset, available};
    }

    // 成员声明顺序与初始化顺序一致：ring_buffer 必须先于 write_base 有效。
    std::size_t buffer_capacity;
    MirroredMemoryMapping ring_buffer;

    alignas(64) std::atomic<std::size_t> write_position {0};

    std::byte* write_base;
    std::size_t view_length_;
    std::size_t position_mask;
    std::size_t writer_cached_write_limit;
    std::size_t writer_cached_write_position = 0;

    alignas(64) std::atomic<std::size_t> write_limit;

    std::size_t read_commit_threshold;
    std::size_t read_uncommitted;
    std::size_t reader_pending_write_limit;
};
