#include "common.h"

#include <string.h>

ManagedVideoFrame::ManagedVideoFrame()
{
    memset(&frame_, 0, sizeof(frame_));
}

ManagedVideoFrame::ManagedVideoFrame(const VideoFrame& frame)
    : frame_(frame)
{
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
    if(frame_.buffer)
        mpp_buffer_put(frame_.buffer);

    memset(&frame_, 0, sizeof(frame_));
}
