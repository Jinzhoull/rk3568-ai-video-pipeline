/*
 * 每个实例处理一路视频，负责取帧、检测和输出。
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
 * @brief 视频和 AI 分开处理，共用同一帧图像。
 * 视频线程按输入节奏输出，使用最近一次检测结果。
 * AI 队列只留一帧，推理忙时，新帧会替换还在等待的旧帧。
 */
class StreamPipeline
{
public:
    /** @brief 启动本路处理，等取帧和推理线程结束后返回。 */
    bool run(
        const PipelineConfig& config,
        MosaicCompositor* mosaic_compositor = nullptr,
        size_t mosaic_stream_index = 0);
    /** @brief 返回已输出或已交给合成线程的帧数。 */
    int frameCount() const;
    /** @brief 返回解码器或摄像头产生的帧数。 */
    int decodedFrameCount() const;
    /** @brief 返回完成 RKNN 推理的帧数。 */
    int inferenceFrameCount() const;
    /** @brief 返回视频队列满时丢弃的旧帧数。 */
    size_t droppedFrameCount() const;
    /** @brief 返回视频队列中同时等待的最大帧数。 */
    size_t maximumQueueDepth() const;
    /** @brief 返回 AI Queue 被新帧覆盖的旧帧数。 */
    size_t inferenceDroppedFrameCount() const;
    /** @brief 返回 AI Queue 历史最大深度（设计上不超过 1）。 */
    size_t inferenceMaximumQueueDepth() const;
    /** @brief 返回 RGA 直接读取 MPP DMA buffer 的帧数。 */
    size_t directRgaFrameCount() const;
    /** @brief 返回 RGA 无法直接读取、需要先复制的帧数。 */
    size_t copiedRgaFrameCount() const;
    /** @brief 返回实际视频输出帧率。 */
    double videoOutputFps() const;
    /** @brief 返回每秒完成的推理次数。 */
    double inferenceFps() const;

private:
    /**
     * @brief 保存本路最近一次检测结果。
     * 检测框、原图尺寸和时间戳一起读写，避免把不同帧的数据混在一起。
     */
    struct DetectionSnapshot
    {
        std::vector<Detection> detections;
        int64_t source_pts = -1;
        int frame_width = 0;
        int frame_height = 0;
        bool valid = false;
    };

    /** @brief 把采集或解码得到的 NV12 帧送入视频队列和 AI 队列。 */
    void decodeLoop();
    /** @brief 用 RGA 预处理图像，再用 RKNN 推理并更新检测结果。 */
    void inferenceLoop();
    /** @brief 取出已解码的帧，为两个队列分别保留一份缓冲区引用。 */
    bool queueDecodedFrames(int timeout_ms);
    /** @brief 从摄像头取一帧，交给视频线程和 AI 线程。 */
    bool queueCameraFrame(int timeout_ms);
    /** @brief 定时重试 RTSP 连接，连上后重建解码器。 */
    bool reconnectRtspInput();
    /** @brief 暂停取用新帧，等正在处理的旧帧释放后清空检测结果。 */
    void beginInputReconnect();
    /** @brief 允许视频和 AI 线程继续处理新帧。 */
    void endInputReconnect();
    /** @brief 登记正在使用帧的线程，重连期间拒绝处理旧帧。 */
    bool beginFrameConsumer();
    /** @brief 最后一个线程用完帧后，通知重连线程可以重建解码器。 */
    void endFrameConsumer();
    /** @brief 画好检测框后，直接编码或交给合成线程。 */
    bool processVideoFrame(const VideoFrame& frame);
    /** @brief 连接输出端、编码并写出，写入成功才计帧。 */
    bool encodeAndWrite(const VideoFrame& frame, int64_t detection_pts);
    /** @brief 统计本路实际输出或提交给合成线程的帧数和帧率。 */
    void recordVideoOutput(int64_t detection_pts);
    /** @brief 按首帧尺寸和输入帧率初始化编码器，读取 SPS/PPS。 */
    bool initializeOutput(const VideoFrame& frame);
    /** @brief 检查推流连接，断开后按间隔重试。 */
    bool ensureSinkConnected();
    /** @brief 关闭失效的推流连接，设置下次重试时间。 */
    void markSinkDisconnected();
    /** @brief 按真实输入 FPS 节拍输出，防止文件输入被瞬间推完。 */
    void paceRealtimeOutput();
    /** @brief 取出与当前帧尺寸和时间戳匹配的检测结果。 */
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
