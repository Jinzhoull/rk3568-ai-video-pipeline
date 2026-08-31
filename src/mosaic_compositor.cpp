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

bool isRetryableRtmpOutput(const std::string& output_url)
{
    return output_url.compare(0, 7, "rtmp://") == 0;
}
}

struct MosaicCompositor::Snapshot
{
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
};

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

MosaicCompositor::~MosaicCompositor()
{
    stop();
    sink_.close();
    releaseCanvasBuffers();
    for(const std::unique_ptr<Snapshot>& snapshot : snapshots_)
        releaseSnapshotBuffers(*snapshot);
}

bool MosaicCompositor::init()
{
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
    printf(
        "MosaicCompositor stopped: output_frames=%d output_fps=%.3f\n",
        frame_count_, outputFps());
}

void MosaicCompositor::stop()
{
    stop_requested_ = true;
}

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

    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    Snapshot& snapshot = *snapshots_[stream_index];
    if(!allocateSnapshotBuffers(snapshot, overlay_frame))
        return false;

    const int source_fd = mpp_buffer_get_fd(overlay_frame.buffer);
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

    snapshot.front_index = target_index;
    snapshot.valid = true;
    return true;
}

void MosaicCompositor::invalidate(size_t stream_index)
{
    if(stream_index >= snapshots_.size())
        return;

    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    snapshots_[stream_index]->valid = false;
}

int MosaicCompositor::frameCount() const
{
    return frame_count_;
}

double MosaicCompositor::outputFps() const
{
    if(!output_timing_started_ || frame_count_ < 2)
        return 0.0;

    const double seconds = std::chrono::duration_cast<std::chrono::microseconds>(
        last_output_time_ - first_output_time_).count() / 1000000.0;
    return seconds > 0.0 ? (frame_count_ - 1) / seconds : 0.0;
}

bool MosaicCompositor::failed() const
{
    return failed_;
}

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

bool MosaicCompositor::composeAndOutput()
{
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
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        if(!clearCanvas(canvas))
            return false;

        for(const MosaicTileLayout& cell : layout_.tiles)
        {
            const Snapshot& snapshot = *snapshots_[cell.stream_index];
            if(!snapshot.valid)
                continue;
            if(!blitSnapshot(snapshot, cell, canvas))
                return false;
        }
    }

    if(!ensureSinkConnected())
    {
        if(!isRetryableRtmpOutput(config_.output_url))
            return false;
        return true;
    }

    EncodedPacket packet;
    if(!encoder_.encode(canvas, frame_count_, packet))
        return false;

    active_canvas_index_ = canvas_index;
    if(!sink_.write(packet))
    {
        markSinkDisconnected();
        return true;
    }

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

void MosaicCompositor::markSinkDisconnected()
{
    if(!sink_.isOpen())
        return;

    printf("Mosaic RTMP disconnected\n");
    sink_.close();
    next_sink_retry_time_ = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(kReconnectDelayMs);
}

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

int MosaicCompositor::evenFloor(int value)
{
    return value > 0 ? value & ~1 : 0;
}
