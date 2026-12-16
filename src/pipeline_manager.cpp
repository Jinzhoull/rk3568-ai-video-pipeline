/*
 * 多路入口：检查配置，启动各路工作线程，join 后汇总各路完成状态。
 * Mosaic 模式还启动合成线程，各路发布画面快照，由合成线程统一编码输出。
 */
// 教学重点：Manager 负责多路生命周期；独立输出与 Mosaic 输出在此分流。
#include "pipeline_manager.h"

#include <exception>
#include <stdio.h>
#include <thread>

#include "mosaic_compositor.h"
#include "stream_pipeline.h"

namespace
{
/**
 * @brief 在 Pipeline 停止后复制其帧率、队列和 RGA 统计。
 * @param pipeline 已结束或不再变化的 Pipeline。
 * @param status 要更新的 Manager 状态槽。
 */
void populateStatus(const StreamPipeline& pipeline, PipelineStatus& status)
{
    status.decoded_frames = pipeline.decodedFrameCount();
    status.processed_frames = pipeline.frameCount();
    status.inference_frames = pipeline.inferenceFrameCount();
    status.dropped_frames = pipeline.droppedFrameCount();
    status.maximum_queue_depth = pipeline.maximumQueueDepth();
    status.inference_dropped_frames = pipeline.inferenceDroppedFrameCount();
    status.inference_maximum_queue_depth = pipeline.inferenceMaximumQueueDepth();
    status.direct_rga_frames = pipeline.directRgaFrameCount();
    status.copied_rga_frames = pipeline.copiedRgaFrameCount();
    status.video_output_fps = pipeline.videoOutputFps();
    status.inference_fps = pipeline.inferenceFps();
}

/** @brief 打印单个 worker 的紧凑结束摘要，便于多路日志快速定位失败流。 */
void printWorkerStatus(const PipelineStatus& status)
{
    printf(
        "[%s] worker %s, decoded=%d processed=%d "
        "ai_inference=%d video_fps=%.3f ai_fps=%.3f "
        "video_dropped=%zu ai_dropped=%zu\n",
        status.name.c_str(),
        status.success ? "completed" : "failed",
        status.decoded_frames,
        status.processed_frames,
        status.inference_frames,
        status.video_output_fps,
        status.inference_fps,
        status.dropped_frames,
        status.inference_dropped_frames);
}
}

/**
 * @brief 验证并追加一条 Pipeline 配置。
 * @param config 来自 CLI 或 ConfigLoader 的完整配置。
 * @return 必需字段存在且 name/output 不重复时为 true。
 *
 * Manager 在任何线程启动前完成重复检查，避免两个 worker 争用同一个 RTMP
 * 发布路径；Mosaic 模式允许每路 output 为空，因为它们统一发布给 compositor。
 */
bool PipelineManager::addPipeline(const PipelineConfig& config)
{
    if(config.name.empty() || config.input_url.empty() || config.model_path.empty() ||
       (!mosaic_config_.enabled && config.output_url.empty()))
    {
        printf("PipelineManager rejected an incomplete pipeline config\n");
        return false;
    }

    if(hasDuplicate(config))
    {
        printf(
            "PipelineManager rejected duplicate name or output: %s\n",
            config.name.c_str());
        return false;
    }

    configs_.push_back(config);
    return true;
}

/** @brief 保存 ConfigLoader/调用方提供的 Mosaic 运行配置。 */
void PipelineManager::setMosaicConfig(const MosaicConfig& config)
{
    mosaic_config_ = config;
}

/**
 * @brief 根据 mosaic.enabled 选择唯一运行模式，并同步等待全部线程结束。
 * @return 所有输入 Pipeline 及可选 compositor 都成功时为 true。
 */
