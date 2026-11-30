/*
 * 多路画面合成：每路维护两块快照 buffer，publish 写后槽并切换前槽。
 * 合成线程按固定节拍读取前槽、缩放到画布，再完成一次编码和推流。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
// 教学重点：每路只保留最新快照，动态布局由 RGA 合成到单 Encoder 输出。
#include "mosaic_compositor.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sys/ioctl.h>
#include <thread>

#include <linux/dma-buf.h>

#include "im2d.h"

namespace
{
const int kReconnectDelayMs = 1000;

/** @brief 判断 Mosaic 输出是否为可在运行中自动重试的 RTMP URL。 */
bool isRetryableRtmpOutput(const std::string& output_url)
{
    return output_url.compare(0, 7, "rtmp://") == 0;
}
}

struct MosaicCompositor::Snapshot
{
    /**
     * @brief 构造一路尚无画面的双 buffer 快照。
     *
     * publish 写 back buffer 后切换 front_index；合成线程只读取 front buffer，
     * 避免 RGA 正在复制新帧时读到半更新内容。实际互斥仍由 snapshot_mutex_ 保证。
     */
    Snapshot()
        : group(nullptr),
          buffer_size(0),
          width(0),
          height(0),
          hor_stride(0),
          ver_stride(0),
          front_index(0),
          valid(false)
    {
        buffers[0] = nullptr;
        buffers[1] = nullptr;
    }

    MppBufferGroup group;
    MppBuffer buffers[2];
    size_t buffer_size;
    int width;
    int height;
    int hor_stride;
    int ver_stride;
    int front_index;
    bool valid;
    uint64_t generation = 0;
    uint64_t last_composed_generation = 0;
};

/**
 * @brief 保存 Mosaic 配置和流名称，建立可安全析构的空资源状态。
 * @param config 共享输出、画布尺寸和 FPS。
 * @param stream_names 每个 snapshot/index 对应的流名称。
 */
MosaicCompositor::MosaicCompositor(
    const MosaicConfig& config,
    const std::vector<std::string>& stream_names)
    : config_(config),
      stream_names_(stream_names),
      canvas_group_(nullptr),
      canvas_buffer_size_(0),
      active_canvas_index_(0),
      initialized_(false),
      sink_ever_connected_(false),
      stop_requested_(false),
      failed_(false),
      frame_count_(0),
      output_timing_started_(false),
      sync_warning_printed_(false)
{
    canvas_buffers_[0] = nullptr;
    canvas_buffers_[1] = nullptr;
}

/**
 * @brief 请求停止并释放 sink、双画布和每路 snapshot buffer。
 *
 * PipelineManager 会先 join run 线程再让本对象析构；这里的 stop 是额外防护，
 * 不负责 join 外部线程。
 */
MosaicCompositor::~MosaicCompositor()
{
    stop();
    sink_.close();
    releaseCanvasBuffers();
    for(const std::unique_ptr<Snapshot>& snapshot : snapshots_)
        releaseSnapshotBuffers(*snapshot);
}

/**
 * @brief 校验配置、创建每路 latest snapshot、计算布局并初始化单 Encoder。
 *
 * 数据流在此建立为：多路 StreamPipeline::publish → snapshots_ → run 定时合成 →
 * 一个 MPP StreamEncoder → 一个 RtmpSink。画布宽高要求偶数以满足 NV12 2x2
 * 色度采样。snapshot buffer 延迟到各路首帧才按真实 stride 分配。
 *
 * @return 全部静态资源和 H.264 SPS/PPS 准备完成时为 true。
 */
