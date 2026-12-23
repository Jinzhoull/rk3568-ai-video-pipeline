/*
 * 多路输出模式将各路画面拼成一张图，只编码和推送一路视频。
 */
#ifndef MOSAIC_COMPOSITOR_H
#define MOSAIC_COMPOSITOR_H

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "common.h"
#include "benchmark_stats.h"
#include "rtmp_sink.h"
#include "stream_encoder.h"

/** @brief 一路画面在合成图中的位置和大小。 */
struct MosaicTileLayout
{
    size_t stream_index;
    int x;
    int y;
    int width;
    int height;
};

/** @brief 合成图的行列数和各路画面的位置。 */
struct MosaicLayout
{
    size_t rows;
    size_t cols;
    std::vector<MosaicTileLayout> tiles;
};

/** @brief 合成线程按设定帧率读取各路最新画面。某一路没有新帧时，沿用它的上一帧。 */
class MosaicCompositor
{
public:
    /** @brief 保存画布参数和输入路数。 */
    MosaicCompositor(const MosaicConfig& config, size_t stream_count);
    /** @brief 释放各路画面、画布和输出资源。 */
    ~MosaicCompositor();

    /** @brief 计算布局，分配两张画布，初始化共用的编码器。 */
    bool init();
    /** @brief 定时拼接各路画面，编码并推流。 */
    void run();
    /** @brief 通知合成线程在下一轮循环前退出。 */
    void stop();

    /** @brief 复制本路已画好检测框的画面，供合成线程读取。 */
    bool publish(size_t stream_index, const VideoFrame& overlay_frame);
    /** @brief 断线或结束时清除该路旧画面，对应区域显示黑色。 */
    void invalidate(size_t stream_index);

    /** @brief 返回成功输出的合成帧数。 */
    int frameCount() const;
    /** @brief 根据首末帧的输出时间计算实际帧率。 */
    double outputFps() const;
    /** @brief 检查合成线程是否遇到无法恢复的错误。 */
    bool failed() const;
    /** @brief 根据输入路数计算网格布局。 */
    static MosaicLayout calculateLayout(
        size_t stream_count,
        int canvas_width,
        int canvas_height);

private:
    struct Snapshot;

    /** @brief 交替使用两张画布，避免覆盖硬件正在读取的图像。 */
    bool allocateCanvasBuffers();
    /** @brief 按本路帧的尺寸和行跨度分配缓冲区。 */
    bool allocateSnapshotBuffers(Snapshot& snapshot, const VideoFrame& frame);
    /** @brief 清空画布，拼接各路画面，再编码输出。 */
    bool composeAndOutput();
    /** @brief 连接推流服务器，失败后按间隔重试。 */
    bool ensureSinkConnected();
    /** @brief 关闭失效连接，安排下次重试。 */
    void markSinkDisconnected();
    /** @brief 把整张 NV12 画布填成黑色，包括对齐填充区。 */
    void clearCanvas(VideoFrame& canvas);
    /** @brief 等比缩放画面，居中放到对应区域。 */
    bool blitSnapshot(
        const Snapshot& snapshot,
        const MosaicTileLayout& cell,
        VideoFrame& canvas);
    /** @brief 在 CPU 和硬件交替访问缓冲区时同步缓存。 */
    void syncBuffer(MppBuffer buffer, uint64_t flags) const;
    /** @brief 释放两张画布及其缓冲区组。 */
    void releaseCanvasBuffers();
    /** @brief 释放本路保存画面的缓冲区。 */
    void releaseSnapshotBuffers(Snapshot& snapshot);
    /** @brief 向下取偶数，满足 NV12 色度采样的坐标/尺寸要求。 */
    static int evenFloor(int value);

    MosaicConfig config_;
    BenchmarkStats benchmark_;
    const size_t stream_count_;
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
    std::chrono::steady_clock::time_point first_output_time_;
    std::chrono::steady_clock::time_point last_output_time_;
    mutable bool sync_warning_printed_;
};

#endif
