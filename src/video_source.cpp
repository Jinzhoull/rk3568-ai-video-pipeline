#include "video_source.h"

#include <algorithm>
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

void printAvError(const char* operation, int error_code)
{
    char error_text[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(error_code, error_text, sizeof(error_text));
    printf("%s failed: %s (%d)\n", operation, error_text, error_code);
}
}

VideoSource::VideoSource()
    : format_context_(nullptr),
      bitstream_filter_(nullptr),
      video_stream_index_(-1),
      width_(0),
      height_(0),
      fps_(30),
      packet_time_base_({1, 30}),
      pts_origin_(AV_NOPTS_VALUE),
      next_pts_(0),
      input_eof_(false),
      eof_(false),
      rtsp_input_(false),
      io_timeout_active_(false)
{
}

VideoSource::~VideoSource()
{
    close();
}

bool VideoSource::open(const std::string& input_url)
{
    close();

    input_url_ = input_url;
    rtsp_input_ = input_url.compare(0, 7, "rtsp://") == 0;

    AVDictionary* options = nullptr;

    if(rtsp_input_)
    {
        av_dict_set(&options, "rtsp_transport", "tcp", 0);
        av_dict_set(&options, "stimeout", "10000000", 0);
        av_dict_set(&options, "rw_timeout", "10000000", 0);
    }

    format_context_ = avformat_alloc_context();
    if(!format_context_)
    {
        av_dict_free(&options);
        return false;
    }
    format_context_->interrupt_callback.callback = &VideoSource::interruptCallback;
    format_context_->interrupt_callback.opaque = this;

    beginIoTimeout();
    int ret = avformat_open_input(
        &format_context_, input_url.c_str(), nullptr, &options);
    endIoTimeout();
    av_dict_free(&options);

    if(ret < 0)
    {
        printAvError("avformat_open_input", ret);
        return false;
    }

    beginIoTimeout();
    ret = avformat_find_stream_info(format_context_, nullptr);
    endIoTimeout();
    if(ret < 0)
    {
        printAvError("avformat_find_stream_info", ret);
        close();
        return false;
    }

    video_stream_index_ = av_find_best_stream(
        format_context_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);

    if(video_stream_index_ < 0)
    {
        printAvError("av_find_best_stream", video_stream_index_);
        close();
        return false;
    }

    AVStream* stream = format_context_->streams[video_stream_index_];
    AVCodecParameters* parameters = stream->codecpar;

    if(parameters->codec_id != AV_CODEC_ID_H264)
    {
        printf("VideoSource requires H.264 for the MPP decoder\n");
        close();
        return false;
    }

    const AVBitStreamFilter* filter =
        av_bsf_get_by_name("h264_mp4toannexb");
    if(!filter || av_bsf_alloc(filter, &bitstream_filter_) < 0)
    {
        printf("create h264_mp4toannexb filter failed\n");
        close();
        return false;
    }

    ret = avcodec_parameters_copy(bitstream_filter_->par_in, parameters);
    if(ret < 0)
    {
        printAvError("avcodec_parameters_copy", ret);
        close();
        return false;
    }

    bitstream_filter_->time_base_in = stream->time_base;
    ret = av_bsf_init(bitstream_filter_);
    if(ret < 0)
    {
        printAvError("av_bsf_init", ret);
        close();
        return false;
    }

    AVRational frame_rate = av_guess_frame_rate(format_context_, stream, nullptr);
    if(frame_rate.num > 0 && frame_rate.den > 0)
    {
        int guessed_fps = (int)(av_q2d(frame_rate) + 0.5);
        if(guessed_fps > 0)
            fps_ = guessed_fps;
    }

    packet_time_base_ = bitstream_filter_->time_base_out.num > 0 &&
                        bitstream_filter_->time_base_out.den > 0
        ? bitstream_filter_->time_base_out
        : stream->time_base;

    width_ = parameters->width;
    height_ = parameters->height;
    pts_origin_ = AV_NOPTS_VALUE;
    next_pts_ = 0;
    input_eof_ = false;
    eof_ = false;

    printf(
        "VideoSource opened: %s, H.264 %dx%d @ %d fps\n",
        input_url.c_str(), width_, height_, fps_);

    return true;
}