bool MosaicCompositor::init()
{
    benchmark_.start("mosaic");
    if(!config_.enabled || config_.output_url.empty() || config_.width <= 0 ||
       config_.height <= 0 || config_.fps <= 0 ||
       (config_.width & 1) || (config_.height & 1) || stream_names_.empty())
    {
        printf("MosaicCompositor received an invalid mosaic configuration\n");
        return false;
    }

    snapshots_.clear();
    snapshots_.reserve(stream_names_.size());
    for(size_t index = 0; index < stream_names_.size(); ++index)
        snapshots_.emplace_back(new Snapshot());

    layout_ = calculateLayout(
        stream_names_.size(), config_.width, config_.height);
    if(layout_.tiles.size() != stream_names_.size() || layout_.rows == 0 ||
       layout_.cols == 0)
    {
        printf("MosaicCompositor failed to calculate a layout\n");
        return false;
    }

    if(!allocateCanvasBuffers())
        return false;

    if(!encoder_.init(
        config_.width,
        config_.height,
        config_.width,
        config_.height,
        config_.fps))
    {
        return false;
    }

    if(!encoder_.getHeader(codec_header_))
        return false;

    stop_requested_ = false;
    failed_ = false;
    frame_count_ = 0;
    output_timing_started_ = false;
    sink_ever_connected_ = false;
    next_sink_retry_time_ = std::chrono::steady_clock::now();
    initialized_ = true;

    printf(
        "MosaicCompositor initialized: streams=%zu layout=%zux%zu "
        "canvas=%dx%d@%d output=%s\n",
        stream_names_.size(),
        layout_.cols,
        layout_.rows,
        config_.width,
        config_.height,
        config_.fps,
        config_.output_url.c_str());
    return true;
}

/**
 * @brief Mosaic 专用输出线程，以配置 FPS 周期性生成合成帧。
 *
 * 每个 tick 读取当时的 latest snapshots；输入未更新时可复用上一快照，输入快
 * 于输出时中间历史帧自然被覆盖，不形成队列。sleep_until 维持稳定节拍；若
 * 某轮处理超时，则把下次 tick 重置为当前时间，避免追赶并突发输出多帧。
 */
void MosaicCompositor::run()
{
    if(!initialized_)
    {
        failed_ = true;
        return;
    }

    const std::chrono::microseconds interval(
        1000000LL / config_.fps);
    std::chrono::steady_clock::time_point next_tick =
        std::chrono::steady_clock::now();

    while(!stop_requested_)
    {
        if(!composeAndOutput())
        {
            failed_ = true;
            break;
        }

        next_tick += interval;
        const std::chrono::steady_clock::time_point now =
            std::chrono::steady_clock::now();
        if(next_tick > now)
        {
            std::this_thread::sleep_until(next_tick);
        }
        else
        {
            next_tick = now;
        }
    }

    sink_.close();
    benchmark_.dump();
    printf(
        "MosaicCompositor stopped: output_frames=%d output_fps=%.3f\n",
        frame_count_, outputFps());
}

/** @brief 原子设置退出标记，run() 会在下一轮循环边界结束。 */
void MosaicCompositor::stop()
{
    stop_requested_ = true;
}

/**
 * @brief 将一路最新 Overlay 帧复制进其 snapshot 的 back buffer 并原子切换。
 *
 * @param stream_index PipelineManager 分配的稳定流索引。
 * @param overlay_frame StreamPipeline 已完成框/文字的 NV12 帧。
 * @return index、帧和 RGA copy 都有效时为 true。
 *
 * 不能只保存 overlay_frame 的裸 MppBuffer：它属于 Pipeline 的临时帧，下一次
 * 解码/Overlay 后可能被复用或释放。这里用 RGA imcopy 深拷贝到 compositor 自有
 * DMA buffer，因此 Pipeline 与合成线程的生命周期完全解耦。
 */
