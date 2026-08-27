#ifndef VIDEO_SOURCE_H
#define VIDEO_SOURCE_H

#include <stdint.h>

#include <string>
#include <vector>

extern "C"
{
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
}

class VideoSource
{
public:
    VideoSource();
    ~VideoSource();

    bool open(const std::string& input_url);
    bool readPacket(std::vector<uint8_t>& data, int64_t& pts, int64_t& dts);

    int width() const;
    int height() const;
    int fps() const;
    bool eof() const;

private:
    void close();

    AVFormatContext* format_context_;
    AVBSFContext* bitstream_filter_;
    int video_stream_index_;
    int width_;
    int height_;
    int fps_;
    AVRational packet_time_base_;
    int64_t pts_origin_;
    int64_t next_pts_;
    bool input_eof_;
    bool eof_;
};

#endif
