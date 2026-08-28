#ifndef VIDEO_DECODER_H
#define VIDEO_DECODER_H

#include "common.h"
#include "rk_mpi.h"

enum class DecoderSendStatus
{
    Accepted,
    Retry,
    Failed
};

class VideoDecoder
{
public:
    VideoDecoder();
    ~VideoDecoder();

    bool init();
    bool reset();
    DecoderSendStatus sendPacket(
        const uint8_t* data,
        int size,
        int64_t pts,
        int64_t dts);
    bool sendEos();
    bool getFrame(VideoFrame& frame, int timeout_ms);
    void releaseFrame();

private:
    void deinit();

    MppCtx ctx_;
    MppApi* mpi_;
    MppBufferGroup group_;
    MppFrame current_frame_;
};

#endif