bool MosaicCompositor::publish(
    size_t stream_index,
    const VideoFrame& overlay_frame)
{
    if(!initialized_ || stream_index >= snapshots_.size() ||
       !overlay_frame.buffer || overlay_frame.width <= 0 ||
       overlay_frame.height <= 0 || overlay_frame.hor_stride < overlay_frame.width ||
       overlay_frame.ver_stride < overlay_frame.height)
    {
        return false;
    }

    // 同一把锁覆盖 buffer 分配、RGA copy 和 front 切换，compose 不会观察到
    // 尺寸元数据与像素来自不同帧的中间状态。
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    Snapshot& snapshot = *snapshots_[stream_index];
    if(!allocateSnapshotBuffers(snapshot, overlay_frame))
        return false;

    const int source_fd = mpp_buffer_get_fd(overlay_frame.buffer);
    // 当前前槽供合成读取，这次把输入图像复制到另一个槽。
    const int target_index = 1 - snapshot.front_index;
    const int target_fd = mpp_buffer_get_fd(snapshot.buffers[target_index]);
    if(source_fd < 0 || target_fd < 0)
    {
        printf("Mosaic snapshot requires DMA-backed source and destination buffers\n");
        return false;
    }

    rga_buffer_t source = wrapbuffer_fd(
        source_fd,
        overlay_frame.width,
        overlay_frame.height,
        RK_FORMAT_YCbCr_420_SP,
        overlay_frame.hor_stride,
        overlay_frame.ver_stride);
    rga_buffer_t target = wrapbuffer_fd(
        target_fd,
        overlay_frame.width,
        overlay_frame.height,
        RK_FORMAT_YCbCr_420_SP,
        snapshot.hor_stride,
        snapshot.ver_stride);
    const IM_STATUS status = imcopy(source, target);
    if(status != IM_STATUS_SUCCESS)
    {
        printf("Mosaic snapshot RGA copy failed: %s\n", imStrError(status));
        return false;
    }

    // RGA 拷贝完成后，将新槽标为前槽，并增加这一路的画面代次。
    snapshot.front_index = target_index;
    snapshot.valid = true;
    ++snapshot.generation;
    return true;
}

/**
 * @brief 把指定流的 latest snapshot 标为无效。
 *
 * RTSP reconnect 时旧快照属于断线前内容；立即失效后对应 tile 保持黑色，直到
 * 新连接发布新帧，避免用户误以为冻结画面仍是实时输入。
 */
void MosaicCompositor::invalidate(size_t stream_index)
{
    if(stream_index >= snapshots_.size())
        return;

    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    snapshots_[stream_index]->valid = false;
}

/** @brief 返回成功写入 sink 的 Mosaic 帧数。 */
int MosaicCompositor::frameCount() const
{
    return frame_count_;
}

/** @brief 根据首末成功输出的 steady_clock 时刻计算真实 Mosaic FPS。 */
double MosaicCompositor::outputFps() const
{
    if(!output_timing_started_ || frame_count_ < 2)
        return 0.0;

    const double seconds = std::chrono::duration_cast<std::chrono::microseconds>(
        last_output_time_ - first_output_time_).count() / 1000000.0;
    return seconds > 0.0 ? (frame_count_ - 1) / seconds : 0.0;
}

/** @brief 返回 run 线程是否遇到不可恢复的合成/编码错误。 */
bool MosaicCompositor::failed() const
{
    return failed_;
}

/**
 * @brief 为任意流数量计算接近正方形的动态网格。
 * @param stream_count 输入路数。
 * @param canvas_width/canvas_height NV12 画布有效尺寸。
 * @return 行列数及每路固定 index 的 tile；无效输入返回空布局。
 *
 * cols=ceil(sqrt(N))，rows=ceil(N/cols)。边界按比例而非简单整数 cell 大小计算，
 * 可吸收除法余数；坐标向下取偶数，最后一行/列再贴齐画布边缘。
 */
