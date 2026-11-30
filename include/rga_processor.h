/*
 * 前处理接口：接收 VideoFrame，返回模型尺寸 RGB 指针和字节数。
 */
// 核心模块接口：职责、数据边界与资源约束见对应实现文件和 architecture.md。
#ifndef RGA_PROCESSOR_H
#define RGA_PROCESSOR_H

#include <stddef.h>
#include <stdint.h>

#include "common.h"
#include "benchmark_stats.h"

/**
 * @brief 使用 Rockchip RGA 完成 RKNN 前处理：NV12 resize 后转 RGB888。
 *
 * RGA 是独立二维图形加速器，可直接通过 dma-buf fd 访问 MPP 输出，减少 CPU
 * 拷贝。若某个来源的 DMA buffer 无法被 RGA 导入，则回退到自身 DMA32 buffer。
 * 最终 RGB 数据交给 RKNNDetector，尺寸由模型 input tensor 决定。
 */
class RgaProcessor
{
public:
    /** @brief 让可选窗口统计按stream具名输出。 */
    void setBenchmarkName(const std::string& name) { benchmark_.start(name + ".rga"); }
    /** @brief 构造未分配 DMA buffer 的处理器。 */
    RgaProcessor();
    /** @brief 解除 mmap 并关闭本类拥有的 dma-buf fd。 */
    ~RgaProcessor();

    /** @brief 设置模型要求的输出宽高，实际 buffer 在首帧时按需分配。 */
    bool init(int output_width, int output_height);
    /** @brief 把一帧 NV12 转换为紧密排列的 RGB888，并返回内部 buffer 只读时限内的指针。 */
    bool process(const VideoFrame& frame, uint8_t*& rgb_data, size_t& size);
    /** @brief 返回直接读取上游 DMA buffer 的帧数。 */
    size_t directFrameCount() const;
    /** @brief 返回因兼容性回退而先复制源数据的帧数。 */
    size_t sourceCopyCount() const;
    /** @brief 测试结束时统一打印 resize、色彩转换和总前处理耗时。 */
    void printProfilingStats() const;

private:
    /** @brief 按源帧和模型尺寸申请/映射三块 DMA32 buffer。 */
    bool allocateBuffers(size_t source_size);

    int source_fd_;
    mutable BenchmarkStats benchmark_;
    int resized_nv12_fd_;
    int rgb_fd_;
    uint8_t* source_data_;
    uint8_t* resized_nv12_data_;
    uint8_t* rgb_data_;
    size_t source_size_;
    size_t resized_nv12_size_;
    size_t rgb_size_;
    int output_width_;
    int output_height_;
    bool direct_source_checked_;
    bool direct_source_supported_;
    size_t direct_frame_count_;
    size_t source_copy_count_;
    LatencyStats resize_stats_;
    LatencyStats color_convert_stats_;
    LatencyStats preprocess_stats_;
};

#endif
