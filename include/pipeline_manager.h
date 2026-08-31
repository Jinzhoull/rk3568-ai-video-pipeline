#ifndef PIPELINE_MANAGER_H
#define PIPELINE_MANAGER_H

#include <string>
#include <vector>

#include "common.h"

struct PipelineStatus
{
    std::string name;
    bool success;
    int decoded_frames;
    int processed_frames;
    int inference_frames;
    size_t dropped_frames;
    size_t maximum_queue_depth;
    size_t inference_dropped_frames;
    size_t inference_maximum_queue_depth;
    size_t direct_rga_frames;
    size_t copied_rga_frames;
    double video_output_fps;
    double inference_fps;
    std::string message;
};

class PipelineManager
{
public:
    PipelineManager();

    bool addPipeline(const PipelineConfig& config);
    void setMosaicConfig(const MosaicConfig& config);
    bool runAll();

    const std::vector<PipelineStatus>& statuses() const;

private:
    bool hasDuplicate(const PipelineConfig& config) const;
    bool runIndependent();
    bool runMosaic();
    void printSummary() const;

    std::vector<PipelineConfig> configs_;
    std::vector<PipelineStatus> statuses_;
    MosaicConfig mosaic_config_;
};

#endif