MosaicLayout MosaicCompositor::calculateLayout(
    size_t stream_count,
    int canvas_width,
    int canvas_height)
{
    MosaicLayout layout = {};
    if(stream_count == 0 || canvas_width <= 0 || canvas_height <= 0)
        return layout;

    layout.cols = static_cast<size_t>(std::ceil(std::sqrt(
        static_cast<double>(stream_count))));
    layout.rows = (stream_count + layout.cols - 1) / layout.cols;
    layout.tiles.reserve(stream_count);

    for(size_t index = 0; index < stream_count; ++index)
    {
        const size_t row = index / layout.cols;
        const size_t col = index % layout.cols;
        const int left = evenFloor(static_cast<int>(
            col * static_cast<size_t>(canvas_width) / layout.cols));
        const int top = evenFloor(static_cast<int>(
            row * static_cast<size_t>(canvas_height) / layout.rows));
        int right = evenFloor(static_cast<int>(
            (col + 1) * static_cast<size_t>(canvas_width) / layout.cols));
        int bottom = evenFloor(static_cast<int>(
            (row + 1) * static_cast<size_t>(canvas_height) / layout.rows));
        if(col + 1 == layout.cols)
            right = canvas_width;
        if(row + 1 == layout.rows)
            bottom = canvas_height;

        MosaicTileLayout tile = {};
        tile.stream_index = index;
        tile.x = left;
        tile.y = top;
        tile.width = std::max(0, right - left);
        tile.height = std::max(0, bottom - top);
        layout.tiles.push_back(tile);
    }

    return layout;
}

/**
 * @brief 申请两张完整 NV12 Mosaic 画布。
 *
 * 双 buffer 使当前画布交给 MPP Encoder 时，下一 tick 可选择另一张画布重新合成。
 * 画布 stride 等于配置宽高，大小为 width*height*3/2；优先 DMA32，回退 ION。
 */
bool MosaicCompositor::allocateCanvasBuffers()
{
    releaseCanvasBuffers();

    canvas_buffer_size_ = static_cast<size_t>(config_.width) *
                          config_.height * 3 / 2;
    MppBufferType dma32_type = static_cast<MppBufferType>(
        MPP_BUFFER_TYPE_DMA_HEAP | MPP_BUFFER_FLAGS_DMA32);
    MPP_RET ret = mpp_buffer_group_get_internal(&canvas_group_, dma32_type);
    if(ret != MPP_OK)
    {
        printf(
            "Mosaic canvas DMA32 group unavailable, falling back to ION: %d\n",
            ret);
        ret = mpp_buffer_group_get_internal(&canvas_group_, MPP_BUFFER_TYPE_ION);
    }
    if(ret != MPP_OK)
    {
        printf("Mosaic canvas buffer group failed: %d\n", ret);
        releaseCanvasBuffers();
        return false;
    }

    for(size_t index = 0; index < 2; ++index)
    {
        ret = mpp_buffer_get(
            canvas_group_, &canvas_buffers_[index], canvas_buffer_size_);
        if(ret != MPP_OK || !canvas_buffers_[index])
        {
            printf("Mosaic canvas buffer allocation failed: %d\n", ret);
            releaseCanvasBuffers();
            return false;
        }
    }

    return true;
}

/**
 * @brief 按某路实际 width/height/stride 申请或复用双 snapshot buffer。
 * @param snapshot 该 stream 独占的资源。
 * @param frame 当前发布帧，仅用于尺寸和 buffer 大小。
 * @return 两块 DMA buffer 就绪时为 true。
 *
 * 分辨率或 stride 变化时必须整体重建，否则 RGA 会按旧布局读写。新 buffer 初始
 * valid=false，只有 publish 完成一次 RGA copy 后才允许合成线程读取。
 */
bool MosaicCompositor::allocateSnapshotBuffers(
    Snapshot& snapshot,
    const VideoFrame& frame)
{
    const size_t required_size = static_cast<size_t>(frame.hor_stride) *
                                 frame.ver_stride * 3 / 2;
    if(snapshot.group && snapshot.buffer_size >= required_size &&
       snapshot.width == frame.width && snapshot.height == frame.height &&
       snapshot.hor_stride == frame.hor_stride &&
       snapshot.ver_stride == frame.ver_stride)
    {
        return true;
    }

    releaseSnapshotBuffers(snapshot);

    MppBufferType dma32_type = static_cast<MppBufferType>(
        MPP_BUFFER_TYPE_DMA_HEAP | MPP_BUFFER_FLAGS_DMA32);
    MPP_RET ret = mpp_buffer_group_get_internal(&snapshot.group, dma32_type);
    if(ret != MPP_OK)
    {
        printf(
            "Mosaic snapshot DMA32 group unavailable, falling back to ION: %d\n",
            ret);
        ret = mpp_buffer_group_get_internal(
            &snapshot.group, MPP_BUFFER_TYPE_ION);
    }
    if(ret != MPP_OK)
    {
        printf("Mosaic snapshot buffer group failed: %d\n", ret);
        releaseSnapshotBuffers(snapshot);
        return false;
    }

    for(size_t index = 0; index < 2; ++index)
    {
        ret = mpp_buffer_get(snapshot.group, &snapshot.buffers[index], required_size);
        if(ret != MPP_OK || !snapshot.buffers[index])
        {
            printf("Mosaic snapshot buffer allocation failed: %d\n", ret);
            releaseSnapshotBuffers(snapshot);
            return false;
        }
    }

    snapshot.buffer_size = required_size;
    snapshot.width = frame.width;
    snapshot.height = frame.height;
    snapshot.hor_stride = frame.hor_stride;
    snapshot.ver_stride = frame.ver_stride;
    snapshot.front_index = 0;
    snapshot.valid = false;
    return true;
}

