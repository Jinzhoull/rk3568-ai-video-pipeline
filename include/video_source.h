/*
 * 输入接口：打开来源、读取 Annex-B 压缩包、查询尺寸/帧率和关闭来源。
 */
// 核心模块接口：职责、数据边界与资源约束见对应实现文件和 architecture.md。
#ifndef VIDEO_SOURCE_H
#define VIDEO_SOURCE_H

#include <chrono>
#include <stdint.h>

#include <string>
#include <vector>

extern "C"
{
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
}

/**
 * @brief 用 FFmpeg 打开 MP4 或 RTSP，并输出 MPP 可接收的 H.264 Annex-B 包。
 *
 * FFmpeg 负责 demux（从容器/网络中拆出视频 packet），bitstream filter 将 MP4
 * 常见的长度前缀 H.264 转成以 start code 分隔的 Annex-B。输出 packet 随后由
 * StreamPipeline 送入 VideoDecoder，而不是由 FFmpeg 软件解码。
 */
class VideoSource
{
public:
    /** @brief 构造未打开的输入源。 */
    VideoSource();
    /** @brief 自动关闭 FFmpeg context 和 bitstream filter。 */
    ~VideoSource();

    /** @brief 打开 MP4/RTSP、选择 H.264 视频流并建立 Annex-B 过滤器。 */
    bool open(const std::string& input_url);
    /**
     * @brief 读取下一份 H.264 Annex-B 数据及 1/fps 时间基下的时间戳。
     * @return 成功产生数据为 true；EOF、超时或错误为 false，可结合 eof() 判断。
     */
    bool readPacket(std::vector<uint8_t>& data, int64_t& pts, int64_t& dts);

    /** @brief 释放 packet filter 和 demux context，并复位输入状态。 */
    void close();

    /** @brief 返回输入视频宽度。 */
    int width() const;
    /** @brief 返回输入视频高度。 */
    int height() const;
    /** @brief 返回 FFmpeg 推导出的名义帧率。 */
    int fps() const;
    /** @brief 判断是否已经正常读到流末尾。 */
    bool eof() const;
    /** @brief 判断当前输入是否为需要自动重连的 RTSP。 */
    bool isRtsp() const;

private:
    bool feedBitstreamFilter();
    void normalizePacketTimestamps(const AVPacket& packet, int64_t& pts, int64_t& dts);

    /** @brief FFmpeg 阻塞 I/O 回调；到达 deadline 时返回非零中断网络调用。 */
    static int interruptCallback(void* opaque);
    /** @brief 检查当前 I/O 是否超过允许时限。 */
    bool shouldInterrupt() const;
    /** @brief 在进入可能阻塞的 FFmpeg 调用前设置 deadline。 */
    void beginIoTimeout();
    /** @brief 清除 I/O deadline，避免普通代码被误判为超时。 */
    void endIoTimeout();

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
    std::string input_url_;
    bool rtsp_input_;
    bool io_timeout_active_;
    std::chrono::steady_clock::time_point io_deadline_;
};

#endif
