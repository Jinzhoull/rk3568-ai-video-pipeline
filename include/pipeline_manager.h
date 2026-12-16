/*
 * 多路管理接口：保存各路配置和结束状态，选择独立输出或合成输出。
 */
#ifndef PIPELINE_MANAGER_H
#define PIPELINE_MANAGER_H

#include <string>
#include <vector>

#include "common.h"

class MosaicCompositor;

/** @brief 一条 Pipeline 结束后的功能、吞吐、队列和错误状态快照。 */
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
 * @brief 创建并管理多条 StreamPipeline，汇总它们的最终状态。
 *
 * 独立模式中每路拥有自己的输出；Mosaic 模式中各 Pipeline 仍独立完成输入、
 * 解码、AI 与 Overlay，再把 latest frame 发布给一个 MosaicCompositor。Manager
 * 只管理生命周期和线程，不复制 StreamPipeline 内部处理逻辑。
 */
class PipelineManager
{
public:
    /** @brief 校验 name/output 不重复后追加一条配置。 */
    bool addPipeline(const PipelineConfig& config);
    /** @brief 保存 Mosaic 输出配置；是否启用由 config.enabled 决定。 */
    void setMosaicConfig(const MosaicConfig& config);
    /** @brief 根据 Mosaic 开关选择运行模式，并等待全部工作线程结束。 */
    bool runAll();

private:
    /** @brief 检查新配置是否与已有 stream name 或独立 output URL 冲突。 */
    bool hasDuplicate(const PipelineConfig& config) const;
    /** @brief 统一启动并等待各路 worker；只有 Mosaic 模式传入合成器。 */
    void runWorkers(MosaicCompositor* compositor);
    /** @brief 汇总所有已退出的 worker，同时判断是否全部成功。 */
    bool printSummary() const;

    std::vector<PipelineConfig> configs_;
    std::vector<PipelineStatus> statuses_;
    MosaicConfig mosaic_config_{};
};

#endif
