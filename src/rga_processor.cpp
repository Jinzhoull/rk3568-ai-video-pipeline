/*
 * AI 前处理：把原尺寸 NV12 缩放至模型尺寸，再转为 RGB888。
 * 输出指针指向本对象持有的映射内存；下次 process 会复用这些缓冲区。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
// 教学重点：RGA 在 DMA buffer 上执行 NV12 缩放与 RGB 转换，避免 CPU 图像处理。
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
/**
 * @brief 从 Linux dma-heap 申请一块 RK3568 硬件可访问的 DMA32 buffer。
 * @param size 申请字节数。
 * @return 成功时返回 dma-buf fd，失败返回 -1。
 *
 * dma-buf fd 是可在 MPP/RGA 等驱动间传递的共享内存句柄；DMA32 heap 保证地址
 * 位于硬件兼容范围。关闭 heap fd 不会释放 allocation，allocation fd 才拥有内存。
 */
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

/**
 * @brief 把 dma-buf 映射到 CPU 地址空间。
 * @param fd dma-heap 返回的 allocation fd。
 * @param size 映射长度。
 * @return 成功时为可读写指针，失败时为 nullptr。
 */
uint8_t* mapDmaBuffer(int fd, size_t size)
{
    void* address = mmap(
        nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return address == MAP_FAILED ? nullptr : static_cast<uint8_t*>(address);
}
}

/** @brief 构造空的 RGA 处理器；DMA buffer 延迟到首帧按真实 stride 分配。 */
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

/**
 * @brief 解除三块 DMA 内存映射并关闭 allocation fd。
 *
 * source 是兼容性 fallback，resized_nv12 是中间结果，rgb 是 RKNN 输入。munmap
 * 只移除 CPU 映射，close fd 才最终归还 dma-heap allocation。
 */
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

/**
 * @brief 配置模型要求的前处理输出尺寸。
 * @param output_width/output_height RKNN input tensor 的宽高。
 * @return 尺寸为正偶数时返回 true。
 *
 * NV12 使用 2x2 色度采样，宽高必须为偶数。此处不分配源 buffer，因为其大小
 * 还取决于首个 MPP/V4L2 frame 的实际 hor_stride/ver_stride。
 */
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

/**
 * @brief 把上游 NV12 frame 缩放到模型尺寸并转换成 RGB888。
 *
 * 数据流：MPP/Camera NV12 → RGA imresize → 模型尺寸 NV12 → RGA imcvtcolor →
 * RGB tensor → RKNNDetector::inference。优先直接用 frame.buffer 的 dma-buf fd；
 * 首次发现硬件不兼容后固定走 memcpy 到 DMA32 的回退路径，避免每帧重复试错。
 *
 * @param frame 只读 NV12 帧，stride 可能大于有效宽高。
 * @param rgb_data 返回本类内部 RGB buffer 指针；只在本对象及下次 process 前有效。
 * @param size 返回 RGB 字节数。
 * @return 两次 RGA 操作都成功时为 true。
 */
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

    // RGA 通过 fd 访问 DMA buffer，不需要把像素先读回普通 CPU heap。
    //将一个 DMA Buffer 的文件描述符（fd），包装成 RGA 硬件能够直接识别和操作的 rga_buffer_t 结构体。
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

    // direct path 保留上游真实 width/height/stride。stride 描述每行/平面实际跨度，
    // 若误用有效宽高计算地址，RGA 会读错 UV 起点或越过 buffer 边界。
    if(!direct_source_checked_ || direct_source_supported_)
    {
        int decoded_fd = mpp_buffer_get_fd(frame.buffer);
        if(decoded_fd >= 0)
        {
            rga_buffer_t direct_source = wrapbuffer_fd(
                decoded_fd,
                frame.width,//有效
                frame.height,
                RK_FORMAT_YCbCr_420_SP,
                frame.hor_stride,//内存占用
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

    // MppBuffer直接导入RGA失败
    if(!resize_success)
    {
        //frame.data 复制到 source_data_，再由 RGA 读取 source_data_ 进行 resize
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
    benchmark_.latency("resize_ms", resize_start);

    const std::chrono::steady_clock::time_point color_convert_start =
        std::chrono::steady_clock::now();
    // 颜色转换：NV12 → RGB888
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
    benchmark_.latency("color_ms", color_convert_start);

    rgb_data = rgb_data_;
    size = rgb_size_;

    preprocess_stats_.add(
        std::chrono::steady_clock::now() - preprocess_start);

    return rgb_data != nullptr;
}

/** @brief 返回成功直接导入上游 MPP dma-buf 的累计帧数。 */
size_t RgaProcessor::directFrameCount() const
{
    return direct_frame_count_;
}

/** @brief 返回进入 DMA32 fallback copy 的累计帧数。 */
size_t RgaProcessor::sourceCopyCount() const
{
    return source_copy_count_;
}

/** @brief 统一打印 resize、NV12→RGB 和整个前处理阶段的累计延迟。 */
void RgaProcessor::printProfilingStats() const
{
    benchmark_.dump();
    printLatencyStats("RGA resize", resize_stats_);
    printLatencyStats("RGA NV12->RGB", color_convert_stats_);
    printLatencyStats("RGA preprocess total", preprocess_stats_);
}

/**
 * @brief 为兼容源、中间 NV12 和最终 RGB 分配并映射 DMA32 内存。
 * @param source_size 根据首帧 stride 计算出的完整 NV12 字节数。
 * @return 三块 allocation 与 mmap 全部成功时为 true。
 *
 * 三个 fd/data 由 RgaProcessor 独占并在析构释放；process 返回的 rgb_data 只是
 * 借用指针，RKNN 必须在下一帧覆盖前完成 inputs_set/run。
 */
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
