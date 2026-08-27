#include "pipeline_manager.h"

#include <exception>
#include <stdio.h>
#include <thread>

#include "stream_pipeline.h"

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

    std::vector<std::thread> workers;
    workers.reserve(configs_.size());

    printf("PipelineManager starting %zu streams\n", configs_.size());

    for(size_t index = 0; index < configs_.size(); ++index)
    {
        const PipelineConfig config = configs_[index];
        workers.emplace_back([this, config, index]()
        {
            PipelineStatus status;
            status.name = config.name;
            status.success = false;
            status.decoded_frames = 0;
            status.processed_frames = 0;
            status.dropped_frames = 0;
            status.maximum_queue_depth = 0;
            status.direct_rga_frames = 0;
            status.copied_rga_frames = 0;

            try
            {
                printf("[%s] worker started\n", config.name.c_str());
                StreamPipeline pipeline;
                status.success = pipeline.run(config);
                status.decoded_frames = pipeline.decodedFrameCount();
                status.processed_frames = pipeline.frameCount();
                status.dropped_frames = pipeline.droppedFrameCount();
                status.maximum_queue_depth = pipeline.maximumQueueDepth();
                status.direct_rga_frames = pipeline.directRgaFrameCount();
                status.copied_rga_frames = pipeline.copiedRgaFrameCount();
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
                "[%s] worker %s, decoded=%d processed=%d dropped=%zu\n",
                config.name.c_str(),
                status.success ? "completed" : "failed",
                status.decoded_frames,
                status.processed_frames,
                status.dropped_frames);
        });
    }

    for(std::thread& worker : workers)
        worker.join();

    printSummary();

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

void PipelineManager::printSummary() const
{
    int successful_streams = 0;

    printf("PipelineManager summary:\n");
    for(const PipelineStatus& status : statuses_)
    {
        if(status.success)
            ++successful_streams;

        printf(
            "  %s: %s, decoded=%d processed=%d dropped=%zu "
            "max_queue_depth=%zu rga_direct=%zu rga_copied=%zu, detail=%s\n",
            status.name.c_str(),
            status.success ? "success" : "failed",
            status.decoded_frames,
            status.processed_frames,
            status.dropped_frames,
            status.maximum_queue_depth,
            status.direct_rga_frames,
            status.copied_rga_frames,
            status.message.c_str());
    }

    printf(
        "PipelineManager completed: %d/%zu streams succeeded\n",
        successful_streams,
        statuses_.size());
}
