#ifndef STREAM_PIPELINE_H
#define STREAM_PIPELINE_H

#include <atomic>
#include <chrono>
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

class StreamPipeline
{
public:
    StreamPipeline();

    bool run(const PipelineConfig& config);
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
    struct InferenceQueueFrame
    {
        InferenceQueueFrame();
        explicit InferenceQueueFrame(const VideoFrame& frame);

        ManagedVideoFrame managed_frame;
        std::chrono::steady_clock::time_point queued_at;
    };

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
    bool processVideoFrame(const VideoFrame& frame);
    bool initializeOutput(const VideoFrame& frame);
    void paceRealtimeOutput();
    void printAiCadenceStats() const;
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
    VideoSource source_;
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
    std::atomic<bool> stop_requested_;
    std::atomic<bool> decode_failed_;
    std::atomic<bool> inference_failed_;
    std::unique_ptr<BoundedQueue<ManagedVideoFrame>> frame_queue_;
    std::unique_ptr<BoundedQueue<InferenceQueueFrame>> inference_queue_;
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
    LatencyStats ai_queue_push_interval_stats_;
    LatencyStats inference_queue_wait_stats_;
    LatencyStats inference_queue_residence_stats_;
    LatencyStats inference_start_interval_stats_;
    LatencyStats inference_completion_to_start_stats_;
    LatencyStats inference_completion_to_wait_stats_;
    bool ai_queue_push_timing_started_;
    bool inference_start_timing_started_;
    bool inference_completion_timing_started_;
    std::chrono::steady_clock::time_point last_ai_queue_push_time_;
    std::chrono::steady_clock::time_point last_inference_start_time_;
    std::chrono::steady_clock::time_point last_inference_completion_time_;
    size_t ai_queue_push_interval_under_50ms_;
    size_t ai_queue_push_interval_50_to_150ms_;
    size_t ai_queue_push_interval_at_least_150ms_;
};

#endif
