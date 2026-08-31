#include "pipeline_manager.h"

#include <exception>
#include <stdio.h>
#include <thread>

#include "mosaic_compositor.h"
#include "stream_pipeline.h"

namespace
{
PipelineStatus makeInitialStatus(const PipelineConfig& config)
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
    return status;
}

void populateStatus(StreamPipeline& pipeline, PipelineStatus& status)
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

PipelineManager::PipelineManager()
    : mosaic_config_{}
{
}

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

void PipelineManager::setMosaicConfig(const MosaicConfig& config)
{
    mosaic_config_ = config;
}

bool PipelineManager::runAll()
{
    if(configs_.empty())
    {
        printf("PipelineManager has no configured streams\n");
        return false;
    }

    return mosaic_config_.enabled ? runMosaic() : runIndependent();
}

bool PipelineManager::runIndependent()
{
    statuses_.clear();
    statuses_.resize(configs_.size());
    std::vector<std::thread> workers;
    workers.reserve(configs_.size());

    printf("PipelineManager starting %zu independent streams\n", configs_.size());
    for(size_t index = 0; index < configs_.size(); ++index)
    {
        const PipelineConfig config = configs_[index];
        workers.emplace_back([this, config, index]()
        {
            PipelineStatus status = makeInitialStatus(config);
            try
            {
                printf("[%s] worker started\n", config.name.c_str());
                StreamPipeline pipeline;
                status.success = pipeline.run(config);
                populateStatus(pipeline, status);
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
            printWorkerStatus(status);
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

bool PipelineManager::runMosaic()
{
    std::vector<std::string> stream_names;
    stream_names.reserve(configs_.size());
    for(const PipelineConfig& config : configs_)
    {
        if(!config.output_url.empty())
        {
            printf("Mosaic mode requires streams without independent outputs\n");
            return false;
        }
        stream_names.push_back(config.name);
    }

    MosaicCompositor compositor(mosaic_config_, stream_names);
    if(!compositor.init())
        return false;

    statuses_.clear();
    statuses_.resize(configs_.size());
    std::thread mosaic_worker(&MosaicCompositor::run, &compositor);
    std::vector<std::thread> workers;
    workers.reserve(configs_.size());

    printf(
        "PipelineManager starting %zu mosaic input streams\n",
        configs_.size());
    for(size_t index = 0; index < configs_.size(); ++index)
    {
        const PipelineConfig config = configs_[index];
        workers.emplace_back([this, config, index, &compositor]()
        {
            PipelineStatus status = makeInitialStatus(config);
            try
            {
                printf("[%s] mosaic worker started\n", config.name.c_str());
                StreamPipeline pipeline;
                status.success = pipeline.run(config, &compositor, index);
                populateStatus(pipeline, status);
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
            printWorkerStatus(status);
        });
    }

    for(std::thread& worker : workers)
        worker.join();

    compositor.stop();
    mosaic_worker.join();
    printSummary();
    printf(
        "Mosaic summary: output_frames=%d output_fps=%.3f failed=%s\n",
        compositor.frameCount(),
        compositor.outputFps(),
        compositor.failed() ? "true" : "false");

    if(compositor.failed())
        return false;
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
           (!config.output_url.empty() &&
            current.output_url == config.output_url))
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
}
