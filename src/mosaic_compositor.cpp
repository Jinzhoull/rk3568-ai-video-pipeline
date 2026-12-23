/*
 * 多路输出模式下，每路只保存最新画面。合成线程定时拼图，再统一编码推流。
 */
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

/** @brief 只有 RTMP 输出需要断线重连。 */
bool isRetryableRtmpOutput(const std::string& output_url)
{
    return output_url.compare(0, 7, "rtmp://") == 0;
}
}

struct MosaicCompositor::Snapshot
{
    /** @brief 每路使用两块缓冲区。新画面写完后再切换，合成线程就不会读到半帧。 */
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

/** @brief 保存画布配置和输入路数。 */
MosaicCompositor::MosaicCompositor(
    const MosaicConfig& config,
    size_t stream_count)
    : config_(config),
      stream_count_(stream_count),
      canvas_group_(nullptr),
      canvas_buffer_size_(0),
      active_canvas_index_(0),
      initialized_(false),
      sink_ever_connected_(false),
      stop_requested_(false),
      failed_(false),
      frame_count_(0),
      sync_warning_printed_(false)
{
    canvas_buffers_[0] = nullptr;
    canvas_buffers_[1] = nullptr;
}

/** @brief 管理器等所有线程退出后，才释放画布和各路图像。 */
MosaicCompositor::~MosaicCompositor()
{
    stop();
    sink_.close();
    releaseCanvasBuffers();
    for(const std::unique_ptr<Snapshot>& snapshot : snapshots_)
        releaseSnapshotBuffers(*snapshot);
}

/**
 * @brief 根据输入路数划分画布，初始化共用的编码器。
 * 各路图像的行跨度要到首帧才能确定，因此缓冲区在首次收到画面时分配。
 */
bool MosaicCompositor::init()
{
    benchmark_.start("mosaic");
    if(!config_.enabled || config_.output_url.empty() || config_.width <= 0 ||
       config_.height <= 0 || config_.fps <= 0 ||
       (config_.width & 1) || (config_.height & 1) || stream_count_ == 0)
    {
        printf("MosaicCompositor received an invalid mosaic configuration\n");
        return false;
    }

    snapshots_.clear();
    snapshots_.reserve(stream_count_);
    for(size_t index = 0; index < stream_count_; ++index)
        snapshots_.emplace_back(new Snapshot());

    layout_ = calculateLayout(stream_count_, config_.width, config_.height);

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
    sink_ever_connected_ = false;
    next_sink_retry_time_ = std::chrono::steady_clock::now();
    initialized_ = true;

    printf(
        "MosaicCompositor initialized: streams=%zu layout=%zux%zu "
        "canvas=%dx%d@%d output=%s\n",
        stream_count_,
        layout_.cols,
        layout_.rows,
        config_.width,
        config_.height,
        config_.fps,
        config_.output_url.c_str());
    return true;
}

/** @brief 按设定帧率合成画面。处理超时时从当前时刻重新计时，避免连续补帧。 */
void MosaicCompositor::run()
{
    if(!initialized_)
    {
        failed_ = true;
        return;
    }

    // 按输出帧率计算两帧之间的时间
    const std::chrono::microseconds interval(
        1000000LL / config_.fps);
    std::chrono::steady_clock::time_point next_tick =
        std::chrono::steady_clock::now();

    while(!stop_requested_)
    {
        if(!composeAndOutput())//合成+输出一帧
        {
            failed_ = true;
            break;
        }

        next_tick += interval;// 下一帧的计划输出时间
        const std::chrono::steady_clock::time_point now =
            std::chrono::steady_clock::now();
        if(next_tick > now) //正常 等到目标时刻
        {
            std::this_thread::sleep_until(next_tick);
        }
        else//超时，重置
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
 * @brief 把画好检测框的帧复制到本路备用缓冲区。
 * 原图可能在下一帧被复用，合成线程不能长期保存它的地址。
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
    // 合成线程读取当前画面，新图像写到另一块缓冲区。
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

    // 复制完成后切换缓冲区，更新本路帧序号。
    snapshot.front_index = target_index;
    snapshot.valid = true;
    ++snapshot.generation;
    return true;
}

/** @brief 断线时清掉本路画面，收到新帧前对应区域保持黑色。 */
void MosaicCompositor::invalidate(size_t stream_index)
{
    if(stream_index >= snapshots_.size())
        return;

    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    snapshots_[stream_index]->valid = false;
}

/** @brief 返回成功写出的合成帧数。 */
int MosaicCompositor::frameCount() const
{
    return frame_count_;
}

/** @brief 用首末帧的输出时间计算实际帧率。 */
double MosaicCompositor::outputFps() const
{
    if(frame_count_ < 2)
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
 * @brief 按输入路数划分接近正方形的网格。
 * 按比例计算每条分界线，避免整除留下空隙。NV12 要求分界线对齐到偶数坐标。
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

/** @brief 两张 NV12 画布轮换使用，避免下一帧覆盖编码器正在读取的画面。 */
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

/** @brief 输入尺寸和行跨度都没变时，复用本路的两块图像缓冲区。 */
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
 * @brief 清空画布，拼接各路最新画面，再编码推流。
 * 拼图完成后立即解锁，避免网络写入阻塞各路画面更新。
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
        // 每一帧先清黑画布
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        clearCanvas(canvas);

        for(const MosaicTileLayout& cell : layout_.tiles)
        {
            Snapshot& snapshot = *snapshots_[cell.stream_index];
            if(!snapshot.valid)
                continue;
            if(!blitSnapshot(snapshot, cell, canvas))//拼接画面
                return false;
            // 同一帧可能被多次用于拼图，只统计一次更新。
            if(snapshot.generation != snapshot.last_composed_generation)
            {
                benchmark_.add(("tile" + std::to_string(cell.stream_index) + "_updates").c_str());
                snapshot.last_composed_generation = snapshot.generation;
            }
        }
    }
    benchmark_.latency("compose_ms", compose_start);

    if(!ensureSinkConnected())
        return isRetryableRtmpOutput(config_.output_url);

    EncodedPacket packet;
    const auto encode_start = BenchmarkStats::Clock::now();
    if(!encoder_.encode(canvas, frame_count_, packet))  //编码拼接后的画面
        return false;
    benchmark_.latency("encode_ms", encode_start);
    benchmark_.add("encoded");

    active_canvas_index_ = canvas_index;
    const auto write_start = BenchmarkStats::Clock::now();
    //推流发送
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
    if(frame_count_ == 1)
        first_output_time_ = now;
    last_output_time_ = now;

    if(frame_count_ % 30 == 0)
    {
        printf(
            "Mosaic output=%d output_fps=%.3f active_streams=%zu\n",
            frame_count_, outputFps(), stream_count_);
    }
    return true;
}

/** @brief 推流中断后每秒重试一次，连上后请求关键帧，方便播放器恢复解码。 */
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
void MosaicCompositor::clearCanvas(VideoFrame& canvas)
{
    syncBuffer(canvas.buffer, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);

    const size_t y_size = static_cast<size_t>(canvas.hor_stride) *
                          canvas.ver_stride;
    memset(canvas.data, 16, y_size);
    memset(canvas.data + y_size, 128, canvas_buffer_size_ - y_size);

    syncBuffer(canvas.buffer, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
}

/**
 * @brief 拼接画面 用 RGA 等比缩放并居中显示。
 * 未填满的区域保留黑边，宽高和坐标都对齐到偶数。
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

    // 计算 letterbox 缩放比例
    const double scale = std::min(
        static_cast<double>(cell.width) / snapshot.width,
        static_cast<double>(cell.height) / snapshot.height);
    const int target_width = evenFloor(std::min(
        cell.width,
        std::max(2, static_cast<int>(std::floor(snapshot.width * scale)))));
    const int target_height = evenFloor(std::min(
        cell.height,
        std::max(2, static_cast<int>(std::floor(snapshot.height * scale)))));

    // 计算居中坐标（偶数对齐）
    const int target_x = evenFloor(cell.x + (cell.width - target_width) / 2);
    const int target_y = evenFloor(cell.y + (cell.height - target_height) / 2);

    //获取 DMA buffer 并包装为 RGA 描述符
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
    //缩放 + 定位到画布指定坐标 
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

/** @brief CPU 写画布前后同步缓存，同一类错误只提示一次。 */
void MosaicCompositor::syncBuffer(MppBuffer buffer, uint64_t flags) const
{
    const int fd = buffer ? mpp_buffer_get_fd(buffer) : -1;
    if(fd < 0)
        return;

    struct dma_buf_sync sync = {};
    sync.flags = flags;
    if(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0)
        return;

    if(!sync_warning_printed_)
    {
        sync_warning_printed_ = true;
        perror("Mosaic DMA buffer sync failed");
    }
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

/** @brief 释放本路的两块图像缓冲区，清空尺寸和显示状态。 */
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
