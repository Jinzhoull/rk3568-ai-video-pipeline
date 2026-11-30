/*
 * 在 NV12 图像上画检测矩形、标签和置信度，像素地址按 stride 计算。
 * 无检测时返回原帧视图；有检测时复制到本对象的独立输出 buffer 后绘制。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
// 教学重点：Overlay 复制到独立 DMA buffer，不能修改 H.264 decoder reference frame。
#include "video_overlay.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sys/ioctl.h>

#include <linux/dma-buf.h>

namespace
{
const int kGlyphWidth = 5;
const int kGlyphHeight = 7;

const uint8_t kBlank[7] = {0, 0, 0, 0, 0, 0, 0};
const uint8_t kUnknown[7] = {14, 17, 1, 2, 4, 0, 4};
}

/** @brief 构造尚未申请独立输出 buffer 的 Overlay 绘制器。 */
VideoOverlay::VideoOverlay()
    : output_group_(nullptr),
      output_buffer_(nullptr),
      output_buffer_size_(0),
      rendered_frame_count_(0),
      rendered_detection_count_(0),
      sync_warning_printed_(false),
      first_overlay_printed_(false)
{
}

/** @brief 释放用于保护 decoder reference frame 的独立 MPP buffer。 */
VideoOverlay::~VideoOverlay()
{
    releaseOutputBuffer();
}

/**
 * @brief 把检测框、类别名称和置信度绘制到一份独立 NV12 帧副本。
 *
 * 输入来自 Video Queue，并可能仍是 MPP 的 H.264 reference frame：后续 P/B 帧
 * 会用它做运动补偿。若原地修改，框会进入解码参考链并形成历史框重影。因此有
 * Detection 时先复制完整 stride buffer，再只修改副本；没有 Detection 时直接
 * 透传只读帧，避免无意义拷贝。输出交给 StreamEncoder 或 MosaicCompositor。
 *
 * @param frame 当前只读 NV12 视频帧。
 * @param detections 已通过尺寸/PTS 校验的 Detection snapshot。
 * @param output_frame 返回透传帧或独立 Overlay 帧视图。
 * @return frame/buffer 合法且绘制完成时为 true。
 */
