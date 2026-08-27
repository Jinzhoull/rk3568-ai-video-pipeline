#ifndef RGA_PROCESSOR_H
#define RGA_PROCESSOR_H

#include <stddef.h>
#include <stdint.h>

#include "common.h"

class RgaProcessor
{
public:
    RgaProcessor();
    ~RgaProcessor();

    bool init(int output_width, int output_height);
    bool process(const VideoFrame& frame, uint8_t*& rgb_data, size_t& size);
    size_t directFrameCount() const;
    size_t sourceCopyCount() const;
    void printProfilingStats() const;

private:
    bool allocateBuffers(size_t source_size);

    int source_fd_;
    int resized_nv12_fd_;
    int rgb_fd_;
    uint8_t* source_data_;
    uint8_t* resized_nv12_data_;
    uint8_t* rgb_data_;
    size_t source_size_;
    size_t resized_nv12_size_;
    size_t rgb_size_;
    int output_width_;
    int output_height_;
    bool direct_source_checked_;
    bool direct_source_supported_;
    size_t direct_frame_count_;
    size_t source_copy_count_;
    LatencyStats resize_stats_;
    LatencyStats color_convert_stats_;
    LatencyStats preprocess_stats_;
};

#endif
