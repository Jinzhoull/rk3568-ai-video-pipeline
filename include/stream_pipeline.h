/*
 * 单路控制接口：持有输入、解码、AI、Overlay 和输出模块及两条帧队列。
 */
#ifndef STREAM_PIPELINE_H
#define STREAM_PIPELINE_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>

#include "bounded_queue.h"
#include "benchmark_stats.h"
#include "common.h"
#include "rga_processor.h"
#include "rknn_detector.h"
#include "rtmp_sink.h"
#include "stream_encoder.h"
#include "video_overlay.h"
#include "video_decoder.h"
#include "video_source.h"
#include "camera_video_source.h"

class MosaicCompositor;

/**
 * @brief 一路视频从输入到 AI Overlay、编码和输出的完整运行单元。
 *
 * MP4/RTSP 通过 FFmpeg+MPP 得到 NV12，Camera 直接产生 NV12；两种来源从
 * ManagedVideoFrame 开始汇合。解码/采集线程把同一底层 buffer 的两个引用分别
 * 送入 Video Queue 与容量固定为 1 的 AI Queue。视频线程维持输入帧率，AI 线程
 * 以自身速度更新 latest Detection snapshot，因此慢推理不会阻塞编码推流。
 */
class StreamPipeline
{
public:
    /** @brief 每个 worker 创建一个独立实例，运行一次并等待本路结束。 */
    bool run(
        const PipelineConfig& config,
        MosaicCompositor* mosaic_compositor = nullptr,
        size_t mosaic_stream_index = 0);
    /** @brief 返回成功编码/发布的视频帧数。 */
    int frameCount() const;
    /** @brief 返回解码器或摄像头产生的帧数。 */
    int decodedFrameCount() const;
    /** @brief 返回完成 RKNN 推理的帧数。 */
    int inferenceFrameCount() const;
    /** @brief 返回 Video Queue 因 drop-oldest 丢弃的帧数。 */
    size_t droppedFrameCount() const;
    /** @brief 返回 Video Queue 历史最大深度。 */
    size_t maximumQueueDepth() const;
    /** @brief 返回 AI Queue 被新帧覆盖的旧帧数。 */
    size_t inferenceDroppedFrameCount() const;
    /** @brief 返回 AI Queue 历史最大深度（设计上不超过 1）。 */
    size_t inferenceMaximumQueueDepth() const;
    /** @brief 返回 RGA 直接读取 MPP DMA buffer 的帧数。 */
    size_t directRgaFrameCount() const;
    /** @brief 返回 RGA fallback copy 的帧数。 */
    size_t copiedRgaFrameCount() const;
    /** @brief 返回真实视频输出 FPS，而非配置中伪造的名义值。 */
    double videoOutputFps() const;
    /** @brief 返回真实 AI 完成 FPS。 */
    double inferenceFps() const;

private:
    /**
     * @brief AI 线程发布、Video 线程读取的最新检测快照。
     *
     * snapshot 只保留最新结果，不建立历史队列。mutex 保证 vector 和元数据原子
     * 更新；PTS 与帧尺寸用于拒绝网络重连前或其他分辨率的过期检测结果。
     */
    struct DetectionSnapshot
    {
        std::vector<Detection> detections;
        int64_t source_pts = -1;
        int frame_width = 0;
        int frame_height = 0;
        bool valid = false;
    };

