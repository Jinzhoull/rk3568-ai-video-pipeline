/*
 * 编码接口：配置 NV12 格式、请求关键帧、获取参数头和输出 H.264 编码包。
 */
// 核心模块接口：职责、数据边界与资源约束见对应实现文件和 architecture.md。
#ifndef STREAM_ENCODER_H
#define STREAM_ENCODER_H

#include <stdint.h>

#include <vector>

#include "common.h"
#include "rk_mpi.h"
#include "rk_venc_cfg.h"

/**
 * @brief 使用 Rockchip MPP 把 NV12 视频帧硬件编码为 H.264。
 *
 * 输入来自 Overlay 或 Mosaic 画布，输出 EncodedPacket 交给 RtmpSink。编码器按
 * 实际输入 FPS 配置码率、GOP 和时间戳；IDR 是不依赖旧参考帧的关键帧，网络
 * 重连后主动请求 IDR，播放器才能从新连接处尽快恢复解码。SPS/PPS 则描述
 * H.264 序列参数和图像参数，作为 codec header 提供给封装器。
 */
class StreamEncoder
{
public:
    /** @brief 构造未初始化的 MPP encoder context。 */
    StreamEncoder();
    /** @brief 释放编码配置和 MPP context。 */
    ~StreamEncoder();

    /** @brief 按视频有效尺寸、stride 和 FPS 创建 H.264 编码器。 */
    bool init(
        int width,
        int height,
        int hor_stride,
        int ver_stride,
        int fps);
    /** @brief 获取编码器生成的 SPS/PPS 头，供 FLV/RTMP 建立视频轨。 */
    bool getHeader(std::vector<uint8_t>& header);
    /** @brief 请求下一帧编码为 IDR，用于 RTMP 重连后的解码恢复。 */
    bool requestIdr();
    /** @brief 判断当前编码器参数是否可直接接收给定帧。 */
    bool matchesFrame(const VideoFrame& frame) const;
    /** @brief 将一帧 NV12 MppBuffer 编码为 H.264 packet，并使用指定输出 PTS。 */
    bool encode(
        const VideoFrame& source_frame,
        int64_t output_pts,
        EncodedPacket& packet);

private:
    MppCtx context_;
    MppApi* mpi_;
    MppEncCfg config_;
    int width_;
    int height_;
    int hor_stride_;
    int ver_stride_;
    int fps_;
    int frame_index_;
    int64_t last_idr_pts_;
    bool initialized_;
};

#endif
