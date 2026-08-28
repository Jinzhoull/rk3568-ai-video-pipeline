#ifndef RTMP_SINK_H
#define RTMP_SINK_H

#include <chrono>
#include <stdint.h>

#include <string>
#include <vector>

#include "common.h"

extern "C"
{
#include <libavformat/avformat.h>
}

class RtmpSink
{
public:
    RtmpSink();
    ~RtmpSink();

    bool open(
        const std::string& output_url,
        int width,
        int height,
        int fps,
        const std::vector<uint8_t>& codec_header);
    bool write(const EncodedPacket& packet);
    void close();
    bool isOpen() const;

private:
    static int interruptCallback(void* opaque);
    bool shouldInterrupt() const;
    void beginIoTimeout();
    void endIoTimeout();

    AVFormatContext* format_context_;
    AVStream* video_stream_;
    AVRational encoder_time_base_;
    AVRational packet_time_base_;
    std::chrono::steady_clock::time_point realtime_start_time_;
    int64_t last_realtime_pts_;
    int nominal_frame_duration_ms_;
    bool realtime_output_;
    bool realtime_clock_started_;
    bool header_written_;
    bool io_timeout_active_;
    std::chrono::steady_clock::time_point io_deadline_;
};

#endif