/**
 * @brief 生成一个 Mosaic tick：清黑、合成快照、编码并写出。
 *
 * snapshot mutex 只覆盖读取 latest 像素与 RGA blit；网络连接、MPP 编码和 RTMP
 * 写入均在锁外，避免慢网络阻塞各 StreamPipeline 的 publish。RTMP 暂时断开时
 * 当前 tick 被丢弃而不是积压，下一 tick 使用更新后的 snapshots，保持低延迟。
 *
 * @return 不可恢复错误为 false；可重连 RTMP 暂不可用仍返回 true 维持线程。
 */
bool MosaicCompositor::composeAndOutput()
{
    const auto compose_start = BenchmarkStats::Clock::now();
    const int canvas_index = 1 - active_canvas_index_;
    VideoFrame canvas = {};
    canvas.buffer = canvas_buffers_[canvas_index];
    canvas.data = static_cast<uint8_t*>(mpp_buffer_get_ptr(canvas.buffer));
    canvas.width = config_.width;
    canvas.height = config_.height;
    canvas.hor_stride = config_.width;
    canvas.ver_stride = config_.height;
    canvas.pts = frame_count_;
    if(!canvas.buffer || !canvas.data)
    {
        printf("Mosaic canvas mapping failed\n");
        return false;
    }

    {
        // 每一帧先恢复黑色背景；无效 stream 或保持宽高比后的空余区域自然为黑边。
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        if(!clearCanvas(canvas))
            return false;

        for(const MosaicTileLayout& cell : layout_.tiles)
        {
            Snapshot& snapshot = *snapshots_[cell.stream_index];
            if(!snapshot.valid)
                continue;
            if(!blitSnapshot(snapshot, cell, canvas))
                return false;
            // 仅当前槽代次发生变化时累计一次 tile 更新；重复采样同一画面不累计。
            if(snapshot.generation != snapshot.last_composed_generation)
            {
                benchmark_.add(("tile" + std::to_string(cell.stream_index) + "_updates").c_str());
                snapshot.last_composed_generation = snapshot.generation;
            }
        }
    }
    benchmark_.latency("compose_ms", compose_start);

    if(!ensureSinkConnected())
    {
        if(!isRetryableRtmpOutput(config_.output_url))
            return false;
        return true;
    }

    EncodedPacket packet;
    const auto encode_start = BenchmarkStats::Clock::now();
    if(!encoder_.encode(canvas, frame_count_, packet))
        return false;
    benchmark_.latency("encode_ms", encode_start);
    benchmark_.add("encoded");

    active_canvas_index_ = canvas_index;
    const auto write_start = BenchmarkStats::Clock::now();
    if(!sink_.write(packet))
    {
        benchmark_.add("write_error");
        markSinkDisconnected();
        return true;
    }
    benchmark_.latency("write_ms", write_start);
    benchmark_.add("written");

    ++frame_count_;
    const std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    if(!output_timing_started_)
    {
        first_output_time_ = now;
        output_timing_started_ = true;
    }
    last_output_time_ = now;

    if(frame_count_ % 30 == 0)
    {
        printf(
            "Mosaic output=%d output_fps=%.3f active_streams=%zu\n",
            frame_count_, outputFps(), stream_names_.size());
    }
    return true;
}

