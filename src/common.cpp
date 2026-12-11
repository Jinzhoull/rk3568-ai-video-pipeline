/*
 * 实现通用耗时累计，以及 ManagedVideoFrame 的引用增加、移动和释放。
 * 帧对象移动只转移句柄和元数据，构造引用时不复制图像像素。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
#include "common.h"

#include <limits>
#include <stdio.h>
#include <string.h>

/** @brief 构造一个没有样本的延迟统计器。 */
LatencyStats::LatencyStats()
{
    reset();
}

/**
 * @brief 清空所有累计值。
 *
 * minimum 使用 uint64 最大值作为首个样本到来前的哨兵，避免每次 add 再单独
 * 判断“是否为第一项”；对外 getter 会在 count 为 0 时返回 0。
 */
void LatencyStats::reset()
{
    count = 0;
    total_nanoseconds = 0;
    minimum_nanoseconds = std::numeric_limits<uint64_t>::max();
    maximum_nanoseconds = 0;
}

/**
 * @brief 把一次 steady_clock duration 累加到统计器。
 * @param duration 某个处理阶段的墙钟耗时；负值按 0 处理。
 */
void LatencyStats::add(const std::chrono::steady_clock::duration& duration)
{
    const int64_t elapsed_nanoseconds =
        std::chrono::duration_cast<std::chrono::nanoseconds>(duration)
            .count();
    const uint64_t value = elapsed_nanoseconds > 0
        ? static_cast<uint64_t>(elapsed_nanoseconds) : 0;

    ++count;
    total_nanoseconds += value;
    if(value < minimum_nanoseconds)
        minimum_nanoseconds = value;
    if(value > maximum_nanoseconds)
        maximum_nanoseconds = value;
}

/** @brief 返回所有样本的平均毫秒数，无样本时返回 0。 */
double LatencyStats::averageMilliseconds() const
{
    return count == 0 ? 0.0 :
        static_cast<double>(total_nanoseconds) / count / 1000000.0;
}

/** @brief 返回最短样本的毫秒数，无样本时返回 0。 */
double LatencyStats::minimumMilliseconds() const
{
    return count == 0 ? 0.0 :
        static_cast<double>(minimum_nanoseconds) / 1000000.0;
}

/** @brief 返回最长样本的毫秒数，无样本时返回 0。 */
double LatencyStats::maximumMilliseconds() const
{
    return count == 0 ? 0.0 :
        static_cast<double>(maximum_nanoseconds) / 1000000.0;
}

/**
 * @brief 用统一格式输出性能统计。
 * @param label 阶段名称。
 * @param stats 已累计的统计对象。
 *
 * 该函数只在测试结束时调用，避免逐帧 printf 改变实时线程调度和测量结果。
 */
void printLatencyStats(const char* label, const LatencyStats& stats)
{
    printf(
        "[AI profile] %s: count=%llu avg=%.3f ms min=%.3f ms max=%.3f ms\n",
        label,
        static_cast<unsigned long long>(stats.count),
        stats.averageMilliseconds(),
        stats.minimumMilliseconds(),
        stats.maximumMilliseconds());
}

/** @brief 构造不持有任何 MppBuffer 的空帧所有者。 */
ManagedVideoFrame::ManagedVideoFrame()
{
    memset(&frame_, 0, sizeof(frame_));
}

/**
 * @brief 从轻量 VideoFrame 建立一个可跨线程持有的资源引用。
 * @param frame 上游当前有效的帧视图。
 *
 * mpp_buffer_inc_ref 增加的是底层 DMA buffer 引用，不复制像素。生产者随后可
 * releaseFrame/put 原始引用，而队列中的 ManagedVideoFrame 仍保持内存有效。
 */
ManagedVideoFrame::ManagedVideoFrame(const VideoFrame& frame)
    : frame_(frame)
{
    if(frame_.buffer && mpp_buffer_inc_ref(frame_.buffer) != MPP_OK) //增加引用
    {
        memset(&frame_, 0, sizeof(frame_));
    }
}

/** @brief 归还当前持有的 MPP 引用；空对象析构不会执行 put。 */
ManagedVideoFrame::~ManagedVideoFrame()
{
    release();
}

/**
 * @brief 移动构造：接管已有引用而不增加引用计数。
 * @param other 被移动对象；完成后其 frame_ 清零，析构不会重复释放。
 */
ManagedVideoFrame::ManagedVideoFrame(ManagedVideoFrame&& other) noexcept
    : frame_(other.frame_)
{
    memset(&other.frame_, 0, sizeof(other.frame_));
}

/**
 * @brief 移动赋值：先释放自身旧引用，再接管来源引用。
 * @return 当前对象，便于遵循 C++ 赋值运算符约定。
 */
ManagedVideoFrame& ManagedVideoFrame::operator=(
    ManagedVideoFrame&& other) noexcept
{
    if(this != &other)
    {
        release();
        frame_ = other.frame_;
        memset(&other.frame_, 0, sizeof(other.frame_));
    }

    return *this;
}

/** @brief 返回当前帧的只读元数据/指针视图，生命周期不超过本对象。 */
const VideoFrame& ManagedVideoFrame::frame() const
{
    return frame_;
}

/** @brief 通过底层 MppBuffer 是否存在判断对象是否持有有效帧。 */
bool ManagedVideoFrame::valid() const
{
    return frame_.buffer != nullptr;
}

/**
 * @brief 释放当前唯一的所有权令牌并清零元数据。
 *
 * 多线程共享的是 MPP 内部引用计数；每个 ManagedVideoFrame 最终只 put 一次。
 * 清零还能防止移动后的析构、重复赋值造成 double put。
 */
void ManagedVideoFrame::release()
{
    if(frame_.buffer)
        mpp_buffer_put(frame_.buffer);//释放mpp buffer 引用

    memset(&frame_, 0, sizeof(frame_));
}
