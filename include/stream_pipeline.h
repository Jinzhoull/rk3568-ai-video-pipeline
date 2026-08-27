#ifndef STREAM_PIPELINE_H
#define STREAM_PIPELINE_H

#include <atomic>
#include <memory>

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
    size_t droppedFrameCount() const;
    size_t maximumQueueDepth() const;
    size_t directRgaFrameCount() const;
    size_t copiedRgaFrameCount() const;

private:
    void decodeLoop();
    bool queueDecodedFrames(int timeout_ms);
    bool processFrame(const VideoFrame& frame);
    bool initializeOutput(const VideoFrame& frame);
    void printDetections(
        const std::vector<Detection>& detections,
        int64_t source_pts) const;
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
    int64_t last_output_pts_;
    bool output_initialized_;
    std::atomic<bool> stop_requested_;
    std::atomic<bool> decode_failed_;
    std::unique_ptr<BoundedQueue<ManagedVideoFrame>> frame_queue_;
    BoundedQueueStats queue_stats_;
};

#endif
