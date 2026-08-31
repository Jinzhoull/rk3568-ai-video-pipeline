#ifndef CAMERA_VIDEO_SOURCE_H
#define CAMERA_VIDEO_SOURCE_H

#include <atomic>
#include <string>
#include <vector>

#include "common.h"

class CameraVideoSource
{
public:
    CameraVideoSource();
    ~CameraVideoSource();
    bool open(const std::string& device, int width, int height, int fps, const char* stream_name);
    bool readFrame(VideoFrame& frame, int timeout_ms);
    void close();
    int width() const { return width_; }
    int height() const { return height_; }
    int fps() const { return fps_; }
private:
    struct Buffer { void* data; size_t length; };
    int fd_, width_, height_, fps_, bytes_per_line_, size_image_;
    MppBufferGroup group_;
    std::vector<Buffer> buffers_;
    std::string name_;
};
#endif
