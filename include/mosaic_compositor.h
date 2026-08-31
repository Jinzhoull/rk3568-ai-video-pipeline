#ifndef MOSAIC_COMPOSITOR_H
#define MOSAIC_COMPOSITOR_H

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "common.h"
#include "rtmp_sink.h"
#include "stream_encoder.h"

struct MosaicTileLayout
{
    size_t stream_index;
    int x;
    int y;
    int width;
    int height;
};

struct MosaicLayout
{
    size_t rows;
    size_t cols;
    std::vector<MosaicTileLayout> tiles;
};

class MosaicCompositor
{
public:
    MosaicCompositor(
        const MosaicConfig& config,
        const std::vector<std::string>& stream_names);
    ~MosaicCompositor();

    bool init();
    void run();
    void stop();

    bool publish(size_t stream_index, const VideoFrame& overlay_frame);
    void invalidate(size_t stream_index);

    int frameCount() const;
    double outputFps() const;
    bool failed() const;
    static MosaicLayout calculateLayout(
        size_t stream_count,
        int canvas_width,
        int canvas_height);

private:
    struct Snapshot;

    bool allocateCanvasBuffers();
    bool allocateSnapshotBuffers(Snapshot& snapshot, const VideoFrame& frame);
    bool composeAndOutput();
    bool ensureSinkConnected();
    void markSinkDisconnected();
    bool clearCanvas(VideoFrame& canvas);
    bool blitSnapshot(
        const Snapshot& snapshot,
        const MosaicTileLayout& cell,
        VideoFrame& canvas);
    bool syncBuffer(MppBuffer buffer, uint64_t flags) const;
    void releaseCanvasBuffers();
    void releaseSnapshotBuffers(Snapshot& snapshot);
    static int evenFloor(int value);

    MosaicConfig config_;
    std::vector<std::string> stream_names_;
    std::vector<std::unique_ptr<Snapshot>> snapshots_;
    MosaicLayout layout_;
    mutable std::mutex snapshot_mutex_;
    MppBufferGroup canvas_group_;
    MppBuffer canvas_buffers_[2];
    size_t canvas_buffer_size_;
    int active_canvas_index_;
    StreamEncoder encoder_;
    RtmpSink sink_;
    std::vector<uint8_t> codec_header_;
    bool initialized_;
    bool sink_ever_connected_;
    std::chrono::steady_clock::time_point next_sink_retry_time_;
    std::atomic<bool> stop_requested_;
    std::atomic<bool> failed_;
    int frame_count_;
    bool output_timing_started_;
    std::chrono::steady_clock::time_point first_output_time_;
    std::chrono::steady_clock::time_point last_output_time_;
    mutable bool sync_warning_printed_;
};

#endif