    /** @brief 生产线程：从 Camera 或 FFmpeg+MPP 连续取得 NV12 帧并送入双队列。 */
    void decodeLoop();
    /** @brief AI 消费线程：RGA 前处理、RKNN 推理并更新 Detection snapshot。 */
    void inferenceLoop();
    /** @brief 从 MPP 排出可用帧并各自创建 Video/AI 的 ManagedVideoFrame 引用。 */
    bool queueDecodedFrames(int timeout_ms);
    /** @brief 从 V4L2 取一帧并送入 Video/AI 队列。 */
    bool queueCameraFrame(int timeout_ms);
    /** @brief RTSP 断线后按退避策略重开 FFmpeg source 并重建 MPP decoder。 */
    bool reconnectRtspInput();
    /** @brief 进入重连屏障，等待当前帧消费者退出并清理旧代数据。 */
    void beginInputReconnect();
    /** @brief 退出重连屏障，允许消费者处理新帧。 */
    void endInputReconnect();
    /** @brief 消费帧前进入 generation 屏障，避免 decoder reset 与读取并发。 */
    bool beginFrameConsumer();
    /** @brief 消费结束后递减活动计数并通知重连线程。 */
    void endFrameConsumer();
    /** @brief 获取当前 Detection snapshot、Overlay，然后编码或发布给 Mosaic。 */
    bool processVideoFrame(const VideoFrame& frame);
    /** @brief 独立输出路径：重连、编码并写入 sink，成功写入后才计帧。 */
    bool encodeAndWrite(const VideoFrame& frame, int64_t detection_pts);
    /** @brief 统计成功发布的快照或成功写出的编码帧。 */
    void recordVideoOutput(int64_t detection_pts);
    /** @brief 根据首个实际帧尺寸/FPS 初始化 encoder 和 header。 */
    bool initializeOutput(const VideoFrame& frame);
    /** @brief 确保独立 RTMP sink 可写；失败时按时间退避重连。 */
    bool ensureSinkConnected();
    /** @brief 标记 RTMP 断线、关闭旧 context 并安排重试。 */
    void markSinkDisconnected();
    /** @brief 按真实输入 FPS 节拍输出，防止文件输入被瞬间推完。 */
    void paceRealtimeOutput();
    /** @brief 在线程锁保护下复制与当前 frame 尺寸/时序相容的最新检测。 */
    std::vector<Detection> latestDetectionsForFrame(
        const VideoFrame& frame,
        int64_t& detection_pts) const;
    /** @brief 用首末事件时间计算完成速率；少于两帧时返回 0。 */
    static double calculateFps(
        int frame_count,
        const std::chrono::steady_clock::time_point& first_time,
        const std::chrono::steady_clock::time_point& last_time);
    /** @brief 以受控频率打印检测结果，供板端功能确认。 */
    void printDetections(
        const std::vector<Detection>& detections,
        int64_t source_pts,
        int inference_index) const;
    /** @brief 返回配置名称的 C 字符串，统一日志前缀。 */
    const char* name() const;

    PipelineConfig config_;
    mutable BenchmarkStats benchmark_;
    MosaicCompositor* mosaic_compositor_;
    size_t mosaic_stream_index_;
    VideoSource source_;
    CameraVideoSource camera_source_;
    VideoDecoder decoder_;
    RgaProcessor rga_processor_;
    RKNNDetector detector_;
    VideoOverlay overlay_;
    StreamEncoder encoder_;
    RtmpSink sink_;
    int frame_count_ = 0;
    int decoded_frame_count_ = 0;
    int inference_frame_count_ = 0;
    size_t inference_detection_count_ = 0;

    int64_t last_output_pts_ = -1;
    bool output_initialized_ = false;
    bool output_pacing_started_ = false;
    int output_width_ = 0;
    int output_height_ = 0;
    int output_fps_ = 0;
    std::vector<uint8_t> codec_header_;
    bool sink_ever_connected_ = false;
    std::chrono::steady_clock::time_point next_sink_retry_time_;
    size_t rtsp_reconnect_attempt_count_ = 0;
    size_t rtsp_reconnect_success_count_ = 0;
    size_t rtmp_reconnect_attempt_count_ = 0;
    size_t rtmp_reconnect_success_count_ = 0;

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> decode_failed_{false};
    std::atomic<bool> inference_failed_{false};
    std::atomic<uint64_t> input_generation_{0};
    std::mutex reconnect_mutex_;
    std::condition_variable reconnect_condition_;
    bool input_reconnecting_ = false;
    size_t active_frame_consumers_ = 0;

    std::unique_ptr<BoundedQueue<ManagedVideoFrame>> frame_queue_;
    std::unique_ptr<BoundedQueue<ManagedVideoFrame>> inference_queue_;
    BoundedQueueStats queue_stats_{};
    BoundedQueueStats inference_queue_stats_{};
    mutable std::mutex detection_mutex_;
    DetectionSnapshot latest_detection_;

    std::chrono::steady_clock::time_point first_video_output_time_;
    std::chrono::steady_clock::time_point last_video_output_time_;
    std::chrono::steady_clock::time_point last_paced_output_time_;
    std::chrono::steady_clock::time_point first_inference_time_;
    std::chrono::steady_clock::time_point last_inference_time_;
    LatencyStats ai_pipeline_stats_;
};

#endif