bool VideoOverlay::draw(
    const VideoFrame& frame,
    const std::vector<Detection>& detections,
    VideoFrame& output_frame)
{
    // 先返回输入视图作为默认结果；检测列表为空时直接结束，不分配或绘制。
    output_frame = frame;
    if(detections.empty())
        return true;

    if(!frame.buffer || !frame.data || frame.width <= 0 || frame.height <= 0 ||
       frame.hor_stride < frame.width || frame.ver_stride < frame.height)
    {
        printf("Detection overlay rejected an invalid NV12 frame\n");
        return false;
    }

    // buffer 边界按 stride 计算，不能只用 width*height*1.5；硬件 padding 也必须
    // 一起复制，否则编码器按 stride 读取时可能访问未初始化或越界区域。
    size_t required_size = static_cast<size_t>(frame.hor_stride) *
                           frame.ver_stride * 3 / 2;
    if(mpp_buffer_get_size(frame.buffer) < required_size)
    {
        printf(
            "Detection overlay buffer too small: need=%zu actual=%zu\n",
            required_size,
            mpp_buffer_get_size(frame.buffer));
        return false;
    }

    if(!ensureOutputBuffer(required_size))
        return false;

    VideoFrame overlay_frame = frame;
    overlay_frame.buffer = output_buffer_;
    overlay_frame.data = static_cast<uint8_t*>(
        mpp_buffer_get_ptr(output_buffer_));
    if(!overlay_frame.data)
    {
        printf("Detection overlay output buffer mapping failed\n");
        return false;
    }

    // DMA buffer 可能刚由 MPP/RGA 硬件写完。CPU memcpy/绘制前开始 cache 同步，
    // 完成后再 END，确保后续编码硬件看到 CPU 的最新修改。
    syncBuffer(frame, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    syncBuffer(overlay_frame, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
    memcpy(overlay_frame.data, frame.data, required_size);

    size_t rendered = 0;
    for(const Detection& detection : detections)
    {
        // 对外部模型结果做有限数和边界防护；NaN 参与整数转换或地址计算会导致
        // 未定义行为，越界框则可能写坏相邻 DMA 内存。
        if(!std::isfinite(detection.x1) || !std::isfinite(detection.y1) ||
           !std::isfinite(detection.x2) || !std::isfinite(detection.y2))
        {
            continue;
        }

        int x1 = clampValue(
            static_cast<int>(std::floor(detection.x1)), 0, frame.width - 1);
        int y1 = clampValue(
            static_cast<int>(std::floor(detection.y1)), 0, frame.height - 1);
        int x2 = clampValue(
            static_cast<int>(std::ceil(detection.x2)), 0, frame.width - 1);
        int y2 = clampValue(
            static_cast<int>(std::ceil(detection.y2)), 0, frame.height - 1);

        if(x2 <= x1 || y2 <= y1)
            continue;

        YuvColor box_color = detectionColor(detection.class_id);
        int thickness = std::max(2, std::min(frame.width, frame.height) / 180);
        drawRectangle(
            overlay_frame, x1, y1, x2, y2, thickness, box_color);

        int confidence_percent = clampValue(
            static_cast<int>(detection.confidence * 100.0f + 0.5f), 0, 100);
        std::string text = detection.label + " " +
                           std::to_string(confidence_percent) + "%";

        // 字模按画面宽度选择 1x/2x；文本长度也裁剪到一行可容纳范围，确保
        // 多字类别不会越过 Y/UV buffer 右边界。
        int scale = frame.width >= 480 ? 2 : 1;
        int character_step = (kGlyphWidth + 1) * scale;
        int max_characters = std::max(1, (frame.width - 4) / character_step);
        if(static_cast<int>(text.size()) > max_characters)
            text.resize(max_characters);

        int text_width = static_cast<int>(text.size()) * character_step + 4;
        int text_height = kGlyphHeight * scale + 4;
        int label_x = clampValue(x1, 0, std::max(0, frame.width - text_width));
        int label_y = y1 >= text_height ? y1 - text_height : y1;

        fillRectangle(
            overlay_frame,
            label_x,
            label_y,
            std::min(text_width, frame.width - label_x),
            std::min(text_height, frame.height - label_y),
            rgbToYuv(16, 16, 16));
        drawText(
            overlay_frame,
            label_x + 2,
            label_y + 2,
            text,
            scale,
            rgbToYuv(255, 255, 255));
        ++rendered;
    }

    syncBuffer(overlay_frame, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    syncBuffer(frame, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);

    output_frame = overlay_frame;

    if(rendered > 0)
    {
        ++rendered_frame_count_;
        rendered_detection_count_ += rendered;
        if(!first_overlay_printed_)
        {
            first_overlay_printed_ = true;
            printf(
                "Detection overlay active: stride-aware NV12, "
                "labels and confidence enabled\n");
        }
    }

    return true;
}

/** @brief 返回至少绘制了一个有效检测框的帧数。 */
size_t VideoOverlay::renderedFrameCount() const
{
    return rendered_frame_count_;
}

/** @brief 返回累计成功绘制的检测框数量。 */
size_t VideoOverlay::renderedDetectionCount() const
{
    return rendered_detection_count_;
}

/**
 * @brief 使用 BT.601 整数近似把 RGB 显示颜色转换为 YUV。
 * @param red/green/blue 0~255 的 RGB 分量。
 * @return 可直接写入 NV12 Y 与交错 UV 平面的颜色。
 */
VideoOverlay::YuvColor VideoOverlay::rgbToYuv(
    uint8_t red,
    uint8_t green,
    uint8_t blue)
{
    int y = ((66 * red + 129 * green + 25 * blue + 128) >> 8) + 16;
    int u = ((-38 * red - 74 * green + 112 * blue + 128) >> 8) + 128;
    int v = ((112 * red - 94 * green - 18 * blue + 128) >> 8) + 128;

    YuvColor color;
    color.y = static_cast<uint8_t>(clampValue(y, 0, 255));
    color.u = static_cast<uint8_t>(clampValue(u, 0, 255));
    color.v = static_cast<uint8_t>(clampValue(v, 0, 255));
    return color;
}

/**
 * @brief 根据 class_id 从固定调色板选择检测框颜色。
 * @param class_id YOLO 类别编号，负值也会被安全归一化。
 * @return NV12 绘制用 YUV 颜色。
 *
 * 使用确定性映射可让同一类别跨帧保持相同颜色，便于观察。
 */
VideoOverlay::YuvColor VideoOverlay::detectionColor(int class_id)
{
    static const uint8_t palette[][3] = {
        {255, 64, 64},
        {64, 255, 64},
        {64, 160, 255},
        {255, 220, 64},
        {255, 64, 220},
        {64, 255, 220}
    };
    int index = class_id;
    if(index < 0)
        index = -index;
    index %= static_cast<int>(sizeof(palette) / sizeof(palette[0]));
    return rgbToYuv(
        palette[index][0], palette[index][1], palette[index][2]);
}

/**
 * @brief 查找一个字符的 5x7 位图字模。
 * @param character 标签中的 ASCII 字符；小写先转大写。
 * @return 指向静态 7 行位图的指针，调用者无需释放。
 *
 * 内置字模避免在 Buildroot 板端增加字体渲染依赖，未知字符显示问号。
 */
const uint8_t* VideoOverlay::glyph(char character)
{
    static const uint8_t glyphs[][7] = {
        {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30},
        {14,17,16,16,16,17,14}, {30,17,17,17,17,17,30},
        {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16},
        {14,17,16,23,17,17,15}, {17,17,17,31,17,17,17},
        {14,4,4,4,4,4,14},     {7,2,2,2,2,18,12},
        {17,18,20,24,20,18,17},{16,16,16,16,16,16,31},
        {17,27,21,21,17,17,17},{17,25,21,19,17,17,17},
        {14,17,17,17,17,17,14},{30,17,17,30,16,16,16},
        {14,17,17,17,21,18,13},{30,17,17,30,20,18,17},
        {15,16,16,14,1,1,30},  {31,4,4,4,4,4,4},
        {17,17,17,17,17,17,14},{17,17,17,17,17,10,4},
        {17,17,17,21,21,21,10},{17,17,10,4,10,17,17},
        {17,17,10,4,4,4,4},    {31,1,2,4,8,16,31}
    };
    static const uint8_t digits[][7] = {
        {14,17,19,21,25,17,14},{4,12,4,4,4,4,14},
        {14,17,1,2,4,8,31},    {30,1,1,14,1,1,30},
        {2,6,10,18,31,2,2},    {31,16,16,30,1,1,30},
        {14,16,16,30,17,17,14},{31,1,2,4,8,8,8},
        {14,17,17,14,17,17,14},{14,17,17,15,1,1,14}
    };
    static const uint8_t period[7] = {0,0,0,0,0,12,12};
    static const uint8_t percent[7] = {25,25,2,4,8,19,19};
    static const uint8_t hyphen[7] = {0,0,0,31,0,0,0};
    static const uint8_t underscore[7] = {0,0,0,0,0,0,31};

    if(character >= 'a' && character <= 'z')
        character = static_cast<char>(character - 'a' + 'A');
    if(character >= 'A' && character <= 'Z')
        return glyphs[character - 'A'];
    if(character >= '0' && character <= '9')
        return digits[character - '0'];
    if(character == ' ')
        return kBlank;
    if(character == '.')
        return period;
    if(character == '%')
        return percent;
    if(character == '-')
        return hyphen;
    if(character == '_')
        return underscore;
    return kUnknown;
}

/** @brief 把整数限制在闭区间内，供所有像素坐标和置信度边界复用。 */
int VideoOverlay::clampValue(int value, int minimum, int maximum)
{
    return std::max(minimum, std::min(value, maximum));
}

/**
 * @brief 按 NV12 内存布局写一个像素的亮度和所属 2x2 色度单元。
 * @param frame 可写 Overlay 副本。
 * @param x/y 有效图像坐标。
 * @param color 要写入的 YUV 颜色。
 *
 * Y 地址使用 y*hor_stride+x；UV 起点使用 hor_stride*ver_stride，而不是
 * width*height。NV12 每两个水平像素共享一对 U/V，因此 x 向下对齐到偶数。
 */
void VideoOverlay::setPixel(
    const VideoFrame& frame,
    int x,
    int y,
    const YuvColor& color) const
{
    if(x < 0 || x >= frame.width || y < 0 || y >= frame.height)
        return;

    frame.data[static_cast<size_t>(y) * frame.hor_stride + x] = color.y;

    uint8_t* uv_plane = frame.data +
        static_cast<size_t>(frame.hor_stride) * frame.ver_stride;
    size_t uv_offset = static_cast<size_t>(y / 2) * frame.hor_stride +
                       static_cast<size_t>(x & ~1);
    uv_plane[uv_offset] = color.u;
    if((x & ~1) + 1 < frame.hor_stride)
        uv_plane[uv_offset + 1] = color.v;
}

/**
 * @brief 在帧边界内填充一个实心矩形。
 *
 * 先裁剪四条边，再逐像素调用 setPixel，从而让检测框、标签背景和字模共用
 * 同一套 stride/UV 边界处理。
 */
void VideoOverlay::fillRectangle(
    const VideoFrame& frame,
    int x,
    int y,
    int width,
    int height,
    const YuvColor& color) const
{
    int x1 = clampValue(x, 0, frame.width);
    int y1 = clampValue(y, 0, frame.height);
    int x2 = clampValue(x + width, 0, frame.width);
    int y2 = clampValue(y + height, 0, frame.height);

    for(int row = y1; row < y2; ++row)
    {
        for(int column = x1; column < x2; ++column)
            setPixel(frame, column, row, color);
    }
}

/** @brief 用上、下、左、右四个实心窄矩形拼成指定粗细的检测框。 */
void VideoOverlay::drawRectangle(
    const VideoFrame& frame,
    int x1,
    int y1,
    int x2,
    int y2,
    int thickness,
    const YuvColor& color) const
{
    fillRectangle(frame, x1, y1, x2 - x1 + 1, thickness, color);
    fillRectangle(
        frame, x1, y2 - thickness + 1, x2 - x1 + 1, thickness, color);
    fillRectangle(frame, x1, y1, thickness, y2 - y1 + 1, color);
    fillRectangle(
        frame, x2 - thickness + 1, y1, thickness, y2 - y1 + 1, color);
}

/**
 * @brief 按 5x7 字模在 NV12 帧上绘制一行 ASCII 文本。
 * @param scale 每个字模像素放大的倍数。
 *
 * 置位 bit 被扩展成 scale×scale 方块，字符之间保留一列间隔。
 */
void VideoOverlay::drawText(
    const VideoFrame& frame,
    int x,
    int y,
    const std::string& text,
    int scale,
    const YuvColor& color) const
{
    int cursor_x = x;
    for(char character : text)
    {
        const uint8_t* rows = glyph(character);
        for(int row = 0; row < kGlyphHeight; ++row)
        {
            for(int column = 0; column < kGlyphWidth; ++column)
            {
                if(!(rows[row] & (1 << (kGlyphWidth - 1 - column))))
                    continue;
                fillRectangle(
                    frame,
                    cursor_x + column * scale,
                    y + row * scale,
                    scale,
                    scale,
                    color);
            }
        }
        cursor_x += (kGlyphWidth + 1) * scale;
    }
}

/**
 * @brief 对 dma-buf 执行 CPU 访问开始/结束 cache 同步。
 * @param frame 其 MppBuffer 提供 dma-buf fd。
 * @param flags DMA_BUF_SYNC_START/END 与 READ/WRITE 组合。
 * @return ioctl 成功时为 true；失败只打印一次警告，调用者保留现有兼容行为。
 */
bool VideoOverlay::syncBuffer(const VideoFrame& frame, uint64_t flags) const
{
    int fd = mpp_buffer_get_fd(frame.buffer);
    if(fd < 0)
        return false;

    struct dma_buf_sync sync = {};
    sync.flags = flags;
    if(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0)
        return true;

    if(!sync_warning_printed_)
    {
        sync_warning_printed_ = true;
        perror("Detection overlay DMA buffer sync failed");
    }
    return false;
}

/**
 * @brief 确保存在至少 size 字节的独立 Overlay MppBuffer。
 *
 * 已有 buffer 足够大时直接复用；分辨率/stride 增大时释放并重新申请。优先
 * DMA32 以兼容 MPP Encoder，ION 作为平台回退。buffer/group 均由本对象持有。
 */
bool VideoOverlay::ensureOutputBuffer(size_t size)
{
    if(output_buffer_ && output_buffer_size_ >= size)
        return true;

    releaseOutputBuffer();

    MppBufferType dma32_type = static_cast<MppBufferType>(
        MPP_BUFFER_TYPE_DMA_HEAP | MPP_BUFFER_FLAGS_DMA32);
    MPP_RET ret = mpp_buffer_group_get_internal(&output_group_, dma32_type);
    if(ret != MPP_OK)
    {
        printf(
            "Detection overlay DMA32 group unavailable, "
            "falling back to ION: %d\n",
            ret);
        ret = mpp_buffer_group_get_internal(
            &output_group_, MPP_BUFFER_TYPE_ION);
    }

    if(ret != MPP_OK)
    {
        printf("Detection overlay buffer group failed: %d\n", ret);
        releaseOutputBuffer();
        return false;
    }

    ret = mpp_buffer_get(output_group_, &output_buffer_, size);
    if(ret != MPP_OK || !output_buffer_)
    {
        printf("Detection overlay output buffer allocation failed: %d\n", ret);
        releaseOutputBuffer();
        return false;
    }

    output_buffer_size_ = size;
    printf(
        "Detection overlay uses an isolated encoder buffer: %zu bytes\n",
        output_buffer_size_);
    return true;
}

/**
 * @brief 先释放 MppBuffer，再释放其所属 buffer group，并清空大小状态。
 *
 * 该顺序保证 allocation 不会在仍有本地句柄时被 group 回收；函数可重复调用。
 */
void VideoOverlay::releaseOutputBuffer()
{
    if(output_buffer_)
        mpp_buffer_put(output_buffer_);
    output_buffer_ = nullptr;
    output_buffer_size_ = 0;

    if(output_group_)
        mpp_buffer_group_put(output_group_);
    output_group_ = nullptr;
}
