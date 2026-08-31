#include "common.h"

#include <limits>
#include <stdio.h>
#include <string.h>

LatencyStats::LatencyStats()
{
    reset();
}

void LatencyStats::reset()
{
    count = 0;
    total_nanoseconds = 0;
    minimum_nanoseconds = std::numeric_limits<uint64_t>::max();
    maximum_nanoseconds = 0;
}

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

double LatencyStats::averageMilliseconds() const
{
    return count == 0 ? 0.0 :
        static_cast<double>(total_nanoseconds) / count / 1000000.0;
}

double LatencyStats::minimumMilliseconds() const
{
    return count == 0 ? 0.0 :
        static_cast<double>(minimum_nanoseconds) / 1000000.0;
}

double LatencyStats::maximumMilliseconds() const
{
    return count == 0 ? 0.0 :
        static_cast<double>(maximum_nanoseconds) / 1000000.0;
}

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

ManagedVideoFrame::ManagedVideoFrame()
{
    memset(&frame_, 0, sizeof(frame_));
}

ManagedVideoFrame::ManagedVideoFrame(const VideoFrame& frame)
    : frame_(frame)
{
    // Video and AI queues consume the same buffer asynchronously; retain it
    // until the final moved frame is destroyed.
    if(frame_.buffer && mpp_buffer_inc_ref(frame_.buffer) != MPP_OK)
    {
        memset(&frame_, 0, sizeof(frame_));
    }
}

ManagedVideoFrame::~ManagedVideoFrame()
{
    release();
}

ManagedVideoFrame::ManagedVideoFrame(ManagedVideoFrame&& other) noexcept
    : frame_(other.frame_)
{
    memset(&other.frame_, 0, sizeof(other.frame_));
}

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

const VideoFrame& ManagedVideoFrame::frame() const
{
    return frame_;
}

bool ManagedVideoFrame::valid() const
{
    return frame_.buffer != nullptr;
}

void ManagedVideoFrame::release()
{
    // Move/destruction is the single ownership endpoint for a queued buffer.
    if(frame_.buffer)
        mpp_buffer_put(frame_.buffer);

    memset(&frame_, 0, sizeof(frame_));
}
