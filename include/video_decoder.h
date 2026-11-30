/*
 * 解码接口：sendPacket 返回接受/重试/失败，getFrame 返回当前 NV12 帧视图。
 */
// 核心模块接口：职责、数据边界与资源约束见对应实现文件和 architecture.md。
#ifndef VIDEO_DECODER_H
#define VIDEO_DECODER_H

#include "common.h"
#include "rk_mpi.h"

/** @brief 向 MPP 解码器送包后的三态结果；Retry 表示背压而不是致命错误。 */
enum class DecoderSendStatus
{
    Accepted,
    Retry,
    Failed
};

/**
 * @brief 封装 Rockchip MPP H.264 硬件解码器。
 *
 * H.264 packet 来自 VideoSource，解码结果以 MppFrame/MppBuffer 形式交给
 * StreamPipeline。解码器可能继续把输出 buffer 当作 H.264 reference frame
 * （后续帧预测参考），因此下游只能读取它，Overlay 必须写入独立 buffer。
 */
class VideoDecoder
{
public:
    /** @brief 构造空的 MPP context。 */
    VideoDecoder();
    /** @brief 释放未归还帧、buffer group 和 MPP context。 */
    ~VideoDecoder();

    /** @brief 创建 MPP context、配置 H.264 解码和 DMA32 输出缓冲组。 */
    bool init();
    /** @brief 网络重连时销毁并重建解码器，清除旧码流参考状态。 */
    bool reset();
    /** @brief 将一份 H.264 packet 送入 MPP；数据在调用内封装为 MppPacket。 */
    DecoderSendStatus sendPacket(
        const uint8_t* data,
        int size,
        int64_t pts,
        int64_t dts);
    /** @brief 向解码器发送 EOS packet，促使内部剩余帧排空。 */
    bool sendEos();
    /** @brief 轮询取得一帧 NV12 MppFrame，并把只读视图写入 frame。 */
    bool getFrame(VideoFrame& frame, int timeout_ms);
    /** @brief 归还当前 MppFrame；ManagedVideoFrame 的额外 buffer 引用仍可继续有效。 */
    void releaseFrame();

private:
    /** @brief 统一执行 MPP 资源逆序清理，供析构和 reset 复用。 */
    void deinit();

    MppCtx ctx_;
    MppApi* mpi_;
    MppBufferGroup group_;
    MppFrame current_frame_;
};

#endif
