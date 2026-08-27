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

VideoOverlay::~VideoOverlay()
{
    releaseOutputBuffer();
}

bool VideoOverlay::draw(
    const VideoFrame& frame,
    const std::vector<Detection>& detections,
    VideoFrame& output_frame)
{
    output_frame = frame;
    if(detections.empty())
        return true;

    if(!frame.buffer || !frame.data || frame.width <= 0 || frame.height <= 0 ||
       frame.hor_stride < frame.width || frame.ver_stride < frame.height)
    {
        printf("Detection overlay rejected an invalid NV12 frame\n");
        return false;
    }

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

    syncBuffer(frame, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    syncBuffer(overlay_frame, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
    memcpy(overlay_frame.data, frame.data, required_size);

    size_t rendered = 0;
    for(const Detection& detection : detections)
    {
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

size_t VideoOverlay::renderedFrameCount() const
{
    return rendered_frame_count_;
}

size_t VideoOverlay::renderedDetectionCount() const
{
    return rendered_detection_count_;
}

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

int VideoOverlay::clampValue(int value, int minimum, int maximum)
{
    return std::max(minimum, std::min(value, maximum));
}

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
