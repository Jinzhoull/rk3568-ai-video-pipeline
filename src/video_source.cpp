/*
 * FFmpeg 输入端：打开 H.264 文件或 RTSP，过滤其他流，转为 Annex-B 数据包。
 * readPacket 输出压缩数据和按 1/fps 换算的时间戳，像素由后面的 MPP 解码产生。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
// 教学重点：FFmpeg 负责 demux/超时控制，压缩 H.264 包随后交给 MPP 解码。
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

/**
 * @brief 把 FFmpeg 负错误码转换为可读文本并打印。
 * @param operation 失败的 FFmpeg API 名称。
 * @param error_code FFmpeg 返回值。
 */
void printAvError(const char* operation, int error_code)
{
    char error_text[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(error_code, error_text, sizeof(error_text));
    printf("%s failed: %s (%d)\n", operation, error_text, error_code);
}
}

/** @brief 构造未打开的 FFmpeg 输入源，并建立安全默认时间基。 */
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

/** @brief 释放 bitstream filter、demux context 和可能打开的网络连接。 */
VideoSource::~VideoSource()
{
    close();
}

/**
 * @brief 打开 MP4/RTSP 输入并准备 H.264 Annex-B packet 输出。
 *
 * 输入 URL 由 CLI/config 提供。函数先让 FFmpeg demux 找到 H.264 视频流，再
 * 建立 h264_mp4toannexb bitstream filter。MP4 通常以“长度+NALU”保存 H.264，
 * MPP 解码器需要 Annex-B start code，因此这里只变换码流格式，不做软件解码。
 * RTSP 使用 TCP 并安装 interrupt callback，网络断线时阻塞调用能够超时返回，
 * 后续由 StreamPipeline 执行完整重连。
 *
 * @param input_url 本地媒体路径或 rtsp:// URL。
 * @return 输入、视频流和过滤器全部就绪时为 true。
 */
