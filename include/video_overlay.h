#ifndef VIDEO_OVERLAY_H
#define VIDEO_OVERLAY_H

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "common.h"

class VideoOverlay
{
public:
    VideoOverlay();
    ~VideoOverlay();

    bool draw(
        const VideoFrame& frame,
        const std::vector<Detection>& detections,
        VideoFrame& output_frame);

    size_t renderedFrameCount() const;
    size_t renderedDetectionCount() const;

private:
    struct YuvColor
    {
        uint8_t y;
        uint8_t u;
        uint8_t v;
    };

    static YuvColor rgbToYuv(uint8_t red, uint8_t green, uint8_t blue);
    static YuvColor detectionColor(int class_id);
    static const uint8_t* glyph(char character);
    static int clampValue(int value, int minimum, int maximum);

    void setPixel(
        const VideoFrame& frame,
        int x,
        int y,
        const YuvColor& color) const;
    void fillRectangle(
        const VideoFrame& frame,
        int x,
        int y,
        int width,
        int height,
        const YuvColor& color) const;
    void drawRectangle(
        const VideoFrame& frame,
        int x1,
        int y1,
        int x2,
        int y2,
        int thickness,
        const YuvColor& color) const;
    void drawText(
        const VideoFrame& frame,
        int x,
        int y,
        const std::string& text,
        int scale,
        const YuvColor& color) const;

    bool syncBuffer(const VideoFrame& frame, uint64_t flags) const;
    bool ensureOutputBuffer(size_t size);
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
