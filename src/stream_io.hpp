#pragma once

#include "common.hpp"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <format>
#include <utility>
#ifdef _WIN32
    #include <io.h>
#else
    #include <unistd.h>
#endif
// noexcept 安全写入：失败时调用错误回调，绝不抛异常
inline void write_stream(const void* ptr,
                         std::size_t size,
                         std::size_t count,
                         FILE* stream,
                         ErrorHandler const& error_handler) noexcept
{
    const std::size_t total_bytes = size * count;
    std::size_t bytes_written = 0;

    while (bytes_written < total_bytes)
    {
        const auto* current_ptr = static_cast<const char*>(ptr) + bytes_written;
        const std::size_t remaining = total_bytes - bytes_written;
        const std::size_t written = std::fwrite(current_ptr, 1, remaining, stream);

        if (written < remaining) [[unlikely]]
        {
            if (std::ferror(stream))
            {
                const int saved_errno = errno;
                std::clearerr(stream);
                if (error_handler)
                {
                    error_handler(std::format("fwrite failed errno: {}, error: {}",
                                              saved_errno,
                                              std::strerror(saved_errno)));
                }
                return;
            }
            if (written == 0)
            {
                std::clearerr(stream);
                if (error_handler)
                {
                    error_handler("fwrite returned 0 bytes written without error");
                }
                return;
            }
        }

        bytes_written += written;
    }
}

// noexcept 安全刷新：失败时调用错误回调，绝不抛异常
inline void flush_stream(FILE* stream, ErrorHandler const& error_handler) noexcept
{
    if (std::fflush(stream) == EOF) [[unlikely]]
    {
        const int saved_errno {errno};
        std::clearerr(stream);
        if (error_handler)
        {
            error_handler(std::format("fflush failed errno: {}, error: {}",
                                      saved_errno,
                                      std::strerror(saved_errno)));
        }
    }
}

// ==========================================
// 无锁 I/O（来自 Chronicle）
// 后端消费者线程和 FileSink 的 FILE* 均为单写者，
// FILE* 内部锁完全是冗余开销，跳过可显著减少系统调用耗时
// Linux: fwrite_unlocked / fflush_unlocked (glibc)
// Windows: _fwrite_nolock / _fflush_nolock (MSVC)
// ==========================================
inline void write_stream_unlocked(const void* ptr,
                                  std::size_t size,
                                  std::size_t count,
                                  FILE* stream,
                                  ErrorHandler const& error_handler) noexcept
{
    const std::size_t total_bytes = size * count;
    std::size_t bytes_written = 0;

    while (bytes_written < total_bytes)
    {
        const auto* current_ptr = static_cast<const char*>(ptr) + bytes_written;
        const std::size_t remaining = total_bytes - bytes_written;
#if defined(__linux__) && defined(__GLIBC__)
        const std::size_t written = ::fwrite_unlocked(current_ptr, 1, remaining, stream);
#elif defined(_WIN32)
        const std::size_t written = ::_fwrite_nolock(current_ptr, 1, remaining, stream);
#else
        const std::size_t written = std::fwrite(current_ptr, 1, remaining, stream);
#endif
        if (written < remaining) [[unlikely]]
        {
            if (std::ferror(stream))
            {
                const int saved_errno = errno;
                std::clearerr(stream);
                if (error_handler)
                {
                    error_handler(std::format("fwrite_unlocked failed errno: {}, error: {}",
                                              saved_errno,
                                              std::strerror(saved_errno)));
                }
                return;
            }
            if (written == 0)
            {
                std::clearerr(stream);
                if (error_handler)
                {
                    error_handler("fwrite_unlocked returned 0 bytes written without error");
                }
                return;
            }
        }
        bytes_written += written;
    }
}

inline void flush_stream_unlocked(FILE* stream, ErrorHandler const& error_handler) noexcept
{
#if defined(__linux__) && defined(__GLIBC__)
    if (::fflush_unlocked(stream) == EOF) [[unlikely]]
#elif defined(_WIN32)
    if (::_fflush_nolock(stream) == EOF) [[unlikely]]
#else
    if (std::fflush(stream) == EOF) [[unlikely]]
#endif
    {
        const int saved_errno {errno};
        std::clearerr(stream);
        if (error_handler)
        {
            error_handler(std::format("fflush_unlocked failed errno: {}, error: {}",
                                      saved_errno,
                                      std::strerror(saved_errno)));
        }
    }
}

// Step 07A：把已 flush 的 FILE* 持久化到存储。调用方必须先完成 flush，并保证
// 没有并发的无锁写者（后台消费线程或 SyncLogger 互斥区内）。
inline void sync_file_stream(FILE* stream, ErrorHandler const& error_handler) noexcept
{
    if (stream == nullptr) { return; }
#if defined(_WIN32)
    const int fd = ::_fileno(stream);
    if (fd < 0) { return; }
    if (::_commit(fd) != 0) [[unlikely]]
    {
        const int saved_errno {errno};
        if (error_handler)
        {
            error_handler(std::format("_commit failed errno: {}, error: {}",
                                      saved_errno,
                                      std::strerror(saved_errno)));
        }
    }
#elif defined(__unix__) || defined(__APPLE__)
    const int fd = ::fileno(stream);
    if (fd < 0) { return; }
    if (::fsync(fd) != 0) [[unlikely]]
    {
        const int saved_errno {errno};
        if (error_handler)
        {
            error_handler(std::format("fsync failed errno: {}, error: {}",
                                      saved_errno,
                                      std::strerror(saved_errno)));
        }
    }
#else
    (void)error_handler;
#endif
}