bool VideoSource::open(const std::string& input_url)
{
    close();

    input_url_ = input_url;
    rtsp_input_ = input_url.compare(0, 7, "rtsp://") == 0;

    AVDictionary* options = nullptr;

    if(rtsp_input_)
    {
        // TCP 避免 UDP 丢包直接破坏 H.264 NALU；stimeout/rw_timeout 与自定义
        // interrupt callback 共同防止网络 API 在设备掉线后无限阻塞。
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

    // avformat_open_input 建立文件/RTSP 会话；网络模式下 deadline 只包围可能
    // 阻塞的 FFmpeg 调用，结束后立即关闭超时开关。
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

    // stream info 阶段读取必要包来识别编码参数、尺寸、时间基与帧率。
    beginIoTimeout();
    ret = avformat_find_stream_info(format_context_, nullptr);
    endIoTimeout();
    if(ret < 0)
    {
        printAvError("avformat_find_stream_info", ret);
        close();
        return false;
    }
    // MP4 可能同时含有视频、音频和字幕。这里选出交给 MPP 的视频轨道。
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

    // 本工程只把压缩包交给 MPP H.264 decoder，其他编码格式不能在此链路解码。
    if(parameters->codec_id != AV_CODEC_ID_H264)
    {
        printf("VideoSource requires H.264 for the MPP decoder\n");
        close();
        return false;
    }

    // 过滤器输出仍是压缩 H.264，不发生像素级复制/解码。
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

    // 优先使用过滤器实际输出的时间基。
    packet_time_base_ = stream->time_base;
    const AVRational filter_time_base = bitstream_filter_->time_base_out;
    if(filter_time_base.num > 0 && filter_time_base.den > 0)
        packet_time_base_ = filter_time_base;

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

/**
 * @brief 读取并输出下一份属于视频流的 H.264 Annex-B packet。
 *
 * 数据流：FFmpeg demux packet → h264_mp4toannexb → data/PTS/DTS →
 * StreamPipeline::decodeLoop → VideoDecoder::sendPacket。
 *
 * PTS（显示时间）决定画面时序，DTS（解码时间）决定压缩包送解码器的顺序。
 * 容器缺失时间戳时使用 next_pts_ 生成连续值；首次有效 PTS 被当作原点，使
 * 每次打开/重连后的流从 0 开始。过滤器出现 EAGAIN 时继续读取输入包，而不是
 * 把它误判为错误；输入 EOF 后发送空包排空过滤器。
 *
 * @param data 输出 Annex-B 字节数组。
 * @param pts 输出按 1/fps 时间基归一化的显示时间戳。
 * @param dts 输出按相同时间基归一化的解码时间戳。
 * @return 成功得到非空视频 packet 为 true；EOF 或错误为 false。
 */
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
        // 先尝试从过滤器取输出。一个输入 packet 可能产生零个或多个输出，
        // 因此 receive/send 必须按 FFmpeg 的 EAGAIN 协议循环驱动。
        const int ret = av_bsf_receive_packet(bitstream_filter_, filtered_packet);
        if(ret == 0)
        {
            data.assign(
                filtered_packet->data,
                filtered_packet->data + filtered_packet->size);
            normalizePacketTimestamps(*filtered_packet, pts, dts);
            break;
        }

        if(ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
        {
            printAvError("av_bsf_receive_packet", ret);
            break;
        }

        if(input_eof_)
        {
            eof_ = true;
            break;
        }

        if(!feedBitstreamFilter())
            break;
    }

    av_packet_free(&filtered_packet);
    return !data.empty();
}

// 读取一个视频包并交给过滤器，跳过音频、字幕等其他轨道。
bool VideoSource::feedBitstreamFilter()
{
    AVPacket* packet = av_packet_alloc();
    if(!packet)
        return false;

    int read_result;
    while(true)
    {
        beginIoTimeout();
        read_result = av_read_frame(format_context_, packet);
        endIoTimeout();

        if(read_result < 0 || packet->stream_index == video_stream_index_)
            break;
        av_packet_unref(packet);
    }

    if(read_result == AVERROR_EOF)
    {
        input_eof_ = true;
        av_bsf_send_packet(bitstream_filter_, nullptr); // 通知过滤器排出缓存。
        av_packet_free(&packet);
        return true;
    }

    if(read_result < 0)
    {
        printAvError("av_read_frame", read_result);
        av_packet_free(&packet);
        return false;
    }

    const int send_result = av_bsf_send_packet(bitstream_filter_, packet);
    av_packet_free(&packet);
    if(send_result < 0)
    {
        printAvError("av_bsf_send_packet", send_result);
        return false;
    }
    return true;
}

// 首个有效 PTS 作为原点，输出统一采用 1/fps 时间基。
void VideoSource::normalizePacketTimestamps(
    const AVPacket& packet,
    int64_t& pts,
    int64_t& dts)
{
    const AVRational output_time_base = {1, fps_};
    pts = next_pts_;
    if(packet.pts != AV_NOPTS_VALUE)
    {
        if(pts_origin_ == AV_NOPTS_VALUE)
            pts_origin_ = packet.pts;

        pts = av_rescale_q(
            packet.pts - pts_origin_, packet_time_base_, output_time_base);
        if(pts < 0)
            pts = 0;
    }

    dts = pts;
    if(packet.dts != AV_NOPTS_VALUE && pts_origin_ != AV_NOPTS_VALUE)
    {
        dts = av_rescale_q(
            packet.dts - pts_origin_, packet_time_base_, output_time_base);
    }

    next_pts_ = std::max(next_pts_, pts + 1);
}

/** @brief 返回 open() 从 H.264 stream 参数读取的有效宽度。 */
int VideoSource::width() const
{
    return width_;
}

/** @brief 返回 open() 从 H.264 stream 参数读取的有效高度。 */
int VideoSource::height() const
{
    return height_;
}

/** @brief 返回 FFmpeg 推导并取整后的名义输入 FPS。 */
int VideoSource::fps() const
{
    return fps_;
}

/** @brief 判断 demux 与 bitstream filter 是否都已排空到流末尾。 */
bool VideoSource::eof() const
{
    return eof_;
}

/** @brief 判断当前来源是否为需要断线恢复的 RTSP 网络输入。 */
bool VideoSource::isRtsp() const
{
    return rtsp_input_;
}

/**
 * @brief 关闭当前输入并恢复构造时状态。
 *
 * bitstream filter 引用了 codec 参数，应先于 format context 释放。函数可重复
 * 调用，供析构、open 前清理和 RTSP reconnect 共同使用。
 */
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

/**
 * @brief FFmpeg 在阻塞 I/O 内周期调用的 C 风格中断入口。
 * @param opaque open() 注册的 this 指针。
 * @return 超过 I/O deadline 时返回 1，要求 FFmpeg 中止；否则返回 0。
 */
int VideoSource::interruptCallback(void* opaque)
{
    const VideoSource* source = static_cast<const VideoSource*>(opaque);
    return source && source->shouldInterrupt() ? 1 : 0;
}

/** @brief 使用单调时钟判断当前网络 I/O 是否已经超过 deadline。 */
bool VideoSource::shouldInterrupt() const
{
    return io_timeout_active_ &&
           std::chrono::steady_clock::now() >= io_deadline_;
}

/**
 * @brief 为下一次 RTSP 阻塞调用建立十秒超时窗口。
 *
 * 本地 MP4 不设置该窗口，避免慢磁盘读取被当作网络断线。
 */
void VideoSource::beginIoTimeout()
{
    if(!rtsp_input_)
        return;

    io_deadline_ = std::chrono::steady_clock::now() +
        std::chrono::microseconds(kNetworkIoTimeoutUs);
    io_timeout_active_ = true;
}

/** @brief 清除活动超时标记，使 callback 在 FFmpeg 调用外始终返回继续。 */
void VideoSource::endIoTimeout()
{
    io_timeout_active_ = false;
}
