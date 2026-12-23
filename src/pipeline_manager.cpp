/*
 * 启动各路视频处理线程，等所有线程结束后汇总结果。
 */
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

/** @brief 启动前检查必填项和重复的名称、推流地址，防止两路视频抢占同一路径。 */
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

/** @brief 保存多路输出模式的配置。 */
void PipelineManager::setMosaicConfig(const MosaicConfig& config)
{
    mosaic_config_ = config;
}

/** @brief 选择独立输出或多路输出模式，并等待各路处理结束。 */
bool PipelineManager::runAll()
{
    if(configs_.empty())
    {
        printf("PipelineManager has no configured streams\n");
        return false;
    }

    statuses_.assign(configs_.size(), PipelineStatus{});
    // 独立输出模式：每路 Pipeline 自行编码并写入各自 output_url。
    if(!mosaic_config_.enabled)
    {
        runWorkers(nullptr);
        return printSummary();
    }
     // 多路输出模式只允许设置一个合成视频地址。
    for(const PipelineConfig& config : configs_)
    {
        if(!config.output_url.empty())
        {
            printf("Mosaic mode requires streams without independent outputs\n");
            return false;
        }
    }

    // 初始化compositor
    MosaicCompositor compositor(mosaic_config_, configs_.size());
    if(!compositor.init())
        return false;

    // 先启动合成线程，等各路输入结束后再停止合成。
    std::thread mosaic_worker(&MosaicCompositor::run, &compositor);
    runWorkers(&compositor);
    compositor.stop();
    mosaic_worker.join();

    // 汇总
    const bool inputs_ok = printSummary();
    printf(
        "Mosaic summary: output_frames=%d output_fps=%.3f failed=%s\n",
        compositor.frameCount(),
        compositor.outputFps(),
        compositor.failed() ? "true" : "false");
    return inputs_ok && !compositor.failed();
}

/**
 * @brief 每个线程只写自己对应的状态，某一路失败不影响其他路。
 * 所有线程退出后，主线程再统一读取结果。
 */
void PipelineManager::runWorkers(MosaicCompositor* compositor)
{
    std::vector<std::thread> workers;
    workers.reserve(configs_.size());
    printf("PipelineManager starting %zu %s streams\n", configs_.size(),
           compositor ? "mosaic input" : "independent");

    for(size_t index = 0; index < configs_.size(); ++index)
    {
        // 每路独立线程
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
        worker.join(); //阻塞等待全部线程结束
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