bool PipelineManager::runAll()
{
    if(configs_.empty())
    {
        printf("PipelineManager has no configured streams\n");
        return false;
    }

    statuses_.assign(configs_.size(), PipelineStatus{});
    if(!mosaic_config_.enabled)
    {
        runWorkers(nullptr);
        return printSummary();
    }

    for(const PipelineConfig& config : configs_)
    {
        if(!config.output_url.empty())
        {
            printf("Mosaic mode requires streams without independent outputs\n");
            return false;
        }
    }

    // 合成器必须覆盖全部输入线程的生命周期，最后一个发布者退出后才能停止。
    MosaicCompositor compositor(mosaic_config_, configs_.size());
    if(!compositor.init())
        return false;

    std::thread mosaic_worker(&MosaicCompositor::run, &compositor);
    runWorkers(&compositor);
    compositor.stop();
    mosaic_worker.join();

    const bool inputs_ok = printSummary();
    printf(
        "Mosaic summary: output_frames=%d output_fps=%.3f failed=%s\n",
        compositor.frameCount(),
        compositor.outputFps(),
        compositor.failed() ? "true" : "false");
    return inputs_ok && !compositor.failed();
}

/**
 * @brief 每路独立运行，异常只记入该路的状态。
 *
 * 启动前已经分配好所有状态槽。线程只写自己的下标，主线程在 join 后汇总。
 * 独立输出与 Mosaic 使用同一套启动流程，区别在于帧的输出目标。
 */
void PipelineManager::runWorkers(MosaicCompositor* compositor)
{
    std::vector<std::thread> workers;
    workers.reserve(configs_.size());
    printf("PipelineManager starting %zu %s streams\n", configs_.size(),
           compositor ? "mosaic input" : "independent");

    for(size_t index = 0; index < configs_.size(); ++index)
    {
        workers.emplace_back([this, index, compositor]()
        {
            const PipelineConfig& config = configs_[index];
            PipelineStatus& status = statuses_[index];
            status.name = config.name;
            try
            {
                printf("[%s] %sworker started\n", config.name.c_str(),
                       compositor ? "mosaic " : "");
                StreamPipeline pipeline;
                status.success = pipeline.run(config, compositor, index);
                populateStatus(pipeline, status);
                status.message = status.success ? "completed" : "pipeline returned failure";
            }
            catch(const std::exception& exception)
            {
                status.message = exception.what();
            }
            catch(...)
            {
                status.message = "unknown exception";
            }
            printWorkerStatus(status);
        });
    }

    for(std::thread& worker : workers)
        worker.join();
}

/**
 * @brief 检查 stream name，及非空独立 output URL 是否已经存在。
 * @return 任一冲突时为 true。
 */
bool PipelineManager::hasDuplicate(const PipelineConfig& config) const
{
    for(const PipelineConfig& current : configs_)
    {
        if(current.name == config.name ||
           (!config.output_url.empty() &&
            current.output_url == config.output_url))
        {
            return true;
        }
    }

    return false;
}

/**
 * @brief 输出所有 Pipeline 的功能结果、真实 FPS、背压和 Reduced-Copy 统计。
 *
 * 汇总发生在 join 之后，读取状态无需额外锁，也不会干扰实时处理线程。
 */
bool PipelineManager::printSummary() const
{
    size_t successful_streams = 0;

    printf("PipelineManager summary:\n");
    for(const PipelineStatus& status : statuses_)
    {
        if(status.success)
            ++successful_streams;

        printf(
            "  %s: %s, decoded=%d processed=%d ai_inference=%d "
            "video_fps=%.3f ai_fps=%.3f video_dropped=%zu "
            "video_max_queue_depth=%zu ai_dropped=%zu "
            "ai_max_queue_depth=%zu rga_direct=%zu rga_copied=%zu, "
            "detail=%s\n",
            status.name.c_str(),
            status.success ? "success" : "failed",
            status.decoded_frames,
            status.processed_frames,
            status.inference_frames,
            status.video_output_fps,
            status.inference_fps,
            status.dropped_frames,
            status.maximum_queue_depth,
            status.inference_dropped_frames,
            status.inference_maximum_queue_depth,
            status.direct_rga_frames,
            status.copied_rga_frames,
            status.message.c_str());
    }

    printf(
        "PipelineManager completed: %zu/%zu streams succeeded\n",
        successful_streams,
        statuses_.size());
    return successful_streams == statuses_.size();
}