/**
 * @brief 确保 Mosaic sink 已连接，并按一秒退避处理 RTMP 失败。
 *
 * 首连/重连成功后请求 IDR。SPS/PPS 已由 EACH_IDR 模式附带，新播放器因此能从
 * 该点建立完整 H.264 解码状态。文件输出不可重试，失败直接报告给 run。
 */
bool MosaicCompositor::ensureSinkConnected()
{
    if(sink_.isOpen())
        return true;

    const bool retryable = isRetryableRtmpOutput(config_.output_url);
    const std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    if(retryable && now < next_sink_retry_time_)
        return false;

    if(sink_ever_connected_)
        printf("Mosaic RTMP reconnect attempt\n");
    else
        printf("Mosaic RTMP connection attempt\n");

    if(!sink_.open(
        config_.output_url,
        config_.width,
        config_.height,
        config_.fps,
        codec_header_))
    {
        if(!retryable)
            return false;
        next_sink_retry_time_ = now + std::chrono::milliseconds(kReconnectDelayMs);
        return false;
    }

    const bool reconnect = sink_ever_connected_;
    sink_ever_connected_ = true;
    next_sink_retry_time_ = now;
    printf(
        "%s, requesting IDR\n",
        reconnect ? "Mosaic RTMP reconnected" : "Mosaic RTMP connected");
    if(!encoder_.requestIdr())
    {
        markSinkDisconnected();
        return false;
    }
    return true;
}

/** @brief 关闭已失败的 RTMP context，并把下次重连时间设置到一秒以后。 */
void MosaicCompositor::markSinkDisconnected()
{
    if(!sink_.isOpen())
        return;

    printf("Mosaic RTMP disconnected\n");
    sink_.close();
    next_sink_retry_time_ = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(kReconnectDelayMs);
}

/**
 * @brief 将整张 NV12 画布清成视频范围黑色。
 *
 * Y=16 表示黑色亮度，UV=128 表示无色度。同步 cache 后 CPU memset，结束同步
 * 使后续 RGA/MPP 看到最新背景。padding 也一起初始化，避免硬件读取脏数据。
 */
