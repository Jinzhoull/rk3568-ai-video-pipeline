/*
 * 多路管理接口：保存各路配置和结束状态，选择独立输出或合成输出。
 */
#ifndef PIPELINE_MANAGER_H
#define PIPELINE_MANAGER_H

#include <string>
#include <vector>

#include "common.h"

class MosaicCompositor;

/** @brief 记录每路的帧率、丢帧数和退出原因。 */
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

/**
 * @brief 每路视频独立采集、检测和画框。
 * 独立输出时各自编码推流，多路输出模式下先拼图，再共用一个编码器。
 */
class PipelineManager
{
public:
    /** @brief 校验 name/output 不重复后追加一条配置。 */
    bool addPipeline(const PipelineConfig& config);
    /** @brief 保存多路输出模式的画布和推流配置。 */
    void setMosaicConfig(const MosaicConfig& config);
    /** @brief 按配置启动各路视频，等待全部线程结束。 */
    bool runAll();

private:
    /** @brief 检查新配置是否与已有 stream name 或独立 output URL 冲突。 */
    bool hasDuplicate(const PipelineConfig& config) const;
    /** @brief 启动并等待各路工作线程。只有多路输出模式需要合成器。 */
    void runWorkers(MosaicCompositor* compositor);
    /** @brief 汇总各路运行结果，全部成功时返回 true。 */
    bool printSummary() const;

    std::vector<PipelineConfig> configs_;
    std::vector<PipelineStatus> statuses_;
    MosaicConfig mosaic_config_{};
};

#endif
