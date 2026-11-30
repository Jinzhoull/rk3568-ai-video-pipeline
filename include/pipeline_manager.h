/*
 * 多路管理接口：保存各路配置和结束状态，选择独立输出或合成输出。
 */
// 核心模块接口：职责、数据边界与资源约束见对应实现文件和 architecture.md。
#ifndef PIPELINE_MANAGER_H
#define PIPELINE_MANAGER_H

#include <string>
#include <vector>

#include "common.h"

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
    /** @brief 构造空 Pipeline 列表和禁用状态的 Mosaic 配置。 */
    PipelineManager();

    /** @brief 校验 name/output 不重复后追加一条配置。 */
    bool addPipeline(const PipelineConfig& config);
    /** @brief 保存 Mosaic 输出配置；是否启用由 config.enabled 决定。 */
    void setMosaicConfig(const MosaicConfig& config);
    /** @brief 根据 Mosaic 开关选择运行模式，并等待全部工作线程结束。 */
    bool runAll();

    /** @brief 返回上一次 runAll 收集的各路状态。 */
    const std::vector<PipelineStatus>& statuses() const;

private:
    /** @brief 检查新配置是否与已有 stream name 或独立 output URL 冲突。 */
    bool hasDuplicate(const PipelineConfig& config) const;
    /** @brief 每路启动一个独立 Pipeline 线程并汇总结果。 */
    bool runIndependent();
    /** @brief 启动各路 Pipeline 加单个 Mosaic 合成线程并协调退出。 */
    bool runMosaic();
    /** @brief 统一打印每路和整体运行结果。 */
    void printSummary() const;

    std::vector<PipelineConfig> configs_;
    std::vector<PipelineStatus> statuses_;
    MosaicConfig mosaic_config_;
};

#endif
