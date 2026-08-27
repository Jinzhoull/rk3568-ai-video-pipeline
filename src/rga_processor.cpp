#include "rga_processor.h"

#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/dma-heap.h>

#include "im2d.h"

namespace
{
int allocateDma32Buffer(size_t size)
{
    int heap_fd = open("/dev/dma_heap/system-dma32", O_RDWR);
    if(heap_fd < 0)
    {
        perror("open system-dma32 failed");
        return -1;
    }

    struct dma_heap_allocation_data allocation = {};
    allocation.len = size;
    allocation.fd_flags = O_RDWR | O_CLOEXEC;

    if(ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &allocation) < 0)
    {
        perror("DMA_HEAP_IOCTL_ALLOC failed");
        close(heap_fd);
        return -1;
    }

    close(heap_fd);
    return allocation.fd;
}

uint8_t* mapDmaBuffer(int fd, size_t size)
{
    void* address = mmap(
        nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return address == MAP_FAILED ? nullptr : static_cast<uint8_t*>(address);
}
}

RgaProcessor::RgaProcessor()
    : source_fd_(-1),
      resized_nv12_fd_(-1),
      rgb_fd_(-1),
      source_data_(nullptr),
      resized_nv12_data_(nullptr),
      rgb_data_(nullptr),
      source_size_(0),
      resized_nv12_size_(0),
      rgb_size_(0),
      output_width_(0),
      output_height_(0),
      direct_source_checked_(false),
      direct_source_supported_(false),
      direct_frame_count_(0),
      source_copy_count_(0)
{
}

RgaProcessor::~RgaProcessor()
{
    if(source_data_)
        munmap(source_data_, source_size_);
    if(resized_nv12_data_)
        munmap(resized_nv12_data_, resized_nv12_size_);
    if(rgb_data_)
        munmap(rgb_data_, rgb_size_);

    if(source_fd_ >= 0)
        close(source_fd_);
    if(resized_nv12_fd_ >= 0)
        close(resized_nv12_fd_);
    if(rgb_fd_ >= 0)
        close(rgb_fd_);
}

bool RgaProcessor::init(int output_width, int output_height)
{
    if(output_width <= 0 || output_height <= 0 ||
       (output_width & 1) || (output_height & 1))
    {
        printf("RGA output size must be positive and even\n");
        return false;
    }

    output_width_ = output_width;
    output_height_ = output_height;

    resized_nv12_size_ = output_width_ * output_height_ * 3 / 2;
    rgb_size_ = output_width_ * output_height_ * 3;

    printf("RGA processor configured: %dx%d RGB888\n",
           output_width_, output_height_);
    return true;
}

bool RgaProcessor::process(
    const VideoFrame& frame,
    uint8_t*& rgb_data,
    size_t& size)
{
    const std::chrono::steady_clock::time_point preprocess_start =
        std::chrono::steady_clock::now();
    if(!frame.data)
        return false;

    size_t required_source_size =
        frame.hor_stride * frame.ver_stride * 3 / 2;
    if(!source_data_ && !allocateBuffers(required_source_size))
        return false;

    if(required_source_size > source_size_)
    {
        printf("decoded frame is larger than the RGA source buffer\n");
        return false;
    }

    rga_buffer_t resized = wrapbuffer_fd(
        resized_nv12_fd_,
        output_width_,
        output_height_,
        RK_FORMAT_YCbCr_420_SP);

    rga_buffer_t rgb = wrapbuffer_fd(
        rgb_fd_,
        output_width_,
        output_height_,
        RK_FORMAT_RGB_888);

    bool resize_success = false;
    IM_STATUS status = IM_STATUS_FAILED;
    const std::chrono::steady_clock::time_point resize_start =
        std::chrono::steady_clock::now();

    if(!direct_source_checked_ || direct_source_supported_)
    {
        int decoded_fd = mpp_buffer_get_fd(frame.buffer);
        if(decoded_fd >= 0)
        {
            rga_buffer_t direct_source = wrapbuffer_fd(
                decoded_fd,
                frame.width,
                frame.height,
                RK_FORMAT_YCbCr_420_SP,
                frame.hor_stride,
                frame.ver_stride);
            status = imresize(direct_source, resized);
            resize_success = status == IM_STATUS_SUCCESS;
        }

        if(!direct_source_checked_)
        {
            direct_source_checked_ = true;
            direct_source_supported_ = resize_success;
            printf(
                "RGA decoded-buffer path: %s\n",
                direct_source_supported_
                    ? "direct DMA32, source memcpy eliminated"
                    : "fallback copy");
        }

        if(resize_success)
            ++direct_frame_count_;
    }

    if(!resize_success)
    {
        memcpy(source_data_, frame.data, required_source_size);
        rga_buffer_t copied_source = wrapbuffer_fd(
            source_fd_,
            frame.width,
            frame.height,
            RK_FORMAT_YCbCr_420_SP,
            frame.hor_stride,
            frame.ver_stride);
        status = imresize(copied_source, resized);
        if(status != IM_STATUS_SUCCESS)
        {
            printf("RGA resize failed: %s\n", imStrError(status));
            return false;
        }
        ++source_copy_count_;
    }

    resize_stats_.add(std::chrono::steady_clock::now() - resize_start);

    const std::chrono::steady_clock::time_point color_convert_start =
        std::chrono::steady_clock::now();
    status = imcvtcolor(
        resized,
        rgb,
        RK_FORMAT_YCbCr_420_SP,
        RK_FORMAT_RGB_888);
    if(status != IM_STATUS_SUCCESS)
    {
        printf("RGA NV12 to RGB failed: %s\n", imStrError(status));
        return false;
    }
    color_convert_stats_.add(
        std::chrono::steady_clock::now() - color_convert_start);

    rgb_data = rgb_data_;
    size = rgb_size_;

    preprocess_stats_.add(
        std::chrono::steady_clock::now() - preprocess_start);

    return rgb_data != nullptr;
}

size_t RgaProcessor::directFrameCount() const
{
    return direct_frame_count_;
}

size_t RgaProcessor::sourceCopyCount() const
{
    return source_copy_count_;
}

void RgaProcessor::printProfilingStats() const
{
    printLatencyStats("RGA resize", resize_stats_);
    printLatencyStats("RGA NV12->RGB", color_convert_stats_);
    printLatencyStats("RGA preprocess total", preprocess_stats_);
}

bool RgaProcessor::allocateBuffers(size_t source_size)
{
    source_size_ = source_size;
    source_fd_ = allocateDma32Buffer(source_size_);
    resized_nv12_fd_ = allocateDma32Buffer(resized_nv12_size_);
    rgb_fd_ = allocateDma32Buffer(rgb_size_);

    if(source_fd_ < 0 || resized_nv12_fd_ < 0 || rgb_fd_ < 0)
        return false;

    source_data_ = mapDmaBuffer(source_fd_, source_size_);
    resized_nv12_data_ = mapDmaBuffer(resized_nv12_fd_, resized_nv12_size_);
    rgb_data_ = mapDmaBuffer(rgb_fd_, rgb_size_);

    if(!source_data_ || !resized_nv12_data_ || !rgb_data_)
    {
        printf("map RGA dma32 buffers failed\n");
        return false;
    }

    printf(
        "RGA dma32 buffers allocated: source=%zu resized=%zu rgb=%zu\n",
        source_size_, resized_nv12_size_, rgb_size_);
    return true;
}
