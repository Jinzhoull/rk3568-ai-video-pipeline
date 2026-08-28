#include "rtmp_sink.h"

#include <stdio.h>
#include <string.h>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
}

namespace
{
const int kNetworkIoTimeoutUs = 10000000;

void printSinkError(const char* operation, int error_code)
{
    char error_text[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(error_code, error_text, sizeof(error_text));
    printf("%s failed: %s (%d)\n", operation, error_text, error_code);
}
}

RtmpSink::RtmpSink()
    : format_context_(nullptr),
      video_stream_(nullptr),
      encoder_time_base_({1, 30}),
      packet_time_base_({1, 30}),
      last_realtime_pts_(-1),
      nominal_frame_duration_ms_(33),
      realtime_output_(false),
      realtime_clock_started_(false),
      header_written_(false),
      io_timeout_active_(false)
{
}

RtmpSink::~RtmpSink()
{
    close();
}

bool RtmpSink::open(
    const std::string& output_url,
    int width,
    int height,
    int fps,
    const std::vector<uint8_t>& codec_header)
{
    close();
    encoder_time_base_ = AVRational{1, fps};
    realtime_output_ = output_url.compare(0, 7, "rtmp://") == 0;
    packet_time_base_ = realtime_output_ ? AVRational{1, 1000}
                                         : encoder_time_base_;
    nominal_frame_duration_ms_ = fps > 0 ? (1000 + fps / 2) / fps : 33;
    last_realtime_pts_ = -1;
    realtime_clock_started_ = false;

    int ret = avformat_alloc_output_context2(
        &format_context_, nullptr, "flv", output_url.c_str());
    if(ret < 0 || !format_context_)
    {
        printSinkError("avformat_alloc_output_context2", ret);
        return false;
    }

    format_context_->interrupt_callback.callback = &RtmpSink::interruptCallback;
    format_context_->interrupt_callback.opaque = this;

    video_stream_ = avformat_new_stream(format_context_, nullptr);
    if(!video_stream_)
    {
        printf("create FFmpeg output stream failed\n");
        close();
        return false;
    }

    video_stream_->time_base = packet_time_base_;
    AVCodecParameters* parameters = video_stream_->codecpar;
    parameters->codec_type = AVMEDIA_TYPE_VIDEO;
    parameters->codec_id = AV_CODEC_ID_H264;
    parameters->codec_tag = 0;
    parameters->width = width;
    parameters->height = height;

    parameters->extradata = static_cast<uint8_t*>(av_mallocz(
        codec_header.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if(!parameters->extradata)
    {
        close();
        return false;
    }

    memcpy(parameters->extradata, codec_header.data(), codec_header.size());
    parameters->extradata_size = codec_header.size();

    if(!(format_context_->oformat->flags & AVFMT_NOFILE))
    {
        AVDictionary* options = nullptr;
        if(realtime_output_)
            av_dict_set(&options, "rw_timeout", "10000000", 0);

        beginIoTimeout();
        ret = avio_open2(
            &format_context_->pb,
            output_url.c_str(),
            AVIO_FLAG_WRITE,
            &format_context_->interrupt_callback,
            &options);
        endIoTimeout();
        av_dict_free(&options);
        if(ret < 0)
        {
            printSinkError("avio_open2", ret);
            close();
            return false;
        }
    }

    beginIoTimeout();
    ret = avformat_write_header(format_context_, nullptr);
    endIoTimeout();
    if(ret < 0)
    {
        printSinkError("avformat_write_header", ret);
        close();
        return false;
    }

    header_written_ = true;
    printf(
        "RTMP/FLV sink opened: %s, timestamp clock=%s\n",
        output_url.c_str(),
        realtime_output_ ? "monotonic realtime (milliseconds)"
                         : "source media time");
    return true;
}

bool RtmpSink::write(const EncodedPacket& encoded_packet)
{
    if(!header_written_ || encoded_packet.data.empty())
        return false;

    AVPacket* packet = av_packet_alloc();
    if(!packet)
        return false;

    int ret = av_new_packet(packet, encoded_packet.data.size());
    if(ret < 0)
    {
        av_packet_free(&packet);
        return false;
    }

    memcpy(packet->data, encoded_packet.data.data(), encoded_packet.data.size());
    packet->stream_index = video_stream_->index;
    AVRational input_time_base = encoder_time_base_;
    packet->pts = encoded_packet.pts;
    packet->dts = encoded_packet.dts;
    packet->duration = 1;

    if(realtime_output_)
    {
        const std::chrono::steady_clock::time_point now =
            std::chrono::steady_clock::now();
        int64_t realtime_pts = 0;

        if(!realtime_clock_started_)
        {
            realtime_start_time_ = now;
            realtime_clock_started_ = true;
        }
        else
        {
            realtime_pts = std::chrono::duration_cast<std::chrono::milliseconds>(
                               now - realtime_start_time_)
                               .count();
        }

        if(realtime_pts <= last_realtime_pts_)
            realtime_pts = last_realtime_pts_ + 1;

        packet->pts = realtime_pts;
        packet->dts = realtime_pts;
        packet->duration = last_realtime_pts_ < 0
                               ? nominal_frame_duration_ms_
                               : realtime_pts - last_realtime_pts_;
        last_realtime_pts_ = realtime_pts;
        input_time_base = packet_time_base_;
    }

    if(encoded_packet.key_frame)
        packet->flags |= AV_PKT_FLAG_KEY;

    av_packet_rescale_ts(
        packet, input_time_base, video_stream_->time_base);
    beginIoTimeout();
    ret = av_interleaved_write_frame(format_context_, packet);
    if(ret >= 0 && format_context_->pb)
        avio_flush(format_context_->pb);
    endIoTimeout();
    av_packet_free(&packet);

    if(ret < 0)
    {
        printSinkError("av_write_frame", ret);
        return false;
    }

    return true;
}

bool RtmpSink::isOpen() const
{
    return header_written_;
}

void RtmpSink::close()
{
    if(format_context_)
    {
        if(header_written_)
        {
            beginIoTimeout();
            av_write_trailer(format_context_);
            endIoTimeout();
        }

        if(format_context_->pb &&
           !(format_context_->oformat->flags & AVFMT_NOFILE))
        {
            beginIoTimeout();
            avio_closep(&format_context_->pb);
            endIoTimeout();
        }

        avformat_free_context(format_context_);
    }

    format_context_ = nullptr;
    video_stream_ = nullptr;
    last_realtime_pts_ = -1;
    realtime_output_ = false;
    realtime_clock_started_ = false;
    header_written_ = false;
    io_timeout_active_ = false;
}

int RtmpSink::interruptCallback(void* opaque)
{
    const RtmpSink* sink = static_cast<const RtmpSink*>(opaque);
    return sink && sink->shouldInterrupt() ? 1 : 0;
}

bool RtmpSink::shouldInterrupt() const
{
    return io_timeout_active_ &&
           std::chrono::steady_clock::now() >= io_deadline_;
}

void RtmpSink::beginIoTimeout()
{
    if(!realtime_output_)
        return;

    io_deadline_ = std::chrono::steady_clock::now() +
        std::chrono::microseconds(kNetworkIoTimeoutUs);
    io_timeout_active_ = true;
}

void RtmpSink::endIoTimeout()
{
    io_timeout_active_ = false;
}
