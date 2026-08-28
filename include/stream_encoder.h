#ifndef STREAM_ENCODER_H
#define STREAM_ENCODER_H

#include <stdint.h>

#include <vector>

#include "common.h"
#include "rk_mpi.h"
#include "rk_venc_cfg.h"

class StreamEncoder
{
public:
    StreamEncoder();
    ~StreamEncoder();

    bool init(
        int width,
        int height,
        int hor_stride,
        int ver_stride,
        int fps);
    bool getHeader(std::vector<uint8_t>& header);
    bool requestIdr();
    bool matchesFrame(const VideoFrame& frame) const;
    bool encode(
        const VideoFrame& source_frame,
        int64_t output_pts,
        EncodedPacket& packet);

private:
    MppCtx context_;
    MppApi* mpi_;
    MppEncCfg config_;
    int width_;
    int height_;
    int hor_stride_;
    int ver_stride_;
    int fps_;
    int frame_index_;
    int64_t last_idr_pts_;
    bool initialized_;
};

#endif
