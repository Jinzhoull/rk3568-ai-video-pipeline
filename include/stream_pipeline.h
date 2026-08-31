#ifndef STREAM_PIPELINE_H
#define STREAM_PIPELINE_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>

#include "bounded_queue.h"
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

class StreamPipeline
{
public:
    StreamPipeline();

    bool run(
        const PipelineConfig& config,
        MosaicCompositor* mosaic_compositor = nullptr,
        size_t mosaic_stream_index = 0);
    int frameCount() const;
    int decodedFrameCount() const;
    int inferenceFrameCount() const;
    size_t droppedFrameCount() const;
    size_t maximumQueueDepth() const;
    size_t inferenceDroppedFrameCount() const;
    size_t inferenceMaximumQueueDepth() const;
    size_t directRgaFrameCount() const;
    size_t copiedRgaFrameCount() const;
    double videoOutputFps() const;
    double inferenceFps() const;

private:
    struct DetectionSnapshot
    {
        std::vector<Detection> detections;
        int64_t source_pts;
        int frame_width;
        int frame_height;
        bool valid;
    };

    void decodeLoop();
    void inferenceLoop();
    bool queueDecodedFrames(int timeout_ms);
    bool queueCameraFrame(int timeout_ms);
    bool reconnectRtspInput();
    void beginInputReconnect();
    void endInputReconnect();
    bool beginFrameConsumer();
    void endFrameConsumer();
    bool processVideoFrame(const VideoFrame& frame);
    bool initializeOutput(const VideoFrame& frame);
    bool ensureSinkConnected();
    void markSinkDisconnected();
    void paceRealtimeOutput();
    std::vector<Detection> latestDetectionsForFrame(
        const VideoFrame& frame,
        int64_t& detection_pts) const;
    static double calculateFps(
        int frame_count,
        bool timing_started,
        const std::chrono::steady_clock::time_point& first_time,
        const std::chrono::steady_clock::time_point& last_time);
    void printDetections(
        const std::vector<Detection>& detections,
        int64_t source_pts,
        int inference_index) const;
    const char* name() const;

    PipelineConfig config_;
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
    int frame_count_;
    int decoded_frame_count_;
    int inference_frame_count_;
    size_t inference_detection_count_;
    int64_t last_output_pts_;
    bool output_initialized_;
    bool output_pacing_started_;
    int output_width_;
    int output_height_;
    int output_hor_stride_;
    int output_ver_stride_;
    int output_fps_;
    std::vector<uint8_t> codec_header_;
    bool sink_ever_connected_;
    std::chrono::steady_clock::time_point next_sink_retry_time_;
    size_t rtsp_reconnect_attempt_count_;
    size_t rtsp_reconnect_success_count_;
    size_t rtmp_reconnect_attempt_count_;
    size_t rtmp_reconnect_success_count_;
    std::atomic<bool> stop_requested_;
    std::atomic<bool> decode_failed_;
    std::atomic<bool> inference_failed_;
    std::atomic<uint64_t> input_generation_;
    std::mutex reconnect_mutex_;
    std::condition_variable reconnect_condition_;
    bool input_reconnecting_;
    size_t active_frame_consumers_;
    std::unique_ptr<BoundedQueue<ManagedVideoFrame>> frame_queue_;
    std::unique_ptr<BoundedQueue<ManagedVideoFrame>> inference_queue_;
    BoundedQueueStats queue_stats_;
    BoundedQueueStats inference_queue_stats_;
    mutable std::mutex detection_mutex_;
    DetectionSnapshot latest_detection_;
    bool video_timing_started_;
    bool inference_timing_started_;
    std::chrono::steady_clock::time_point first_video_output_time_;
    std::chrono::steady_clock::time_point last_video_output_time_;
    std::chrono::steady_clock::time_point last_paced_output_time_;
    std::chrono::steady_clock::time_point first_inference_time_;
    std::chrono::steady_clock::time_point last_inference_time_;
    LatencyStats ai_pipeline_stats_;
};

#endif
