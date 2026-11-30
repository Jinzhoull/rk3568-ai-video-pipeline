/*
 * 合成接口：各路调用 publish/invalidate，合成线程调用 run，管理器调用 stop。
 */
// 核心模块接口：职责、数据边界与资源约束见对应实现文件和 architecture.md。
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

/** @brief 一路输入在 Mosaic 画布中的目标矩形。 */
struct MosaicTileLayout
{
    size_t stream_index;
    int x;
    int y;
    int width;
    int height;
};

/** @brief 根据有效路数生成的行列数和每路 tile 集合。 */
struct MosaicLayout
{
    size_t rows;
    size_t cols;
    std::vector<MosaicTileLayout> tiles;
};

/**
 * @brief 将多路最新 Overlay 帧动态排版到一张 NV12 画布并统一编码输出。
 *
 * 每路 publish 只覆盖自己的 latest snapshot（最新快照），合成线程按固定 FPS
 * 读取这些快照；慢路不会阻塞快路，也不会积压历史帧。RGA 按原宽高比缩放，
 * 剩余区域保留黑边。全部 tile 最终共用一个 StreamEncoder 和一个 RtmpSink。
 */
class MosaicCompositor
{
public:
    /** @brief 保存画布配置和 stream 名称，创建对应数量的空 snapshot。 */
    MosaicCompositor(
        const MosaicConfig& config,
        const std::vector<std::string>& stream_names);
    /** @brief 停止线程并释放 snapshot、画布、编码器和输出资源。 */
    ~MosaicCompositor();

    /** @brief 计算布局、分配双画布并初始化唯一的 MPP encoder。 */
    bool init();
    /** @brief 以配置 FPS 周期性合成 latest snapshot、编码并推流。 */
    void run();
    /** @brief 设置退出标记；run 在下一轮检查时结束。 */
    void stop();

    /** @brief 深拷贝一路 Overlay 帧到该 stream 的 latest snapshot。 */
    bool publish(size_t stream_index, const VideoFrame& overlay_frame);
    /** @brief 输入重连/结束时使对应快照失效，避免画面长期停在旧帧。 */
    void invalidate(size_t stream_index);

    /** @brief 返回成功输出的 Mosaic 帧数。 */
    int frameCount() const;
    /** @brief 根据首末输出时刻计算实际 Mosaic FPS。 */
    double outputFps() const;
    /** @brief 判断合成线程是否遇到不可恢复错误。 */
    bool failed() const;
    /** @brief 根据流数量和画布大小计算近似方形的动态网格布局。 */
    static MosaicLayout calculateLayout(
        size_t stream_count,
        int canvas_width,
        int canvas_height);

private:
    struct Snapshot;

    /** @brief 申请两个画布 buffer，在合成与硬件读取之间轮换。 */
    bool allocateCanvasBuffers();
    /** @brief 为某一路 snapshot 申请或调整独立 MPP buffer。 */
    bool allocateSnapshotBuffers(Snapshot& snapshot, const VideoFrame& frame);
    /** @brief 清画布、逐路 RGA blit、编码并写出一帧。 */
    bool composeAndOutput();
    /** @brief 打开或按退避时间重连 Mosaic RTMP sink。 */
    bool ensureSinkConnected();
    /** @brief 关闭失败 sink 并安排下一次重试。 */
    void markSinkDisconnected();
    /** @brief 把包含 stride/padding 的整张 NV12 画布清为黑色。 */
    bool clearCanvas(VideoFrame& canvas);
    /** @brief 保持宽高比地将 snapshot 缩放到 tile 中央。 */
    bool blitSnapshot(
        const Snapshot& snapshot,
        const MosaicTileLayout& cell,
        VideoFrame& canvas);
    /** @brief 在 CPU 与硬件交替访问 MppBuffer 时同步 cache。 */
    bool syncBuffer(MppBuffer buffer, uint64_t flags) const;
    /** @brief 释放双画布及其 group。 */
    void releaseCanvasBuffers();
    /** @brief 释放一路 latest snapshot 的独立 buffer。 */
    void releaseSnapshotBuffers(Snapshot& snapshot);
    /** @brief 向下取偶数，满足 NV12 色度采样的坐标/尺寸要求。 */
    static int evenFloor(int value);

    MosaicConfig config_;
    BenchmarkStats benchmark_;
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
