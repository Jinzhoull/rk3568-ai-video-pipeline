/*
 * FFmpeg 输出端：创建 FLV stream，写入 H.264 参数头并提交编码包。
 * 文件沿用编码时间基；RTMP 使用连接内的单调时钟毫秒时间戳。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
// 教学重点：RTMP Sink 用 FLV 封装 H.264，断线后重连并请求下一帧 IDR。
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

/** @brief 将 FFmpeg 输出错误码翻译成可读文本并打印。 */
void printSinkError(const char* operation, int error_code)
{
    char error_text[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(error_code, error_text, sizeof(error_text));
    printf("%s failed: %s (%d)\n", operation, error_text, error_code);
}
}

/** @brief 构造关闭状态的 FLV/RTMP 输出端，并设置安全默认时间基。 */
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

/** @brief 尝试写 trailer 并释放 FFmpeg 输出资源。 */
RtmpSink::~RtmpSink()
{
    close();
}

/**
 * @brief 创建 FLV muxer、H.264 video stream，并连接文件或 RTMP URL。
 *
 * StreamEncoder 输出的是裸 H.264，本函数只封装（mux）而不重新编码。SPS/PPS
 * 复制到 codecpar extradata，FFmpeg 用它生成 FLV sequence header。RTMP 使用
 * 毫秒 time_base 和单调实时墙钟；文件输出保留 encoder 的 1/fps 媒体时间。
 * 网络 open/header 写入都受 interrupt deadline 保护，失败交由 StreamPipeline
 * 的重连状态机处理。
 *
 * @param output_url rtmp:// 地址或本地 .flv 路径。
 * @param width/height/fps 编码流属性。
 * @param codec_header StreamEncoder 提供的 SPS/PPS。
 * @return FLV header 成功写出时为 true。
 */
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
    packet_time_base_ = encoder_time_base_;
    if(realtime_output_)
        packet_time_base_ = AVRational{1, 1000};

    nominal_frame_duration_ms_ = 33;
    if(fps > 0)
        nominal_frame_duration_ms_ = (1000 + fps / 2) / fps;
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
    // 创建视频流并设置编码参数，extradata 保存 SPS/PPS。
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

    // FFmpeg 要求 extradata 后保留 padding，解码/封装优化代码可能按机器字读取
    // 尾部；av_mallocz 同时完成分配和清零。
    parameters->extradata = static_cast<uint8_t*>(av_mallocz(
        codec_header.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if(!parameters->extradata)
    {
        close();
        return false;
    }

    memcpy(parameters->extradata, codec_header.data(), codec_header.size());
    parameters->extradata_size = codec_header.size();

    // RTMP 和普通文件都通过 AVIO 写入；网络额外设置 rw_timeout。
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

/**
 * @brief 把一份 EncodedPacket 写成 FLV video tag。
 *
 * @param encoded_packet MPP Encoder 输出的自有 H.264 字节和关键帧标记。
 * @return packet 成功交给 muxer 并刷新 AVIO 时为 true。
 *
 * 对实时 RTMP，PTS/DTS 取 steady_clock 实际经过毫秒，因 AI/线程抖动导致帧间隔
 * 不均匀时仍反映真实产生节奏。这样播放器不会按照虚假的 30 FPS 时间戳快速
 * 消耗少量帧后长时间停住。单调校正确保同一毫秒内两帧也不会出现重复 PTS。
 */
bool RtmpSink::write(const EncodedPacket& encoded_packet)
{
    if(!header_written_ || encoded_packet.data.empty())
        return false;

    //分配 AVPacket 并拷贝数据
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
    // 设置默认时间戳
    AVRational input_time_base = encoder_time_base_;
    packet->pts = encoded_packet.pts;
    packet->dts = encoded_packet.dts;
    packet->duration = 1;

    if(realtime_output_)// 实时模式：用 steady_clock 生成 PTS
    {
        // steady_clock 不受 NTP/手动改系统时间影响，适合生成进程内连续媒体时钟。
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
        // 第一帧使用名义时长，后续帧使用相邻输出时间之差。
        packet->duration = nominal_frame_duration_ms_;
        if(last_realtime_pts_ >= 0)
            packet->duration = realtime_pts - last_realtime_pts_;
        last_realtime_pts_ = realtime_pts;
        input_time_base = packet_time_base_;
    }
    //关键帧标记
    if(encoded_packet.key_frame)
        packet->flags |= AV_PKT_FLAG_KEY;

    // 时间基换算
    av_packet_rescale_ts(
        packet, input_time_base, video_stream_->time_base);
    //写入 + flush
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

/** @brief 只有 FLV header 已成功写出时，sink 才被视为可写。 */
bool RtmpSink::isOpen() const
{
    return header_written_;
}

/**
 * @brief 结束当前 FLV/RTMP 会话并恢复关闭状态。
 *
 * 正常路径先写 trailer，再关闭 AVIO，最后释放 format context；断线场景中这些
 * 调用仍受 deadline 保护。close 可重复调用，供析构与重连共同使用。
 */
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

/**
 * @brief FFmpeg 网络 I/O 的 C callback 入口。
 * @return 当前调用超过 deadline 时为 1，通知 FFmpeg 中断；否则为 0。
 */
int RtmpSink::interruptCallback(void* opaque)
{
    const RtmpSink* sink = static_cast<const RtmpSink*>(opaque);
    return sink && sink->shouldInterrupt() ? 1 : 0;
}

/** @brief 用单调时钟判断当前 RTMP open/write/close 是否超时。 */
bool RtmpSink::shouldInterrupt() const
{
    return io_timeout_active_ &&
           std::chrono::steady_clock::now() >= io_deadline_;
}

/**
 * @brief 为即将执行的实时网络 I/O 设置十秒 deadline。
 *
 * 本地文件不启用，以免慢存储被网络重连逻辑误判。
 */
void RtmpSink::beginIoTimeout()
{
    if(!realtime_output_)
        return;

    io_deadline_ = std::chrono::steady_clock::now() +
        std::chrono::microseconds(kNetworkIoTimeoutUs);
    io_timeout_active_ = true;
}

/** @brief 清除 deadline 活动标记，防止 callback 在 I/O 调用外触发。 */
void RtmpSink::endIoTimeout()
{
    io_timeout_active_ = false;
}
