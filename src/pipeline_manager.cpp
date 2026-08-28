#include "pipeline_manager.h"

#include <exception>
#include <stdio.h>
#include <thread>

#include "stream_pipeline.h"
#include "shared_npu_scheduler.h"

bool PipelineManager::addPipeline(const PipelineConfig& config)
{
    if(config.name.empty() ||
       config.input_url.empty() ||
       config.output_url.empty() ||
       config.model_path.empty())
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

bool PipelineManager::runAll()
{
    if(configs_.empty())
    {
        printf("PipelineManager has no configured streams\n");
        return false;
    }

    statuses_.clear();
    statuses_.resize(configs_.size());

    const PipelineConfig& shared_config = configs_.front();
    for(const PipelineConfig& config : configs_)
    {
        if(config.model_path != shared_config.model_path ||
           config.labels_path != shared_config.labels_path)
        {
            printf("PipelineManager requires one model and labels set for shared NPU\n");
            return false;
        }
    }

    SharedNpuScheduler npu_scheduler;
    if(!npu_scheduler.initialize(
        shared_config.model_path,
        shared_config.labels_path))
    {
        return false;
    }

    std::vector<std::thread> workers;
    workers.reserve(configs_.size());

    printf("PipelineManager starting %zu streams\n", configs_.size());

    for(size_t index = 0; index < configs_.size(); ++index)
    {
        const PipelineConfig config = configs_[index];
        workers.emplace_back([this, config, index, &npu_scheduler]()
        {
            PipelineStatus status;
            status.name = config.name;
            status.success = false;
            status.decoded_frames = 0;
            status.processed_frames = 0;
            status.inference_frames = 0;
            status.dropped_frames = 0;
            status.maximum_queue_depth = 0;
            status.inference_dropped_frames = 0;
            status.inference_maximum_queue_depth = 0;
            status.direct_rga_frames = 0;
            status.copied_rga_frames = 0;
            status.video_output_fps = 0.0;
            status.inference_fps = 0.0;

            try
            {
                printf("[%s] worker started\n", config.name.c_str());
                StreamPipeline pipeline;
                status.success = pipeline.run(config, &npu_scheduler);
                status.decoded_frames = pipeline.decodedFrameCount();
                status.processed_frames = pipeline.frameCount();
                status.inference_frames = pipeline.inferenceFrameCount();
                status.dropped_frames = pipeline.droppedFrameCount();
                status.maximum_queue_depth = pipeline.maximumQueueDepth();
                status.inference_dropped_frames =
                    pipeline.inferenceDroppedFrameCount();
                status.inference_maximum_queue_depth =
                    pipeline.inferenceMaximumQueueDepth();
                status.direct_rga_frames = pipeline.directRgaFrameCount();
                status.copied_rga_frames = pipeline.copiedRgaFrameCount();
                status.video_output_fps = pipeline.videoOutputFps();
                status.inference_fps = pipeline.inferenceFps();
                status.message = status.success
                    ? "completed"
                    : "pipeline returned failure";
            }
            catch(const std::exception& exception)
            {
                status.message = exception.what();
            }
            catch(...)
            {
                status.message = "unknown exception";
            }

            statuses_[index] = status;
            printf(
                "[%s] worker %s, decoded=%d processed=%d "
                "ai_inference=%d video_fps=%.3f ai_fps=%.3f "
                "video_dropped=%zu ai_dropped=%zu\n",
                config.name.c_str(),
                status.success ? "completed" : "failed",
                status.decoded_frames,
                status.processed_frames,
                status.inference_frames,
                status.video_output_fps,
                status.inference_fps,
                status.dropped_frames,
                status.inference_dropped_frames);
        });
    }

    for(std::thread& worker : workers)
        worker.join();

    npu_scheduler.shutdown();
    npu_scheduler.printProfilingStats();
    const SharedNpuSchedulerStats scheduler_stats = npu_scheduler.stats();
    printSummary(scheduler_stats);

    for(const PipelineStatus& status : statuses_)
    {
        if(!status.success)
            return false;
    }

    return true;
}

const std::vector<PipelineStatus>& PipelineManager::statuses() const
{
    return statuses_;
}

bool PipelineManager::hasDuplicate(const PipelineConfig& config) const
{
    for(const PipelineConfig& current : configs_)
    {
        if(current.name == config.name ||
           current.output_url == config.output_url)
        {
            return true;
        }
    }

    return false;
}

void PipelineManager::printSummary(
    const SharedNpuSchedulerStats& scheduler_stats) const
{
    int successful_streams = 0;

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
        "PipelineManager completed: %d/%zu streams succeeded\n",
        successful_streams,
        statuses_.size());
    printf(
        "PipelineManager shared_npu: aggregate_ai_fps=%.3f "
        "scheduler_max_queue_depth=%zu scheduler_completed=%zu\n",
        scheduler_stats.aggregate_inference_fps,
        scheduler_stats.maximum_queue_depth,
        scheduler_stats.completed);
}
