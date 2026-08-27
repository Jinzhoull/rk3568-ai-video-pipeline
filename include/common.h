#ifndef COMMON_H
#define COMMON_H

#include <stdint.h>

#include <string>
#include <vector>

#include "rk_mpi.h"

struct EncodedPacket
{
    std::vector<uint8_t> data;
    int64_t pts;
    int64_t dts;
    bool key_frame;
};

struct VideoFrame
{
    MppBuffer buffer;
    uint8_t* data;
    int width;
    int height;
    int hor_stride;
    int ver_stride;
    int64_t pts;
    bool eos;
};

struct Detection
{
    int class_id;
    float confidence;
    float x1;
    float y1;
    float x2;
    float y2;
    std::string label;
};

struct PipelineConfig
{
    std::string name;
    std::string input_url;
    std::string output_url;
    std::string model_path;
    std::string labels_path;
    int max_frames;
    int queue_capacity;
};

class ManagedVideoFrame
{
public:
    ManagedVideoFrame();
    explicit ManagedVideoFrame(const VideoFrame& frame);
    ~ManagedVideoFrame();

    ManagedVideoFrame(ManagedVideoFrame&& other) noexcept;
    ManagedVideoFrame& operator=(ManagedVideoFrame&& other) noexcept;

    ManagedVideoFrame(const ManagedVideoFrame&) = delete;
    ManagedVideoFrame& operator=(const ManagedVideoFrame&) = delete;

    const VideoFrame& frame() const;
    bool valid() const;

private:
    void release();

    VideoFrame frame_;
};

#endif