bool MosaicCompositor::clearCanvas(VideoFrame& canvas)
{
    syncBuffer(canvas.buffer, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);

    const size_t y_size = static_cast<size_t>(canvas.hor_stride) *
                          canvas.ver_stride;
    memset(canvas.data, 16, y_size);
    memset(canvas.data + y_size, 128, canvas_buffer_size_ - y_size);

    syncBuffer(canvas.buffer, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    return true;
}

/**
 * @brief 用 RGA 把一路 front snapshot 等比缩放并居中写入目标 tile。
 *
 * scale 取宽高约束较小值，确保图像完整放入 tile 而不裁剪；多余空间保留为
 * clearCanvas 的黑边。目标坐标和尺寸取偶数以满足 NV12 色度采样对齐。
 *
 * @return 空/过小 tile 视为无需绘制并返回 true；RGA 错误返回 false。
 */
bool MosaicCompositor::blitSnapshot(
    const Snapshot& snapshot,
    const MosaicTileLayout& cell,
    VideoFrame& canvas)
{
    if(cell.width < 2 || cell.height < 2 || snapshot.width <= 0 ||
       snapshot.height <= 0)
    {
        return true;
    }

    // min(width ratio, height ratio) 是 letterbox 式缩放，保持原始 aspect ratio。
    const double scale = std::min(
        static_cast<double>(cell.width) / snapshot.width,
        static_cast<double>(cell.height) / snapshot.height);
    const int target_width = evenFloor(std::min(
        cell.width,
        std::max(2, static_cast<int>(std::floor(snapshot.width * scale)))));
    const int target_height = evenFloor(std::min(
        cell.height,
        std::max(2, static_cast<int>(std::floor(snapshot.height * scale)))));
    if(target_width < 2 || target_height < 2)
        return true;

    const int target_x = evenFloor(
        cell.x + std::max(0, (cell.width - target_width) / 2));
    const int target_y = evenFloor(
        cell.y + std::max(0, (cell.height - target_height) / 2));
    const int source_fd = mpp_buffer_get_fd(snapshot.buffers[snapshot.front_index]);
    const int canvas_fd = mpp_buffer_get_fd(canvas.buffer);
    if(source_fd < 0 || canvas_fd < 0)
    {
        printf("Mosaic RGA blit requires DMA-backed buffers\n");
        return false;
    }

    rga_buffer_t source = wrapbuffer_fd(
        source_fd,
        snapshot.width,
        snapshot.height,
        RK_FORMAT_YCbCr_420_SP,
        snapshot.hor_stride,
        snapshot.ver_stride);
    rga_buffer_t destination = wrapbuffer_fd(
        canvas_fd,
        canvas.width,
        canvas.height,
        RK_FORMAT_YCbCr_420_SP,
        canvas.hor_stride,
        canvas.ver_stride);
    rga_buffer_t pattern = {};
    im_rect source_rect = {0, 0, snapshot.width, snapshot.height};
    im_rect destination_rect = {
        target_x, target_y, target_width, target_height};
    im_rect pattern_rect = {};
    const IM_STATUS status = improcess(
        source,
        destination,
        pattern,
        source_rect,
        destination_rect,
        pattern_rect,
        -1,
        nullptr,
        nullptr,
        IM_SYNC);
    if(status != IM_STATUS_SUCCESS)
    {
        printf("Mosaic RGA blit failed: %s\n", imStrError(status));
        return false;
    }

    return true;
}

/** @brief 对 Mosaic CPU 写入使用的 dma-buf 执行 cache 同步，并只报告一次错误。 */
bool MosaicCompositor::syncBuffer(MppBuffer buffer, uint64_t flags) const
{
    const int fd = buffer ? mpp_buffer_get_fd(buffer) : -1;
    if(fd < 0)
        return false;

    struct dma_buf_sync sync = {};
    sync.flags = flags;
    if(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0)
        return true;

    if(!sync_warning_printed_)
    {
        sync_warning_printed_ = true;
        perror("Mosaic DMA buffer sync failed");
    }
    return false;
}

/** @brief 释放两张画布 buffer，随后释放其 group；允许重复调用。 */
void MosaicCompositor::releaseCanvasBuffers()
{
    for(size_t index = 0; index < 2; ++index)
    {
        if(canvas_buffers_[index])
            mpp_buffer_put(canvas_buffers_[index]);
        canvas_buffers_[index] = nullptr;
    }
    canvas_buffer_size_ = 0;

    if(canvas_group_)
        mpp_buffer_group_put(canvas_group_);
    canvas_group_ = nullptr;
}

/**
 * @brief 释放一路双 snapshot buffer/group，并清空全部布局和有效状态。
 * @param snapshot 要回收的 stream 快照。
 */
void MosaicCompositor::releaseSnapshotBuffers(Snapshot& snapshot)
{
    for(size_t index = 0; index < 2; ++index)
    {
        if(snapshot.buffers[index])
            mpp_buffer_put(snapshot.buffers[index]);
        snapshot.buffers[index] = nullptr;
    }
    snapshot.buffer_size = 0;
    snapshot.width = 0;
    snapshot.height = 0;
    snapshot.hor_stride = 0;
    snapshot.ver_stride = 0;
    snapshot.front_index = 0;
    snapshot.valid = false;

    if(snapshot.group)
        mpp_buffer_group_put(snapshot.group);
    snapshot.group = nullptr;
}

/**
 * @brief 将正整数向下对齐到偶数，非正数返回 0。
 *
 * NV12 每个 UV 样本覆盖 2x2 Y 像素，因此 RGA 的裁剪/目标矩形使用偶数边界。
 */
int MosaicCompositor::evenFloor(int value)
{
    return value > 0 ? value & ~1 : 0;
}
