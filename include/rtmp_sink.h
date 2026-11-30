/*
 * 输出接口：持有 FFmpeg 封装上下文和 AVIO，管理写包及网络 I/O 超时。
 */
// 核心模块接口：职责、数据边界与资源约束见对应实现文件和 architecture.md。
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

/**
 * @brief 使用 FFmpeg 把 H.264 packet 封装为 FLV，并写入 RTMP 或本地文件。
 *
 * 本类不重新编码，只负责 mux 和网络 I/O。网络写操作设置 deadline 并通过
 * interrupt callback 中断永久阻塞；失败后 StreamPipeline 关闭 sink，稍后重连，
 * 成功重连时再让 StreamEncoder 发送 SPS/PPS 与 IDR 恢复播放器。
 */
class RtmpSink
{
public:
    /** @brief 构造关闭状态的输出端。 */
    RtmpSink();
    /** @brief 写 trailer 并释放 FFmpeg 输出 context。 */
    ~RtmpSink();

    /** @brief 创建 FLV 输出、设置 H.264 参数并连接目标 URL。 */
    bool open(
        const std::string& output_url,
        int width,
        int height,
        int fps,
        const std::vector<uint8_t>& codec_header);
    /** @brief 重新标定时间戳后写入一帧 H.264 packet。 */
    bool write(const EncodedPacket& packet);
    /** @brief 尽可能写 trailer，然后关闭 AVIO 和 format context。 */
    void close();
    /** @brief 判断输出 context、video stream 和 header 是否均已就绪。 */
    bool isOpen() const;

private:
    /** @brief FFmpeg 阻塞 I/O 中断回调，到达 deadline 时要求调用尽快返回。 */
    static int interruptCallback(void* opaque);
    /** @brief 检查本次 open/write 是否已经超时。 */
    bool shouldInterrupt() const;
    /** @brief 启动一次网络 I/O 超时窗口。 */
    void beginIoTimeout();
    /** @brief 结束超时窗口。 */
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
