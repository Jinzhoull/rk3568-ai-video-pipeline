/*
 * 绘制接口：接收原帧和检测列表，返回原图或独立绘制缓冲区的视图。
 */
// 核心模块接口：职责、数据边界与资源约束见对应实现文件和 architecture.md。
#ifndef VIDEO_OVERLAY_H
#define VIDEO_OVERLAY_H

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "common.h"

/**
 * @brief 在 NV12 视频上绘制检测框、类别和置信度。
 *
 * 输入通常仍是 MPP 解码参考帧。H.264 解码器可能在后续帧继续读取该 buffer，
 * 原地写字/画框会污染参考图像并造成重影，因此 draw() 先复制到独立的 MPP
 * DMA buffer，只修改副本，再把副本交给编码器或 MosaicCompositor。
 */
class VideoOverlay
{
public:
    /** @brief 构造空 Overlay 输出缓冲区。 */
    VideoOverlay();
    /** @brief 释放独立 MPP buffer 和 buffer group。 */
    ~VideoOverlay();

    /**
     * @brief 复制输入帧并在副本上绘制当前 Detection 列表。
     * @param frame 来自 Video Queue 的只读 NV12 帧。
     * @param detections 与该帧尺寸/PTS 匹配的最新检测快照。
     * @param output_frame 返回可安全写入且供下游读取的独立帧。
     */
    bool draw(
        const VideoFrame& frame,
        const std::vector<Detection>& detections,
        VideoFrame& output_frame);

    /** @brief 返回实际生成 Overlay 副本的帧数。 */
    size_t renderedFrameCount() const;
    /** @brief 返回累计绘制检测框数。 */
    size_t renderedDetectionCount() const;

private:
    struct YuvColor
    {
        uint8_t y;
        uint8_t u;
        uint8_t v;
    };

    /** @brief 将 RGB 显示色转换为 NV12 所需的 YUV 分量。 */
    static YuvColor rgbToYuv(uint8_t red, uint8_t green, uint8_t blue);
    /** @brief 根据 class_id 选择稳定颜色，便于区分不同类别。 */
    static YuvColor detectionColor(int class_id);
    /** @brief 返回内置 5x7 字模；无需引入字体库即可在板端绘字。 */
    static const uint8_t* glyph(char character);
    /** @brief 将数值裁剪到 buffer 有效范围。 */
    static int clampValue(int value, int minimum, int maximum);

    /** @brief 按 stride 计算 NV12 Y/UV 地址并写入一个像素。 */
    void setPixel(
        const VideoFrame& frame,
        int x,
        int y,
        const YuvColor& color) const;
    /** @brief 用指定 YUV 颜色填充裁剪后的矩形区域。 */
    void fillRectangle(
        const VideoFrame& frame,
        int x,
        int y,
        int width,
        int height,
        const YuvColor& color) const;
    /** @brief 用若干窄矩形组成空心检测框。 */
    void drawRectangle(
        const VideoFrame& frame,
        int x1,
        int y1,
        int x2,
        int y2,
        int thickness,
        const YuvColor& color) const;
    /** @brief 使用内置位图字模绘制类别和置信度文本。 */
    void drawText(
        const VideoFrame& frame,
        int x,
        int y,
        const std::string& text,
        int scale,
        const YuvColor& color) const;

    /** @brief 在 CPU 读写 DMA buffer 前后执行 MPP cache 同步。 */
    bool syncBuffer(const VideoFrame& frame, uint64_t flags) const;
    /** @brief 按当前 stride 尺寸申请或复用独立 Overlay buffer。 */
    bool ensureOutputBuffer(size_t size);
    /** @brief 释放本类拥有的 Overlay buffer/group。 */
    void releaseOutputBuffer();

    MppBufferGroup output_group_;
    MppBuffer output_buffer_;
    size_t output_buffer_size_;
    size_t rendered_frame_count_;
    size_t rendered_detection_count_;
    mutable bool sync_warning_printed_;
    bool first_overlay_printed_;
};

#endif
