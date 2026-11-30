/*
 * 公共数据结构：编码包、NV12 帧视图、检测框、Pipeline 配置及帧引用所有者。
 */
// 核心模块接口：职责、数据边界与资源约束见对应实现文件和 architecture.md。
#ifndef COMMON_H
#define COMMON_H

#include <chrono>
#include <stdint.h>

#include <string>
#include <vector>

#include "rk_mpi.h"

/**
 * @brief 一帧已经由 MPP 编码完成的 H.264 数据。
 *
 * data 交给 RtmpSink 封装为 FLV/RTMP；PTS 表示“应在何时显示”，DTS 表示
 * “应在何时解码”。H.264 存在重排序时二者可能不同，本项目仍分别保存，避免
 * 在封装层丢失时序语义。key_frame 标记 IDR 等可独立开始解码的关键帧。
 */
struct EncodedPacket
{
    std::vector<uint8_t> data;  // H.264 Annex-B 编码数据。
    int64_t pts;                // 显示时间戳（Presentation Timestamp）。
    int64_t dts;                // 解码时间戳（Decoding Timestamp）。
    bool key_frame;             // 是否为无需前向参考即可解码的关键帧。
};

/**
 * @brief 描述一帧 NV12 图像及其底层 MPP 缓冲区。
 *
 * MPP 是 Rockchip 的多媒体硬件接口；MppFrame 描述图像，MppBuffer 则拥有
 * 真正的 DMA 内存。DMA 内存可由解码器、RGA、编码器等硬件模块直接访问，
 * 减少 CPU 拷贝。VideoFrame 本身只是轻量视图，不自动增加引用计数；需要跨
 * 线程保存时必须包装为 ManagedVideoFrame。
 *
 * NV12 的 Y 平面为全分辨率，后面紧跟交错 UV 平面；hor_stride/ver_stride
 * 是硬件实际分配的行跨度和列跨度，可能大于肉眼可见的 width/height。
 */
struct VideoFrame
{
    MppBuffer buffer;  // 底层 MPP/DMA buffer 句柄，资源所有权由上层管理。
    uint8_t* data;     // CPU 映射地址；只在 buffer 有效期间可访问。
    int width;         // 图像有效宽度。
    int height;        // 图像有效高度。
    int hor_stride;    // 每行实际占用的像素/字节跨度，通常按硬件要求对齐。
    int ver_stride;    // 缓冲区实际分配的行数，可能大于有效高度。
    int64_t pts;       // MP4/RTSP 使用 1/fps 时间基；Camera 使用毫秒，用于本路检测匹配。
    bool eos;          // 是否为流结束标记。
};

/** @brief YOLO 后处理输出的一项目标检测结果，坐标使用原始视频像素。 */
struct Detection
{
    int class_id;          // COCO 类别编号。
    float confidence;      // 目标置信度，范围通常为 0~1。
    float x1;              // 左上角 x。
    float y1;              // 左上角 y。
    float x2;              // 右下角 x。
    float y2;              // 右下角 y。
    std::string label;     // 用于 Overlay 显示的类别名称。
};

/** @brief 启动一条 StreamPipeline 所需的静态配置。 */
struct PipelineConfig
{
    std::string name;          // 多路状态与日志使用的唯一名称。
    std::string input_url;     // MP4/RTSP URL，或 V4L2 设备路径。
    std::string output_url;    // 独立 RTMP/文件输出地址。
    std::string model_path;    // RKNN 模型路径。
    std::string labels_path;   // 类别名称文件路径。
    int max_frames;            // 0 表示持续运行，否则处理指定帧数后退出。
    int queue_capacity;        // 视频队列容量；AI 队列在 Pipeline 内固定为 1。
    std::string input_type;    // auto、rtsp/mp4 或 camera。
    int camera_width;          // 摄像头请求宽度。
    int camera_height;         // 摄像头请求高度。
    int camera_fps;            // 摄像头请求帧率。
};

/** @brief 多路画面合成为一个输出时使用的画布与编码配置。 */
struct MosaicConfig
{
    bool enabled;
    std::string output_url;
    int width;
    int height;
    int fps;
};

/**
 * @brief 低开销累计耗时统计器。
 *
 * 热路径只累计 count/total/min/max，测试结束时才换算成毫秒并打印，避免逐帧
 * 日志影响实时线程调度。该对象由所属线程写入，不提供内部锁。
 */
struct LatencyStats
{
    /** @brief 构造空统计值，尚未采样时最小值在实现中使用最大整数占位。 */
    LatencyStats();

    /** @brief 清空全部样本。 */
    void reset();
    /** @brief 加入一次 steady_clock 耗时；steady_clock 不受系统时间校准影响。 */
    void add(const std::chrono::steady_clock::duration& duration);
    /** @brief 返回平均耗时（毫秒），无样本时返回 0。 */
    double averageMilliseconds() const;
    /** @brief 返回最小耗时（毫秒），无样本时返回 0。 */
    double minimumMilliseconds() const;
    /** @brief 返回最大耗时（毫秒），无样本时返回 0。 */
    double maximumMilliseconds() const;

    uint64_t count;
    uint64_t total_nanoseconds;
    uint64_t minimum_nanoseconds;
    uint64_t maximum_nanoseconds;
};

/** @brief 以统一格式打印一组延迟统计，供 RGA、RKNN 和 AI Pipeline 复用。 */
void printLatencyStats(const char* label, const LatencyStats& stats);

/**
 * @brief 跨线程安全持有一帧 MPP 视频缓冲区的移动型对象。
 *
 * 构造时对 MppBuffer 增加引用，析构时调用 mpp_buffer_put() 释放该引用。
 * 对象只允许 move、不允许 copy，避免同一份“所有权令牌”被无意复制；但它所
 * 持有的 MPP 引用使生产者释放原始 MppFrame 后，Video/AI 消费线程仍能安全
 * 使用底层 DMA buffer。
 */
class ManagedVideoFrame
{
public:
    /** @brief 构造一个不持有 buffer 的空对象。 */
    ManagedVideoFrame();
    /** @brief 保存帧元数据并增加底层 MppBuffer 引用。 */
    explicit ManagedVideoFrame(const VideoFrame& frame);
    /** @brief 释放当前持有的 MppBuffer 引用。 */
    ~ManagedVideoFrame();

    /** @brief 转移 buffer 引用；被移动对象随后变为空。 */
    ManagedVideoFrame(ManagedVideoFrame&& other) noexcept;
    /** @brief 先释放自身旧引用，再接管另一个对象的引用。 */
    ManagedVideoFrame& operator=(ManagedVideoFrame&& other) noexcept;

    ManagedVideoFrame(const ManagedVideoFrame&) = delete;
    ManagedVideoFrame& operator=(const ManagedVideoFrame&) = delete;

    /** @brief 返回只读帧视图，调用者不得越过本对象生命周期保存其 data 指针。 */
    const VideoFrame& frame() const;
    /** @brief 判断对象是否持有有效 MppBuffer。 */
    bool valid() const;

private:
    /** @brief 归还 MPP 引用并清空元数据，供析构和移动赋值共同调用。 */
    void release();

    VideoFrame frame_;
};

#endif
