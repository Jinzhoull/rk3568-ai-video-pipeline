/*
 * 摄像头接口：管理 V4L2 fd、MMAP 采集槽位与每次返回的 MPP 图像缓冲区。
 */
#ifndef CAMERA_VIDEO_SOURCE_H
#define CAMERA_VIDEO_SOURCE_H

#include <string>
#include <vector>

#include "common.h"

/**
 * @brief 使用 V4L2 直接采集 OV5695 等摄像头的 NV12 视频帧。
 *
 * V4L2 是 Linux 视频设备 API；MPLANE 表示每个采集 buffer 通过 plane 描述，
 * 即使当前 NV12 由单 plane 承载也必须使用 *_MPLANE ioctl。驱动 buffer 通过
 * MMAP 映射到进程，DQBUF 后短暂归应用使用，QBUF 后立即重新归还驱动。
 * 因 Pipeline 的 Video/AI 线程会异步消费帧，本类把采集数据复制到独立的
 * MPP DMA buffer，再交给 ManagedVideoFrame 管理生命周期。
 */
class CameraVideoSource
{
public:
    /** @brief 构造关闭状态的摄像头源，不立即占用设备。 */
    CameraVideoSource();
    /** @brief 停流、解除所有 MMAP 并关闭设备。 */
    ~CameraVideoSource();
    /** @brief 配置设备格式/帧率、申请并映射采集 buffer，最后启动采集流。 */
    bool open(const std::string& device, int width, int height, int fps, const char* stream_name);
    /** @brief 等待并读取一帧，复制到独立 MPP buffer 后通过 frame 返回。 */
    bool readFrame(VideoFrame& frame, int timeout_ms);
    /** @brief 按 STREAMOFF、munmap、释放 MPP group、close 的顺序回收资源。 */
    void close();
    /** @brief 返回请求并用于 Pipeline 编码时序的采集帧率。 */
    int fps() const { return fps_; }
private:
    /** @brief 一块由 V4L2 驱动分配、通过 mmap 映射到用户空间的采集内存。 */
    struct Buffer { void* data; size_t length; };
    int fd_;
    int width_;
    int height_;
    int fps_;
    int bytes_per_line_;  // 驱动返回的行跨度，可能包含对齐填充。
    MppBufferGroup group_;       // 为每帧独立副本分配 DMA32 MppBuffer。
    std::vector<Buffer> buffers_; // 驱动 MMAP 采集缓冲区集合。
    std::string name_;            // 日志中的流名称。
};
#endif
