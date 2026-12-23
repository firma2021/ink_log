#pragma once

#include "format.hpp"
#include "record_metadata.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <type_traits>
// 前向声明
template <typename SinksType>
class AsyncLoggerCore;

// ==========================================
// 异步消费端的分发契约
//
// 环形缓冲区里每一帧的头部保存一个函数指针，指向由该帧实际参数类型
// 实例化的 trampoline。消费线程只认识这个统一签名，不需要知道参数类型。
//
// 参数: 输出消息、当前帧起始位置、Core 引用、时间戳字符串、logger 名称
// 返回: 下一帧的起始位置
// ==========================================
template <typename SinksType>
using DispatchFunction = std::byte* (*)(FormattedMsg& msg,
                                        std::byte* record,
                                        AsyncLoggerCore<SinksType>& core,
                                        std::chrono::system_clock::time_point const*
                                            shared_time,
                                        RecordMetadataView* metadata,
                                        LogRecordView* record_view) noexcept;

// 向上对齐到 alignment 的倍数（alignment 必须是 2 的幂）
//
// 截至 C++26，标准库仍没有 std::align_up / std::align_down。
// std::align 是指针版且语义不同，std::assume_aligned 只是断言，
// std::is_sufficiently_aligned（C++26）是检查而非计算，都不能替代。
template <typename T>
constexpr T align_up(T value, T alignment) noexcept
{ return (value + (alignment - 1)) & ~(alignment - 1); }

// 从帧内偏移读取标量。
//
// 可变长度字符串后的下一个长度字段可能不在 alignof(To) 边界上，因此不能对
// 任意地址使用 assume_aligned/bit_cast 的对齐假定。memcpy 对任意对齐安全，
// 固定长度拷贝在优化构建中通常会内联为单次加载。
template <typename To>
[[nodiscard]] inline To load_scalar(const std::byte* p) noexcept
{
    static_assert(std::is_trivially_copyable_v<To>);
    static_assert(sizeof(To) == 4 || sizeof(To) == 8);
    To value;
    std::memcpy(&value, p, sizeof(To));
    return value;
}
