#ifndef COMMON_H
#define COMMON_H

#include <chrono>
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
    std::string input_type;
    int camera_width;
    int camera_height;
    int camera_fps;
};

struct MosaicConfig
{
    bool enabled;
    std::string output_url;
    int width;
    int height;
    int fps;
};

struct LatencyStats
{
    LatencyStats();

    void reset();
    void add(const std::chrono::steady_clock::duration& duration);
    double averageMilliseconds() const;
    double minimumMilliseconds() const;
    double maximumMilliseconds() const;

    uint64_t count;
    uint64_t total_nanoseconds;
    uint64_t minimum_nanoseconds;
    uint64_t maximum_nanoseconds;
};

void printLatencyStats(const char* label, const LatencyStats& stats);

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