bool VideoSource::readPacket(
    std::vector<uint8_t>& data,
    int64_t& pts,
    int64_t& dts)
{
    data.clear();

    if(!format_context_ || !bitstream_filter_ || eof_)
        return false;

    AVPacket* filtered_packet = av_packet_alloc();
    if(!filtered_packet)
        return false;

    while(true)
    {
        int ret = av_bsf_receive_packet(bitstream_filter_, filtered_packet);
        if(ret == 0)
        {
            data.assign(
                filtered_packet->data,
                filtered_packet->data + filtered_packet->size);
            AVRational output_time_base = {1, fps_};
            if(filtered_packet->pts != AV_NOPTS_VALUE)
            {
                if(pts_origin_ == AV_NOPTS_VALUE)
                    pts_origin_ = filtered_packet->pts;

                pts = av_rescale_q(
                    filtered_packet->pts - pts_origin_,
                    packet_time_base_,
                    output_time_base);
                if(pts < 0)
                    pts = 0;
            }
            else
            {
                pts = next_pts_;
            }

            if(filtered_packet->dts != AV_NOPTS_VALUE &&
               pts_origin_ != AV_NOPTS_VALUE)
            {
                dts = av_rescale_q(
                    filtered_packet->dts - pts_origin_,
                    packet_time_base_,
                    output_time_base);
            }
            else
            {
                dts = pts;
            }

            next_pts_ = std::max(next_pts_, pts + 1);
            av_packet_free(&filtered_packet);
            return !data.empty();
        }

        if(ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
        {
            printAvError("av_bsf_receive_packet", ret);
            av_packet_free(&filtered_packet);
            return false;
        }

        if(input_eof_)
        {
            eof_ = true;
            av_packet_free(&filtered_packet);
            return false;
        }

        AVPacket* input_packet = av_packet_alloc();
        if(!input_packet)
        {
            av_packet_free(&filtered_packet);
            return false;
        }

        while(true)
        {
            beginIoTimeout();
            ret = av_read_frame(format_context_, input_packet);
            endIoTimeout();

            if(ret < 0 || input_packet->stream_index == video_stream_index_)
                break;

            av_packet_unref(input_packet);
        }

        if(ret == AVERROR_EOF)
        {
            input_eof_ = true;
            av_bsf_send_packet(bitstream_filter_, nullptr);
            av_packet_free(&input_packet);
            continue;
        }

        if(ret < 0)
        {
            printAvError("av_read_frame", ret);
            av_packet_free(&input_packet);
            av_packet_free(&filtered_packet);
            return false;
        }

        ret = av_bsf_send_packet(bitstream_filter_, input_packet);
        av_packet_free(&input_packet);

        if(ret < 0)
        {
            printAvError("av_bsf_send_packet", ret);
            av_packet_free(&filtered_packet);
            return false;
        }
    }
}

int VideoSource::width() const
{
    return width_;
}

int VideoSource::height() const
{
    return height_;
}

int VideoSource::fps() const
{
    return fps_;
}

bool VideoSource::eof() const
{
    return eof_;
}

bool VideoSource::isRtsp() const
{
    return rtsp_input_;
}

void VideoSource::close()
{
    if(bitstream_filter_)
        av_bsf_free(&bitstream_filter_);

    if(format_context_)
        avformat_close_input(&format_context_);

    video_stream_index_ = -1;
    width_ = 0;
    height_ = 0;
    fps_ = 30;
    packet_time_base_ = AVRational{1, 30};
    pts_origin_ = AV_NOPTS_VALUE;
    next_pts_ = 0;
    input_eof_ = false;
    eof_ = false;
    input_url_.clear();
    rtsp_input_ = false;
    io_timeout_active_ = false;
}

int VideoSource::interruptCallback(void* opaque)
{
    const VideoSource* source = static_cast<const VideoSource*>(opaque);
    return source && source->shouldInterrupt() ? 1 : 0;
}

bool VideoSource::shouldInterrupt() const
{
    return io_timeout_active_ &&
           std::chrono::steady_clock::now() >= io_deadline_;
}

void VideoSource::beginIoTimeout()
{
    if(!rtsp_input_)
        return;

    io_deadline_ = std::chrono::steady_clock::now() +
        std::chrono::microseconds(kNetworkIoTimeoutUs);
    io_timeout_active_ = true;
}

void VideoSource::endIoTimeout()
{
    io_timeout_active_ = false;
}
